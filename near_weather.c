/*
 * Copyright (c) 2026, Barry Martin
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "near_weather.h"

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DEG_TO_RAD (3.14159265358979323846 / 180.0)
#define BATCH_SIZE 100U
#define DEFAULT_CHUNK_MAX 3800U

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
} strbuf;

static int strbuf_ensure(strbuf *sb, size_t extra)
{
    if (extra > SIZE_MAX - sb->length - 1)
        return -1;

    size_t needed = sb->length + extra + 1;
    if (needed <= sb->capacity)
        return 0;

    size_t cap = sb->capacity == 0 ? 512 : sb->capacity;
    while (cap < needed) {
        if (cap > SIZE_MAX / 2) {
            cap = needed;
            break;
        }
        cap *= 2;
    }

    char *grown = realloc(sb->data, cap);
    if (grown == NULL)
        return -1;

    sb->data = grown;
    sb->capacity = cap;
    return 0;
}

static int strbuf_append(strbuf *sb, const char *s, size_t len)
{
    if (strbuf_ensure(sb, len) != 0)
        return -1;

    if (len > 0)
        memcpy(sb->data + sb->length, s, len);

    sb->length += len;
    sb->data[sb->length] = '\0';
    return 0;
}

static int strbuf_append_str(strbuf *sb, const char *s)
{
    return strbuf_append(sb, s, strlen(s));
}

static int strbuf_append_fmt(strbuf *sb, const char *fmt, ...)
{
    va_list ap;
    va_list ap_copy;

    va_start(ap, fmt);
    va_copy(ap_copy, ap);
    int n = vsnprintf(NULL, 0, fmt, ap_copy);
    va_end(ap_copy);

    if (n < 0) {
        va_end(ap);
        return -1;
    }

    if (strbuf_ensure(sb, (size_t)n) != 0) {
        va_end(ap);
        return -1;
    }

    vsnprintf(sb->data + sb->length, (size_t)n + 1, fmt, ap);
    va_end(ap);

    sb->length += (size_t)n;
    return 0;
}

static int strbuf_append_html(strbuf *sb, const char *s)
{
    for (const char *p = s; *p != '\0'; p++) {
        switch (*p) {
        case '&':
            if (strbuf_append(sb, "&amp;", 5) != 0)
                return -1;
            break;
        case '<':
            if (strbuf_append(sb, "&lt;", 4) != 0)
                return -1;
            break;
        case '>':
            if (strbuf_append(sb, "&gt;", 4) != 0)
                return -1;
            break;
        default:
            if (strbuf_append(sb, p, 1) != 0)
                return -1;
            break;
        }
    }
    return 0;
}

static void strbuf_free(strbuf *sb)
{
    free(sb->data);
    sb->data = NULL;
    sb->length = 0;
    sb->capacity = 0;
}

const char *near_weather_compass_direction(double bearing)
{
    static const char *const directions[] = {
        "N", "NNE", "NE", "ENE",
        "E", "ESE", "SE", "SSE",
        "S", "SSW", "SW", "WSW",
        "W", "WNW", "NW", "NNW"
    };

    int index = (int)((bearing + 11.25) / 22.5) % 16;
    if (index < 0)
        index += 16;

    return directions[index];
}

static double initial_bearing(
    double lat1, double lon1,
    double lat2, double lon2)
{
    lat1 *= DEG_TO_RAD;
    lon1 *= DEG_TO_RAD;
    lat2 *= DEG_TO_RAD;
    lon2 *= DEG_TO_RAD;

    double dlon = lon2 - lon1;

    double y = sin(dlon) * cos(lat2);
    double x = cos(lat1) * sin(lat2)
             - sin(lat1) * cos(lat2) * cos(dlon);

    double bearing = atan2(y, x) / DEG_TO_RAD;
    if (bearing < 0.0)
        bearing += 360.0;

    return bearing;
}

int near_weather_normalise_icao(const char *input, char out[5])
{
    if (input == NULL || out == NULL)
        return -1;

    size_t len = strlen(input);
    if (len != 3 && len != 4)
        return -1;

    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)input[i];
        if (!((c >= 'A' && c <= 'Z') ||
              (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9')))
            return -1;
        out[i] = (char)toupper(c);
    }

    out[len] = '\0';
    return 0;
}

static void record_fetch_error(
    const weather_result *res,
    const char *label,
    char *error,
    size_t error_size)
{
    snprintf(error, error_size, "%s request failed: %s (HTTP %ld)",
             label,
             res->error[0] ? res->error :
             weather_status_string(res->status),
             res->http_status);
}

static const station_record *resolve_reference_station(
    const station_catalogue *catalogue,
    const char *icao)
{
    const station_record *ref = station_catalogue_find(catalogue, icao);
    if (ref == NULL)
        return NULL;

    if (strlen(icao) == 3 &&
        ref->flags == 0 &&
        strcmp(ref->country, "US") == 0) {
        static const char prefixes[2] = { 'K', 'P' };
        for (size_t i = 0; i < 2; i++) {
            char cand[5];
            cand[0] = prefixes[i];
            memcpy(cand + 1, icao, 4);

            const station_record *kref = station_catalogue_find(catalogue, cand);
            if (kref != NULL &&
                kref->flags != 0 &&
                (kref->country[0] == '\0' || strcmp(kref->country, "US") == 0)) {
                return kref;
            }
        }
    }

    return ref;
}

int near_weather_lookup(
    const station_catalogue *catalogue,
    const char *icao_in,
    near_weather_result *result)
{
    if (catalogue == NULL || icao_in == NULL || result == NULL) {
        if (result != NULL) {
            memset(result, 0, sizeof(*result));
            result->status = NEAR_WEATHER_BAD_ARGUMENT;
            snprintf(result->error, sizeof(result->error), "invalid argument");
        }
        return -1;
    }

    memset(result, 0, sizeof(*result));

    char icao[5];
    if (near_weather_normalise_icao(icao_in, icao) != 0) {
        result->status = NEAR_WEATHER_BAD_ARGUMENT;
        snprintf(result->error, sizeof(result->error),
                 "invalid ICAO identifier");
        return -1;
    }

    const station_record *reference = resolve_reference_station(catalogue, icao);
    if (reference == NULL) {
        result->status = NEAR_WEATHER_NOT_FOUND;
        return 0;
    }

    result->reference.station = reference;
    result->reference.distance_nm = 0.0;
    result->reference.bearing_deg = 0.0;

    station_nearby *nearby = NULL;
    size_t nearby_count = 0;

    if (station_catalogue_nearest(
            catalogue,
            reference->latitude,
            reference->longitude,
            catalogue->count,
            STATION_FLAG_METAR | STATION_FLAG_TAF,
            reference->icao,
            &nearby,
            &nearby_count) != 0) {
        result->status = NEAR_WEATHER_MEMORY_ERROR;
        snprintf(result->error, sizeof(result->error),
                 "nearest-station lookup failed");
        return -1;
    }

    station_nearby *candidates = calloc(nearby_count + 1, sizeof(*candidates));
    if (candidates == NULL) {
        free(nearby);
        result->status = NEAR_WEATHER_MEMORY_ERROR;
        snprintf(result->error, sizeof(result->error),
                 "unable to allocate candidate list");
        return -1;
    }

    size_t candidate_count = 0;
    candidates[candidate_count].station = reference;
    candidates[candidate_count].distance_nm = 0.0;
    candidate_count++;

    for (size_t i = 0; i < nearby_count; i++) {
        if (nearby[i].distance_nm > NEAR_WEATHER_MAX_DISTANCE_NM)
            break;
        candidates[candidate_count++] = nearby[i];
    }

    for (size_t offset = 0;
         offset < candidate_count &&
         result->nearby_count < NEAR_WEATHER_MAX_NEARBY;
         offset += BATCH_SIZE) {

        size_t batch_count = candidate_count - offset;
        if (batch_count > BATCH_SIZE)
            batch_count = BATCH_SIZE;

        const char *metar_icaos[BATCH_SIZE];
        const char *taf_icaos[BATCH_SIZE];
        size_t metar_map[BATCH_SIZE];
        size_t taf_map[BATCH_SIZE];
        size_t metar_count = 0;
        size_t taf_count = 0;

        for (size_t i = 0; i < batch_count; i++) {
            const station_record *st = candidates[offset + i].station;
            int is_ref = (offset == 0 && i == 0);
            int can_query_live = (strlen(st->icao) == WEATHER_ICAO_LENGTH);

            if (can_query_live &&
                ((st->flags & STATION_FLAG_METAR) ||
                 (is_ref && st->flags == 0))) {
                metar_icaos[metar_count] = st->icao;
                metar_map[metar_count] = i;
                metar_count++;
            }

            if (can_query_live &&
                ((st->flags & STATION_FLAG_TAF) ||
                 (is_ref && st->flags == 0))) {
                taf_icaos[taf_count] = st->icao;
                taf_map[taf_count] = i;
                taf_count++;
            }
        }

        if (metar_count == 0 && taf_count == 0)
            continue;

        weather_result metar = {0};
        weather_result taf = {0};

        if (weather_fetch_both(
                metar_icaos, metar_count, &metar,
                taf_icaos, taf_count, &taf) != 0) {
            if (metar_count > 0 &&
                metar.status != WEATHER_STATUS_OK &&
                metar.status != WEATHER_STATUS_NO_DATA) {
                record_fetch_error(&metar, "METAR",
                                   result->error, sizeof(result->error));
            } else {
                record_fetch_error(&taf, "TAF",
                                   result->error, sizeof(result->error));
            }
            weather_result_free(&metar);
            weather_result_free(&taf);
            free(candidates);
            free(nearby);
            result->status = NEAR_WEATHER_FETCH_ERROR;
            return -1;
        }

        const weather_report *m_by_idx[BATCH_SIZE] = {0};
        const weather_report *t_by_idx[BATCH_SIZE] = {0};

        if (metar.reports != NULL) {
            for (size_t k = 0; k < metar.station_count; k++) {
                if (metar.reports[k].found)
                    m_by_idx[metar_map[k]] = &metar.reports[k];
            }
        }

        if (taf.reports != NULL) {
            for (size_t k = 0; k < taf.station_count; k++) {
                if (taf.reports[k].found)
                    t_by_idx[taf_map[k]] = &taf.reports[k];
            }
        }

        for (size_t i = 0;
             i < batch_count &&
             result->nearby_count < NEAR_WEATHER_MAX_NEARBY;
             i++) {

            const weather_report *m = m_by_idx[i];
            const weather_report *t = t_by_idx[i];

            if (offset == 0 && i == 0) {
                if (m != NULL) {
                    result->reference.has_metar = 1;
                    result->reference.metar = *m;
                }
                if (t != NULL) {
                    result->reference.has_taf = 1;
                    result->reference.taf = *t;
                }
                continue;
            }

            if (m == NULL && t == NULL)
                continue;

            near_weather_entry *entry = &result->nearby[result->nearby_count];
            const station_record *st = candidates[offset + i].station;

            entry->station = st;
            entry->distance_nm = candidates[offset + i].distance_nm;
            entry->bearing_deg = initial_bearing(
                reference->latitude,
                reference->longitude,
                st->latitude,
                st->longitude);

            if (m != NULL) {
                entry->has_metar = 1;
                entry->metar = *m;
            }
            if (t != NULL) {
                entry->has_taf = 1;
                entry->taf = *t;
            }

            result->nearby_count++;
        }

        weather_result_free(&metar);
        weather_result_free(&taf);
    }

    free(candidates);
    free(nearby);

    result->status = NEAR_WEATHER_OK;
    return 0;
}

static int format_entry_header(
    strbuf *sb,
    const near_weather_entry *entry,
    int is_reference)
{
    const station_record *st = entry->station;
    const char *name = st->name[0] ? st->name : "Unknown airport";
    int distance = (int)(entry->distance_nm + 0.5);

    if (strbuf_append_str(sb, "<b>") != 0 ||
        strbuf_append_html(sb, st->icao) != 0 ||
        strbuf_append_str(sb, " - ") != 0 ||
        strbuf_append_html(sb, name) != 0 ||
        strbuf_append_fmt(sb, "</b> %dNM", distance) != 0)
        return -1;

    if (!is_reference && entry->distance_nm > 0.5) {
        if (strbuf_append_fmt(
                sb, " %s",
                near_weather_compass_direction(entry->bearing_deg)) != 0)
            return -1;
    }

    return strbuf_append_str(sb, "\n");
}

static int format_entry_html(
    strbuf *sb,
    const near_weather_entry *entry,
    int is_reference)
{
    if (format_entry_header(sb, entry, is_reference) != 0)
        return -1;

    if (!entry->has_metar && !entry->has_taf) {
        return strbuf_append_str(sb, "No current METAR or TAF.\n");
    }

    if (entry->has_metar) {
        if (strbuf_append_html(sb, entry->metar.raw) != 0 ||
            strbuf_append_str(sb, "\n") != 0)
            return -1;
    }

    if (entry->has_taf) {
        if (strbuf_append_html(sb, entry->taf.raw) != 0 ||
            strbuf_append_str(sb, "\n") != 0)
            return -1;
    }

    return 0;
}

static int flush_chunk(
    strbuf *msg,
    near_weather_chunk_fn chunk_fn,
    void *userdata)
{
    if (msg->length == 0)
        return 0;

    int rc = chunk_fn(msg->data, userdata);
    msg->length = 0;
    msg->data[0] = '\0';
    return rc;
}

static int append_or_flush_entry(
    strbuf *msg,
    const near_weather_entry *entry,
    int is_reference,
    size_t max_chunk_bytes,
    near_weather_chunk_fn chunk_fn,
    void *userdata)
{
    strbuf block = {0};

    if (format_entry_html(&block, entry, is_reference) != 0) {
        strbuf_free(&block);
        return -1;
    }

    size_t sep_len = (msg->length > 0 && !is_reference) ? 1 : 0;

    if (msg->length > 0 &&
        msg->length + sep_len + block.length > max_chunk_bytes) {
        if (flush_chunk(msg, chunk_fn, userdata) != 0) {
            strbuf_free(&block);
            return -1;
        }
        sep_len = 0;
    }

    if (msg->length + sep_len + block.length <= max_chunk_bytes) {
        if (sep_len > 0 && strbuf_append_str(msg, "\n") != 0) {
            strbuf_free(&block);
            return -1;
        }
        if (strbuf_append(msg, block.data, block.length) != 0) {
            strbuf_free(&block);
            return -1;
        }
        strbuf_free(&block);
        return 0;
    }

    strbuf_free(&block);

    if (msg->length > 0 && flush_chunk(msg, chunk_fn, userdata) != 0)
        return -1;

    strbuf part = {0};
    if (format_entry_header(&part, entry, is_reference) != 0) {
        strbuf_free(&part);
        return -1;
    }
    if (entry->has_metar) {
        if (strbuf_append_html(&part, entry->metar.raw) != 0 ||
            strbuf_append_str(&part, "\n") != 0) {
            strbuf_free(&part);
            return -1;
        }
    }
    if (part.length > max_chunk_bytes)
        part.data[max_chunk_bytes] = '\0';
    if (chunk_fn(part.data, userdata) != 0) {
        strbuf_free(&part);
        return -1;
    }
    strbuf_free(&part);

    if (entry->has_taf) {
        if (format_entry_header(&part, entry, is_reference) != 0 ||
            strbuf_append_html(&part, entry->taf.raw) != 0 ||
            strbuf_append_str(&part, "\n") != 0) {
            strbuf_free(&part);
            return -1;
        }
        if (part.length > max_chunk_bytes)
            part.data[max_chunk_bytes] = '\0';
        if (chunk_fn(part.data, userdata) != 0) {
            strbuf_free(&part);
            return -1;
        }
        strbuf_free(&part);
    }

    return 0;
}

int near_weather_format_telegram_html(
    const near_weather_result *result,
    size_t max_chunk_bytes,
    near_weather_chunk_fn chunk_fn,
    void *userdata)
{
    if (result == NULL || chunk_fn == NULL ||
        result->status != NEAR_WEATHER_OK ||
        result->reference.station == NULL)
        return -1;

    if (max_chunk_bytes == 0 || max_chunk_bytes > 4096U)
        max_chunk_bytes = DEFAULT_CHUNK_MAX;

    strbuf msg = {0};

    if (strbuf_append_str(&msg, "Nearest weather stations:\n") != 0) {
        strbuf_free(&msg);
        return -1;
    }

    if (append_or_flush_entry(
            &msg, &result->reference, 1,
            max_chunk_bytes, chunk_fn, userdata) != 0) {
        strbuf_free(&msg);
        return -1;
    }

    for (size_t i = 0; i < result->nearby_count; i++) {
        if (append_or_flush_entry(
                &msg, &result->nearby[i], 0,
                max_chunk_bytes, chunk_fn, userdata) != 0) {
            strbuf_free(&msg);
            return -1;
        }
    }

    if (result->nearby_count == 0) {
        static const char none_msg[] =
            "\nNo nearby reporting stations found within 200 NM.\n";
        if (msg.length + sizeof(none_msg) > max_chunk_bytes &&
            flush_chunk(&msg, chunk_fn, userdata) != 0) {
            strbuf_free(&msg);
            return -1;
        }
        if (strbuf_append_str(&msg, none_msg) != 0) {
            strbuf_free(&msg);
            return -1;
        }
    }

    int rc = flush_chunk(&msg, chunk_fn, userdata);
    strbuf_free(&msg);
    return rc;
}

static void populate_entry_from_cache(
    const weather_cache *cache,
    const station_record *st,
    near_weather_entry *entry)
{
    const weather_cache_entry *m = weather_cache_find_metar(cache, st->icao);
    const weather_cache_entry *t = weather_cache_find_taf(cache, st->icao);

    if (m != NULL) {
        entry->has_metar = 1;
        snprintf(entry->metar.icao, sizeof(entry->metar.icao), "%s", m->icao);
        snprintf(entry->metar.raw, sizeof(entry->metar.raw), "%s", m->raw);
        snprintf(entry->metar.report_time, sizeof(entry->metar.report_time),
                 "%s", m->timestamp);
        entry->metar.found = 1;
    }

    if (t != NULL) {
        entry->has_taf = 1;
        snprintf(entry->taf.icao, sizeof(entry->taf.icao), "%s", t->icao);
        snprintf(entry->taf.raw, sizeof(entry->taf.raw), "%s", t->raw);
        snprintf(entry->taf.issue_time, sizeof(entry->taf.issue_time),
                 "%s", t->timestamp);
        entry->taf.found = 1;
    }
}

int near_weather_lookup_cached(
    const station_catalogue *catalogue,
    const weather_cache *cache,
    const char *icao_in,
    near_weather_result *result)
{
    if (catalogue == NULL || cache == NULL || icao_in == NULL || result == NULL) {
        if (result != NULL) {
            memset(result, 0, sizeof(*result));
            result->status = NEAR_WEATHER_BAD_ARGUMENT;
            snprintf(result->error, sizeof(result->error), "invalid argument");
        }
        return -1;
    }

    memset(result, 0, sizeof(*result));

    char icao[5];
    if (near_weather_normalise_icao(icao_in, icao) != 0) {
        result->status = NEAR_WEATHER_BAD_ARGUMENT;
        snprintf(result->error, sizeof(result->error),
                 "invalid ICAO identifier");
        return -1;
    }

    const station_record *reference = resolve_reference_station(catalogue, icao);
    if (reference == NULL) {
        result->status = NEAR_WEATHER_NOT_FOUND;
        return 0;
    }

    result->reference.station = reference;
    result->reference.distance_nm = 0.0;
    result->reference.bearing_deg = 0.0;
    populate_entry_from_cache(cache, reference, &result->reference);

    station_nearby *nearby = NULL;
    size_t nearby_count = 0;

    if (station_catalogue_nearest(
            catalogue,
            reference->latitude,
            reference->longitude,
            catalogue->count,
            STATION_FLAG_METAR | STATION_FLAG_TAF,
            reference->icao,
            &nearby,
            &nearby_count) != 0) {
        result->status = NEAR_WEATHER_MEMORY_ERROR;
        snprintf(result->error, sizeof(result->error),
                 "nearest-station lookup failed");
        return -1;
    }

    for (size_t i = 0;
         i < nearby_count && result->nearby_count < NEAR_WEATHER_MAX_NEARBY;
         i++) {
        if (nearby[i].distance_nm > NEAR_WEATHER_MAX_DISTANCE_NM)
            break;

        const station_record *st = nearby[i].station;
        near_weather_entry candidate = {0};
        candidate.station = st;
        candidate.distance_nm = nearby[i].distance_nm;
        candidate.bearing_deg = initial_bearing(
            reference->latitude,
            reference->longitude,
            st->latitude,
            st->longitude);

        populate_entry_from_cache(cache, st, &candidate);

        if (!candidate.has_metar && !candidate.has_taf)
            continue;

        result->nearby[result->nearby_count++] = candidate;
    }

    free(nearby);
    result->status = NEAR_WEATHER_OK;
    return 0;
}

/*
 * Copyright (c) 2026, Barry Martin
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "weather_cache.h"

#include <curl/curl.h>
#include <zlib.h>

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define METAR_CACHE_URL "https://aviationweather.gov/data/cache/metars.cache.csv.gz"
#define TAF_CACHE_URL   "https://aviationweather.gov/data/cache/tafs.cache.xml.gz"
#define CACHE_USER_AGENT "AviationWeatherBot/0.1"

#define COMPRESSED_MAX   (8U * 1024U * 1024U)
#define UNCOMPRESSED_MAX (32U * 1024U * 1024U)

typedef struct {
    unsigned char *data;
    size_t length;
    size_t capacity;
    int failed;
} byte_buffer;

typedef struct {
    char etag[128];
} header_capture;

static int ascii_strncasecmp(const char *a, const char *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (a[i] == '\0' || b[i] == '\0')
            return (unsigned char)a[i] - (unsigned char)b[i];
        int ca = tolower((unsigned char)a[i]);
        int cb = tolower((unsigned char)b[i]);
        if (ca != cb)
            return ca - cb;
    }
    return 0;
}

static char *dup_nstr(const char *s, size_t len)
{
    char *copy = malloc(len + 1);
    if (copy == NULL)
        return NULL;
    if (len > 0)
        memcpy(copy, s, len);
    copy[len] = '\0';
    return copy;
}

static void free_table(weather_cache_table *table)
{
    if (table == NULL)
        return;

    for (size_t i = 0; i < table->count; i++)
        free(table->entries[i].raw);

    free(table->entries);
    table->entries = NULL;
    table->count = 0;
}

void weather_cache_init(weather_cache *cache, int refresh_interval_sec)
{
    if (cache == NULL)
        return;

    memset(cache, 0, sizeof(*cache));
    cache->refresh_interval_sec =
        refresh_interval_sec > 0 ? refresh_interval_sec : 60;
}

void weather_cache_free(weather_cache *cache)
{
    if (cache == NULL)
        return;

    free_table(&cache->metars);
    free_table(&cache->tafs);
    memset(cache, 0, sizeof(*cache));
}

int weather_cache_ready(const weather_cache *cache)
{
    if (cache == NULL)
        return 0;
    return cache->metars.count > 0 || cache->tafs.count > 0;
}

static size_t write_bytes_cb(
    char *ptr, size_t size, size_t nmemb, void *userdata)
{
    byte_buffer *buf = userdata;

    if (size != 0 && nmemb > SIZE_MAX / size) {
        buf->failed = 1;
        return 0;
    }

    size_t bytes = size * nmemb;
    if (bytes > COMPRESSED_MAX - buf->length) {
        buf->failed = 1;
        return 0;
    }

    size_t needed = buf->length + bytes + 1;
    if (needed > buf->capacity) {
        size_t cap = buf->capacity == 0 ? 65536U : buf->capacity;
        while (cap < needed) {
            if (cap > COMPRESSED_MAX / 2) {
                cap = COMPRESSED_MAX + 1;
                break;
            }
            cap *= 2;
        }
        if (cap > COMPRESSED_MAX + 1)
            cap = COMPRESSED_MAX + 1;

        unsigned char *grown = realloc(buf->data, cap);
        if (grown == NULL) {
            buf->failed = 1;
            return 0;
        }
        buf->data = grown;
        buf->capacity = cap;
    }

    memcpy(buf->data + buf->length, ptr, bytes);
    buf->length += bytes;
    buf->data[buf->length] = '\0';
    return bytes;
}

static size_t header_cb(
    char *buffer, size_t size, size_t nitems, void *userdata)
{
    header_capture *cap = userdata;
    size_t total = size * nitems;

    if (total > 5 && ascii_strncasecmp(buffer, "ETag:", 5) == 0) {
        const char *p = buffer + 5;
        size_t rem = total - 5;

        while (rem > 0 && (*p == ' ' || *p == '\t')) {
            p++;
            rem--;
        }
        while (rem > 0 &&
               (p[rem - 1] == '\r' || p[rem - 1] == '\n' ||
                p[rem - 1] == ' '  || p[rem - 1] == '\t')) {
            rem--;
        }
        if (rem > 0 && rem < sizeof(cap->etag)) {
            memcpy(cap->etag, p, rem);
            cap->etag[rem] = '\0';
        }
    }

    return total;
}

static int gunzip_buffer(
    const unsigned char *src,
    size_t src_len,
    char **out_data,
    size_t *out_len)
{
    *out_data = NULL;
    *out_len = 0;

    if (src == NULL || src_len == 0)
        return -1;

    z_stream zs;
    memset(&zs, 0, sizeof(zs));

    if (inflateInit2(&zs, 16 + MAX_WBITS) != Z_OK)
        return -1;

    size_t cap = src_len * 6U;
    if (cap < 65536U)
        cap = 65536U;
    if (cap > UNCOMPRESSED_MAX + 1)
        cap = UNCOMPRESSED_MAX + 1;

    char *dst = malloc(cap);
    if (dst == NULL) {
        inflateEnd(&zs);
        return -1;
    }

    zs.next_in = (Bytef *)(uintptr_t)src;
    zs.avail_in = (uInt)src_len;

    for (;;) {
        if (zs.total_out >= UNCOMPRESSED_MAX) {
            free(dst);
            inflateEnd(&zs);
            return -1;
        }

        if (zs.total_out + 1 >= cap) {
            size_t new_cap = cap * 2U;
            if (new_cap > UNCOMPRESSED_MAX + 1)
                new_cap = UNCOMPRESSED_MAX + 1;
            if (new_cap <= cap) {
                free(dst);
                inflateEnd(&zs);
                return -1;
            }
            char *grown = realloc(dst, new_cap);
            if (grown == NULL) {
                free(dst);
                inflateEnd(&zs);
                return -1;
            }
            dst = grown;
            cap = new_cap;
        }

        zs.next_out = (Bytef *)(dst + zs.total_out);
        zs.avail_out = (uInt)(cap - 1 - zs.total_out);

        int zrc = inflate(&zs, Z_NO_FLUSH);
        if (zrc == Z_STREAM_END)
            break;
        if (zrc != Z_OK) {
            free(dst);
            inflateEnd(&zs);
            return -1;
        }
    }

    size_t total = zs.total_out;
    inflateEnd(&zs);

    dst[total] = '\0';
    *out_data = dst;
    *out_len = total;
    return 0;
}

static int normalise_icao(const char *s, size_t len, char out[5])
{
    if (s == NULL || len != WEATHER_ICAO_LENGTH)
        return -1;

    for (size_t i = 0; i < 4; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!((c >= 'A' && c <= 'Z') ||
              (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9')))
            return -1;
        out[i] = (char)toupper(c);
    }
    out[4] = '\0';
    return 0;
}

static int compare_cache_entries(const void *a, const void *b)
{
    const weather_cache_entry *ea = a;
    const weather_cache_entry *eb = b;

    int cmp = strcmp(ea->icao, eb->icao);
    if (cmp != 0)
        return cmp;

    /* Newest timestamp first within each ICAO group. */
    return strcmp(eb->timestamp, ea->timestamp);
}

static void sort_and_dedup(
    weather_cache_entry *entries,
    size_t count,
    weather_cache_table *out_table)
{
    if (count == 0) {
        free(entries);
        free_table(out_table);
        return;
    }

    qsort(entries, count, sizeof(*entries), compare_cache_entries);

    size_t unique = 0;
    for (size_t i = 0; i < count; i++) {
        if (unique > 0 &&
            strcmp(entries[unique - 1].icao, entries[i].icao) == 0) {
            free(entries[i].raw);
            continue;
        }
        if (unique != i)
            entries[unique] = entries[i];
        unique++;
    }

    free_table(out_table);
    out_table->entries = entries;
    out_table->count = unique;
}

static int csv_next_record(
    const char **cursor,
    const char *end,
    char **fields,
    size_t max_fields,
    size_t *field_count,
    char *scratch,
    size_t scratch_cap)
{
    const char *p = *cursor;
    while (p < end && (*p == '\r' || *p == '\n'))
        p++;
    if (p >= end)
        return 0;

    size_t f = 0;
    size_t pos = 0;
    int quoted = 0;
    int at_start = 1;

    fields[0] = scratch;

    while (p < end) {
        char c = *p++;

        if (quoted) {
            if (c == '"') {
                if (p < end && *p == '"') {
                    p++;
                } else {
                    quoted = 0;
                    continue;
                }
            }
            if (pos + 1 >= scratch_cap)
                return -1;
            scratch[pos++] = c;
            continue;
        }

        if (at_start && c == '"') {
            quoted = 1;
            at_start = 0;
            continue;
        }

        if (c == ',') {
            if (pos >= scratch_cap)
                return -1;
            scratch[pos++] = '\0';
            f++;
            if (f >= max_fields)
                return -1;
            fields[f] = scratch + pos;
            at_start = 1;
            continue;
        }

        if (c == '\r' || c == '\n') {
            if (c == '\r' && p < end && *p == '\n')
                p++;
            break;
        }

        if (pos + 1 >= scratch_cap)
            return -1;
        scratch[pos++] = c;
        at_start = 0;
    }

    if (pos >= scratch_cap)
        return -1;
    scratch[pos] = '\0';

    *cursor = p;
    *field_count = f + 1;
    return 1;
}

static int parse_metar_csv(
    const char *csv,
    size_t csv_len,
    weather_cache_table *out_table)
{
    const char *p = csv;
    const char *end = csv + csv_len;

    char *fields[64];
    char *scratch = malloc(16384);
    if (scratch == NULL)
        return -1;

    size_t nfields = 0;
    int rc = csv_next_record(&p, end, fields, 64, &nfields, scratch, 16384);
    if (rc <= 0) {
        free(scratch);
        return -1;
    }

    int col_raw = -1;
    int col_id = -1;
    int col_obs = -1;
    for (size_t i = 0; i < nfields; i++) {
        if (strcmp(fields[i], "raw_text") == 0) col_raw = (int)i;
        else if (strcmp(fields[i], "station_id") == 0) col_id = (int)i;
        else if (strcmp(fields[i], "observation_time") == 0) col_obs = (int)i;
    }

    if (col_raw < 0 || col_id < 0 || col_obs < 0) {
        free(scratch);
        return -1;
    }

    size_t cap = 4096;
    size_t count = 0;
    weather_cache_entry *entries = malloc(cap * sizeof(*entries));
    if (entries == NULL) {
        free(scratch);
        return -1;
    }

    while ((rc = csv_next_record(&p, end, fields, 64, &nfields, scratch, 16384)) > 0) {
        if ((size_t)col_raw >= nfields ||
            (size_t)col_id >= nfields ||
            (size_t)col_obs >= nfields)
            continue;

        char icao[5];
        if (normalise_icao(fields[col_id], strlen(fields[col_id]), icao) != 0)
            continue;

        const char *raw = fields[col_raw];
        size_t raw_len = strlen(raw);
        if (raw_len == 0)
            continue;
        if (raw_len >= WEATHER_RAW_MAX)
            raw_len = WEATHER_RAW_MAX - 1;

        if (count == cap) {
            cap *= 2U;
            weather_cache_entry *grown = realloc(entries, cap * sizeof(*entries));
            if (grown == NULL) {
                for (size_t i = 0; i < count; i++)
                    free(entries[i].raw);
                free(entries);
                free(scratch);
                return -1;
            }
            entries = grown;
        }

        weather_cache_entry *e = &entries[count];
        memset(e, 0, sizeof(*e));
        memcpy(e->icao, icao, 5);
        snprintf(e->timestamp, sizeof(e->timestamp), "%s", fields[col_obs]);
        e->raw = dup_nstr(raw, raw_len);
        if (e->raw == NULL) {
            for (size_t i = 0; i < count; i++)
                free(entries[i].raw);
            free(entries);
            free(scratch);
            return -1;
        }
        count++;
    }

    free(scratch);

    if (rc < 0) {
        for (size_t i = 0; i < count; i++)
            free(entries[i].raw);
        free(entries);
        return -1;
    }

    sort_and_dedup(entries, count, out_table);
    return 0;
}

static size_t decode_xml_text(
    const char *src,
    size_t len,
    char *dst,
    size_t dst_cap)
{
    if (len >= 12 &&
        memcmp(src, "<![CDATA[", 9) == 0 &&
        memcmp(src + len - 3, "]]>", 3) == 0) {
        src += 9;
        len -= 12;
        size_t out = 0;
        int prev_space = 0;
        for (size_t i = 0; i < len && out + 1 < dst_cap; i++) {
            char c = src[i];
            if (c == '\r' || c == '\n' || c == '\t')
                c = ' ';
            if (c == ' ') {
                if (prev_space || out == 0)
                    continue;
                prev_space = 1;
            } else {
                prev_space = 0;
            }
            dst[out++] = c;
        }
        if (out > 0 && dst[out - 1] == ' ')
            out--;
        dst[out] = '\0';
        return out;
    }

    size_t out = 0;
    int prev_space = 0;
    for (size_t i = 0; i < len && out + 1 < dst_cap; i++) {
        char c = src[i];
        if (c == '&') {
            if (i + 5 <= len && memcmp(src + i, "&amp;", 5) == 0) {
                c = '&';
                i += 4;
            } else if (i + 4 <= len && memcmp(src + i, "&lt;", 4) == 0) {
                c = '<';
                i += 3;
            } else if (i + 4 <= len && memcmp(src + i, "&gt;", 4) == 0) {
                c = '>';
                i += 3;
            } else if (i + 6 <= len && memcmp(src + i, "&quot;", 6) == 0) {
                c = '"';
                i += 5;
            } else if (i + 6 <= len && memcmp(src + i, "&apos;", 6) == 0) {
                c = '\'';
                i += 5;
            }
        } else if (c == '\r' || c == '\n' || c == '\t') {
            c = ' ';
        }
        if (c == ' ') {
            if (prev_space || out == 0)
                continue;
            prev_space = 1;
        } else {
            prev_space = 0;
        }
        dst[out++] = c;
    }
    if (out > 0 && dst[out - 1] == ' ')
        out--;
    dst[out] = '\0';
    return out;
}

static int extract_xml_tag(
    const char *block,
    const char *block_end,
    const char *open_tag,
    const char *close_tag,
    const char **val_start,
    size_t *val_len)
{
    size_t open_len = strlen(open_tag);
    size_t close_len = strlen(close_tag);

    const char *s = strstr(block, open_tag);
    if (s == NULL || s >= block_end)
        return 0;
    s += open_len;

    const char *e = strstr(s, close_tag);
    if (e == NULL || e + close_len > block_end)
        return 0;

    *val_start = s;
    *val_len = (size_t)(e - s);
    return 1;
}

static int parse_taf_xml(
    const char *xml,
    size_t xml_len,
    weather_cache_table *out_table)
{
    (void)xml_len;

    if (strstr(xml, "<TAF>") == NULL && strstr(xml, "<data ") == NULL)
        return -1;

    size_t cap = 4096;
    size_t count = 0;
    weather_cache_entry *entries = malloc(cap * sizeof(*entries));
    if (entries == NULL)
        return -1;

    char raw_buf[WEATHER_RAW_MAX];
    const char *p = xml;

    while ((p = strstr(p, "<TAF>")) != NULL) {
        p += 5;
        const char *end = strstr(p, "</TAF>");
        if (end == NULL)
            break;

        const char *id_s = NULL;
        size_t id_len = 0;
        const char *raw_s = NULL;
        size_t raw_len = 0;
        const char *iss_s = NULL;
        size_t iss_len = 0;

        if (extract_xml_tag(p, end, "<station_id>", "</station_id>", &id_s, &id_len) &&
            extract_xml_tag(p, end, "<raw_text>", "</raw_text>", &raw_s, &raw_len)) {

            char icao[5];
            if (normalise_icao(id_s, id_len, icao) == 0) {
                size_t decoded_len = decode_xml_text(
                    raw_s, raw_len, raw_buf, sizeof(raw_buf));
                if (decoded_len > 0) {
                    if (count == cap) {
                        cap *= 2U;
                        weather_cache_entry *grown = realloc(
                            entries, cap * sizeof(*entries));
                        if (grown == NULL) {
                            for (size_t i = 0; i < count; i++)
                                free(entries[i].raw);
                            free(entries);
                            return -1;
                        }
                        entries = grown;
                    }

                    weather_cache_entry *e = &entries[count];
                    memset(e, 0, sizeof(*e));
                    memcpy(e->icao, icao, 5);
                    if (extract_xml_tag(p, end, "<issue_time>", "</issue_time>",
                                        &iss_s, &iss_len)) {
                        size_t copy_len = iss_len < sizeof(e->timestamp) - 1
                            ? iss_len : sizeof(e->timestamp) - 1;
                        memcpy(e->timestamp, iss_s, copy_len);
                        e->timestamp[copy_len] = '\0';
                    }
                    e->raw = dup_nstr(raw_buf, decoded_len);
                    if (e->raw == NULL) {
                        for (size_t i = 0; i < count; i++)
                            free(entries[i].raw);
                        free(entries);
                        return -1;
                    }
                    count++;
                }
            }
        }

        p = end + 6;
    }

    sort_and_dedup(entries, count, out_table);
    return 0;
}

typedef struct {
    const char *url;
    int is_taf;
    weather_cache_table *table;
    CURL *curl;
    struct curl_slist *headers;
    byte_buffer body;
    header_capture hdr;
    CURLcode curl_rc;
    int done_seen;
} cache_transfer;

static int setup_cache_transfer(
    cache_transfer *t,
    const char *url,
    int is_taf,
    weather_cache_table *table)
{
    memset(t, 0, sizeof(*t));
    t->url = url;
    t->is_taf = is_taf;
    t->table = table;

    t->curl = curl_easy_init();
    if (t->curl == NULL)
        return -1;

    if (table->count > 0 && table->etag[0] != '\0') {
        char hdr_line[160];
        snprintf(hdr_line, sizeof(hdr_line), "If-None-Match: %s", table->etag);
        t->headers = curl_slist_append(NULL, hdr_line);
        if (t->headers == NULL) {
            curl_easy_cleanup(t->curl);
            t->curl = NULL;
            return -1;
        }
    }

    curl_easy_setopt(t->curl, CURLOPT_URL, url);
    curl_easy_setopt(t->curl, CURLOPT_USERAGENT, CACHE_USER_AGENT);
    if (t->headers != NULL)
        curl_easy_setopt(t->curl, CURLOPT_HTTPHEADER, t->headers);
    curl_easy_setopt(t->curl, CURLOPT_WRITEFUNCTION, write_bytes_cb);
    curl_easy_setopt(t->curl, CURLOPT_WRITEDATA, &t->body);
    curl_easy_setopt(t->curl, CURLOPT_HEADERFUNCTION, header_cb);
    curl_easy_setopt(t->curl, CURLOPT_HEADERDATA, &t->hdr);
    curl_easy_setopt(t->curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(t->curl, CURLOPT_TIMEOUT, 10L);
    curl_easy_setopt(t->curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(t->curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(t->curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(t->curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(t->curl, CURLOPT_PROTOCOLS_STR, "https");

    return 0;
}

static int apply_cache_transfer(cache_transfer *t)
{
    long http_status = 0;
    if (t->curl_rc == CURLE_OK)
        curl_easy_getinfo(t->curl, CURLINFO_RESPONSE_CODE, &http_status);

    if (t->curl_rc != CURLE_OK || t->body.failed) {
        fprintf(stderr, "weather_cache %s fetch failed: %s\n",
                t->is_taf ? "TAF" : "METAR",
                curl_easy_strerror(t->curl_rc));
        return -1;
    }

    if (http_status == 304) {
        t->table->last_refresh = time(NULL);
        return 0;
    }

    if (http_status != 200) {
        fprintf(stderr, "weather_cache %s HTTP %ld\n",
                t->is_taf ? "TAF" : "METAR", http_status);
        return -1;
    }

    char *plain = NULL;
    size_t plain_len = 0;
    if (gunzip_buffer(t->body.data, t->body.length, &plain, &plain_len) != 0) {
        fprintf(stderr, "weather_cache %s gunzip failed\n",
                t->is_taf ? "TAF" : "METAR");
        return -1;
    }

    int parse_rc = t->is_taf
        ? parse_taf_xml(plain, plain_len, t->table)
        : parse_metar_csv(plain, plain_len, t->table);

    free(plain);

    if (parse_rc != 0) {
        fprintf(stderr, "weather_cache %s parse failed\n",
                t->is_taf ? "TAF" : "METAR");
        return -1;
    }

    if (t->hdr.etag[0] != '\0')
        snprintf(t->table->etag, sizeof(t->table->etag), "%s", t->hdr.etag);
    t->table->last_refresh = time(NULL);
    return 0;
}

static void cleanup_cache_transfer(cache_transfer *t)
{
    if (t->headers != NULL)
        curl_slist_free_all(t->headers);
    if (t->curl != NULL)
        curl_easy_cleanup(t->curl);
    free(t->body.data);
}

int weather_cache_refresh(weather_cache *cache, int force)
{
    if (cache == NULL)
        return -1;

    time_t now = time(NULL);
    if (!force &&
        cache->last_attempt != 0 &&
        (now - cache->last_attempt) < cache->refresh_interval_sec) {
        return 0;
    }
    cache->last_attempt = now;

    cache_transfer t[2];
    memset(t, 0, sizeof(t));

    if (setup_cache_transfer(&t[0], METAR_CACHE_URL, 0, &cache->metars) != 0 ||
        setup_cache_transfer(&t[1], TAF_CACHE_URL, 1, &cache->tafs) != 0) {
        cleanup_cache_transfer(&t[0]);
        cleanup_cache_transfer(&t[1]);
        return -1;
    }

    CURLM *multi = curl_multi_init();
    if (multi == NULL) {
        cleanup_cache_transfer(&t[0]);
        cleanup_cache_transfer(&t[1]);
        return -1;
    }

    curl_multi_add_handle(multi, t[0].curl);
    curl_multi_add_handle(multi, t[1].curl);

    int running = 0;
    CURLMcode mc = curl_multi_perform(multi, &running);
    while (mc == CURLM_OK && running > 0) {
        mc = curl_multi_poll(multi, NULL, 0, 1000, NULL);
        if (mc == CURLM_OK)
            mc = curl_multi_perform(multi, &running);
    }

    CURLMsg *msg;
    int left = 0;
    while ((msg = curl_multi_info_read(multi, &left)) != NULL) {
        if (msg->msg == CURLMSG_DONE) {
            for (int i = 0; i < 2; i++) {
                if (t[i].curl == msg->easy_handle) {
                    t[i].curl_rc = msg->data.result;
                    t[i].done_seen = 1;
                }
            }
        }
    }

    for (int i = 0; i < 2; i++) {
        curl_multi_remove_handle(multi, t[i].curl);
        if (!t[i].done_seen)
            t[i].curl_rc = CURLE_RECV_ERROR;
    }

    curl_multi_cleanup(multi);

    int rc = 0;
    if (apply_cache_transfer(&t[0]) != 0)
        rc = -1;
    if (apply_cache_transfer(&t[1]) != 0)
        rc = -1;

    cleanup_cache_transfer(&t[0]);
    cleanup_cache_transfer(&t[1]);

    return rc;
}

static const weather_cache_entry *find_in_table(
    const weather_cache_table *table,
    const char *icao)
{
    if (table == NULL || icao == NULL || table->count == 0)
        return NULL;

    size_t low = 0;
    size_t high = table->count;

    while (low < high) {
        size_t mid = low + (high - low) / 2;
        int cmp = strcmp(icao, table->entries[mid].icao);
        if (cmp == 0)
            return &table->entries[mid];
        if (cmp < 0)
            high = mid;
        else
            low = mid + 1;
    }

    return NULL;
}

const weather_cache_entry *weather_cache_find_metar(
    const weather_cache *cache,
    const char *icao)
{
    return cache ? find_in_table(&cache->metars, icao) : NULL;
}

const weather_cache_entry *weather_cache_find_taf(
    const weather_cache *cache,
    const char *icao)
{
    return cache ? find_in_table(&cache->tafs, icao) : NULL;
}

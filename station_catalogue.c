/*
 * Copyright (c) 2026, Barry Martin
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "station_catalogue.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#define EARTH_RADIUS_NM 3440.065

typedef struct {
    char magic[8];
    uint32_t version;
    uint32_t record_size;
    uint32_t count;
    uint32_t reserved;
} file_header;

typedef struct {
    char icao[5];
    double latitude;
    double longitude;
    double x, y, z;
    uint32_t flags;
} station_v1;

typedef struct {
    char icao[5];
    double latitude;
    double longitude;
    double x, y, z;
    uint32_t flags;

    char name[128];
    char type[32];
    char municipality[96];
    char country[3];
    char region[16];
    char iata[8];

    double elevation_ft;
    uint32_t metadata_flags;
} station_v2;

static void set_error(char *error, size_t size, const char *message)
{
    if (error != NULL && size != 0)
        snprintf(error, size, "%s", message);
}

static void terminate_strings(station_record *s)
{
    s->icao[4] = '\0';
    s->name[127] = '\0';
    s->type[31] = '\0';
    s->municipality[95] = '\0';
    s->country[2] = '\0';
    s->region[15] = '\0';
    s->iata[7] = '\0';
}

int station_catalogue_load(station_catalogue *catalogue,
                           const char *filename,
                           char *error,
                           size_t error_size)
{
    if (catalogue == NULL || filename == NULL) {
        set_error(error, error_size, "invalid argument");
        return -1;
    }

    memset(catalogue, 0, sizeof(*catalogue));

    FILE *fp = fopen(filename, "rb");

    if (fp == NULL) {
        char message[256];
        snprintf(message, sizeof(message), "cannot open %s: %s",
                 filename, strerror(errno));
        set_error(error, error_size, message);
        return -1;
    }

    file_header header;

    if (fread(&header, sizeof(header), 1, fp) != 1) {
        set_error(error, error_size, "cannot read catalogue header");
        fclose(fp);
        return -1;
    }

    unsigned int version;

    if (memcmp(header.magic, "AWCSTN1", 7) == 0 &&
        header.version == 1 &&
        header.record_size == sizeof(station_v1)) {
        version = 1;
    } else if (memcmp(header.magic, "AWCSTN2", 7) == 0 &&
               header.version == 2 &&
               header.record_size == sizeof(station_v2)) {
        version = 2;
    } else {
        set_error(error, error_size, "invalid or incompatible catalogue");
        fclose(fp);
        return -1;
    }

    size_t count = header.count;

    if (count > SIZE_MAX / sizeof(station_record)) {
        set_error(error, error_size, "catalogue too large");
        fclose(fp);
        return -1;
    }

    station_record *records = calloc(count, sizeof(*records));

    if (records == NULL && count != 0) {
        set_error(error, error_size, "out of memory");
        fclose(fp);
        return -1;
    }

    for (size_t i = 0; i < count; i++) {
        station_record *s = &records[i];

        if (version == 1) {
            station_v1 old;

            if (fread(&old, sizeof(old), 1, fp) != 1) {
                set_error(error, error_size,
                          "incomplete version 1 catalogue");
                free(records);
                fclose(fp);
                return -1;
            }

            memcpy(s->icao, old.icao, sizeof(s->icao));
            s->latitude = old.latitude;
            s->longitude = old.longitude;
            s->x = old.x;
            s->y = old.y;
            s->z = old.z;
            s->flags = old.flags;
        } else {
            station_v2 old;

            if (fread(&old, sizeof(old), 1, fp) != 1) {
                set_error(error, error_size,
                          "incomplete version 2 catalogue");
                free(records);
                fclose(fp);
                return -1;
            }

            memcpy(s->icao, old.icao, sizeof(s->icao));
            s->latitude = old.latitude;
            s->longitude = old.longitude;
            s->x = old.x;
            s->y = old.y;
            s->z = old.z;
            s->flags = old.flags;

            memcpy(s->name, old.name, sizeof(s->name));
            memcpy(s->type, old.type, sizeof(s->type));
            memcpy(s->municipality, old.municipality,
                   sizeof(s->municipality));
            memcpy(s->country, old.country, sizeof(s->country));
            memcpy(s->region, old.region, sizeof(s->region));
            memcpy(s->iata, old.iata, sizeof(s->iata));

            s->elevation_ft = old.elevation_ft;
            s->metadata_flags = old.metadata_flags;
        }

        terminate_strings(s);

        if (i != 0 && strcmp(records[i - 1].icao, s->icao) >= 0) {
            set_error(error, error_size,
                      "catalogue records are not strictly ICAO-sorted");
            free(records);
            fclose(fp);
            return -1;
        }

        if (!isfinite(s->latitude) || !isfinite(s->longitude) ||
            s->latitude < -90.0 || s->latitude > 90.0 ||
            s->longitude < -180.0 || s->longitude > 180.0) {
            set_error(error, error_size,
                      "catalogue contains invalid coordinates");
            free(records);
            fclose(fp);
            return -1;
        }
    }

    if (fgetc(fp) != EOF || ferror(fp)) {
        set_error(error, error_size,
                  "unexpected trailing data or read error");
        free(records);
        fclose(fp);
        return -1;
    }

    fclose(fp);

    catalogue->records = records;
    catalogue->count = count;
    catalogue->version = version;

    return 0;
}

void station_catalogue_free(station_catalogue *catalogue)
{
    if (catalogue == NULL)
        return;

    free(catalogue->records);
    memset(catalogue, 0, sizeof(*catalogue));
}

const station_record *station_catalogue_find(
    const station_catalogue *catalogue,
    const char *icao)
{
    if (catalogue == NULL || icao == NULL)
        return NULL;

    size_t low = 0;
    size_t high = catalogue->count;

    while (low < high) {
        size_t mid = low + (high - low) / 2;
        int cmp = strcmp(icao, catalogue->records[mid].icao);

        if (cmp == 0)
            return &catalogue->records[mid];

        if (cmp < 0)
            high = mid;
        else
            low = mid + 1;
    }

    return NULL;
}

double station_catalogue_distance_nm(
    double lat1, double lon1,
    double lat2, double lon2)
{
    const double rad = 3.14159265358979323846 / 180.0;

    lat1 *= rad;
    lon1 *= rad;
    lat2 *= rad;
    lon2 *= rad;

    double dlat = lat2 - lat1;
    double dlon = lon2 - lon1;

    double a =
        sin(dlat / 2.0) * sin(dlat / 2.0) +
        cos(lat1) * cos(lat2) *
        sin(dlon / 2.0) * sin(dlon / 2.0);

    if (a > 1.0)
        a = 1.0;

    return 2.0 * EARTH_RADIUS_NM * asin(sqrt(a));
}

static int compare_nearby(const void *a, const void *b)
{
    const station_nearby *ra = a;
    const station_nearby *rb = b;

    if (ra->distance_nm < rb->distance_nm)
        return -1;

    if (ra->distance_nm > rb->distance_nm)
        return 1;

    return strcmp(ra->station->icao, rb->station->icao);
}

int station_catalogue_nearest(
    const station_catalogue *catalogue,
    double latitude,
    double longitude,
    size_t limit,
    uint32_t filter_flags,
    const char *exclude_icao,
    station_nearby **results,
    size_t *result_count)
{
    if (catalogue == NULL || results == NULL || result_count == NULL ||
        !isfinite(latitude) || !isfinite(longitude) ||
        latitude < -90.0 || latitude > 90.0 ||
        longitude < -180.0 || longitude > 180.0 ||
        limit == 0 ||
        (filter_flags & ~(STATION_FLAG_METAR | STATION_FLAG_TAF)) != 0)
        return -1;

    *results = NULL;
    *result_count = 0;

    station_nearby *found =
        malloc(catalogue->count * sizeof(*found));

    if (found == NULL && catalogue->count != 0)
        return -1;

    size_t count = 0;

    for (size_t i = 0; i < catalogue->count; i++) {
        const station_record *s = &catalogue->records[i];

        if (exclude_icao != NULL &&
            strcmp(s->icao, exclude_icao) == 0)
            continue;

        if (filter_flags != 0 &&
            (s->flags & filter_flags) == 0)
            continue;

        found[count].station = s;
        found[count].distance_nm =
            station_catalogue_distance_nm(
                latitude, longitude,
                s->latitude, s->longitude);

        count++;
    }

    qsort(found, count, sizeof(*found), compare_nearby);

    if (count > limit)
        count = limit;

    *results = found;
    *result_count = count;

    return 0;
}

/*
 * Copyright (c) 2026, Barry Martin
 * SPDX-License-Identifier: BSD-2-Clause
 */

#ifndef STATION_CATALOGUE_H
#define STATION_CATALOGUE_H

#include <stddef.h>
#include <stdint.h>

#define STATION_FLAG_METAR 0x01U
#define STATION_FLAG_TAF   0x02U

#define STATION_META_MATCHED   0x01U
#define STATION_META_ELEVATION 0x02U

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
} station_record;

typedef struct {
    station_record *records;
    size_t count;
    unsigned int version;
} station_catalogue;

typedef struct {
    const station_record *station;
    double distance_nm;
} station_nearby;

int station_catalogue_load(station_catalogue *catalogue,
                           const char *filename,
                           char *error,
                           size_t error_size);

void station_catalogue_free(station_catalogue *catalogue);

const station_record *station_catalogue_find(
    const station_catalogue *catalogue,
    const char *icao);

/*
 * filter_flags:
 *   0                  all stations
 *   STATION_FLAG_METAR METAR-capable stations
 *   STATION_FLAG_TAF   TAF-capable stations
 *
 * exclude_icao may be NULL.
 *
 * The caller owns the returned array and must free() it.
 */
int station_catalogue_nearest(
    const station_catalogue *catalogue,
    double latitude,
    double longitude,
    size_t limit,
    uint32_t filter_flags,
    const char *exclude_icao,
    station_nearby **results,
    size_t *result_count);

double station_catalogue_distance_nm(
    double lat1, double lon1,
    double lat2, double lon2);

#endif

/*
 * Copyright (c) 2026, Barry Martin
 * SPDX-License-Identifier: BSD-2-Clause
 */

#ifndef NEAR_WEATHER_H
#define NEAR_WEATHER_H

#include "station_catalogue.h"
#include "weather_cache.h"
#include "weather_fetch_module/weather_fetch.h"

#include <stddef.h>

#define NEAR_WEATHER_MAX_NEARBY 10U
#define NEAR_WEATHER_MAX_DISTANCE_NM 200.0

typedef enum {
    NEAR_WEATHER_OK = 0,
    NEAR_WEATHER_NOT_FOUND,
    NEAR_WEATHER_BAD_ARGUMENT,
    NEAR_WEATHER_FETCH_ERROR,
    NEAR_WEATHER_MEMORY_ERROR
} near_weather_status;

typedef struct {
    const station_record *station;
    double distance_nm;
    double bearing_deg;
    int has_metar;
    int has_taf;
    weather_report metar;
    weather_report taf;
} near_weather_entry;

typedef struct {
    near_weather_status status;
    near_weather_entry reference;
    near_weather_entry nearby[NEAR_WEATHER_MAX_NEARBY];
    size_t nearby_count;
    char error[256];
} near_weather_result;

int near_weather_normalise_icao(const char *input, char out[5]);

int near_weather_lookup(
    const station_catalogue *catalogue,
    const char *icao,
    near_weather_result *result);

int near_weather_lookup_cached(
    const station_catalogue *catalogue,
    const weather_cache *cache,
    const char *icao,
    near_weather_result *result);

typedef int (*near_weather_chunk_fn)(const char *chunk, void *userdata);

int near_weather_format_telegram_html(
    const near_weather_result *result,
    size_t max_chunk_bytes,
    near_weather_chunk_fn chunk_fn,
    void *userdata);

const char *near_weather_compass_direction(double bearing);

#endif


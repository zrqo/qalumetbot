/*
 * Copyright (c) 2026, Barry Martin
 * SPDX-License-Identifier: BSD-2-Clause
 */

#ifndef WEATHER_CACHE_H
#define WEATHER_CACHE_H

#include "weather_fetch_module/weather_fetch.h"

#include <stddef.h>
#include <time.h>

typedef struct {
    char icao[WEATHER_ICAO_LENGTH + 1];
    char timestamp[WEATHER_TIME_MAX];
    char *raw;
} weather_cache_entry;

typedef struct {
    weather_cache_entry *entries;
    size_t count;
    char etag[128];
    time_t last_refresh;
} weather_cache_table;

typedef struct {
    weather_cache_table metars;
    weather_cache_table tafs;
    time_t last_attempt;
    int refresh_interval_sec;
} weather_cache;

void weather_cache_init(weather_cache *cache, int refresh_interval_sec);
void weather_cache_free(weather_cache *cache);

/*
 * Returns 1 if at least one table has loaded entries, 0 otherwise.
 */
int weather_cache_ready(const weather_cache *cache);

/*
 * Refresh global METAR CSV and TAF XML caches if force != 0 or
 * refresh_interval_sec has elapsed since the last attempt.
 * Existing cached data is preserved if a refresh attempt fails.
 *
 * Returns 0 on success (including HTTP 304), -1 if either fetch/parse failed.
 */
int weather_cache_refresh(weather_cache *cache, int force);

const weather_cache_entry *weather_cache_find_metar(
    const weather_cache *cache,
    const char *icao);

const weather_cache_entry *weather_cache_find_taf(
    const weather_cache *cache,
    const char *icao);

#endif

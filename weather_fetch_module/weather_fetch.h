/*
 * Copyright (c) 2026, Barry Martin
 * SPDX-License-Identifier: BSD-2-Clause
 */

#ifndef WEATHER_FETCH_H
#define WEATHER_FETCH_H

#include <stddef.h>
#include <stdint.h>

#define WEATHER_ICAO_LENGTH 4
#define WEATHER_RAW_MAX 2048
#define WEATHER_TIME_MAX 40
#define WEATHER_ERROR_MAX 256

typedef enum {
    WEATHER_METAR = 1,
    WEATHER_TAF = 2
} weather_kind;

typedef enum {
    WEATHER_STATUS_OK = 0,
    WEATHER_STATUS_NO_DATA,
    WEATHER_STATUS_BAD_ARGUMENT,
    WEATHER_STATUS_NETWORK_ERROR,
    WEATHER_STATUS_HTTP_ERROR,
    WEATHER_STATUS_INVALID_JSON,
    WEATHER_STATUS_MEMORY_ERROR,
    WEATHER_STATUS_NOT_INITIALISED
} weather_status;

typedef struct {
    char icao[WEATHER_ICAO_LENGTH + 1];
    int found;
    char raw[WEATHER_RAW_MAX];

    /* METAR fields */
    int64_t obs_time;                 /* Unix seconds; zero if unavailable */
    char report_time[WEATHER_TIME_MAX];

    /* TAF fields */
    char issue_time[WEATHER_TIME_MAX];
    char valid_from[WEATHER_TIME_MAX];
    char valid_to[WEATHER_TIME_MAX];
    int most_recent;
} weather_report;

typedef struct {
    weather_status status;
    long http_status;
    size_t station_count;
    weather_report *reports;          /* One entry per requested ICAO */
    char error[WEATHER_ERROR_MAX];
} weather_result;

/* Call once before fetching; call weather_cleanup() at program shutdown. */
int weather_init(void);
void weather_cleanup(void);

/*
 * Fetch the latest METAR or TAF for a list of uppercase four-character ICAO
 * identifiers. The caller owns result->reports and must call
 * weather_result_free() when finished.
 *
 * A successful request can have WEATHER_STATUS_OK while individual
 * reports have found == 0. WEATHER_STATUS_NO_DATA means no requested station
 * had a report in the response (including HTTP 204).
 */
int weather_fetch(weather_kind kind,
                  const char *const *icaos,
                  size_t station_count,
                  weather_result *result);

/*
 * Fetch METARs and TAFs concurrently in a single multi-handle pass.
 * Either metar_count or taf_count (not both) may be zero, in which case
 * the corresponding result is left empty with WEATHER_STATUS_NO_DATA.
 * Callers must still call weather_result_free() on both results.
 */
int weather_fetch_both(const char *const *metar_icaos,
                       size_t metar_count,
                       weather_result *metar_result,
                       const char *const *taf_icaos,
                       size_t taf_count,
                       weather_result *taf_result);

void weather_result_free(weather_result *result);
const char *weather_status_string(weather_status status);

#endif

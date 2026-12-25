/*
 * Copyright (c) 2026, Barry Martin
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "weather_fetch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
print_result(const char *label, const weather_result *result)
{
    size_t i;

    printf("\n%s: %s (HTTP %ld)\n", label,
           weather_status_string(result->status), result->http_status);
    if (result->error[0] != '\0') {
        printf("  Detail: %s\n", result->error);
    }

    for (i = 0; i < result->station_count; ++i) {
        const weather_report *report = &result->reports[i];
        printf("\n  %s: ", report->icao);
        if (!report->found) {
            printf("no report returned\n");
            continue;
        }

        printf("report available\n");
        if (report->obs_time != 0) {
            printf("    Observation time (Unix): %lld\n", (long long)report->obs_time);
        }
        if (report->report_time[0] != '\0') {
            printf("    Report time: %s\n", report->report_time);
        }
        if (report->issue_time[0] != '\0') {
            printf("    Issue time: %s\n", report->issue_time);
        }
        if (report->valid_from[0] != '\0' || report->valid_to[0] != '\0') {
            printf("    Validity: %s to %s\n",
                   report->valid_from[0] ? report->valid_from : "(unknown)",
                   report->valid_to[0] ? report->valid_to : "(unknown)");
        }
        printf("    %s\n", report->raw);
    }
}

int
main(int argc, char **argv)
{
    const char *defaults[] = { "EGLL", "EGLF", "EGUF" };
    const char *const *icaos = defaults;
    size_t count = sizeof(defaults) / sizeof(defaults[0]);
    weather_result metar = {0};
    weather_result taf = {0};
    int rc = EXIT_FAILURE;

    if (argc > 1) {
        icaos = (const char *const *)&argv[1];
        count = (size_t)(argc - 1);
    }

    if (weather_init() != 0) {
        fprintf(stderr, "Unable to initialise libcurl.\n");
        return EXIT_FAILURE;
    }

    printf("Requesting METARs for %zu station(s)...\n", count);
    (void)weather_fetch(WEATHER_METAR, icaos, count, &metar);
    print_result("METAR", &metar);

    printf("\nRequesting TAFs for %zu station(s)...\n", count);
    (void)weather_fetch(WEATHER_TAF, icaos, count, &taf);
    print_result("TAF", &taf);

    if (metar.status == WEATHER_STATUS_OK || metar.status == WEATHER_STATUS_NO_DATA) {
        if (taf.status == WEATHER_STATUS_OK || taf.status == WEATHER_STATUS_NO_DATA) {
            rc = EXIT_SUCCESS;
        }
    }

    weather_result_free(&metar);
    weather_result_free(&taf);
    weather_cleanup();
    return rc;
}


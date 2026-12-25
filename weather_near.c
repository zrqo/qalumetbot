/*
 * Copyright (c) 2026, Barry Martin
 * SPDX-License-Identifier: BSD-2-Clause
 */

#define _POSIX_C_SOURCE 200809L

#include "near_weather.h"
#include "station_catalogue.h"
#include "weather_fetch_module/weather_fetch.h"

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define DEFAULT_CATALOGUE_FILE "data/stations.enriched.bin"

static void print_entry(const near_weather_entry *entry, int is_reference)
{
    const station_record *station = entry->station;
    int distance = (int)(entry->distance_nm + 0.5);

    printf("**%s - %s** %dNM",
           station->icao,
           station->name[0] ? station->name : "Unknown airport",
           distance);

    if (!is_reference && entry->distance_nm > 0.5) {
        printf(" %s", near_weather_compass_direction(entry->bearing_deg));
    }

    printf("\n");

    if (!entry->has_metar && !entry->has_taf) {
        printf("No current METAR or TAF.\n\n");
        return;
    }

    if (entry->has_metar)
        printf("%s\n", entry->metar.raw);

    if (entry->has_taf)
        printf("%s\n", entry->taf.raw);

    printf("\n");
}

static void usage(const char *prog)
{
    fprintf(stderr, "Usage: %s [-c catalogue.bin] ICAO\n", prog);
}

int main(int argc, char **argv)
{
    const char *catalogue_path = getenv("QALUMET_CATALOGUE");
    if (catalogue_path == NULL || catalogue_path[0] == '\0')
        catalogue_path = DEFAULT_CATALOGUE_FILE;

    int opt;
    while ((opt = getopt(argc, argv, "c:h")) != -1) {
        switch (opt) {
        case 'c':
            catalogue_path = optarg;
            break;
        case 'h':
            usage(argv[0]);
            return EXIT_SUCCESS;
        default:
            usage(argv[0]);
            return EXIT_FAILURE;
        }
    }

    if (optind + 1 != argc) {
        usage(argv[0]);
        return EXIT_FAILURE;
    }

    char icao[5];
    if (near_weather_normalise_icao(argv[optind], icao) != 0) {
        usage(argv[0]);
        return EXIT_FAILURE;
    }

    station_catalogue catalogue = {0};
    char error[256] = {0};

    if (station_catalogue_load(
            &catalogue, catalogue_path, error, sizeof(error)) != 0) {
        fprintf(stderr, "Catalogue error: %s\n", error);
        return EXIT_FAILURE;
    }

    if (weather_init() != 0) {
        fprintf(stderr, "Unable to initialise libcurl.\n");
        station_catalogue_free(&catalogue);
        return EXIT_FAILURE;
    }

    near_weather_result result;
    int rc = near_weather_lookup(&catalogue, icao, &result);

    int exit_status = EXIT_FAILURE;

    if (rc != 0) {
        fprintf(stderr, "Lookup failed: %s\n", result.error);
    } else if (result.status == NEAR_WEATHER_NOT_FOUND) {
        fprintf(stderr, "Station %s not found.\n", icao);
    } else {
        printf("Nearest weather stations:\n");
        print_entry(&result.reference, 1);

        for (size_t i = 0; i < result.nearby_count; i++)
            print_entry(&result.nearby[i], 0);

        if (result.nearby_count == 0)
            printf("No nearby reporting stations found within %.0f NM.\n",
                   NEAR_WEATHER_MAX_DISTANCE_NM);

        exit_status = EXIT_SUCCESS;
    }

    weather_cleanup();
    station_catalogue_free(&catalogue);
    return exit_status;
}

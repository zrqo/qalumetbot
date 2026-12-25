/*
 * Copyright (c) 2026, Barry Martin
 * SPDX-License-Identifier: BSD-2-Clause
 */


/*
 * station_lookup.c - NOAA aviation station catalogue lookup.
 *
 * C17, no third-party dependencies.
 *
 * Supports AWCSTN1 and AWCSTN2 catalogues.
 *
 * Usage:
 *   station_lookup catalogue.bin ICAO
 *   station_lookup catalogue.bin LAT LON LIMIT [ALL|METAR|TAF]
 */

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FLAG_METAR 0x01U
#define FLAG_TAF   0x02U

#define META_MATCHED 0x01U
#define META_ELEVATION 0x02U

#define EARTH_RADIUS_NM 3440.065

typedef struct {
    char magic[8];
    uint32_t version;
    uint32_t record_size;
    uint32_t count;
    uint32_t reserved;
} file_header;

/* Original NOAA record, version 1. */
typedef struct {
    char icao[5];
    double latitude;
    double longitude;
    double x;
    double y;
    double z;
    uint32_t flags;
} station_v1;

/* Enriched record, version 2. */
typedef struct {
    char icao[5];
    double latitude;
    double longitude;
    double x;
    double y;
    double z;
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

/* Internal representation used by the lookup engine. */
typedef struct {
    char icao[5];
    double latitude;
    double longitude;
    double x;
    double y;
    double z;
    uint32_t flags;

    char name[128];
    char type[32];
    char municipality[96];
    char country[3];
    char region[16];
    char iata[8];

    double elevation_ft;
    uint32_t metadata_flags;
} station;

typedef struct {
    const station *station;
    double distance;
} result;

static station *stations;
static uint32_t station_count;

static void die(const char *message)
{
    fprintf(stderr, "station_lookup: %s\n", message);
    exit(EXIT_FAILURE);
}

static void terminate_strings(station *s)
{
    s->icao[4] = '\0';
    s->name[127] = '\0';
    s->type[31] = '\0';
    s->municipality[95] = '\0';
    s->country[2] = '\0';
    s->region[15] = '\0';
    s->iata[7] = '\0';
}

static void load_catalogue(const char *filename)
{
    FILE *fp = fopen(filename, "rb");

    if (fp == NULL) {
        fprintf(stderr, "Cannot open %s: %s\n",
                filename, strerror(errno));
        exit(EXIT_FAILURE);
    }

    file_header header;

    if (fread(&header, sizeof(header), 1, fp) != 1)
        die("cannot read catalogue header");

    int version = 0;

    if (memcmp(header.magic, "AWCSTN1", 7) == 0 &&
        header.version == 1 &&
        header.record_size == sizeof(station_v1)) {
        version = 1;
    } else if (memcmp(header.magic, "AWCSTN2", 7) == 0 &&
               header.version == 2 &&
               header.record_size == sizeof(station_v2)) {
        version = 2;
    } else {
        die("invalid or incompatible catalogue");
    }

    station_count = header.count;

    if ((size_t)station_count > SIZE_MAX / sizeof(*stations))
        die("catalogue too large");

    stations = calloc(station_count, sizeof(*stations));

    if (stations == NULL && station_count != 0)
        die("out of memory");

    if (version == 1) {
        for (uint32_t i = 0; i < station_count; i++) {
            station_v1 old;

            if (fread(&old, sizeof(old), 1, fp) != 1)
                die("incomplete version 1 catalogue");

            station *s = &stations[i];

            memcpy(s->icao, old.icao, sizeof(s->icao));
            s->latitude = old.latitude;
            s->longitude = old.longitude;
            s->x = old.x;
            s->y = old.y;
            s->z = old.z;
            s->flags = old.flags;
        }
    } else {
        for (uint32_t i = 0; i < station_count; i++) {
            station_v2 old;

            if (fread(&old, sizeof(old), 1, fp) != 1)
                die("incomplete version 2 catalogue");

            station *s = &stations[i];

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
    }

    if (fgetc(fp) != EOF)
        die("unexpected trailing data in catalogue");

    if (ferror(fp))
        die("error reading catalogue");

    fclose(fp);

    for (uint32_t i = 0; i < station_count; i++)
        terminate_strings(&stations[i]);

    printf("Loaded AWCSTN%u catalogue: %u stations\n",
           (unsigned int)version, station_count);
}

static const station *find_icao(const char *icao)
{
    int64_t low = 0;
    int64_t high = (int64_t)station_count - 1;

    while (low <= high) {
        int64_t mid = low + (high - low) / 2;
        int cmp = strcmp(icao, stations[mid].icao);

        if (cmp == 0)
            return &stations[mid];

        if (cmp < 0)
            high = mid - 1;
        else
            low = mid + 1;
    }

    return NULL;
}

static double distance_nm(double lat1, double lon1,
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

static int compare_results(const void *a, const void *b)
{
    const result *ra = a;
    const result *rb = b;

    if (ra->distance < rb->distance) return -1;
    if (ra->distance > rb->distance) return 1;

    return strcmp(ra->station->icao, rb->station->icao);
}

static int matches_filter(uint32_t flags, const char *filter)
{
    if (strcmp(filter, "ALL") == 0)
        return 1;

    if (strcmp(filter, "METAR") == 0)
        return (flags & FLAG_METAR) != 0;

    if (strcmp(filter, "TAF") == 0)
        return (flags & FLAG_TAF) != 0;

    return 0;
}

static void print_products(uint32_t flags)
{
    if (flags & FLAG_METAR)
        printf("METAR ");

    if (flags & FLAG_TAF)
        printf("TAF");

    if (flags == 0)
        printf("-");
}

static void print_station(const station *s)
{
    printf("\nICAO:         %s\n", s->icao);
    printf("Coordinates:  %.4f, %.4f\n",
           s->latitude, s->longitude);

    printf("Products:     ");
    print_products(s->flags);
    putchar('\n');

    if (!(s->metadata_flags & META_MATCHED)) {
        printf("Enrichment:   No OurAirports match\n");
        return;
    }

    printf("Name:         %s\n", s->name);
    printf("Type:         %s\n", s->type);

    if (s->municipality[0])
        printf("Municipality: %s\n", s->municipality);

    if (s->country[0])
        printf("Country:      %s\n", s->country);

    if (s->region[0])
        printf("Region:       %s\n", s->region);

    if (s->iata[0])
        printf("IATA:         %s\n", s->iata);

    if (s->metadata_flags & META_ELEVATION)
        printf("Elevation:    %.0f ft\n", s->elevation_ft);
}

static void exact_lookup(const char *icao)
{
    char code[5];

    if (strlen(icao) != 4)
        die("ICAO identifier must contain four characters");

    for (int i = 0; i < 4; i++)
        code[i] = (char)toupper((unsigned char)icao[i]);

    code[4] = '\0';

    const station *s = find_icao(code);

    if (s == NULL) {
        printf("Station %s not found.\n", code);
        return;
    }

    print_station(s);
}

static void print_result(const result *r)
{
    const station *s = r->station;

    printf("%-4s  %8.2f  ", s->icao, r->distance);

    if (s->metadata_flags & META_MATCHED) {
        printf("%-32.32s  ", s->name);
    } else {
        printf("%-32s  ", "[unmatched]");
    }

    printf("%-26.26s  ",
           s->municipality[0] ? s->municipality : "-");

    print_products(s->flags);

    putchar('\n');
}

static void nearest_lookup(double lat, double lon,
                           unsigned int limit, const char *filter)
{
    if (lat < -90.0 || lat > 90.0 ||
        lon < -180.0 || lon > 180.0)
        die("coordinates outside valid range");

    if (limit == 0)
        die("result limit must be greater than zero");

    result *results = malloc(
        (size_t)station_count * sizeof(*results));

    if (results == NULL && station_count != 0)
        die("out of memory allocating results");

    size_t matched = 0;

    for (uint32_t i = 0; i < station_count; i++) {
        const station *s = &stations[i];

        if (!matches_filter(s->flags, filter))
            continue;

        results[matched].station = s;
        results[matched].distance =
            distance_nm(lat, lon, s->latitude, s->longitude);

        matched++;
    }

    qsort(results, matched, sizeof(*results), compare_results);

    size_t displayed = matched < limit ? matched : limit;

    printf("\nNearest stations to %.4f, %.4f (%s)\n\n",
           lat, lon, filter);

    printf("ICAO  DIST NM  NAME                              "
           "MUNICIPALITY                PRODUCTS\n");

    for (size_t i = 0; i < displayed; i++)
        print_result(&results[i]);

    printf("\n%zu stations matched; %zu displayed.\n",
           matched, displayed);

    free(results);
}

static unsigned int parse_limit(const char *s)
{
    char *end;
    errno = 0;

    unsigned long value = strtoul(s, &end, 10);

    if (errno || *s == '\0' || *end != '\0' ||
        value == 0 || value > 100000)
        die("invalid result limit");

    return (unsigned int)value;
}

static double parse_coordinate(const char *s)
{
    char *end;
    errno = 0;

    double value = strtod(s, &end);

    if (errno || *s == '\0' || *end != '\0' ||
        !isfinite(value))
        die("invalid coordinate");

    return value;
}

static void usage(const char *program)
{
    fprintf(stderr,
        "Usage:\n"
        "  %s catalogue.bin ICAO\n"
        "  %s catalogue.bin LAT LON LIMIT [ALL|METAR|TAF]\n",
        program, program);
}

int main(int argc, char **argv)
{
    if (argc != 3 && argc != 5 && argc != 6) {
        usage(argv[0]);
        return EXIT_FAILURE;
    }

    load_catalogue(argv[1]);

    if (argc == 3) {
        exact_lookup(argv[2]);
    } else {
        double lat = parse_coordinate(argv[2]);
        double lon = parse_coordinate(argv[3]);
        unsigned int limit = parse_limit(argv[4]);

        const char *filter = argc == 6 ? argv[5] : "ALL";

        if (strcmp(filter, "ALL") != 0 &&
            strcmp(filter, "METAR") != 0 &&
            strcmp(filter, "TAF") != 0)
            die("filter must be ALL, METAR or TAF");

        nearest_lookup(lat, lon, limit, filter);
    }

    free(stations);

    return EXIT_SUCCESS;
}


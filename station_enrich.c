/*
 * Copyright (c) 2026, Barry Martin
 * SPDX-License-Identifier: BSD-2-Clause
 */

/*
 * station_enrich.c - enrich NOAA aviation stations using OurAirports,
 * and include non-NOAA 3/4-character OurAirports airfields and local_code
 * aliases (with flags = 0) so geographical lookups work from any airfield.
 *
 * C17, no third-party dependencies.
 *
 * Usage:
 *   station_enrich stations.bin airports.csv stations.enriched.bin
 */

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DEG_TO_RAD (3.14159265358979323846 / 180.0)

#define FLAG_METAR 0x01U
#define FLAG_TAF   0x02U

#define META_MATCHED   0x01U
#define META_ELEVATION 0x02U

#define MAX_FIELDS 32
#define FIELD_MAX  4096

typedef struct {
    char magic[8];
    uint32_t version;
    uint32_t record_size;
    uint32_t count;
    uint32_t reserved;
} file_header;

/* Must match station_import.c exactly. */
typedef struct {
    char icao[5];
    double latitude;
    double longitude;
    double x;
    double y;
    double z;
    uint32_t flags;
} station_record;

/* OurAirports metadata, sorted by ident. */
typedef struct {
    char ident[16];
    char local_code[32];
    char type[32];
    char name[128];
    char municipality[96];
    char country[3];
    char region[16];
    char iata[8];
    double latitude;
    double longitude;
    double elevation_ft;
    uint32_t flags;
    int valid_coords;
} airport_record;

/* Version 2 output record. */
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
} enriched_record;

static void die(const char *message)
{
    fprintf(stderr, "station_enrich: %s\n", message);
    exit(EXIT_FAILURE);
}

static void *xrealloc(void *ptr, size_t size)
{
    void *p = realloc(ptr, size);
    if (p == NULL)
        die("out of memory");
    return p;
}

static size_t csv_read_record(FILE *fp,
                              char fields[MAX_FIELDS][FIELD_MAX])
{
    memset(fields, 0, MAX_FIELDS * FIELD_MAX);

    size_t field = 0;
    size_t pos = 0;
    int quoted = 0;
    int at_start = 1;
    int any = 0;

    for (;;) {
        int c = fgetc(fp);

        if (c == EOF) {
            if (ferror(fp))
                die("error reading CSV");

            if (!any && field == 0 && pos == 0)
                return 0;

            if (quoted)
                die("unterminated quoted CSV field");

            return field + 1;
        }

        any = 1;

        if (quoted) {
            if (c == '"') {
                int next = fgetc(fp);

                if (next == '"') {
                    c = '"';
                } else {
                    quoted = 0;
                    if (next != EOF)
                        ungetc(next, fp);
                    continue;
                }
            }

            if (pos + 1 >= FIELD_MAX)
                die("CSV field exceeds maximum length");

            fields[field][pos++] = (char)c;
            continue;
        }

        if (at_start && c == '"') {
            quoted = 1;
            at_start = 0;
            continue;
        }

        if (c == ',') {
            field++;
            if (field >= MAX_FIELDS)
                die("too many CSV fields");

            pos = 0;
            at_start = 1;
            continue;
        }

        if (c == '\n' || c == '\r') {
            if (c == '\r') {
                int next = fgetc(fp);
                if (next != '\n' && next != EOF)
                    ungetc(next, fp);
            }
            return field + 1;
        }

        if (pos + 1 >= FIELD_MAX)
            die("CSV field exceeds maximum length");

        fields[field][pos++] = (char)c;
        at_start = 0;
    }
}

static void copy_field(char *destination, size_t capacity,
                       const char *source, const char *field_name)
{
    size_t length = strlen(source);

    if (length >= capacity) {
        fprintf(stderr, "station_enrich: %s is too long (%zu characters)\n",
                field_name, length);
        exit(EXIT_FAILURE);
    }

    memcpy(destination, source, length + 1);
}

static int find_column(char fields[MAX_FIELDS][FIELD_MAX],
                       size_t count, const char *name)
{
    for (size_t i = 0; i < count; i++) {
        if (strcmp(fields[i], name) == 0)
            return (int)i;
    }

    return -1;
}

static double parse_double_field(const char *s, int *valid)
{
    *valid = 0;

    if (*s == '\0')
        return 0.0;

    errno = 0;
    char *end;

    double value = strtod(s, &end);

    if (errno != 0 || end == s || *end != '\0' ||
        !isfinite(value))
        return 0.0;

    *valid = 1;
    return value;
}

static int normalise_station_ident(const char *s, char out[5])
{
    size_t len = strlen(s);
    if (len != 3 && len != 4)
        return 0;

    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!isalnum(c) || c > 0x7f)
            return 0;
        out[i] = (char)toupper(c);
    }
    out[len] = '\0';
    return 1;
}

static int compare_airports(const void *a, const void *b)
{
    const airport_record *aa = a;
    const airport_record *ab = b;

    return strcmp(aa->ident, ab->ident);
}

static int compare_enriched(const void *a, const void *b)
{
    const enriched_record *ea = a;
    const enriched_record *eb = b;

    int cmp = strcmp(ea->icao, eb->icao);
    if (cmp != 0)
        return cmp;

    /* Prefer NOAA weather station records (flags != 0) over plain airfields. */
    if (ea->flags != eb->flags)
        return ea->flags > eb->flags ? -1 : 1;

    return 0;
}

static const airport_record *find_airport(
    const airport_record *airports,
    size_t count,
    const char *ident)
{
    size_t low = 0;
    size_t high = count;

    while (low < high) {
        size_t mid = low + (high - low) / 2;
        int cmp = strcmp(ident, airports[mid].ident);

        if (cmp == 0)
            return &airports[mid];

        if (cmp < 0)
            high = mid;
        else
            low = mid + 1;
    }

    return NULL;
}

static void populate_airport_metadata(enriched_record *r,
                                      const airport_record *a)
{
    copy_field(r->name, sizeof(r->name), a->name, "name");
    copy_field(r->type, sizeof(r->type), a->type, "type");
    copy_field(r->municipality, sizeof(r->municipality),
               a->municipality, "municipality");
    copy_field(r->country, sizeof(r->country),
               a->country, "country");
    copy_field(r->region, sizeof(r->region),
               a->region, "region");
    copy_field(r->iata, sizeof(r->iata), a->iata, "iata");

    r->metadata_flags |= META_MATCHED;

    if (a->flags & META_ELEVATION) {
        r->elevation_ft = a->elevation_ft;
        r->metadata_flags |= META_ELEVATION;
    }
}

static airport_record *load_airports(const char *filename,
                                     size_t *airport_count)
{
    FILE *fp = fopen(filename, "r");

    if (fp == NULL) {
        fprintf(stderr, "Cannot open %s: %s\n",
                filename, strerror(errno));
        exit(EXIT_FAILURE);
    }

    char fields[MAX_FIELDS][FIELD_MAX];

    size_t header_count = csv_read_record(fp, fields);

    if (header_count == 0)
        die("empty OurAirports CSV");

    int col_ident = find_column(fields, header_count, "ident");
    int col_local = find_column(fields, header_count, "local_code");
    int col_type = find_column(fields, header_count, "type");
    int col_name = find_column(fields, header_count, "name");
    int col_lat = find_column(fields, header_count, "latitude_deg");
    int col_lon = find_column(fields, header_count, "longitude_deg");
    int col_municipality = find_column(fields, header_count, "municipality");
    int col_country = find_column(fields, header_count, "iso_country");
    int col_region = find_column(fields, header_count, "iso_region");
    int col_iata = find_column(fields, header_count, "iata_code");
    int col_elevation = find_column(fields, header_count, "elevation_ft");

    if (col_ident < 0 || col_local < 0 || col_type < 0 || col_name < 0 ||
        col_lat < 0 || col_lon < 0 ||
        col_municipality < 0 || col_country < 0 ||
        col_region < 0 || col_iata < 0 || col_elevation < 0)
        die("required OurAirports CSV column missing");

    size_t capacity = 8192;
    size_t count = 0;

    airport_record *airports =
        malloc(capacity * sizeof(*airports));

    if (airports == NULL)
        die("out of memory allocating airport catalogue");

    size_t rows_read = 0;
    size_t skipped = 0;

    for (;;) {
        size_t n = csv_read_record(fp, fields);

        if (n == 0)
            break;

        rows_read++;

        if (n != header_count)
            die("CSV row has incorrect number of fields");

        if (fields[col_ident][0] == '\0') {
            skipped++;
            continue;
        }

        if (count == capacity) {
            if (capacity > SIZE_MAX / 2 / sizeof(*airports))
                die("too many airport records");

            capacity *= 2;
            airports = xrealloc(
                airports, capacity * sizeof(*airports));
        }

        airport_record *a = &airports[count];
        memset(a, 0, sizeof(*a));

        copy_field(a->ident, sizeof(a->ident),
                   fields[col_ident], "ident");

        size_t local_len = strlen(fields[col_local]);
        if (local_len < sizeof(a->local_code))
            memcpy(a->local_code, fields[col_local], local_len + 1);

        copy_field(a->type, sizeof(a->type),
                   fields[col_type], "type");

        copy_field(a->name, sizeof(a->name),
                   fields[col_name], "name");

        copy_field(a->municipality, sizeof(a->municipality),
                   fields[col_municipality], "municipality");

        copy_field(a->country, sizeof(a->country),
                   fields[col_country], "iso_country");

        copy_field(a->region, sizeof(a->region),
                   fields[col_region], "iso_region");

        copy_field(a->iata, sizeof(a->iata),
                   fields[col_iata], "iata_code");

        int lat_ok, lon_ok;
        a->latitude = parse_double_field(fields[col_lat], &lat_ok);
        a->longitude = parse_double_field(fields[col_lon], &lon_ok);
        a->valid_coords = lat_ok && lon_ok &&
                          a->latitude >= -90.0 && a->latitude <= 90.0 &&
                          a->longitude >= -180.0 && a->longitude <= 180.0;

        int elevation_valid;

        a->elevation_ft = parse_double_field(
            fields[col_elevation], &elevation_valid);

        if (elevation_valid)
            a->flags |= META_ELEVATION;

        count++;
    }

    if (fclose(fp) != 0)
        die("error closing OurAirports CSV");

    qsort(airports, count, sizeof(*airports), compare_airports);

    for (size_t i = 1; i < count; i++) {
        if (strcmp(airports[i - 1].ident,
                   airports[i].ident) == 0) {
            fprintf(stderr,
                    "Duplicate OurAirports identifier: %s\n",
                    airports[i].ident);
            die("duplicate identifiers in OurAirports CSV");
        }
    }

    printf("OurAirports rows read:       %zu\n", rows_read);
    printf("Airport records loaded:      %zu\n", count);
    printf("Records without identifier:  %zu\n", skipped);

    *airport_count = count;
    return airports;
}

static station_record *load_stations(const char *filename,
                                     uint32_t *count)
{
    FILE *fp = fopen(filename, "rb");

    if (fp == NULL) {
        fprintf(stderr, "Cannot open %s: %s\n",
                filename, strerror(errno));
        exit(EXIT_FAILURE);
    }

    file_header header;

    if (fread(&header, sizeof(header), 1, fp) != 1)
        die("cannot read NOAA catalogue header");

    if (memcmp(header.magic, "AWCSTN1", 7) != 0 ||
        header.version != 1 ||
        header.record_size != sizeof(station_record))
        die("input is not a compatible AWCSTN1 catalogue");

    *count = header.count;

    station_record *stations =
        malloc((size_t)*count * sizeof(*stations));

    if (stations == NULL && *count != 0)
        die("out of memory allocating NOAA stations");

    if (*count != 0 &&
        fread(stations, sizeof(*stations), *count, fp) != *count)
        die("incomplete NOAA station catalogue");

    if (fgetc(fp) != EOF)
        die("unexpected trailing data in NOAA catalogue");

    if (fclose(fp) != 0)
        die("error closing NOAA catalogue");

    return stations;
}

static void write_enriched(const char *filename,
                           const enriched_record *records,
                           uint32_t count)
{
    FILE *fp = fopen(filename, "wb");

    if (fp == NULL) {
        fprintf(stderr, "Cannot create %s: %s\n",
                filename, strerror(errno));
        exit(EXIT_FAILURE);
    }

    file_header header = {
        .magic = "AWCSTN2",
        .version = 2,
        .record_size = (uint32_t)sizeof(enriched_record),
        .count = count,
        .reserved = 0
    };

    int failed =
        fwrite(&header, sizeof(header), 1, fp) != 1 ||
        (count != 0 &&
         fwrite(records, sizeof(*records), count, fp) != count);

    if (fclose(fp) != 0)
        failed = 1;

    if (failed) {
        remove(filename);
        die("failed writing enriched catalogue");
    }
}

int main(int argc, char **argv)
{
    if (argc != 4) {
        fprintf(stderr,
            "Usage: %s stations.bin airports.csv output.bin\n",
            argv[0]);
        return EXIT_FAILURE;
    }

    printf("Loading OurAirports catalogue...\n");

    size_t airport_count;
    airport_record *airports =
        load_airports(argv[2], &airport_count);

    uint8_t *airport_used = calloc(airport_count ? airport_count : 1, 1);
    if (airport_used == NULL)
        die("out of memory");

    printf("\nLoading NOAA station catalogue...\n");

    uint32_t station_count;
    station_record *stations =
        load_stations(argv[1], &station_count);

    size_t capacity = (size_t)station_count + 49152U;
    enriched_record *records =
        calloc(capacity, sizeof(*records));

    if (records == NULL)
        die("out of memory allocating enriched catalogue");

    size_t matched = 0;
    size_t unmatched = 0;
    size_t with_elevation = 0;
    size_t total = 0;

    printf("\nMatching station identifiers...\n");

    for (uint32_t i = 0; i < station_count; i++) {
        const station_record *s = &stations[i];
        enriched_record *r = &records[total++];

        memcpy(r->icao, s->icao, sizeof(r->icao));

        r->latitude = s->latitude;
        r->longitude = s->longitude;
        r->x = s->x;
        r->y = s->y;
        r->z = s->z;
        r->flags = s->flags;

        const airport_record *a =
            find_airport(airports, airport_count, s->icao);

        if (a == NULL) {
            unmatched++;
            continue;
        }

        airport_used[a - airports] = 1;
        populate_airport_metadata(r, a);

        if (a->flags & META_ELEVATION)
            with_elevation++;

        matched++;
    }

    size_t extra_airfields = 0;
    for (size_t i = 0; i < airport_count; i++) {
        const airport_record *a = &airports[i];
        char icao[5];

        if (airport_used[i] ||
            !a->valid_coords ||
            strcmp(a->type, "closed") == 0 ||
            !normalise_station_ident(a->ident, icao))
            continue;

        if (total == capacity) {
            if (capacity > SIZE_MAX / 2 / sizeof(*records))
                die("too many records");
            capacity *= 2U;
            records = xrealloc(records, capacity * sizeof(*records));
        }

        enriched_record *r = &records[total++];
        memset(r, 0, sizeof(*r));

        memcpy(r->icao, icao, sizeof(r->icao));
        r->latitude = a->latitude;
        r->longitude = a->longitude;

        double lat_rad = a->latitude * DEG_TO_RAD;
        double lon_rad = a->longitude * DEG_TO_RAD;
        r->x = cos(lat_rad) * cos(lon_rad);
        r->y = cos(lat_rad) * sin(lon_rad);
        r->z = sin(lat_rad);
        r->flags = 0;

        populate_airport_metadata(r, a);
        extra_airfields++;
    }

    size_t local_aliases = 0;
    for (size_t i = 0; i < airport_count; i++) {
        const airport_record *a = &airports[i];
        char local_icao[5];

        if (!a->valid_coords ||
            strcmp(a->type, "closed") == 0 ||
            !normalise_station_ident(a->local_code, local_icao) ||
            strcmp(local_icao, a->ident) == 0 ||
            find_airport(airports, airport_count, local_icao) != NULL)
            continue;

        if (total == capacity) {
            if (capacity > SIZE_MAX / 2 / sizeof(*records))
                die("too many records");
            capacity *= 2U;
            records = xrealloc(records, capacity * sizeof(*records));
        }

        enriched_record *r = &records[total++];
        memset(r, 0, sizeof(*r));

        memcpy(r->icao, local_icao, sizeof(r->icao));
        r->latitude = a->latitude;
        r->longitude = a->longitude;

        double lat_rad = a->latitude * DEG_TO_RAD;
        double lon_rad = a->longitude * DEG_TO_RAD;
        r->x = cos(lat_rad) * cos(lon_rad);
        r->y = cos(lat_rad) * sin(lon_rad);
        r->z = sin(lat_rad);
        r->flags = 0;

        populate_airport_metadata(r, a);
        local_aliases++;
    }

    qsort(records, total, sizeof(*records), compare_enriched);

    size_t unique = 0;
    for (size_t i = 0; i < total; i++) {
        if (unique > 0 && strcmp(records[unique - 1].icao, records[i].icao) == 0)
            continue;
        if (unique != i)
            records[unique] = records[i];
        unique++;
    }

    if (unique > UINT32_MAX)
        die("too many records for catalogue format");

    printf("\nWriting enriched catalogue...\n");

    write_enriched(argv[3], records, (uint32_t)unique);

    printf("\nEnrichment complete.\n");
    printf("NOAA stations:               %u\n", station_count);
    printf("Matched to OurAirports:      %zu\n", matched);
    printf("Unmatched NOAA stations:     %zu\n", unmatched);
    printf("Matched with elevation:      %zu\n", with_elevation);
    printf("Extra OurAirports airfields: %zu\n", extra_airfields);
    printf("Local-code aliases:          %zu\n", local_aliases);
    printf("Total records written:       %zu\n", unique);
    printf("Catalogue:                   %s\n", argv[3]);

    free(records);
    free(stations);
    free(airport_used);
    free(airports);

    return EXIT_SUCCESS;
}

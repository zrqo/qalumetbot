/*
 * Copyright (c) 2026, Barry Martin
 * SPDX-License-Identifier: BSD-2-Clause
 */

/*
 * station_import.c - import NOAA Aviation Weather Center station cache.
 * C17, no third-party dependencies.
 * Input: JSON array on stdin. Output: versioned native-endian binary catalogue.
 */

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DEG_TO_RAD (3.14159265358979323846 / 180.0)
#define EARTH_RADIUS_NM 3440.065
#define INITIAL_TOKENS 32768U

#define FLAG_METAR 0x01U
#define FLAG_TAF   0x02U

typedef enum { JT_OBJECT, JT_ARRAY, JT_STRING, JT_PRIMITIVE } token_type;

typedef struct {
    token_type type;
    size_t start;
    size_t end;
    size_t next;       /* index immediately after this token and its descendants */
    size_t children;   /* direct child token count */
} token;

typedef struct {
    const char *json;
    size_t length;
    size_t pos;
    token *tokens;
    size_t count;
    size_t capacity;
} parser;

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
    double x;
    double y;
    double z;
    uint32_t flags;
} station_record;

static void die(const char *message)
{
    fprintf(stderr, "station_import: %s\n", message);
    exit(EXIT_FAILURE);
}

static void *xrealloc(void *ptr, size_t size)
{
    void *p = realloc(ptr, size);
    if (p == NULL)
        die("out of memory");
    return p;
}

static void skip_ws(parser *p)
{
    while (p->pos < p->length &&
           (p->json[p->pos] == ' ' || p->json[p->pos] == '\t' ||
            p->json[p->pos] == '\r' || p->json[p->pos] == '\n'))
        p->pos++;
}

static size_t new_token(parser *p, token_type type, size_t start)
{
    if (p->count == p->capacity) {
        if (p->capacity > SIZE_MAX / 2 / sizeof(*p->tokens))
            die("JSON token array is too large");
        p->capacity *= 2;
        p->tokens = xrealloc(p->tokens, p->capacity * sizeof(*p->tokens));
    }
    size_t i = p->count++;
    p->tokens[i] = (token){ .type = type, .start = start, .end = start,
                            .next = i + 1, .children = 0 };
    return i;
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void parse_string_body(parser *p)
{
    if (p->pos >= p->length || p->json[p->pos] != '"')
        die("expected JSON string");
    p->pos++;
    while (p->pos < p->length) {
        unsigned char c = (unsigned char)p->json[p->pos++];
        if (c == '"') return;
        if (c < 0x20) die("control character in JSON string");
        if (c == '\\') {
            if (p->pos >= p->length) die("incomplete JSON escape");
            char e = p->json[p->pos++];
            if (e == 'u') {
                for (int n = 0; n < 4; n++) {
                    if (p->pos >= p->length || hex_value(p->json[p->pos++]) < 0)
                        die("invalid Unicode escape");
                }
            } else if (e != '"' && e != '\\' && e != '/' && e != 'b' &&
                       e != 'f' && e != 'n' && e != 'r' && e != 't') {
                die("invalid JSON escape");
            }
        }
    }
    die("unterminated JSON string");
}

static size_t parse_value(parser *p)
{
    skip_ws(p);
    if (p->pos >= p->length) die("unexpected end of JSON");

    char c = p->json[p->pos];
    size_t index;
    if (c == '{' || c == '[') {
        token_type type = c == '{' ? JT_OBJECT : JT_ARRAY;
        index = new_token(p, type, p->pos++);
        skip_ws(p);
        char close = c == '{' ? '}' : ']';
        if (p->pos < p->length && p->json[p->pos] == close) {
            p->pos++;
        } else {
            for (;;) {
                skip_ws(p);
                if (type == JT_OBJECT) {
                    size_t key;
                    if (p->pos >= p->length || p->json[p->pos] != '"')
                        die("expected object key");
                    key = new_token(p, JT_STRING, p->pos);
                    parse_string_body(p);
                    p->tokens[key].end = p->pos;
                    p->tokens[key].next = p->count;
                    p->tokens[index].children++;
                    skip_ws(p);
                    if (p->pos >= p->length || p->json[p->pos++] != ':')
                        die("expected ':' after object key");
                    (void)parse_value(p);
                    p->tokens[index].children++;
                } else {
                    (void)parse_value(p);
                    p->tokens[index].children++;
                }
                skip_ws(p);
                if (p->pos >= p->length) die("unterminated JSON container");
                if (p->json[p->pos] == close) {
                    p->pos++;
                    break;
                }
                if (p->json[p->pos++] != ',') die("expected ',' in JSON container");
            }
        }
        p->tokens[index].end = p->pos;
        p->tokens[index].next = p->count;
        return index;
    }

    if (c == '"') {
        index = new_token(p, JT_STRING, p->pos);
        parse_string_body(p);
        p->tokens[index].end = p->pos;
        p->tokens[index].next = p->count;
        return index;
    }

    index = new_token(p, JT_PRIMITIVE, p->pos);
    while (p->pos < p->length) {
        c = p->json[p->pos];
        if (c == ',' || c == ']' || c == '}' || c == ' ' || c == '\t' ||
            c == '\r' || c == '\n') break;
        p->pos++;
    }
    if (p->pos == p->tokens[index].start) die("empty JSON primitive");
    p->tokens[index].end = p->pos;
    p->tokens[index].next = p->count;
    return index;
}

static int token_equals(const parser *p, size_t i, const char *s)
{
    size_t start = p->tokens[i].start;
    size_t end = p->tokens[i].end;
    size_t n = strlen(s);
    return p->tokens[i].type == JT_STRING && end >= start + 2 &&
           end - start - 2 == n && memcmp(p->json + start + 1, s, n) == 0;
}

static size_t object_get(const parser *p, size_t object, const char *key)
{
    if (p->tokens[object].type != JT_OBJECT) return SIZE_MAX;
    size_t i = object + 1;
    size_t limit = p->tokens[object].next;
    while (i < limit) {
        size_t key_token = i;
        size_t value_token = key_token + 1;
        if (token_equals(p, key_token, key)) return value_token;
        i = p->tokens[value_token].next;
    }
    return SIZE_MAX;
}

static int token_is_null(const parser *p, size_t i)
{
    return i == SIZE_MAX || (p->tokens[i].type == JT_PRIMITIVE &&
           p->tokens[i].end - p->tokens[i].start == 4 &&
           memcmp(p->json + p->tokens[i].start, "null", 4) == 0);
}

static int token_number(const parser *p, size_t i, double *out)
{
    if (token_is_null(p, i) || p->tokens[i].type != JT_PRIMITIVE) return 0;
    size_t n = p->tokens[i].end - p->tokens[i].start;
    if (n == 0 || n >= 128) return 0;
    char buf[128];
    memcpy(buf, p->json + p->tokens[i].start, n);
    buf[n] = '\0';
    errno = 0;
    char *end;
    double value = strtod(buf, &end);
    if (errno != 0 || *end != '\0' || !isfinite(value)) return 0;
    *out = value;
    return 1;
}

static int token_icao(const parser *p, size_t i, char out[5])
{
    if (i == SIZE_MAX || p->tokens[i].type != JT_STRING) return 0;
    size_t start = p->tokens[i].start + 1;
    size_t end = p->tokens[i].end - 1;
    if (end - start != 4) return 0;
    for (size_t n = 0; n < 4; n++) {
        unsigned char c = (unsigned char)p->json[start + n];
        if (!isalnum(c) || c > 0x7f) return 0;
        out[n] = (char)toupper(c);
    }
    out[4] = '\0';
    return 1;
}

static int array_has_string(const parser *p, size_t array, const char *value)
{
    if (array == SIZE_MAX || p->tokens[array].type != JT_ARRAY) return 0;
    for (size_t i = array + 1; i < p->tokens[array].next; i = p->tokens[i].next)
        if (token_equals(p, i, value)) return 1;
    return 0;
}

static int compare_icao(const void *a, const void *b)
{
    const station_record *sa = a;
    const station_record *sb = b;
    return strcmp(sa->icao, sb->icao);
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "Usage: %s output.bin < stations.json\n", argv[0]);
        return EXIT_FAILURE;
    }

    size_t json_capacity = 1024 * 1024;
    size_t json_length = 0;
    char *json = malloc(json_capacity);
    if (json == NULL) die("out of memory reading input");
    for (;;) {
        if (json_length == json_capacity) {
            if (json_capacity > SIZE_MAX / 2) die("input too large");
            json_capacity *= 2;
            json = xrealloc(json, json_capacity);
        }
        size_t got = fread(json + json_length, 1, json_capacity - json_length, stdin);
        json_length += got;
        if (got == 0) {
            if (ferror(stdin)) die("error reading standard input");
            break;
        }
    }

    parser p = { .json = json, .length = json_length, .pos = 0,
                 .tokens = malloc(INITIAL_TOKENS * sizeof(token)),
                 .count = 0, .capacity = INITIAL_TOKENS };
    if (p.tokens == NULL) die("out of memory allocating JSON tokens");
    size_t root = parse_value(&p);
    skip_ws(&p);
    if (p.pos != p.length || p.tokens[root].type != JT_ARRAY)
        die("expected one top-level JSON array");

    size_t station_capacity = 4096;
    size_t station_count = 0;
    station_record *stations = malloc(station_capacity * sizeof(*stations));
    if (stations == NULL) die("out of memory allocating station records");

    size_t records_read = 0, with_icao = 0, invalid = 0;
    size_t metar_count = 0, taf_count = 0, neither_count = 0;
    for (size_t i = root + 1; i < p.tokens[root].next; i = p.tokens[i].next) {
        records_read++;
        if (p.tokens[i].type != JT_OBJECT) { invalid++; continue; }

        size_t id_token = object_get(&p, i, "icaoId");
        char icao[5];
        if (!token_icao(&p, id_token, icao)) continue;
        with_icao++;

        double lat, lon;
        if (!token_number(&p, object_get(&p, i, "lat"), &lat) ||
            !token_number(&p, object_get(&p, i, "lon"), &lon) ||
            lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0) {
            invalid++;
            continue;
        }

        size_t types = object_get(&p, i, "siteType");
        uint32_t flags = 0;
        if (array_has_string(&p, types, "METAR")) flags |= FLAG_METAR;
        if (array_has_string(&p, types, "TAF")) flags |= FLAG_TAF;

        if (station_count == station_capacity) {
            if (station_capacity > SIZE_MAX / 2 / sizeof(*stations))
                die("too many stations");
            station_capacity *= 2;
            stations = xrealloc(stations, station_capacity * sizeof(*stations));
        }

        double lat_rad = lat * DEG_TO_RAD;
        double lon_rad = lon * DEG_TO_RAD;
        station_record *s = &stations[station_count++];
        memset(s, 0, sizeof(*s));
        memcpy(s->icao, icao, sizeof(icao));
        s->latitude = lat;
        s->longitude = lon;
        s->x = cos(lat_rad) * cos(lon_rad);
        s->y = cos(lat_rad) * sin(lon_rad);
        s->z = sin(lat_rad);
        s->flags = flags;

        if (flags & FLAG_METAR) metar_count++;
        if (flags & FLAG_TAF) taf_count++;
        if (flags == 0) neither_count++;
    }

    qsort(stations, station_count, sizeof(*stations), compare_icao);
    size_t duplicates = 0;
    for (size_t i = 1; i < station_count; i++) {
        if (strcmp(stations[i - 1].icao, stations[i].icao) == 0) duplicates++;
    }
    if (duplicates != 0) die("duplicate ICAO identifiers found; refusing to write catalogue");
    if (station_count > UINT32_MAX) die("too many records for catalogue format");

    FILE *out = fopen(argv[1], "wb");
    if (out == NULL) {
        fprintf(stderr, "station_import: cannot open %s: %s\n", argv[1], strerror(errno));
        return EXIT_FAILURE;
    }
    file_header header = { .magic = "AWCSTN1", .version = 1,
                           .record_size = (uint32_t)sizeof(station_record),
                           .count = (uint32_t)station_count, .reserved = 0 };
    int failed = fwrite(&header, sizeof(header), 1, out) != 1 ||
                 (station_count != 0 && fwrite(stations, sizeof(*stations), station_count, out) != station_count);
    if (fclose(out) != 0) failed = 1;
    if (failed) {
        remove(argv[1]);
        die("failed writing catalogue");
    }

    printf("Records read:             %zu\n", records_read);
    printf("Records with ICAO ID:     %zu\n", with_icao);
    printf("Records accepted:         %zu\n", station_count);
    printf("METAR available:          %zu\n", metar_count);
    printf("TAF available:            %zu\n", taf_count);
    printf("Neither available:        %zu\n", neither_count);
    printf("Invalid records:          %zu\n", invalid);
    printf("Duplicate identifiers:    %zu\n", duplicates);
    printf("Catalogue:                %s (%zu bytes per record)\n",
           argv[1], sizeof(station_record));

    free(stations);
    free(p.tokens);
    free(json);
    return EXIT_SUCCESS;
}

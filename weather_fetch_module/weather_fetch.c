/*
 * Copyright (c) 2026, Barry Martin
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "weather_fetch.h"

#include <curl/curl.h>
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define AWC_BASE_URL "https://aviationweather.gov/api/data/"
#define AWC_USER_AGENT "AviationWeatherBot/0.1"
#define RESPONSE_LIMIT (8U * 1024U * 1024U)
#define MAX_STATIONS 100U
#define JSON_MAX_DEPTH 64U

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
    int too_large;
    int allocation_failed;
} response_buffer;

typedef enum {
    JT_OBJECT,
    JT_ARRAY,
    JT_STRING,
    JT_NUMBER,
    JT_TRUE,
    JT_FALSE,
    JT_NULL
} json_type;

typedef struct {
    json_type type;
    size_t start;
    size_t end;
    size_t child;
    size_t next;
} json_token;

typedef struct {
    const char *source;
    size_t length;
    size_t position;
    json_token *tokens;
    size_t count;
    size_t capacity;
    int failed;
} json_parser;

typedef struct {
    weather_kind kind;
    int active;
    weather_result *result;
    CURL **persistent_slot;
    CURL *curl;
    struct curl_slist *headers;
    response_buffer response;
    char curl_error[CURL_ERROR_SIZE];
    char *url;
    CURLcode curl_rc;
    int done_seen;
    int added_to_multi;
} weather_transfer;

static int curl_initialised;
static CURL *easy_metar;
static CURL *easy_taf;
static CURLM *multi_handle;

static void
set_error(weather_result *result, weather_status status, const char *message)
{
    result->status = status;
    if (message != NULL) {
        (void)snprintf(result->error, sizeof(result->error), "%s", message);
    }
}

int
weather_init(void)
{
    CURLcode rc;

    if (curl_initialised) {
        return 0;
    }

    rc = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (rc != CURLE_OK) {
        return -1;
    }

    curl_initialised = 1;
    return 0;
}

void
weather_cleanup(void)
{
    if (multi_handle != NULL) {
        curl_multi_cleanup(multi_handle);
        multi_handle = NULL;
    }
    if (easy_metar != NULL) {
        curl_easy_cleanup(easy_metar);
        easy_metar = NULL;
    }
    if (easy_taf != NULL) {
        curl_easy_cleanup(easy_taf);
        easy_taf = NULL;
    }
    if (curl_initialised) {
        curl_global_cleanup();
        curl_initialised = 0;
    }
}

void
weather_result_free(weather_result *result)
{
    if (result == NULL) {
        return;
    }

    free(result->reports);
    memset(result, 0, sizeof(*result));
}

const char *
weather_status_string(weather_status status)
{
    switch (status) {
    case WEATHER_STATUS_OK: return "success";
    case WEATHER_STATUS_NO_DATA: return "no data";
    case WEATHER_STATUS_BAD_ARGUMENT: return "bad argument";
    case WEATHER_STATUS_NETWORK_ERROR: return "network error";
    case WEATHER_STATUS_HTTP_ERROR: return "HTTP error";
    case WEATHER_STATUS_INVALID_JSON: return "invalid JSON";
    case WEATHER_STATUS_MEMORY_ERROR: return "memory error";
    case WEATHER_STATUS_NOT_INITIALISED: return "not initialised";
    }
    return "unknown status";
}

static size_t
receive_data(char *incoming, size_t size, size_t count, void *userdata)
{
    response_buffer *buffer = userdata;
    size_t bytes;
    size_t needed;
    size_t new_capacity;
    char *new_data;

    if (size != 0 && count > SIZE_MAX / size) {
        buffer->too_large = 1;
        return 0;
    }
    bytes = size * count;

    if (bytes > RESPONSE_LIMIT - buffer->length) {
        buffer->too_large = 1;
        return 0;
    }

    needed = buffer->length + bytes + 1;
    if (needed > buffer->capacity) {
        new_capacity = buffer->capacity == 0 ? 4096 : buffer->capacity;
        while (new_capacity < needed) {
            if (new_capacity > RESPONSE_LIMIT / 2) {
                new_capacity = RESPONSE_LIMIT + 1;
                break;
            }
            new_capacity *= 2;
        }
        if (new_capacity > RESPONSE_LIMIT + 1) {
            new_capacity = RESPONSE_LIMIT + 1;
        }
        new_data = realloc(buffer->data, new_capacity);
        if (new_data == NULL) {
            buffer->allocation_failed = 1;
            return 0;
        }
        buffer->data = new_data;
        buffer->capacity = new_capacity;
    }

    memcpy(buffer->data + buffer->length, incoming, bytes);
    buffer->length += bytes;
    buffer->data[buffer->length] = '\0';
    return bytes;
}

static int
valid_icao(const char *icao)
{
    size_t i;

    if (icao == NULL || strlen(icao) != WEATHER_ICAO_LENGTH) {
        return 0;
    }
    for (i = 0; i < WEATHER_ICAO_LENGTH; ++i) {
        unsigned char c = (unsigned char)icao[i];
        if (!(c >= 'A' && c <= 'Z') && !(c >= '0' && c <= '9')) {
            return 0;
        }
    }
    return 1;
}

static int
make_url(weather_kind kind, const char *const *icaos, size_t count, char **url_out)
{
    const char *endpoint;
    size_t length;
    size_t i;
    char *url;
    char *p;

    endpoint = kind == WEATHER_METAR ? "metar" : "taf";
    length = strlen(AWC_BASE_URL) + strlen(endpoint) + strlen("?ids=&format=json") + 1;
    for (i = 0; i < count; ++i) {
        length += WEATHER_ICAO_LENGTH + (i != 0 ? 1U : 0U);
    }

    url = malloc(length);
    if (url == NULL) {
        return -1;
    }

    p = url;
    p += sprintf(p, "%s%s?ids=", AWC_BASE_URL, endpoint);
    for (i = 0; i < count; ++i) {
        if (i != 0) {
            *p++ = ',';
        }
        memcpy(p, icaos[i], WEATHER_ICAO_LENGTH);
        p += WEATHER_ICAO_LENGTH;
    }
    (void)sprintf(p, "&format=json");

    *url_out = url;
    return 0;
}

static void
json_skip_space(json_parser *p)
{
    while (p->position < p->length &&
           (p->source[p->position] == ' ' || p->source[p->position] == '\t' ||
            p->source[p->position] == '\r' || p->source[p->position] == '\n')) {
        ++p->position;
    }
}

static size_t
json_new_token(json_parser *p, json_type type, size_t start)
{
    json_token *grown;
    size_t capacity;
    size_t index;

    if (p->count == p->capacity) {
        capacity = p->capacity == 0 ? 128 : p->capacity * 2;
        if (capacity < p->capacity || capacity > SIZE_MAX / sizeof(*p->tokens)) {
            p->failed = 1;
            return SIZE_MAX;
        }
        grown = realloc(p->tokens, capacity * sizeof(*p->tokens));
        if (grown == NULL) {
            p->failed = 1;
            return SIZE_MAX;
        }
        p->tokens = grown;
        p->capacity = capacity;
    }

    index = p->count++;
    p->tokens[index].type = type;
    p->tokens[index].start = start;
    p->tokens[index].end = start;
    p->tokens[index].child = SIZE_MAX;
    p->tokens[index].next = p->count;
    return index;
}

static int json_parse_value(json_parser *p, unsigned depth, size_t *index_out);

static int
json_parse_string(json_parser *p, size_t *index_out)
{
    size_t start;
    size_t token_index;
    unsigned char c;

    if (p->position >= p->length || p->source[p->position] != '"') {
        return -1;
    }

    start = ++p->position;
    while (p->position < p->length) {
        c = (unsigned char)p->source[p->position++];
        if (c == '"') {
            token_index = json_new_token(p, JT_STRING, start);
            if (token_index == SIZE_MAX) return -1;
            p->tokens[token_index].end = p->position - 1;
            p->tokens[token_index].next = p->count;
            *index_out = token_index;
            return 0;
        }
        if (c < 0x20) return -1;
        if (c == '\\') {
            if (p->position >= p->length) return -1;
            c = (unsigned char)p->source[p->position++];
            if (c == 'u') {
                unsigned j;
                for (j = 0; j < 4; ++j) {
                    if (p->position >= p->length ||
                        !isxdigit((unsigned char)p->source[p->position++])) {
                        return -1;
                    }
                }
            } else if (c != '"' && c != '\\' && c != '/' && c != 'b' &&
                       c != 'f' && c != 'n' && c != 'r' && c != 't') {
                return -1;
            }
        }
    }
    return -1;
}

static int
json_parse_value(json_parser *p, unsigned depth, size_t *index_out)
{
    size_t index;
    size_t child;
    size_t previous = SIZE_MAX;
    char c;

    if (depth > JSON_MAX_DEPTH) return -1;
    json_skip_space(p);
    if (p->position >= p->length) return -1;
    c = p->source[p->position];

    if (c == '"') {
        return json_parse_string(p, index_out);
    }

    if (c == '{' || c == '[') {
        json_type type = c == '{' ? JT_OBJECT : JT_ARRAY;
        char closing = c == '{' ? '}' : ']';
        ++p->position;
        index = json_new_token(p, type, p->position - 1);
        if (index == SIZE_MAX) return -1;
        json_skip_space(p);

        if (p->position < p->length && p->source[p->position] == closing) {
            ++p->position;
            p->tokens[index].end = p->position;
            p->tokens[index].next = p->count;
            *index_out = index;
            return 0;
        }

        for (;;) {
            if (type == JT_OBJECT) {
                size_t key;
                json_skip_space(p);
                if (json_parse_string(p, &key) != 0) return -1;
                if (previous == SIZE_MAX) p->tokens[index].child = key;
                else p->tokens[previous].next = key;
                previous = key;
                json_skip_space(p);
                if (p->position >= p->length || p->source[p->position++] != ':') return -1;
            }

            if (json_parse_value(p, depth + 1, &child) != 0) return -1;
            if (previous == SIZE_MAX) p->tokens[index].child = child;
            else p->tokens[previous].next = child;
            previous = child;
            json_skip_space(p);
            if (p->position >= p->length) return -1;
            c = p->source[p->position++];
            if (c == closing) break;
            if (c != ',') return -1;
        }

        p->tokens[index].end = p->position;
        p->tokens[index].next = p->count;
        *index_out = index;
        return 0;
    }

    if (c == '-' || (c >= '0' && c <= '9')) {
        size_t start = p->position;
        while (p->position < p->length) {
            c = p->source[p->position];
            if ((c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.' || c == 'e' || c == 'E') {
                ++p->position;
            } else break;
        }
        if (p->position == start) return -1;
        index = json_new_token(p, JT_NUMBER, start);
        if (index == SIZE_MAX) return -1;
        p->tokens[index].end = p->position;
        p->tokens[index].next = p->count;
        *index_out = index;
        return 0;
    }

    {
        const char *literal = NULL;
        json_type type = JT_NULL;
        size_t literal_length;
        if (strncmp(p->source + p->position, "true", 4) == 0) {
            literal = "true"; type = JT_TRUE;
        } else if (strncmp(p->source + p->position, "false", 5) == 0) {
            literal = "false"; type = JT_FALSE;
        } else if (strncmp(p->source + p->position, "null", 4) == 0) {
            literal = "null"; type = JT_NULL;
        }
        if (literal == NULL) return -1;
        literal_length = strlen(literal);
        index = json_new_token(p, type, p->position);
        if (index == SIZE_MAX) return -1;
        p->position += literal_length;
        p->tokens[index].end = p->position;
        p->tokens[index].next = p->count;
        *index_out = index;
        return 0;
    }
}

static int
json_parse_document(const char *source, size_t length, json_parser *p, size_t *root)
{
    memset(p, 0, sizeof(*p));
    p->source = source;
    p->length = length;
    if (json_parse_value(p, 0, root) != 0) {
        free(p->tokens);
        p->tokens = NULL;
        return -1;
    }
    json_skip_space(p);
    if (p->position != p->length || p->tokens[*root].type != JT_ARRAY) {
        free(p->tokens);
        p->tokens = NULL;
        return -1;
    }
    return 0;
}

static int
append_utf8(char *out, size_t capacity, size_t *used, unsigned long codepoint)
{
    unsigned char bytes[4];
    size_t n;

    if (codepoint <= 0x7f) {
        bytes[0] = (unsigned char)codepoint; n = 1;
    } else if (codepoint <= 0x7ff) {
        bytes[0] = (unsigned char)(0xc0 | (codepoint >> 6));
        bytes[1] = (unsigned char)(0x80 | (codepoint & 0x3f)); n = 2;
    } else if (codepoint <= 0xffff) {
        bytes[0] = (unsigned char)(0xe0 | (codepoint >> 12));
        bytes[1] = (unsigned char)(0x80 | ((codepoint >> 6) & 0x3f));
        bytes[2] = (unsigned char)(0x80 | (codepoint & 0x3f)); n = 3;
    } else if (codepoint <= 0x10ffff) {
        bytes[0] = (unsigned char)(0xf0 | (codepoint >> 18));
        bytes[1] = (unsigned char)(0x80 | ((codepoint >> 12) & 0x3f));
        bytes[2] = (unsigned char)(0x80 | ((codepoint >> 6) & 0x3f));
        bytes[3] = (unsigned char)(0x80 | (codepoint & 0x3f)); n = 4;
    } else return -1;

    if (*used + n >= capacity) return -1;
    memcpy(out + *used, bytes, n);
    *used += n;
    return 0;
}

static int
hex4(const char *s, unsigned long *value)
{
    unsigned i;
    unsigned long v = 0;
    for (i = 0; i < 4; ++i) {
        unsigned char c = (unsigned char)s[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (unsigned long)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (unsigned long)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (unsigned long)(c - 'A' + 10);
        else return -1;
    }
    *value = v;
    return 0;
}

static int
json_string_copy(const json_parser *p, size_t token_index, char *out, size_t capacity)
{
    const json_token *token;
    size_t i;
    size_t used = 0;

    if (token_index >= p->count || p->tokens[token_index].type != JT_STRING || capacity == 0) return -1;
    token = &p->tokens[token_index];

    for (i = token->start; i < token->end; ++i) {
        unsigned char c = (unsigned char)p->source[i];
        if (c != '\\') {
            if (used + 1 >= capacity) return -1;
            out[used++] = (char)c;
            continue;
        }

        ++i;
        if (i >= token->end) return -1;
        c = (unsigned char)p->source[i];
        switch (c) {
        case '"': case '\\': case '/':
            if (used + 1 >= capacity) return -1;
            out[used++] = (char)c;
            break;
        case 'b': case 'f': case 'n': case 'r': case 't': {
            char decoded = c == 'b' ? '\b' : c == 'f' ? '\f' : c == 'n' ? '\n' : c == 'r' ? '\r' : '\t';
            if (used + 1 >= capacity) return -1;
            out[used++] = decoded;
            break;
        }
        case 'u': {
            unsigned long cp;
            if (i + 4 >= token->end || hex4(p->source + i + 1, &cp) != 0) return -1;
            i += 4;
            if (cp >= 0xd800 && cp <= 0xdbff) {
                unsigned long low;
                if (i + 6 >= token->end || p->source[i + 1] != '\\' || p->source[i + 2] != 'u' ||
                    hex4(p->source + i + 3, &low) != 0 || low < 0xdc00 || low > 0xdfff) return -1;
                cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
                i += 6;
            }
            if (append_utf8(out, capacity, &used, cp) != 0) return -1;
            break;
        }
        default: return -1;
        }
    }

    out[used] = '\0';
    return 0;
}

static size_t
json_object_get(const json_parser *p, size_t object_index, const char *key)
{
    size_t item;
    if (object_index >= p->count || p->tokens[object_index].type != JT_OBJECT) return SIZE_MAX;
    item = p->tokens[object_index].child;
    while (item != SIZE_MAX && item < p->count) {
        size_t value = p->tokens[item].next;
        char key_buffer[64];
        if (value == SIZE_MAX || value >= p->count) return SIZE_MAX;
        if (json_string_copy(p, item, key_buffer, sizeof(key_buffer)) == 0 && strcmp(key_buffer, key) == 0) {
            return value;
        }
        item = p->tokens[value].next;
    }
    return SIZE_MAX;
}

static int
json_get_string(const json_parser *p, size_t object_index, const char *key, char *out, size_t capacity)
{
    size_t token = json_object_get(p, object_index, key);
    if (token == SIZE_MAX || p->tokens[token].type != JT_STRING) return 0;
    return json_string_copy(p, token, out, capacity) == 0 ? 1 : -1;
}

static int64_t
json_get_integer(const json_parser *p, size_t object_index, const char *key)
{
    size_t token = json_object_get(p, object_index, key);
    char number[64];
    char *end;
    long long value;

    if (token == SIZE_MAX || p->tokens[token].type != JT_NUMBER) return 0;
    if (p->tokens[token].end - p->tokens[token].start >= sizeof(number)) return 0;
    memcpy(number, p->source + p->tokens[token].start,
           p->tokens[token].end - p->tokens[token].start);
    number[p->tokens[token].end - p->tokens[token].start] = '\0';
    errno = 0;
    value = strtoll(number, &end, 10);
    if (errno != 0 || *end != '\0') return 0;
    return (int64_t)value;
}

static int
json_get_boolean(const json_parser *p, size_t object_index, const char *key)
{
    size_t token = json_object_get(p, object_index, key);
    if (token == SIZE_MAX) return 0;
    if (p->tokens[token].type == JT_TRUE) return 1;
    if (p->tokens[token].type == JT_NUMBER) return json_get_integer(p, object_index, key) != 0;
    return 0;
}

static size_t
find_station(const weather_result *result, const char *icao)
{
    size_t i;
    for (i = 0; i < result->station_count; ++i) {
        if (strcmp(result->reports[i].icao, icao) == 0) return i;
    }
    return SIZE_MAX;
}

static int
copy_optional_string(const json_parser *p, size_t object_index, const char *key,
                     char *out, size_t capacity)
{
    int rc = json_get_string(p, object_index, key, out, capacity);
    return rc < 0 ? -1 : 0;
}

static int
parse_reports(weather_kind kind, const char *body, size_t body_length, weather_result *result)
{
    json_parser parser;
    size_t root;
    size_t item;
    int any_found = 0;

    if (json_parse_document(body, body_length, &parser, &root) != 0) return -1;

    item = parser.tokens[root].child;
    while (item != SIZE_MAX && item < parser.count) {
        char icao[WEATHER_ICAO_LENGTH + 1] = "";
        char raw[WEATHER_RAW_MAX] = "";
        size_t station_index;
        int raw_rc;

        if (parser.tokens[item].type != JT_OBJECT) {
            free(parser.tokens);
            return -1;
        }
        if (json_get_string(&parser, item, "icaoId", icao, sizeof(icao)) < 0) {
            free(parser.tokens);
            return -1;
        }

        raw_rc = json_get_string(&parser, item,
                                 kind == WEATHER_METAR ? "rawOb" : "rawTAF",
                                 raw, sizeof(raw));
        if (raw_rc < 0) {
            free(parser.tokens);
            return -1;
        }

        station_index = find_station(result, icao);
        if (station_index != SIZE_MAX && raw_rc == 1 && raw[0] != '\0') {
            weather_report candidate;
            weather_report *current = &result->reports[station_index];
            int replace = !current->found;

            memset(&candidate, 0, sizeof(candidate));
            (void)snprintf(candidate.icao, sizeof(candidate.icao), "%s", icao);
            (void)snprintf(candidate.raw, sizeof(candidate.raw), "%s", raw);
            candidate.found = 1;

            if (kind == WEATHER_METAR) {
                candidate.obs_time = json_get_integer(&parser, item, "obsTime");
                if (copy_optional_string(&parser, item, "reportTime",
                                         candidate.report_time, sizeof(candidate.report_time)) != 0) {
                    free(parser.tokens); return -1;
                }
                if (current->found && candidate.obs_time >= current->obs_time) replace = 1;
            } else {
                int comparison;
                if (copy_optional_string(&parser, item, "issueTime",
                                         candidate.issue_time, sizeof(candidate.issue_time)) != 0 ||
                    copy_optional_string(&parser, item, "validTimeFrom",
                                         candidate.valid_from, sizeof(candidate.valid_from)) != 0 ||
                    copy_optional_string(&parser, item, "validTimeTo",
                                         candidate.valid_to, sizeof(candidate.valid_to)) != 0) {
                    free(parser.tokens); return -1;
                }
                candidate.most_recent = json_get_boolean(&parser, item, "mostRecent");
                if (current->found) {
                    if (candidate.most_recent && !current->most_recent) replace = 1;
                    else if (candidate.most_recent == current->most_recent) {
                        comparison = strcmp(candidate.issue_time, current->issue_time);
                        if (comparison > 0) replace = 1;
                    }
                }
            }

            if (replace) *current = candidate;
            any_found = 1;
        }

        item = parser.tokens[item].next;
    }

    free(parser.tokens);
    result->status = any_found ? WEATHER_STATUS_OK : WEATHER_STATUS_NO_DATA;
    return 0;
}

static int
validate_station_list(const char *const *icaos, size_t count, weather_result *result)
{
    size_t i;

    if (icaos == NULL || count == 0 || count > MAX_STATIONS) {
        set_error(result, WEATHER_STATUS_BAD_ARGUMENT,
                  "Invalid station list or station count (1-100 required).");
        return -1;
    }

    for (i = 0; i < count; ++i) {
        size_t j;
        if (!valid_icao(icaos[i])) {
            set_error(result, WEATHER_STATUS_BAD_ARGUMENT,
                      "ICAO identifiers must be four uppercase letters/digits.");
            return -1;
        }
        for (j = 0; j < i; ++j) {
            if (strcmp(icaos[i], icaos[j]) == 0) {
                set_error(result, WEATHER_STATUS_BAD_ARGUMENT,
                          "Duplicate ICAO identifiers are not permitted.");
                return -1;
            }
        }
    }

    return 0;
}

static int
prepare_transfer(weather_transfer *t,
                 weather_kind kind,
                 const char *const *icaos,
                 size_t station_count,
                 weather_result *result,
                 CURL **persistent_slot)
{
    size_t i;
    CURLcode curl_rc;

    memset(t, 0, sizeof(*t));
    t->kind = kind;
    t->result = result;
    t->persistent_slot = persistent_slot;

    if (station_count == 0) {
        if (result != NULL) {
            set_error(result, WEATHER_STATUS_NO_DATA, "No stations requested.");
        }
        return 0;
    }

    result->reports = calloc(station_count, sizeof(*result->reports));
    if (result->reports == NULL) {
        set_error(result, WEATHER_STATUS_MEMORY_ERROR,
                  "Unable to allocate station result array.");
        return -1;
    }
    result->station_count = station_count;
    for (i = 0; i < station_count; ++i) {
        (void)snprintf(result->reports[i].icao, sizeof(result->reports[i].icao),
                       "%s", icaos[i]);
    }

    if (make_url(kind, icaos, station_count, &t->url) != 0) {
        set_error(result, WEATHER_STATUS_MEMORY_ERROR,
                  "Unable to allocate request URL.");
        return -1;
    }

    if (*persistent_slot == NULL) {
        *persistent_slot = curl_easy_init();
        if (*persistent_slot == NULL) {
            set_error(result, WEATHER_STATUS_MEMORY_ERROR,
                      "curl_easy_init() failed.");
            return -1;
        }
    } else {
        curl_easy_reset(*persistent_slot);
    }
    t->curl = *persistent_slot;

    t->headers = curl_slist_append(NULL, "Accept: application/json");
    if (t->headers == NULL) {
        set_error(result, WEATHER_STATUS_MEMORY_ERROR,
                  "Unable to allocate HTTP headers.");
        return -1;
    }

#define SETOPT(option, value) do { \
    curl_rc = curl_easy_setopt(t->curl, option, value); \
    if (curl_rc != CURLE_OK) { \
        set_error(result, WEATHER_STATUS_NETWORK_ERROR, curl_easy_strerror(curl_rc)); \
        return -1; \
    } \
} while (0)

    SETOPT(CURLOPT_URL, t->url);
    SETOPT(CURLOPT_USERAGENT, AWC_USER_AGENT);
    SETOPT(CURLOPT_HTTPHEADER, t->headers);
    SETOPT(CURLOPT_WRITEFUNCTION, receive_data);
    SETOPT(CURLOPT_WRITEDATA, &t->response);
    SETOPT(CURLOPT_ERRORBUFFER, t->curl_error);
    SETOPT(CURLOPT_CONNECTTIMEOUT, 10L);
    SETOPT(CURLOPT_TIMEOUT, 30L);
    SETOPT(CURLOPT_NOSIGNAL, 1L);
    SETOPT(CURLOPT_SSL_VERIFYPEER, 1L);
    SETOPT(CURLOPT_SSL_VERIFYHOST, 2L);
    SETOPT(CURLOPT_FOLLOWLOCATION, 0L);
    SETOPT(CURLOPT_PROTOCOLS_STR, "https");

#undef SETOPT

    t->active = 1;
    return 0;
}

static int
finalise_transfer(weather_transfer *t)
{
    long http_status = 0;

    if (!t->active) {
        return 0;
    }

    (void)curl_easy_getinfo(t->curl, CURLINFO_RESPONSE_CODE, &http_status);
    t->result->http_status = http_status;

    if (t->curl_rc != CURLE_OK) {
        if (t->response.allocation_failed) {
            set_error(t->result, WEATHER_STATUS_MEMORY_ERROR,
                      "Unable to grow HTTP response buffer.");
        } else if (t->response.too_large) {
            set_error(t->result, WEATHER_STATUS_INVALID_JSON,
                      "HTTP response exceeded the 8 MiB safety limit.");
        } else {
            set_error(t->result, WEATHER_STATUS_NETWORK_ERROR,
                      t->curl_error[0] != '\0' ? t->curl_error :
                      curl_easy_strerror(t->curl_rc));
        }
        curl_easy_cleanup(*t->persistent_slot);
        *t->persistent_slot = NULL;
        t->curl = NULL;
        return -1;
    }

    if (http_status == 204) {
        set_error(t->result, WEATHER_STATUS_NO_DATA,
                  "The API returned HTTP 204 (no data).");
        return 0;
    }
    if (http_status < 200 || http_status >= 300) {
        char message[WEATHER_ERROR_MAX];
        (void)snprintf(message, sizeof(message),
                       "NOAA AWC returned HTTP %ld.", http_status);
        set_error(t->result, WEATHER_STATUS_HTTP_ERROR, message);
        return -1;
    }
    if (t->response.data == NULL || t->response.length == 0) {
        set_error(t->result, WEATHER_STATUS_INVALID_JSON,
                  "Successful HTTP response contained no JSON body.");
        return -1;
    }

    if (parse_reports(t->kind, t->response.data, t->response.length, t->result) != 0) {
        set_error(t->result, WEATHER_STATUS_INVALID_JSON,
                  "Unable to parse the NOAA JSON response or a report field exceeded its buffer.");
        return -1;
    }

    return 0;
}

static void
release_transfer_temporaries(weather_transfer *t)
{
    free(t->url);
    t->url = NULL;
    free(t->response.data);
    t->response.data = NULL;
    if (t->headers != NULL) {
        curl_slist_free_all(t->headers);
        t->headers = NULL;
    }
}

int
weather_fetch_both(const char *const *metar_icaos,
                   size_t metar_count,
                   weather_result *metar_result,
                   const char *const *taf_icaos,
                   size_t taf_count,
                   weather_result *taf_result)
{
    weather_transfer transfers[2];
    int active_count = 0;
    int return_code = 0;
    size_t i;

    if (metar_result != NULL) memset(metar_result, 0, sizeof(*metar_result));
    if (taf_result != NULL) memset(taf_result, 0, sizeof(*taf_result));

    if (!curl_initialised) {
        if (metar_result != NULL) {
            set_error(metar_result, WEATHER_STATUS_NOT_INITIALISED,
                      "Call weather_init() before weather_fetch().");
        }
        if (taf_result != NULL) {
            set_error(taf_result, WEATHER_STATUS_NOT_INITIALISED,
                      "Call weather_init() before weather_fetch().");
        }
        return -1;
    }

    if ((metar_count == 0 && taf_count == 0) ||
        (metar_count > 0 && metar_result == NULL) ||
        (taf_count > 0 && taf_result == NULL)) {
        if (metar_result != NULL) {
            set_error(metar_result, WEATHER_STATUS_BAD_ARGUMENT,
                      "Invalid weather_fetch_both arguments.");
        }
        if (taf_result != NULL) {
            set_error(taf_result, WEATHER_STATUS_BAD_ARGUMENT,
                      "Invalid weather_fetch_both arguments.");
        }
        return -1;
    }

    if (metar_count > 0 && validate_station_list(metar_icaos, metar_count, metar_result) != 0) {
        return -1;
    }
    if (taf_count > 0 && validate_station_list(taf_icaos, taf_count, taf_result) != 0) {
        return -1;
    }

    memset(transfers, 0, sizeof(transfers));

    if (prepare_transfer(&transfers[0], WEATHER_METAR,
                         metar_icaos, metar_count, metar_result, &easy_metar) != 0 ||
        prepare_transfer(&transfers[1], WEATHER_TAF,
                         taf_icaos, taf_count, taf_result, &easy_taf) != 0) {
        for (i = 0; i < 2; ++i) {
            release_transfer_temporaries(&transfers[i]);
        }
        return -1;
    }

    for (i = 0; i < 2; ++i) {
        if (transfers[i].active) {
            ++active_count;
        }
    }

    if (active_count == 1) {
        weather_transfer *t = transfers[0].active ? &transfers[0] : &transfers[1];
        t->curl_rc = curl_easy_perform(t->curl);
        t->done_seen = 1;
    } else if (active_count == 2) {
        int still_running = 0;
        CURLMcode mc;

        if (multi_handle == NULL) {
            multi_handle = curl_multi_init();
            if (multi_handle == NULL) {
                set_error(metar_result, WEATHER_STATUS_MEMORY_ERROR,
                          "curl_multi_init() failed.");
                set_error(taf_result, WEATHER_STATUS_MEMORY_ERROR,
                          "curl_multi_init() failed.");
                release_transfer_temporaries(&transfers[0]);
                release_transfer_temporaries(&transfers[1]);
                return -1;
            }
        }

        for (i = 0; i < 2; ++i) {
            mc = curl_multi_add_handle(multi_handle, transfers[i].curl);
            if (mc != CURLM_OK) {
                if (i == 1 && transfers[0].added_to_multi) {
                    (void)curl_multi_remove_handle(multi_handle, transfers[0].curl);
                }
                set_error(metar_result, WEATHER_STATUS_NETWORK_ERROR,
                          curl_multi_strerror(mc));
                set_error(taf_result, WEATHER_STATUS_NETWORK_ERROR,
                          curl_multi_strerror(mc));
                release_transfer_temporaries(&transfers[0]);
                release_transfer_temporaries(&transfers[1]);
                return -1;
            }
            transfers[i].added_to_multi = 1;
        }

        mc = curl_multi_perform(multi_handle, &still_running);
        while (mc == CURLM_OK && still_running > 0) {
            mc = curl_multi_poll(multi_handle, NULL, 0, 1000, NULL);
            if (mc == CURLM_OK) {
                mc = curl_multi_perform(multi_handle, &still_running);
            }
        }

        {
            CURLMsg *msg;
            int msgs_left = 0;
            while ((msg = curl_multi_info_read(multi_handle, &msgs_left)) != NULL) {
                if (msg->msg == CURLMSG_DONE) {
                    for (i = 0; i < 2; ++i) {
                        if (transfers[i].curl == msg->easy_handle) {
                            transfers[i].curl_rc = msg->data.result;
                            transfers[i].done_seen = 1;
                        }
                    }
                }
            }
        }

        for (i = 0; i < 2; ++i) {
            if (transfers[i].added_to_multi) {
                (void)curl_multi_remove_handle(multi_handle, transfers[i].curl);
                transfers[i].added_to_multi = 0;
            }
            if (!transfers[i].done_seen) {
                transfers[i].curl_rc = (mc != CURLM_OK) ? CURLE_RECV_ERROR : CURLE_ABORTED_BY_CALLBACK;
            }
        }
    }

    for (i = 0; i < 2; ++i) {
        if (finalise_transfer(&transfers[i]) != 0) {
            return_code = -1;
        }
        release_transfer_temporaries(&transfers[i]);
    }

    return return_code;
}

int
weather_fetch(weather_kind kind,
              const char *const *icaos,
              size_t station_count,
              weather_result *result)
{
    if (result == NULL) {
        return -1;
    }
    memset(result, 0, sizeof(*result));

    if (!curl_initialised) {
        set_error(result, WEATHER_STATUS_NOT_INITIALISED,
                  "Call weather_init() before weather_fetch().");
        return -1;
    }
    if ((kind != WEATHER_METAR && kind != WEATHER_TAF) ||
        icaos == NULL || station_count == 0) {
        set_error(result, WEATHER_STATUS_BAD_ARGUMENT,
                  "Invalid report type or station count (1-100 required).");
        return -1;
    }

    if (kind == WEATHER_METAR) {
        return weather_fetch_both(icaos, station_count, result, NULL, 0, NULL);
    }
    return weather_fetch_both(NULL, 0, NULL, icaos, station_count, result);
}

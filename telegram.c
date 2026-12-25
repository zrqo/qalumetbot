/*
 * Copyright (c) 2026, Barry Martin
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "telegram.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <limits.h>
#include <errno.h>

#include <curl/curl.h>

#define TELEGRAM_RESPONSE_MAX (8U * 1024U * 1024U)
#define JSON_TOKEN_MAX 100000
#define JSON_DEPTH_MAX 64

#define TELEGRAM_API "https://api.telegram.org/bot"

static char *api_token = NULL;
static int initialised = 0;
static int curl_initialised = 0;
static const volatile sig_atomic_t *stop_flag = NULL;
static CURL *telegram_curl = NULL;

/* ---------------------------------------------------------
 * HTTP response buffer
 * --------------------------------------------------------- */

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
} response_buffer;

static size_t response_callback(
    char *ptr,
    size_t size,
    size_t nmemb,
    void *userdata)
{
    response_buffer *buffer = userdata;

    if (size != 0 && nmemb > SIZE_MAX / size)
        return 0;

    size_t bytes = size * nmemb;

    if (buffer->length > TELEGRAM_RESPONSE_MAX ||
        bytes > TELEGRAM_RESPONSE_MAX - buffer->length)
        return 0;

    size_t required = buffer->length + bytes + 1;

    if (required > buffer->capacity) {
        size_t capacity = buffer->capacity ?
            buffer->capacity : 4096;

        while (capacity < required) {
            if (capacity > TELEGRAM_RESPONSE_MAX / 2) {
                capacity = TELEGRAM_RESPONSE_MAX + 1;
                break;
            }

            capacity *= 2;
        }

        char *new_data = realloc(buffer->data, capacity);

        if (new_data == NULL)
            return 0;

        buffer->data = new_data;
        buffer->capacity = capacity;
    }

    memcpy(buffer->data + buffer->length, ptr, bytes);

    buffer->length += bytes;
    buffer->data[buffer->length] = '\0';

    return bytes;
}

static int progress_callback(
    void *clientp,
    curl_off_t dltotal,
    curl_off_t dlnow,
    curl_off_t ultotal,
    curl_off_t ulnow)
{
    (void)clientp;
    (void)dltotal;
    (void)dlnow;
    (void)ultotal;
    (void)ulnow;

    if (stop_flag != NULL && *stop_flag != 0)
        return 1;

    return 0;
}

/* ---------------------------------------------------------
 * JSON tokenizer
 *
 * Token types:
 * 1 = object
 * 2 = array
 * 3 = string
 * 4 = primitive
 * --------------------------------------------------------- */

typedef struct {
    int type;
    size_t start;
    size_t end;
    int next;
} json_token;

typedef struct {
    const char *json;
    size_t length;
    size_t position;

    json_token *tokens;
    int count;
    int capacity;
    int depth;
} json_parser;

static void json_skip_whitespace(json_parser *p)
{
    while (p->position < p->length) {
        char c = p->json[p->position];

        if (c != ' ' && c != '\t' &&
            c != '\n' && c != '\r')
            break;

        p->position++;
    }
}

static int json_add_token(
    json_parser *p,
    int type,
    size_t start)
{
    if (p->count >= p->capacity)
        return -1;

    int index = p->count++;

    p->tokens[index].type = type;
    p->tokens[index].start = start;
    p->tokens[index].end = 0;
    p->tokens[index].next = 0;

    return index;
}

static int json_parse_value(json_parser *p);

static int json_parse_string(json_parser *p)
{
    if (p->position >= p->length ||
        p->json[p->position] != '"')
        return -1;

    p->position++;

    size_t start = p->position;

    int index = json_add_token(p, 3, start);

    if (index < 0)
        return -1;

    while (p->position < p->length) {
        unsigned char c =
            (unsigned char)p->json[p->position];

        if (c == '"') {
            p->tokens[index].end = p->position;
            p->position++;
            p->tokens[index].next = p->count;

            return index;
        }

        if (c < 0x20)
            return -1;

        if (c == '\\') {
            p->position++;

            if (p->position >= p->length)
                return -1;

            char escaped = p->json[p->position];

            if (escaped == 'u') {
                if (p->length - p->position < 5)
                    return -1;

                for (int i = 1; i <= 4; i++) {
                    char h = p->json[p->position + i];

                    if (!((h >= '0' && h <= '9') ||
                          (h >= 'a' && h <= 'f') ||
                          (h >= 'A' && h <= 'F')))
                        return -1;
                }

                p->position += 5;
                continue;
            }

            if (escaped != '"' && escaped != '\\' &&
                escaped != '/' && escaped != 'b' &&
                escaped != 'f' && escaped != 'n' &&
                escaped != 'r' && escaped != 't')
                return -1;
        }

        p->position++;
    }

    return -1;
}

/* ---------------------------------------------------------
 * JSON primitive validation
 * --------------------------------------------------------- */

static int json_is_digit(char c)
{
    return c >= '0' && c <= '9';
}

static int json_validate_number(
    const char *s,
    size_t length)
{
    size_t i = 0;

    if (i < length && s[i] == '-')
        i++;

    if (i >= length)
        return 0;

    if (s[i] == '0') {
        i++;

        if (i < length && json_is_digit(s[i]))
            return 0;
    } else {
        if (s[i] < '1' || s[i] > '9')
            return 0;

        while (i < length && json_is_digit(s[i]))
            i++;
    }

    if (i < length && s[i] == '.') {
        i++;

        if (i >= length || !json_is_digit(s[i]))
            return 0;

        while (i < length && json_is_digit(s[i]))
            i++;
    }

    if (i < length && (s[i] == 'e' || s[i] == 'E')) {
        i++;

        if (i < length && (s[i] == '+' || s[i] == '-'))
            i++;

        if (i >= length || !json_is_digit(s[i]))
            return 0;

        while (i < length && json_is_digit(s[i]))
            i++;
    }

    return i == length;
}

static int json_validate_primitive(
    const char *s,
    size_t length)
{
    if (length == 4 && memcmp(s, "true", 4) == 0)
        return 1;

    if (length == 5 && memcmp(s, "false", 5) == 0)
        return 1;

    if (length == 4 && memcmp(s, "null", 4) == 0)
        return 1;

    return json_validate_number(s, length);
}

/* ---------------------------------------------------------
 * JSON container parser
 * --------------------------------------------------------- */

static int json_parse_container(
    json_parser *p,
    int type)
{
    char closing = (type == 1) ? '}' : ']';

    if (++p->depth > JSON_DEPTH_MAX) {
        p->depth--;
        return -1;
    }

    size_t start = p->position;

    int index = json_add_token(p, type, start);

    if (index < 0) {
        p->depth--;
        return -1;
    }

    p->position++;

    json_skip_whitespace(p);

    if (p->position < p->length &&
        p->json[p->position] == closing) {

        p->position++;

        p->tokens[index].end = p->position;
        p->tokens[index].next = p->count;

        p->depth--;
        return index;
    }

    while (p->position < p->length) {

        json_skip_whitespace(p);

        if (type == 1) {
            if (json_parse_string(p) < 0) {
                p->depth--;
                return -1;
            }

            json_skip_whitespace(p);

            if (p->position >= p->length ||
                p->json[p->position] != ':') {
                p->depth--;
                return -1;
            }

            p->position++;

            json_skip_whitespace(p);
        }

        if (json_parse_value(p) < 0) {
            p->depth--;
            return -1;
        }

        json_skip_whitespace(p);

        if (p->position >= p->length) {
            p->depth--;
            return -1;
        }

        char c = p->json[p->position];

        if (c == closing) {
            p->position++;

            p->tokens[index].end = p->position;
            p->tokens[index].next = p->count;

            p->depth--;
            return index;
        }

        if (c != ',') {
            p->depth--;
            return -1;
        }

        p->position++;
    }

    p->depth--;
    return -1;
}

/* ---------------------------------------------------------
 * JSON value parser
 * --------------------------------------------------------- */

static int json_parse_value(json_parser *p)
{
    json_skip_whitespace(p);

    if (p->position >= p->length)
        return -1;

    char c = p->json[p->position];

    if (c == '{')
        return json_parse_container(p, 1);

    if (c == '[')
        return json_parse_container(p, 2);

    if (c == '"')
        return json_parse_string(p);

    size_t start = p->position;

    while (p->position < p->length) {
        c = p->json[p->position];

        if (c == ',' || c == '}' || c == ']' ||
            c == ' ' || c == '\t' ||
            c == '\n' || c == '\r')
            break;

        p->position++;
    }

    size_t length = p->position - start;

    if (length == 0 ||
        !json_validate_primitive(
            p->json + start, length))
        return -1;

    int index = json_add_token(p, 4, start);

    if (index < 0)
        return -1;

    p->tokens[index].end = p->position;
    p->tokens[index].next = p->count;

    return index;
}

/* ---------------------------------------------------------
 * JSON document parser
 * --------------------------------------------------------- */

static int json_parse(
    const char *json,
    json_token **tokens_out,
    int *count_out)
{
    if (json == NULL ||
        tokens_out == NULL ||
        count_out == NULL)
        return -1;

    *tokens_out = NULL;
    *count_out = 0;

    size_t length = strlen(json);

    if (length == 0 ||
        length > TELEGRAM_RESPONSE_MAX)
        return -1;

    json_token *tokens = calloc(
        JSON_TOKEN_MAX, sizeof(*tokens));

    if (tokens == NULL)
        return -1;

    json_parser parser = {
        .json = json,
        .length = length,
        .position = 0,
        .tokens = tokens,
        .count = 0,
        .capacity = JSON_TOKEN_MAX,
        .depth = 0
    };

    int root = json_parse_value(&parser);

    json_skip_whitespace(&parser);

    if (root != 0 ||
        parser.position != parser.length) {
        free(tokens);
        return -1;
    }

    *tokens_out = tokens;
    *count_out = parser.count;

    return 0;
}

/* ---------------------------------------------------------
 * JSON access helpers
 * --------------------------------------------------------- */

static int json_string_equals(
    const char *json,
    const json_token *token,
    const char *value)
{
    if (token->type != 3)
        return 0;

    size_t length = token->end - token->start;

    return strlen(value) == length &&
           memcmp(json + token->start, value, length) == 0;
}

static int json_object_get(
    const char *json,
    const json_token *tokens,
    int object,
    const char *key)
{
    if (object < 0 ||
        tokens[object].type != 1)
        return -1;

    int p = object + 1;

    while (p < tokens[object].next) {
        int value = p + 1;

        if (value >= tokens[object].next)
            return -1;

        if (json_string_equals(json, &tokens[p], key))
            return value;

        p = tokens[value].next;
    }

    return -1;
}

/* ---------------------------------------------------------
 * JSON integer extraction
 * --------------------------------------------------------- */

static int json_get_int64(
    const char *json,
    const json_token *token,
    int64_t *value)
{
    if (token == NULL || value == NULL)
        return -1;

    if (token->type != 4 && token->type != 3)
        return -1;

    size_t length = token->end - token->start;

    if (length == 0 || length >= 64)
        return -1;

    char buffer[64];

    memcpy(buffer, json + token->start, length);
    buffer[length] = '\0';

    errno = 0;

    char *end = NULL;

    long long number = strtoll(buffer, &end, 10);

    if (errno == ERANGE ||
        end == buffer ||
        *end != '\0')
        return -1;

    *value = (int64_t)number;

    return 0;
}

/* ---------------------------------------------------------
 * Unicode decoding helpers
 * --------------------------------------------------------- */

static int json_hex_value(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';

    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;

    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;

    return -1;
}

static int json_read_u16(
    const char *json,
    size_t position,
    size_t end,
    uint32_t *value)
{
    if (end - position < 4)
        return -1;

    uint32_t result = 0;

    for (int i = 0; i < 4; i++) {
        int digit = json_hex_value(json[position + i]);

        if (digit < 0)
            return -1;

        result = (result << 4) | (uint32_t)digit;
    }

    *value = result;

    return 0;
}

static size_t json_utf8_encode(
    uint32_t codepoint,
    char *output)
{
    if (codepoint <= 0x7F) {
        output[0] = (char)codepoint;
        return 1;
    }

    if (codepoint <= 0x7FF) {
        output[0] = (char)(0xC0 | (codepoint >> 6));
        output[1] = (char)(0x80 | (codepoint & 0x3F));
        return 2;
    }

    if (codepoint <= 0xFFFF) {
        output[0] = (char)(0xE0 | (codepoint >> 12));
        output[1] = (char)(0x80 | ((codepoint >> 6) & 0x3F));
        output[2] = (char)(0x80 | (codepoint & 0x3F));
        return 3;
    }

    output[0] = (char)(0xF0 | (codepoint >> 18));
    output[1] = (char)(0x80 | ((codepoint >> 12) & 0x3F));
    output[2] = (char)(0x80 | ((codepoint >> 6) & 0x3F));
    output[3] = (char)(0x80 | (codepoint & 0x3F));

    return 4;
}

/* ---------------------------------------------------------
 * JSON string extraction
 * --------------------------------------------------------- */

static int json_get_string(
    const char *json,
    const json_token *token,
    char **output)
{
    if (json == NULL ||
        token == NULL ||
        output == NULL ||
        token->type != 3)
        return -1;

    *output = NULL;

    size_t length = token->end - token->start;

    char *result = malloc(length + 1);

    if (result == NULL)
        return -1;

    size_t out = 0;

    for (size_t i = token->start; i < token->end; i++) {

        unsigned char c = (unsigned char)json[i];

        if (c != '\\') {
            result[out++] = (char)c;
            continue;
        }

        i++;

        if (i >= token->end) {
            free(result);
            return -1;
        }

        c = (unsigned char)json[i];

        switch (c) {
        case '"':
            result[out++] = '"';
            break;

        case '\\':
            result[out++] = '\\';
            break;

        case '/':
            result[out++] = '/';
            break;

        case 'b':
            result[out++] = '\b';
            break;

        case 'f':
            result[out++] = '\f';
            break;

        case 'n':
            result[out++] = '\n';
            break;

        case 'r':
            result[out++] = '\r';
            break;

        case 't':
            result[out++] = '\t';
            break;

        case 'u': {
            uint32_t codepoint;

            if (json_read_u16(
                    json, i + 1,
                    token->end, &codepoint) != 0) {
                free(result);
                return -1;
            }

            i += 4;

            if (codepoint >= 0xD800 &&
                codepoint <= 0xDBFF) {

                if (i + 6 >= token->end ||
                    json[i + 1] != '\\' ||
                    json[i + 2] != 'u') {
                    free(result);
                    return -1;
                }

                uint32_t low;

                if (json_read_u16(
                        json, i + 3,
                        token->end, &low) != 0 ||
                    low < 0xDC00 ||
                    low > 0xDFFF) {
                    free(result);
                    return -1;
                }

                codepoint =
                    0x10000 +
                    ((codepoint - 0xD800) << 10) +
                    (low - 0xDC00);

                i += 6;
            } else if (codepoint >= 0xDC00 &&
                       codepoint <= 0xDFFF) {
                free(result);
                return -1;
            }

            out += json_utf8_encode(
                codepoint, result + out);

            break;
        }

        default:
            free(result);
            return -1;
        }
    }

    result[out] = '\0';

    *output = result;

    return 0;
}

/* ---------------------------------------------------------
 * JSON request escaping
 * --------------------------------------------------------- */

static char *json_escape(const char *input)
{
    if (input == NULL)
        return NULL;

    size_t length = strlen(input);

    if (length > (SIZE_MAX - 1) / 6)
        return NULL;

    char *output = malloc(length * 6 + 1);

    if (output == NULL)
        return NULL;

    size_t pos = 0;

    static const char hex[] = "0123456789abcdef";

    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char)input[i];

        switch (c) {
        case '"':
            output[pos++] = '\\';
            output[pos++] = '"';
            break;

        case '\\':
            output[pos++] = '\\';
            output[pos++] = '\\';
            break;

        case '\b':
            output[pos++] = '\\';
            output[pos++] = 'b';
            break;

        case '\f':
            output[pos++] = '\\';
            output[pos++] = 'f';
            break;

        case '\n':
            output[pos++] = '\\';
            output[pos++] = 'n';
            break;

        case '\r':
            output[pos++] = '\\';
            output[pos++] = 'r';
            break;

        case '\t':
            output[pos++] = '\\';
            output[pos++] = 't';
            break;

        default:
            if (c < 0x20) {
                output[pos++] = '\\';
                output[pos++] = 'u';
                output[pos++] = '0';
                output[pos++] = '0';
                output[pos++] = hex[c >> 4];
                output[pos++] = hex[c & 15];
            } else {
                output[pos++] = (char)c;
            }
        }
    }

    output[pos] = '\0';

    return output;
}

/* ---------------------------------------------------------
 * HTTP request
 * --------------------------------------------------------- */

static int telegram_request(
    const char *method,
    const char *body,
    int timeout,
    response_buffer *response)
{
    if (!initialised ||
        method == NULL ||
        body == NULL ||
        response == NULL ||
        timeout < 1)
        return -1;

    if (telegram_curl == NULL) {
        telegram_curl = curl_easy_init();
        if (telegram_curl == NULL)
            return -1;
    } else {
        curl_easy_reset(telegram_curl);
    }

    CURL *curl = telegram_curl;

    char url[1024];

    int n = snprintf(
        url, sizeof(url),
        "%s%s/%s",
        TELEGRAM_API,
        api_token,
        method);

    if (n < 0 || (size_t)n >= sizeof(url))
        return -1;

    struct curl_slist *headers = NULL;

    headers = curl_slist_append(
        headers, "Content-Type: application/json");

    if (headers == NULL)
        return -1;

    CURLcode rc;

#define CURL_SETOPT(option, value) \
    do { \
        rc = curl_easy_setopt(curl, option, value); \
        if (rc != CURLE_OK) \
            goto request_error; \
    } while (0)

    CURL_SETOPT(CURLOPT_URL, url);
    CURL_SETOPT(CURLOPT_HTTPHEADER, headers);
    CURL_SETOPT(CURLOPT_POST, 1L);
    CURL_SETOPT(CURLOPT_POSTFIELDS, body);
    CURL_SETOPT(CURLOPT_POSTFIELDSIZE,
                (long)strlen(body));

    CURL_SETOPT(CURLOPT_WRITEFUNCTION, response_callback);
    CURL_SETOPT(CURLOPT_WRITEDATA, response);

    CURL_SETOPT(CURLOPT_CONNECTTIMEOUT, 15L);
    CURL_SETOPT(CURLOPT_TIMEOUT, (long)timeout);

    CURL_SETOPT(CURLOPT_NOSIGNAL, 1L);
    CURL_SETOPT(CURLOPT_FOLLOWLOCATION, 0L);
    CURL_SETOPT(CURLOPT_SSL_VERIFYPEER, 1L);
    CURL_SETOPT(CURLOPT_SSL_VERIFYHOST, 2L);
    CURL_SETOPT(CURLOPT_PROTOCOLS_STR, "https");

    if (stop_flag != NULL) {
        CURL_SETOPT(CURLOPT_NOPROGRESS, 0L);
        CURL_SETOPT(CURLOPT_XFERINFOFUNCTION, progress_callback);
    }

    rc = curl_easy_perform(curl);

    long http_status = 0;

    if (rc == CURLE_OK)
        curl_easy_getinfo(
            curl, CURLINFO_RESPONSE_CODE, &http_status);

    if (rc != CURLE_OK || http_status != 200) {
        if (!(stop_flag != NULL && *stop_flag != 0 &&
              rc == CURLE_ABORTED_BY_CALLBACK)) {
            fprintf(stderr,
                    "Telegram HTTP request failed: %s (HTTP %ld)\n",
                    curl_easy_strerror(rc),
                    http_status);
        }

        curl_slist_free_all(headers);
        if (rc != CURLE_OK) {
            curl_easy_cleanup(telegram_curl);
            telegram_curl = NULL;
        }

        return -1;
    }

    curl_slist_free_all(headers);

#undef CURL_SETOPT

    return 0;

request_error:

    fprintf(stderr,
            "Telegram curl configuration failed: %s\n",
            curl_easy_strerror(rc));

    curl_slist_free_all(headers);
    curl_easy_cleanup(telegram_curl);
    telegram_curl = NULL;

#undef CURL_SETOPT

    return -1;
}

/* ---------------------------------------------------------
 * Telegram response validation
 * --------------------------------------------------------- */

static int telegram_response_ok(
    const char *json,
    json_token *tokens,
    int count)
{
    if (json == NULL ||
        tokens == NULL ||
        count < 1 ||
        tokens[0].type != 1)
        return 0;

    int ok = json_object_get(
        json, tokens, 0, "ok");

    return ok >= 0 &&
           tokens[ok].type == 4 &&
           tokens[ok].end - tokens[ok].start == 4 &&
           memcmp(
               json + tokens[ok].start,
               "true", 4) == 0;
}

/* ---------------------------------------------------------
 * Parse Telegram response
 * --------------------------------------------------------- */

static int telegram_parse_response(
    response_buffer *response,
    json_token **tokens,
    int *count)
{
    if (response == NULL ||
        response->data == NULL ||
        response->length == 0)
        return -1;

    if (json_parse(
            response->data, tokens, count) != 0)
        return -1;

    if (!telegram_response_ok(
            response->data, *tokens, *count)) {
        int error_code = json_object_get(
            response->data, *tokens, 0,
            "error_code");

        if (error_code >= 0) {
            int64_t code;

            if (json_get_int64(
                    response->data,
                    &(*tokens)[error_code],
                    &code) == 0) {
                fprintf(stderr,
                        "Telegram API error: %lld\n",
                        (long long)code);
            }
        }

        free(*tokens);
        *tokens = NULL;
        *count = 0;

        return -1;
    }

    return 0;
}

/* ---------------------------------------------------------
 * Public interface: initialisation
 * --------------------------------------------------------- */

int telegram_init(const char *token)
{
    if (token == NULL || token[0] == '\0')
        return -1;

    if (initialised)
        return -1;

    if (strchr(token, '/') != NULL ||
        strchr(token, '\r') != NULL ||
        strchr(token, '\n') != NULL)
        return -1;

    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
        return -1;

    curl_initialised = 1;

    size_t len = strlen(token);
    api_token = malloc(len + 1);

    if (api_token == NULL) {
        curl_global_cleanup();
        curl_initialised = 0;
        return -1;
    }

    memcpy(api_token, token, len + 1);
    initialised = 1;

    return 0;
}

void telegram_set_stop_flag(const volatile sig_atomic_t *flag)
{
    stop_flag = flag;
}

/* ---------------------------------------------------------
 * Public interface: getMe
 * --------------------------------------------------------- */

int telegram_get_me(telegram_bot *bot)
{
    if (!initialised || bot == NULL)
        return -1;

    memset(bot, 0, sizeof(*bot));

    response_buffer response = {0};

    if (telegram_request(
            "getMe", "{}", 30, &response) != 0) {
        free(response.data);
        return -1;
    }

    json_token *tokens = NULL;
    int count = 0;

    if (telegram_parse_response(
            &response, &tokens, &count) != 0) {
        free(response.data);
        return -1;
    }

    int result = json_object_get(
        response.data, tokens, 0, "result");

    if (result < 0 ||
        tokens[result].type != 1)
        goto bot_error;

    int id = json_object_get(
        response.data, tokens, result, "id");

    if (id < 0 ||
        json_get_int64(
            response.data, &tokens[id],
            &bot->id) != 0)
        goto bot_error;

    int first_name = json_object_get(
        response.data, tokens, result, "first_name");

    if (first_name >= 0 &&
        json_get_string(
            response.data, &tokens[first_name],
            &bot->first_name) != 0)
        goto bot_error;

    int username = json_object_get(
        response.data, tokens, result, "username");

    if (username >= 0 &&
        json_get_string(
            response.data, &tokens[username],
            &bot->username) != 0)
        goto bot_error;

    free(tokens);
    free(response.data);

    return 0;

bot_error:

    free(bot->first_name);
    free(bot->username);

    memset(bot, 0, sizeof(*bot));

    free(tokens);
    free(response.data);

    return -1;
}

/* ---------------------------------------------------------
 * Public interface: free bot information
 * --------------------------------------------------------- */

void telegram_bot_free(telegram_bot *bot)
{
    if (bot == NULL)
        return;

    free(bot->first_name);
    free(bot->username);

    memset(bot, 0, sizeof(*bot));
}

/* ---------------------------------------------------------
 * Public interface: getUpdates
 * --------------------------------------------------------- */

int telegram_get_updates(
    int64_t offset,
    int timeout,
    telegram_update **updates,
    size_t *count)
{
    if (!initialised ||
        updates == NULL ||
        count == NULL)
        return -1;

    *updates = NULL;
    *count = 0;

    if (offset < 0 ||
        timeout < 1 ||
        timeout > 50)
        return -1;

    char body[256];

    int n = snprintf(
        body, sizeof(body),
        "{\"offset\":%lld,\"timeout\":%d,"
        "\"allowed_updates\":[\"message\"]}",
        (long long)offset,
        timeout);

    if (n < 0 || (size_t)n >= sizeof(body))
        return -1;

    response_buffer response = {0};

    if (telegram_request(
            "getUpdates",
            body,
            timeout + 15,
            &response) != 0) {
        free(response.data);
        return -1;
    }

    json_token *tokens = NULL;
    int token_count = 0;

    if (telegram_parse_response(
            &response, &tokens, &token_count) != 0) {
        free(response.data);
        return -1;
    }

    int result_array = json_object_get(
        response.data, tokens, 0, "result");

    if (result_array < 0 ||
        tokens[result_array].type != 2) {
        free(tokens);
        free(response.data);
        return -1;
    }

    size_t maximum = 0;

    for (int p = result_array + 1;
         p < tokens[result_array].next;
         p = tokens[p].next)
        maximum++;

    telegram_update *list = calloc(
        maximum ? maximum : 1,
        sizeof(*list));

    if (list == NULL) {
        free(tokens);
        free(response.data);
        return -1;
    }

    size_t used = 0;

    for (int p = result_array + 1;
         p < tokens[result_array].next;
         p = tokens[p].next) {

        if (tokens[p].type != 1)
            continue;

        int update_id = json_object_get(
            response.data, tokens, p, "update_id");

        if (update_id < 0)
            continue;

        int64_t id_value;

        if (json_get_int64(
                response.data,
                &tokens[update_id],
                &id_value) != 0)
            continue;

        telegram_update item = {
            .update_id = id_value,
            .chat_id = 0,
            .text = NULL
        };

        int message = json_object_get(
            response.data, tokens, p, "message");

        if (message >= 0 &&
            tokens[message].type == 1) {

            int chat = json_object_get(
                response.data, tokens,
                message, "chat");

            if (chat >= 0 &&
                tokens[chat].type == 1) {

                int chat_id = json_object_get(
                    response.data, tokens,
                    chat, "id");

                if (chat_id >= 0)
                    (void)json_get_int64(
                        response.data,
                        &tokens[chat_id],
                        &item.chat_id);
            }

            int text_token = json_object_get(
                response.data, tokens,
                message, "text");

            if (text_token >= 0 &&
                tokens[text_token].type == 3) {

                (void)json_get_string(
                    response.data,
                    &tokens[text_token],
                    &item.text);
            }
        }

        list[used++] = item;
    }

    free(tokens);
    free(response.data);

    *updates = list;
    *count = used;

    return 0;
}

/* ---------------------------------------------------------
 * Public interface: sendMessage
 * --------------------------------------------------------- */

static int telegram_send_internal(
    int64_t chat_id,
    const char *text,
    const char *parse_mode)
{
    if (!initialised ||
        text == NULL ||
        chat_id == 0)
        return -1;

    if (strlen(text) > TELEGRAM_TEXT_MAX)
        return -1;

    char *escaped = json_escape(text);

    if (escaped == NULL)
        return -1;

    size_t body_size = strlen(escaped) + 192;

    char *body = malloc(body_size);

    if (body == NULL) {
        free(escaped);
        return -1;
    }

    int n;

    if (parse_mode != NULL) {
        n = snprintf(
            body, body_size,
            "{\"chat_id\":%lld,\"text\":\"%s\",\"parse_mode\":\"%s\"}",
            (long long)chat_id,
            escaped,
            parse_mode);
    } else {
        n = snprintf(
            body, body_size,
            "{\"chat_id\":%lld,\"text\":\"%s\"}",
            (long long)chat_id,
            escaped);
    }

    free(escaped);

    if (n < 0 || (size_t)n >= body_size) {
        free(body);
        return -1;
    }

    response_buffer response = {0};

    int rc = telegram_request(
        "sendMessage",
        body,
        30,
        &response);

    free(body);

    if (rc != 0) {
        free(response.data);
        return -1;
    }

    json_token *tokens = NULL;
    int token_count = 0;

    rc = telegram_parse_response(
        &response, &tokens, &token_count);

    free(tokens);
    free(response.data);

    return rc;
}

int telegram_send_message(
    int64_t chat_id,
    const char *text)
{
    return telegram_send_internal(chat_id, text, NULL);
}

int telegram_send_html(
    int64_t chat_id,
    const char *html)
{
    return telegram_send_internal(chat_id, html, "HTML");
}

/* ---------------------------------------------------------
 * Public interface: free updates
 * --------------------------------------------------------- */

void telegram_updates_free(
    telegram_update *updates,
    size_t count)
{
    if (updates == NULL)
        return;

    for (size_t i = 0; i < count; i++)
        free(updates[i].text);

    free(updates);
}

/* ---------------------------------------------------------
 * Public interface: cleanup
 * --------------------------------------------------------- */

void telegram_cleanup(void)
{
    if (!initialised)
        return;

    if (telegram_curl != NULL) {
        curl_easy_cleanup(telegram_curl);
        telegram_curl = NULL;
    }

    free(api_token);
    api_token = NULL;

    initialised = 0;

    if (curl_initialised) {
        curl_global_cleanup();
        curl_initialised = 0;
    }
}

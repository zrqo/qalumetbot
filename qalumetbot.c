/*
 * Copyright (c) 2026, Barry Martin
 * SPDX-License-Identifier: BSD-2-Clause
 */

#define _POSIX_C_SOURCE 200809L

#include "near_weather.h"
#include "station_catalogue.h"
#include "telegram.h"
#include "weather_cache.h"
#include "weather_fetch_module/weather_fetch.h"

#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_CATALOGUE_PATH "/usr/local/etc/telegrambot/qalumet/stations.enriched.bin"
#define DEFAULT_TOKEN_PATH     "/usr/local/etc/telegrambot/qalumet/bot.token"
#define DEFAULT_POLL_TIMEOUT   30
#define CACHE_REFRESH_SEC      60

static volatile sig_atomic_t stop_requested = 0;

static void handle_signal(int sig)
{
    (void)sig;
    stop_requested = 1;
}

static int install_signal_handlers(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);

    if (sigaction(SIGINT, &sa, NULL) != 0)
        return -1;
    if (sigaction(SIGTERM, &sa, NULL) != 0)
        return -1;

    sa.sa_handler = SIG_IGN;
    if (sigaction(SIGPIPE, &sa, NULL) != 0)
        return -1;

    return 0;
}

static int ascii_strcasecmp(const char *a, const char *b)
{
    while (*a != '\0' && *b != '\0') {
        int ca = tolower((unsigned char)*a);
        int cb = tolower((unsigned char)*b);
        if (ca != cb)
            return ca - cb;
        a++;
        b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

static double elapsed_ms(const struct timespec *a, const struct timespec *b)
{
    return ((double)(b->tv_sec - a->tv_sec) * 1000.0) +
           ((double)(b->tv_nsec - a->tv_nsec) / 1e6);
}

static int read_token_file(const char *path, char *out, size_t out_size)
{
    FILE *fp = fopen(path, "r");
    if (fp == NULL) {
        fprintf(stderr, "Cannot open token file %s: %s\n",
                path, strerror(errno));
        return -1;
    }

    if (fgets(out, (int)out_size, fp) == NULL) {
        fprintf(stderr, "Token file %s is empty or unreadable\n", path);
        fclose(fp);
        return -1;
    }

    fclose(fp);

    size_t len = strlen(out);
    while (len > 0 && isspace((unsigned char)out[len - 1])) {
        out[--len] = '\0';
    }

    if (len == 0) {
        fprintf(stderr, "Token file %s contains no token\n", path);
        return -1;
    }

    return 0;
}

static int send_html_chunk(const char *chunk, void *userdata)
{
    int64_t chat_id = *(const int64_t *)userdata;
    return telegram_send_html(chat_id, chunk);
}

static void send_help(int64_t chat_id)
{
    static const char help_html[] =
        "<b>qalumetbot</b> — Aviation weather (METAR &amp; TAF)\n"
        "\n"
        "Commands:\n"
        "<code>/near ICAO</code> — latest METAR and TAF for the requested "
        "airport and up to 10 reporting stations within 200 NM.\n"
        "<code>/help</code> — show this message.\n"
        "\n"
        "Example:\n"
        "<code>/near FACT</code>";

    (void)telegram_send_html(chat_id, help_html);
}

static void handle_text_message(
    const station_catalogue *catalogue,
    weather_cache *cache,
    const char *bot_username,
    int64_t chat_id,
    const char *text)
{
    const char *p = text;

    while (*p != '\0' && isspace((unsigned char)*p))
        p++;

    if (*p != '/')
        return;

    char cmd[32];
    size_t cmd_len = 0;

    while (*p != '\0' && !isspace((unsigned char)*p) && *p != '@') {
        if (cmd_len + 1 >= sizeof(cmd))
            return;
        cmd[cmd_len++] = *p++;
    }
    cmd[cmd_len] = '\0';

    if (*p == '@') {
        p++;
        char mention[64];
        size_t mention_len = 0;

        while (*p != '\0' && !isspace((unsigned char)*p)) {
            if (mention_len + 1 >= sizeof(mention))
                return;
            mention[mention_len++] = *p++;
        }
        mention[mention_len] = '\0';

        if (bot_username != NULL && bot_username[0] != '\0' &&
            ascii_strcasecmp(mention, bot_username) != 0) {
            return;
        }
    }

    while (*p != '\0' && isspace((unsigned char)*p))
        p++;

    char arg[32];
    size_t arg_len = 0;

    while (*p != '\0' && !isspace((unsigned char)*p)) {
        if (arg_len + 1 >= sizeof(arg)) {
            arg_len = sizeof(arg) - 1;
            break;
        }
        arg[arg_len++] = *p++;
    }
    arg[arg_len] = '\0';

    while (*p != '\0' && isspace((unsigned char)*p))
        p++;

    int has_extra = (*p != '\0');

    if (ascii_strcasecmp(cmd, "/start") == 0 ||
        ascii_strcasecmp(cmd, "/help") == 0) {
        send_help(chat_id);
        return;
    }

    if (ascii_strcasecmp(cmd, "/near") != 0)
        return;

    char icao[5];
    if (has_extra || near_weather_normalise_icao(arg, icao) != 0) {
        (void)telegram_send_html(
            chat_id,
            "Usage: <code>/near ICAO</code> (e.g. <code>/near FACT</code>)");
        return;
    }

    struct timespec t0, t1, t2;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    (void)weather_cache_refresh(cache, 0);

    near_weather_result result;
    int rc;
    int used_cache = weather_cache_ready(cache);

    if (used_cache) {
        rc = near_weather_lookup_cached(catalogue, cache, icao, &result);
    } else {
        rc = near_weather_lookup(catalogue, icao, &result);
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);

    if (rc != 0) {
        fprintf(stderr, "Weather lookup failed for %s: %s\n",
                icao, result.error);
        (void)telegram_send_html(
            chat_id,
            "Unable to retrieve weather data right now. Please try again later.");
        return;
    }

    if (result.status == NEAR_WEATHER_NOT_FOUND) {
        char msg[160];
        snprintf(msg, sizeof(msg),
                 "Station <b>%s</b> was not found in the catalogue.",
                 icao);
        (void)telegram_send_html(chat_id, msg);
        return;
    }

    if (near_weather_format_telegram_html(
            &result, 0, send_html_chunk, &chat_id) != 0) {
        fprintf(stderr, "Failed sending Telegram response to chat %lld\n",
                (long long)chat_id);
    }

    clock_gettime(CLOCK_MONOTONIC, &t2);
    fprintf(stderr, "[timing] /near %s (%s): lookup=%.1fms send=%.1fms\n",
            icao, used_cache ? "cache" : "live",
            elapsed_ms(&t0, &t1), elapsed_ms(&t1, &t2));
}

static void usage(const char *prog)
{
    fprintf(stderr,
            "Usage: %s [-c catalogue.bin] [-t token_file] [-p poll_timeout]\n",
            prog);
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IOLBF, 0);

    const char *catalogue_path = getenv("QALUMET_CATALOGUE");
    if (catalogue_path == NULL || catalogue_path[0] == '\0')
        catalogue_path = DEFAULT_CATALOGUE_PATH;

    const char *token_path = getenv("QALUMET_TOKEN_FILE");
    int token_path_explicit = (token_path != NULL && token_path[0] != '\0');
    if (!token_path_explicit)
        token_path = DEFAULT_TOKEN_PATH;

    int poll_timeout = DEFAULT_POLL_TIMEOUT;

    int opt;
    while ((opt = getopt(argc, argv, "c:t:p:h")) != -1) {
        switch (opt) {
        case 'c':
            catalogue_path = optarg;
            break;
        case 't':
            token_path = optarg;
            token_path_explicit = 1;
            break;
        case 'p': {
            char *end = NULL;
            errno = 0;
            long v = strtol(optarg, &end, 10);
            if (errno != 0 || *optarg == '\0' || *end != '\0' ||
                v < 1 || v > 50) {
                fprintf(stderr, "Poll timeout must be 1..50 seconds.\n");
                return EXIT_FAILURE;
            }
            poll_timeout = (int)v;
            break;
        }
        case 'h':
            usage(argv[0]);
            return EXIT_SUCCESS;
        default:
            usage(argv[0]);
            return EXIT_FAILURE;
        }
    }

    if (optind != argc) {
        usage(argv[0]);
        return EXIT_FAILURE;
    }

    char token[256] = {0};
    const char *env_token = getenv("QALUMET_BOT_TOKEN");
    if (!token_path_explicit && env_token != NULL && env_token[0] != '\0') {
        if (strlen(env_token) >= sizeof(token)) {
            fprintf(stderr, "QALUMET_BOT_TOKEN is too long.\n");
            return EXIT_FAILURE;
        }
        snprintf(token, sizeof(token), "%s", env_token);
    } else if (read_token_file(token_path, token, sizeof(token)) != 0) {
        return EXIT_FAILURE;
    }

    if (install_signal_handlers() != 0) {
        fprintf(stderr, "Failed to install signal handlers.\n");
        return EXIT_FAILURE;
    }

    station_catalogue catalogue = {0};
    char error[256] = {0};

    if (station_catalogue_load(
            &catalogue, catalogue_path, error, sizeof(error)) != 0) {
        fprintf(stderr, "Catalogue error: %s\n", error);
        return EXIT_FAILURE;
    }

    int weather_ready = 0;
    int telegram_ready = 0;
    telegram_bot bot = {0};
    weather_cache cache;
    weather_cache_init(&cache, CACHE_REFRESH_SEC);
    int exit_status = EXIT_FAILURE;

    if (weather_init() != 0) {
        fprintf(stderr, "Unable to initialise weather module.\n");
        goto cleanup;
    }
    weather_ready = 1;

    if (telegram_init(token) != 0) {
        fprintf(stderr, "Unable to initialise Telegram client.\n");
        goto cleanup;
    }
    telegram_ready = 1;
    memset(token, 0, sizeof(token));

    telegram_set_stop_flag(&stop_requested);

    if (telegram_get_me(&bot) != 0) {
        fprintf(stderr, "telegram_get_me() failed.\n");
        goto cleanup;
    }

    (void)weather_cache_refresh(&cache, 1);

    printf("qalumetbot started (@%s, id=%lld), %zu stations, cache=%zu METARs %zu TAFs\n",
           bot.username ? bot.username : "unknown",
           (long long)bot.id,
           catalogue.count,
           cache.metars.count,
           cache.tafs.count);

    int64_t offset = 0;
    int backoff = 2;

    while (!stop_requested) {
        (void)weather_cache_refresh(&cache, 0);

        telegram_update *updates = NULL;
        size_t count = 0;

        if (telegram_get_updates(
                offset, poll_timeout, &updates, &count) != 0) {
            if (stop_requested)
                break;

            fprintf(stderr, "getUpdates failed; retrying in %ds\n", backoff);
            for (int s = 0; s < backoff && !stop_requested; s++)
                sleep(1);

            if (backoff < 60) {
                backoff *= 2;
                if (backoff > 60)
                    backoff = 60;
            }
            continue;
        }

        backoff = 2;

        for (size_t i = 0; i < count && !stop_requested; i++) {
            if (updates[i].update_id >= offset)
                offset = updates[i].update_id + 1;

            if (updates[i].chat_id == 0 || updates[i].text == NULL)
                continue;

            handle_text_message(
                &catalogue,
                &cache,
                bot.username,
                updates[i].chat_id,
                updates[i].text);
        }

        telegram_updates_free(updates, count);
    }

    printf("qalumetbot shutting down.\n");
    exit_status = EXIT_SUCCESS;

cleanup:
    memset(token, 0, sizeof(token));
    weather_cache_free(&cache);
    telegram_bot_free(&bot);
    if (telegram_ready)
        telegram_cleanup();
    if (weather_ready)
        weather_cleanup();
    station_catalogue_free(&catalogue);
    return exit_status;
}

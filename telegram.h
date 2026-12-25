/*
 * Copyright (c) 2026, Barry Martin
 * SPDX-License-Identifier: BSD-2-Clause
 */

#ifndef TELEGRAM_H
#define TELEGRAM_H

#include <signal.h>
#include <stddef.h>
#include <stdint.h>

#define TELEGRAM_TEXT_MAX 4096

typedef struct {
    int64_t update_id;
    int64_t chat_id;
    char *text;
} telegram_update;

typedef struct {
    int64_t id;
    char *first_name;
    char *username;
} telegram_bot;

/*
 * Initialise the Telegram client.
 * Token is supplied by the application, never embedded.
 * Returns 0 on success, -1 on failure.
 */
int telegram_init(const char *token);

/*
 * Optional pointer to a signal flag checked during libcurl transfers so
 * long-polling aborts promptly on SIGINT/SIGTERM.
 */
void telegram_set_stop_flag(const volatile sig_atomic_t *flag);

/*
 * Retrieve bot identity using getMe.
 * Caller owns returned strings and releases them
 * using telegram_bot_free().
 */
int telegram_get_me(telegram_bot *bot);
void telegram_bot_free(telegram_bot *bot);

/*
 * Retrieve updates using Telegram long polling.
 * Updates without usable text are retained:
 * text is NULL and chat_id is zero when unavailable.
 * Caller owns the returned array and strings.
 */
int telegram_get_updates(
    int64_t offset,
    int timeout,
    telegram_update **updates,
    size_t *count
);

int telegram_send_message(int64_t chat_id, const char *text);
int telegram_send_html(int64_t chat_id, const char *html);

void telegram_updates_free(
    telegram_update *updates,
    size_t count
);

void telegram_cleanup(void);

#endif

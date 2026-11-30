/*
 * Telling audiod about our calls
 *
 * The phone app shows an IMS call as a cellular call and reports it to
 * audiod as one. Its audio is ours, on the host, so we report it as well,
 * with "hostMedia":true, and audiod gives it the VoIP call mode: the
 * voicecall profile would silence the host's microphone.
 *
 * Copyright (C) 2026 Herman van Hazendonk <github.com@herrie.org>
 * SPDX-License-Identifier: Apache-2.0
 */
#include "imsd.h"

#include <luna-service2/lunaservice.h>
#include <string.h>

#define SERVICE_NAME "org.webosports.ims"
#define CALL_STATUS "luna://com.palm.audio/phone/CallStatusUpdate"

static LSHandle *ls;
/* The last report, sent again when audiod (re)starts: it keeps calls in
 * memory only, and it restarts with PulseAudio. */
static char *last_lines;
static gboolean audiod_up;

static void send_report(const char *lines_json);

static bool server_status_cb(LSHandle *sh, const char *service, bool connected, void *ctx)
{
    (void)sh; (void)service; (void)ctx;
    if (connected && !audiod_up && last_lines && strcmp(last_lines, "[]") != 0) {
        g_message("audiod came up: reporting the calls again");
        send_report(last_lines);
    }
    audiod_up = connected;
    return true;
}

void ims_audiod_init(GMainContext *ctx)
{
    LSError err;

    LSErrorInit(&err);
    if (!ctx)
        ctx = g_main_context_default();
    if (!LSRegister(SERVICE_NAME, &ls, &err) ||
        !LSGmainContextAttach(ls, ctx, &err)) {
        g_warning("luna bus: %s; audiod will not hear of calls", err.message);
        LSErrorFree(&err);
        ls = NULL;
        return;
    }
    if (!LSRegisterServerStatusEx(ls, "com.palm.audio", server_status_cb, NULL, NULL, &err)) {
        g_warning("luna bus: %s; calls are not re-reported if audiod restarts", err.message);
        LSErrorFree(&err);
    }
}

static bool reply_cb(LSHandle *sh, LSMessage *reply, void *ctx)
{
    (void)sh; (void)ctx;
    if (!strstr(LSMessageGetPayload(reply), "\"returnValue\":true"))
        g_warning("audiod: %s", LSMessageGetPayload(reply));
    return true;
}

void ims_audiod_report(const char *lines_json)
{
    g_free(last_lines);
    last_lines = g_strdup(lines_json);
    send_report(lines_json);
}

static void send_report(const char *lines_json)
{
    g_autofree char *payload = g_strdup_printf("{\"lines\":%s}", lines_json);
    LSError err;

    if (!ls)
        return;
    LSErrorInit(&err);
    if (!LSCallOneReply(ls, CALL_STATUS, payload, reply_cb, NULL, NULL, &err)) {
        g_warning("audiod: %s", err.message);
        LSErrorFree(&err);
    }
}

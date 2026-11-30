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

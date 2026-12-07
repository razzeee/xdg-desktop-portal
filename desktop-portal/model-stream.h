/* SPDX-License-Identifier: LGPL-2.1-or-later
 * SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
 */
#pragma once

#include "model-session.h"
#include "model-varlink.h"

JsonArray *model_records_to_json (GVariant *rows, const char *const *keys, size_t n_keys);
void model_set_guided_arguments (JsonObject *args, GVariant *fields, GVariant *tools, GVariant *results);
void model_request_run (ModelRequest *request, ModelSession *session, const char *method, JsonObject *args);

gboolean model_stream_call (ModelRequest *request, const char *method, JsonObject *args, gboolean streaming,
                            gboolean retain_until_reply, DexFuture *closed, GString *spoken_text,
                            GVariant **results, GError **error);
void model_report_clip_error (GError **error, unsigned int count);

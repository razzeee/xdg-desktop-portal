/* SPDX-License-Identifier: LGPL-2.1-or-later
 * SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
 */

#include "config.h"

#include <stdbool.h>
#include <unistd.h>

#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <glib/gi18n.h>

#include "model-session.h"
#include "model-stream.h"
#include "xdp-app-info.h"
#include "xdp-context.h"
#include "xdp-entitlements.h"
#include "xdp-impl-dbus.h"
#include "xdp-utils.h"

#define MODEL_POINT_PROMPTS_TYPE ((const GVariantType *) "a(ddb)")
#define MODEL_BOX_PROMPTS_TYPE ((const GVariantType *) "a(dddd)")

struct _ModelSession
{
  GObject parent_instance;

  XdpSessionDex *session;
  char *use_case;
  char *daemon_id;
  char *parent_window;
  unsigned enabled_prompt_media;
  DexLimiter *inference_slot;
  gboolean synthesizing;
  DexFuture *cancelling;
  gint64 last_request_number;
  int64_t cancelled_request_number;
  gboolean retry_cancel;
  DexFuture *ending;
};

G_DEFINE_FINAL_TYPE (ModelSession, model_session, G_TYPE_OBJECT)

struct _ModelRequest
{
  XdpContext *context;
  XdpRequestDex *request;
  XdpAppInfo *app_info;
  GDBusInterfaceSkeleton *portal;
  XdpSessionDex *session;
  char *session_handle;
  DexPromise *closed;
  ModelSession *active_session; /* borrowed while the method fiber is running */
  gulong request_closed_handler;
  gulong session_closed_handler;
  DexLimiter *session_slot;
  DexLimiter *worker_slot;
  DexLimiter *background_slot;
  gboolean has_media;
  GPtrArray *annotation_media;
  int64_t screenshot_index;
  gboolean awaiting_unary_reply;
  gboolean closed_seen;
  gboolean request_closed_seen;
  gboolean session_closed_seen;
};

static gboolean model_request_is_exported (ModelRequest *request);

static DexLimiter *
data_workers (void)
{
  static DexLimiter *workers;
  if (!workers)
    workers = dex_limiter_new (16);
  return workers;
}

typedef struct {
  char *method;
  char *session_id;
  gint64 request_number;
} ControlCall;

static DexLimiter *control_workers;

static void
control_call_free (ControlCall *call)
{
  g_free (call->method);
  g_free (call->session_id);
  g_free (call);
}

/* The public adapter reported transport and private protocol failures as
 * org.freedesktop.DBus.Error.Failed, retaining the diagnostic in the text. */
static GError *
public_model_error (const GError *error)
{
  g_autoptr(GError) copy = g_error_copy (error);
  g_autofree char *name = g_dbus_error_get_remote_error (copy);

  if (g_strcmp0 (name, "aileron.Inference.UnsupportedInput") == 0)
    {
      g_dbus_error_strip_remote_error (copy);
      g_debug ("Unsupported model input: %s", copy->message);
      return g_error_new_literal (XDG_DESKTOP_PORTAL_ERROR, XDG_DESKTOP_PORTAL_ERROR_UNSUPPORTED_INPUT,
                                  "The assigned profile does not support this input");
    }

  if (g_strcmp0 (name, "aileron.Inference.PermissionDenied") == 0)
    return g_dbus_error_new_for_dbus_error ("org.freedesktop.DBus.Error.AccessDenied",
                                            "Model permission denied");

  if (name && (g_str_has_prefix (name, "aileron.") ||
               g_str_has_prefix (name, "org.varlink.")))
    {
      g_dbus_error_strip_remote_error (copy);
      if (!g_str_has_prefix (copy->message, name))
        g_prefix_error (&copy, "%s: ", name);
    }
  else if (name || copy->domain == XDG_DESKTOP_PORTAL_ERROR || copy->domain == G_DBUS_ERROR)
    return g_steal_pointer (&copy);

  return g_dbus_error_new_for_dbus_error ("org.freedesktop.DBus.Error.Failed", copy->message);
}

static DexFuture *
control_call (gpointer data)
{
  ControlCall *call = data;
  g_autoptr(JsonObject) args = json_object_new ();
  g_autoptr(DexFuture) timeout = dex_timeout_new_seconds (5);
  g_autoptr(GError) error = NULL;
  json_object_set_string_member (args, "session_id", call->session_id);
  if (call->request_number)
    json_object_set_int_member (args, "request_number", call->request_number);
  g_autoptr(JsonObject) reply = model_varlink_unary (call->method, args, timeout, &error);
  if (!reply)
    {
      g_autofree char *name = g_dbus_error_get_remote_error (error);
      if (g_str_equal (call->method, "aileron.Inference.EndSession") &&
          g_strcmp0 (name, "aileron.Inference.SessionNotFound") == 0)
        return dex_future_new_true ();
      g_warning ("%s: %s", call->method, error->message);
      return dex_future_new_for_error (public_model_error (error));
    }
  return dex_future_new_true ();
}

static DexFuture *
send_control (const char *method, const char *id, gint64 request_number)
{
  if (!control_workers)
    control_workers = dex_limiter_new (4);
  ControlCall *call = g_new0 (ControlCall, 1);
  call->request_number = request_number;
  call->method = g_strdup (method);
  call->session_id = g_strdup (id);
  return dex_limiter_run (control_workers, NULL, 0, control_call, call, (GDestroyNotify) control_call_free);
}

static DexFuture *
cancel_daemon_request (ModelSession *session)
{
  int64_t number = session->cancelled_request_number;
  const char *method = number == 0
    ? "aileron.Inference.CancelActiveRequest"
    : "aileron.Inference.CancelRequest";

  return send_control (method, session->daemon_id, number);
}

void
model_session_drain_control_calls (void)
{
  if (control_workers == NULL)
    return;
  g_autoptr(DexFuture) drained = dex_future_first (
    dex_limiter_close_after_drain (control_workers), dex_timeout_new_seconds (5), NULL);
  while (dex_future_is_pending (drained))
    g_main_context_iteration (NULL, TRUE);
  g_clear_pointer (&control_workers, dex_unref);
}

static DexFuture *
end_session_call (gpointer data)
{
  ModelSession *session = data;
  if (!session->daemon_id)
    return dex_future_new_true ();
  if (session->ending && dex_future_is_rejected (session->ending))
    g_clear_pointer (&session->ending, dex_unref);
  if (!session->ending)
    session->ending = send_control ("aileron.Inference.EndSession", session->daemon_id, 0);
  return dex_ref (session->ending);
}

static void
end_session (ModelSession *session)
{
  if (session->daemon_id)
    {
      dex_future_disown (end_session_call (session));
      g_clear_pointer (&session->daemon_id, g_free);
    }
}

static gboolean
validate_execution_mode (const char  *key,
                         GVariant    *value,
                         GVariant    *options,
                         gpointer     user_data,
                         GError     **error)
{
  const char *execution_mode = g_variant_get_string (value, NULL);

  if (g_str_equal (execution_mode, "interactive") ||
      g_str_equal (execution_mode, "background"))
    return TRUE;

  g_set_error (error,
               XDG_DESKTOP_PORTAL_ERROR,
               XDG_DESKTOP_PORTAL_ERROR_INVALID_ARGUMENT,
               "Unsupported execution mode '%s'",
               execution_mode);
  return FALSE;
}

static const XdpOptionKey create_session_options[] = {
  { "handle_token", G_VARIANT_TYPE_STRING, NULL },
  { "session_handle_token", G_VARIANT_TYPE_STRING, NULL },
};

static const XdpOptionKey prewarm_options[] = {
  { "handle_token", G_VARIANT_TYPE_STRING, NULL },
};

static const XdpOptionKey request_options[] = {
  { "handle_token", G_VARIANT_TYPE_STRING, NULL },
  { "execution_mode", G_VARIANT_TYPE_STRING, validate_execution_mode },
};

static const XdpOptionKey speech_options[] = {
  { "handle_token", G_VARIANT_TYPE_STRING, NULL },
  { "source_language_hint", G_VARIANT_TYPE_STRING, NULL },
  { "execution_mode", G_VARIANT_TYPE_STRING, validate_execution_mode },
};

static const XdpOptionKey synthesis_options[] = {
  { "handle_token", G_VARIANT_TYPE_STRING, NULL },
  { "voice_id", G_VARIANT_TYPE_STRING, NULL },
  { "language_hint", G_VARIANT_TYPE_STRING, NULL },
  { "execution_mode", G_VARIANT_TYPE_STRING, validate_execution_mode },
};

static const XdpOptionKey segment_options[] = {
  { "handle_token", G_VARIANT_TYPE_STRING, NULL },
  { "execution_mode", G_VARIANT_TYPE_STRING, validate_execution_mode },
  { "point_prompts", MODEL_POINT_PROMPTS_TYPE, NULL },
  { "box_prompts", MODEL_BOX_PROMPTS_TYPE, NULL },
};

static void
model_session_dispose (GObject *object)
{
  ModelSession *session = MODEL_SESSION (object);

  if (session->session != NULL)
    {
      xdp_session_dex_set_close_func (session->session, NULL, NULL);
      xdp_session_dex_close (session->session);
    }
  end_session (session);
  g_clear_pointer (&session->ending, dex_unref);
  g_clear_pointer (&session->cancelling, dex_unref);
  g_clear_object (&session->session);

  G_OBJECT_CLASS (model_session_parent_class)->dispose (object);
}

static void
model_session_finalize (GObject *object)
{
  ModelSession *session = MODEL_SESSION (object);

  g_clear_pointer (&session->use_case, g_free);
  g_clear_pointer (&session->parent_window, g_free);
  g_clear_pointer (&session->daemon_id, g_free);
  g_clear_pointer (&session->inference_slot, dex_unref);

  G_OBJECT_CLASS (model_session_parent_class)->finalize (object);
}

static void
model_session_init (ModelSession *session)
{
  session->inference_slot = dex_limiter_new (1);
}

static void
model_session_class_init (ModelSessionClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->dispose = model_session_dispose;
  object_class->finalize = model_session_finalize;
}

XdpSessionDexStore *
model_session_store_new (void)
{
  return xdp_session_dex_store_new_wrapped (ModelSession, session);
}

static ModelSession *
model_session_new (XdpSessionDex *session,
                   const char    *use_case)
{
  ModelSession *model_session;

  model_session = g_object_new (MODEL_TYPE_SESSION, NULL);
  model_session->session = g_object_ref (session);
  model_session->use_case = g_strdup (use_case);
  xdp_session_dex_set_close_func (session, end_session_call, model_session);
  g_signal_connect_object (session, "session-closed", G_CALLBACK (end_session),
                           model_session, G_CONNECT_SWAPPED);

  return model_session;
}

ModelSession *
model_session_create (XdpContext             *context,
                      XdpAppInfo             *app_info,
                      GDBusInterfaceSkeleton *portal,
                      const char             *use_case,
                      GVariant               *options,
                      GError                **error)
{
  g_autoptr(XdpSessionDex) session = NULL;

  session = dex_await_object (xdp_session_dex_new (context,
                                                   app_info,
                                                   portal,
                                                   NULL,
                                                   options),
                              error);
  if (session == NULL)
    return NULL;

  return model_session_new (session, use_case);
}

ModelSession *
model_session_lookup (XdpSessionDexStore    *store,
                      GDBusMethodInvocation *invocation,
                      const char            *session_handle)
{
  XdpAppInfo *app_info = xdp_invocation_get_app_info (invocation);
  ModelSession *session;

  session = xdp_session_dex_store_lookup_session (store,
                                                  session_handle,
                                                  app_info);
  if (session == NULL || session->ending || xdp_session_dex_is_closed (session->session))
    {
      g_dbus_method_invocation_return_error (invocation,
                                             G_DBUS_ERROR,
                                             G_DBUS_ERROR_ACCESS_DENIED,
                                             "Invalid session");
      return NULL;
    }

  return g_object_ref (session);
}

XdpSessionDex *
model_session_get_session (ModelSession *session)
{
  g_return_val_if_fail (MODEL_IS_SESSION (session), NULL);

  return session->session;
}

gboolean
model_use_case_is_supported (const char         *use_case,
                             const char * const *supported_use_cases)
{
  for (size_t i = 0; supported_use_cases[i] != NULL; i++)
    {
      if (g_str_equal (use_case, supported_use_cases[i]))
        return TRUE;
    }

  return FALSE;
}

GVariant *
model_unsupported_use_case_availability (const char *use_case)
{
  g_autofree char *reason = NULL;

  reason = g_strdup_printf ("Unsupported use-case: %s", use_case);
  return g_variant_ref_sink (g_variant_new ("(bss)",
                                            FALSE,
                                            "unsupported_use_case",
                                            reason));
}

GVariant *
model_get_use_case_availability (const char *app_id,
                                 const char *use_case,
                                 GError    **error)
{
  g_autoptr(JsonObject) args = json_object_new ();
  g_autoptr(JsonObject) reply = NULL;
  JsonNode *node;
  JsonObject *availability;
  const char *code, *reason;

  json_object_set_string_member (args, "app_id", app_id);
  json_object_set_string_member (args, "use_case", use_case);
  g_autoptr(GError) failure = NULL;
  g_autoptr(DexFuture) deadline = dex_timeout_new_seconds (30);
  if (dex_await (dex_future_first (dex_limiter_acquire (data_workers ()),
                                   dex_ref (deadline), NULL), &failure))
    {
      reply = model_varlink_unary ("aileron.Inference.GetUseCaseAvailability", args, deadline, &failure);
      dex_limiter_release (data_workers ());
    }
  if (!reply)
    {
      g_propagate_error (error, public_model_error (failure));
      return NULL;
    }
  node = json_object_get_member (reply, "availability");
  if (node && JSON_NODE_HOLDS_OBJECT (node))
    {
      availability = json_node_get_object (node);
      code = json_object_get_string_member_with_default (availability, "code", NULL);
      reason = json_object_get_string_member_with_default (availability, "reason", NULL);
      node = json_object_get_member (availability, "is_available");
      if (code && reason && node && json_node_get_value_type (node) == G_TYPE_BOOLEAN)
        return g_variant_ref_sink (g_variant_new ("(bss)", json_node_get_boolean (node), code, reason));
    }
  g_set_error_literal (error, G_DBUS_ERROR, G_DBUS_ERROR_FAILED, "Invalid availability reply");
  return NULL;
}

gboolean
model_validate_use_case_for_session (GDBusMethodInvocation *invocation,
                                     const char            *use_case,
                                     const char * const    *supported_use_cases)
{
  if (model_use_case_is_supported (use_case, supported_use_cases))
    return TRUE;

  g_dbus_method_invocation_return_error (invocation,
                                         XDG_DESKTOP_PORTAL_ERROR,
                                         XDG_DESKTOP_PORTAL_ERROR_INVALID_ARGUMENT,
                                         "Unsupported use-case: %s",
                                         use_case);
  return FALSE;
}

gboolean
model_session_ensure_use_case (GDBusMethodInvocation *invocation,
                               ModelSession          *session,
                               const char            *method,
                               const char * const    *allowed_use_cases)
{
  if (model_use_case_is_supported (session->use_case, allowed_use_cases))
    return TRUE;

  g_dbus_method_invocation_return_error (invocation,
                                         XDG_DESKTOP_PORTAL_ERROR,
                                         XDG_DESKTOP_PORTAL_ERROR_INVALID_ARGUMENT,
                                         "%s is not available for use-case %s",
                                         method,
                                         session->use_case);
  return FALSE;
}

static GVariant *
filter_options (GVariant           *options,
                const XdpOptionKey *allowed_options,
                size_t              n_allowed_options,
                GError            **error)
{
  g_auto(GVariantBuilder) builder =
    G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE_VARDICT);

  if (!xdp_filter_options (options,
                           &builder,
                           allowed_options,
                           n_allowed_options,
                           NULL,
                           error))
    return NULL;

  return g_variant_ref_sink (g_variant_builder_end (&builder));
}

static gboolean
validate_token_option (GVariant   *options,
                       const char *key,
                       GError    **error)
{
  const char *token = NULL;

  if (!g_variant_lookup (options, key, "&s", &token))
    return TRUE;

  if (xdp_is_valid_token (token))
    return TRUE;

  g_set_error (error,
               XDG_DESKTOP_PORTAL_ERROR,
               XDG_DESKTOP_PORTAL_ERROR_INVALID_ARGUMENT,
               "Invalid token '%s'",
               token);
  return FALSE;
}

gboolean
model_availability_options_validate (GVariant  *options,
                                     GError   **error)
{
  g_autoptr(GVariant) filtered = NULL;

  filtered = filter_options (options, NULL, 0, error);
  return filtered != NULL;
}

gboolean
model_session_options_validate (GVariant  *options,
                                 GError   **error)
{
  g_autoptr(GVariant) filtered = NULL;

  filtered = filter_options (options,
                             create_session_options,
                             G_N_ELEMENTS (create_session_options),
                             error);
  if (filtered == NULL)
    return FALSE;

  return validate_token_option (filtered, "handle_token", error) &&
         validate_token_option (filtered, "session_handle_token", error);
}

gboolean
model_prewarm_options_validate (GVariant  *options,
                                GError   **error)
{
  g_autoptr(GVariant) filtered = NULL;

  filtered = filter_options (options,
                             prewarm_options,
                             G_N_ELEMENTS (prewarm_options),
                             error);
  if (filtered == NULL)
    return FALSE;

  return validate_token_option (filtered, "handle_token", error);
}

static void
set_string_option (JsonObject *object, GVariant *options, const char *key, const char *fallback)
{
  const char *value = fallback;
  g_variant_lookup (options, key, "&s", &value);
  json_object_set_string_member (object, key, value);
}

JsonObject *
model_request_options_from_vardict (GVariant  *options,
                                    GError   **error)
{
  g_autoptr(GVariant) filtered = NULL;

  filtered = filter_options (options,
                             request_options,
                             G_N_ELEMENTS (request_options),
                             error);
  if (filtered == NULL)
    return NULL;

  JsonObject *object = json_object_new ();
  set_string_option (object, filtered, "execution_mode", "interactive");
  return object;
}

GVariant *
model_generation_options_from_vardict (GVariant  *options,
                                       gboolean   guided,
                                       GError   **error)
{
  const XdpOptionKey allowed[] = {
    { "handle_token", G_VARIANT_TYPE_STRING, NULL },
    { "maximum_response_tokens", G_VARIANT_TYPE_INT64, NULL },
    { "temperature", G_VARIANT_TYPE_DOUBLE, NULL },
    { "source_language_hint", G_VARIANT_TYPE_STRING, NULL },
    { "target_language_hint", G_VARIANT_TYPE_STRING, NULL },
    { "execution_mode", G_VARIANT_TYPE_STRING, validate_execution_mode },
    { "thinking", G_VARIANT_TYPE_STRING, NULL },
    { "reasoning_effort", G_VARIANT_TYPE_STRING, NULL },
    { "include_reasoning", G_VARIANT_TYPE_BOOLEAN, NULL },
    { "response_schema", G_VARIANT_TYPE_STRING, NULL },
  };
  g_autoptr(GVariant) filtered = NULL;
  g_auto(GVariantDict) values = G_VARIANT_DICT_INIT (NULL);
  const char *thinking = NULL;
  const char *effort = NULL;

  filtered = filter_options (options, allowed, G_N_ELEMENTS (allowed), error);
  if (filtered == NULL)
    return NULL;

  g_variant_lookup (filtered, "thinking", "&s", &thinking);
  g_variant_lookup (filtered, "reasoning_effort", "&s", &effort);
  if ((thinking != NULL &&
       !g_str_equal (thinking, "auto") &&
       !g_str_equal (thinking, "on") &&
       !g_str_equal (thinking, "off")) ||
      (effort != NULL && (*effort == '\0' ||
                         (thinking != NULL && g_str_equal (thinking, "off")))))
    {
      g_set_error_literal (error, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
                            "Invalid or conflicting reasoning options");
      return NULL;
    }

  g_variant_dict_init (&values, filtered);
  if (!guided && g_variant_dict_contains (&values, "response_schema"))
    {
      g_set_error_literal (error, G_DBUS_ERROR, G_DBUS_ERROR_NOT_SUPPORTED,
                           "response_schema requires guided generation");
      return NULL;
    }

  g_variant_dict_remove (&values, "handle_token");
  if (guided)
    {
      g_variant_dict_remove (&values, "source_language_hint");
      g_variant_dict_remove (&values, "target_language_hint");
    }
  /* Retain legacy defaults unless callers explicitly select reasoning policy. */
  if (thinking == NULL && effort == NULL && !g_variant_dict_contains (&values, "temperature"))
    g_variant_dict_insert (&values, "temperature", "d", 0.7);

  return g_variant_ref_sink (g_variant_dict_end (&values));
}

JsonObject *
model_speech_options_from_vardict (GVariant  *options,
                                   GError   **error)
{
  g_autoptr(GVariant) filtered = NULL;

  filtered = filter_options (options,
                             speech_options,
                             G_N_ELEMENTS (speech_options),
                             error);
  if (filtered == NULL)
    return NULL;

  JsonObject *object = json_object_new ();
  set_string_option (object, filtered, "execution_mode", "interactive");
  set_string_option (object, filtered, "source_language_hint", "");
  return object;
}

JsonObject *
model_synthesis_options_from_vardict (GVariant  *options,
                                      GError   **error)
{
  g_autoptr(GVariant) filtered = NULL;

  filtered = filter_options (options,
                             synthesis_options,
                             G_N_ELEMENTS (synthesis_options),
                             error);
  if (filtered == NULL)
    return NULL;

  JsonObject *object = json_object_new ();
  set_string_option (object, filtered, "execution_mode", "interactive");
  set_string_option (object, filtered, "voice_id", "");
  set_string_option (object, filtered, "language_hint", "");
  return object;
}

JsonObject *
model_segment_options_from_vardict (GVariant  *options,
                                    GError   **error)
{
  g_autoptr(GVariant) filtered = NULL;
  g_autoptr(GVariant) point_prompts = NULL;
  g_autoptr(GVariant) box_prompts = NULL;

  filtered = filter_options (options,
                             segment_options,
                             G_N_ELEMENTS (segment_options),
                             error);
  if (filtered == NULL)
    return NULL;

  JsonObject *object = json_object_new ();
  set_string_option (object, filtered, "execution_mode", "interactive");
  point_prompts = g_variant_lookup_value (filtered,
                                          "point_prompts",
                                          G_VARIANT_TYPE ("a(ddb)"));
  box_prompts = g_variant_lookup_value (filtered,
                                        "box_prompts",
                                        G_VARIANT_TYPE ("a(dddd)"));

  static const char *const point_keys[] = {"x", "y", "positive"};
  static const char *const box_keys[] = {"x", "y", "width", "height"};
  json_object_set_array_member (object, "points", model_records_to_json (point_prompts, point_keys, G_N_ELEMENTS (point_keys)));
  json_object_set_array_member (object, "boxes", model_records_to_json (box_prompts, box_keys, G_N_ELEMENTS (box_keys)));
  return object;
}

static void
set_invalid_fd_error (GError  **error,
                      GError   *cause)
{
  g_debug ("Invalid file descriptor: %s", cause->message);
  g_set_error_literal (error, XDG_DESKTOP_PORTAL_ERROR,
                       XDG_DESKTOP_PORTAL_ERROR_INVALID_ARGUMENT, "Invalid file descriptor");
}

XdpSealedFd *
model_seal_fd (GVariant *handle, GUnixFDList *fd_list, GError **error)
{
  g_autoptr(GError) local_error = NULL;
  XdpSealedFd *fd = xdp_sealed_fd_new_from_handle (handle, fd_list, &local_error);
  if (!fd)
    set_invalid_fd_error (error, local_error);
  return fd;
}

GPtrArray *
model_seal_fds (GVariant *handles, GUnixFDList *fd_list, GError **error)
{
  g_autoptr(GPtrArray) fds = g_ptr_array_new_with_free_func (g_object_unref);
  for (size_t i = 0; i < g_variant_n_children (handles); i++)
    {
      g_autoptr(GVariant) handle = g_variant_get_child_value (handles, i);
      XdpSealedFd *fd = model_seal_fd (handle, fd_list, error);
      if (!fd)
        return NULL;
      g_ptr_array_add (fds, fd);
    }
  return g_steal_pointer (&fds);
}

static void
release_worker_slots (ModelRequest *request)
{
  g_clear_pointer (&request->session_slot, dex_limiter_release);
  g_clear_pointer (&request->worker_slot, dex_limiter_release);
  g_clear_pointer (&request->background_slot, dex_limiter_release);
}

static void
model_request_on_closed (GObject      *object,
                         ModelRequest *request)
{
  if (object == G_OBJECT (request->request))
    request->request_closed_seen = TRUE;
  else if (object == G_OBJECT (request->session))
    request->session_closed_seen = TRUE;

  if (request->closed_seen)
    return;

  request->closed_seen = TRUE;
  if (request->active_session &&
      (request->request_closed_seen || request->active_session->session != request->session) &&
      request->active_session->daemon_id)
    {
      ModelSession *session = request->active_session;
      session->cancelled_request_number = request->awaiting_unary_reply
        ? 0 : session->last_request_number;
      g_clear_pointer (&session->cancelling, dex_unref);
      session->cancelling = cancel_daemon_request (session);
      dex_future_disown (dex_ref (session->cancelling));
    }
  if (!request->awaiting_unary_reply)
    release_worker_slots (request);
  dex_promise_reject (request->closed,
                      g_error_new_literal (XDG_DESKTOP_PORTAL_ERROR,
                                           XDG_DESKTOP_PORTAL_ERROR_CANCELLED,
                                           "Request closed"));
  if (request->session_closed_seen && !request->request_closed_seen)
    {
      g_autoptr(GError) error = NULL;

      error = g_error_new_literal (XDG_DESKTOP_PORTAL_ERROR, XDG_DESKTOP_PORTAL_ERROR_CANCELLED,
                                   "Session closed");
      model_request_emit_error (request, error);
    }
}

ModelRequest *
model_request_new (XdpContext             *context,
                   XdpAppInfo             *app_info,
                   GDBusInterfaceSkeleton *portal,
                   XdpSessionDex          *session,
                   GVariant               *options,
                   GError                **error)
{
  g_autoptr(XdpRequestDex) request = NULL;
  ModelRequest *model_request;

  if (xdp_session_dex_is_closed (session))
    {
      g_set_error_literal (error,
                           G_DBUS_ERROR,
                           G_DBUS_ERROR_ACCESS_DENIED,
                           "Invalid session");
      return NULL;
    }

  request = dex_await_object (xdp_request_dex_new (context,
                                                   app_info,
                                                   portal,
                                                   NULL,
                                                   options),
                              error);
  if (request == NULL)
    return NULL;

  if (!xdp_request_dex_export (request, error))
    return NULL;

  model_request = g_new0 (ModelRequest, 1);
  model_request->context = context;
  model_request->request = g_steal_pointer (&request);
  model_request->app_info = g_object_ref (app_info);
  model_request->portal = g_object_ref (portal);
  model_request->session = g_object_ref (session);
  model_request->session_handle =
    g_strdup (xdp_session_dex_get_object_path (session));
  model_request->closed = dex_promise_new ();
  model_request->request_closed_handler =
    g_signal_connect (model_request->request,
                      "request-closed",
                      G_CALLBACK (model_request_on_closed),
                      model_request);
  model_request->session_closed_handler =
    g_signal_connect (model_request->session,
                      "session-closed",
                      G_CALLBACK (model_request_on_closed),
                      model_request);

  if (!model_request_is_exported (model_request) ||
      xdp_session_dex_is_closed (model_request->session))
    {
      g_set_error_literal (error,
                           G_DBUS_ERROR,
                           G_DBUS_ERROR_ACCESS_DENIED,
                           "Invalid session");
      model_request_free (model_request);
      return NULL;
    }

  return model_request;
}

void
model_request_free (ModelRequest *request)
{
  if (request == NULL)
    return;

  g_clear_signal_handler (&request->request_closed_handler, request->request);
  g_clear_signal_handler (&request->session_closed_handler, request->session);
  xdp_request_dex_close (request->request);

  g_clear_pointer (&request->closed, dex_unref);
  g_clear_object (&request->request);
  g_clear_object (&request->session);
  g_clear_object (&request->app_info);
  g_clear_object (&request->portal);
  g_clear_pointer (&request->annotation_media, g_ptr_array_unref);
  g_clear_pointer (&request->session_handle, g_free);
  g_free (request);
}

const char *
model_request_get_handle (ModelRequest *request)
{
  return xdp_request_dex_get_object_path (request->request);
}

const char *
model_request_get_session_handle (ModelRequest *request)
{
  return request->session_handle;
}

static gboolean
model_request_is_exported (ModelRequest *request)
{
  return g_dbus_interface_skeleton_get_connection (
           G_DBUS_INTERFACE_SKELETON (request->request)) != NULL;
}

void
model_request_set_annotation_media (ModelRequest *request, GPtrArray *media)
{
  request->annotation_media = g_ptr_array_ref (media);
  request->screenshot_index = -1;
}

XdpSealedFd *
model_request_get_annotation_source (ModelRequest *request)
{
  return g_ptr_array_index (request->annotation_media, request->screenshot_index);
}

bool
model_request_emit_image (ModelRequest *request, XdpSealedFd *image, GError **error)
{
  g_autoptr(GUnixFDList) fds = NULL;
  g_autoptr(GDBusMessage) message = NULL;
  GDBusConnection *connection = g_dbus_interface_skeleton_get_connection (request->portal);
  if (!connection || request->closed_seen || !model_request_is_exported (request))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Request closed");
      return FALSE;
    }
  int index;
  fds = g_unix_fd_list_new ();
  index = g_unix_fd_list_append (fds, xdp_sealed_fd_get_fd (image), error);
  if (index < 0)
    return FALSE;
  message = g_dbus_message_new_signal (DESKTOP_DBUS_PATH,
                                       g_dbus_interface_skeleton_get_info (request->portal)->name,
                                       "ImageReceived");
  g_dbus_message_set_destination (message, xdp_app_info_get_sender (request->app_info));
  g_dbus_message_set_body (message, g_variant_new ("(oosh)", model_request_get_handle (request),
                                                   request->session_handle, "image/svg+xml", index));
  g_dbus_message_set_unix_fd_list (message, fds);
  return g_dbus_connection_send_message (connection, message, G_DBUS_SEND_MESSAGE_FLAGS_NONE, NULL, error);
}

void
model_request_emit_signal (ModelRequest *request,
                           const char   *signal_name,
                           GVariant     *parameters)
{
  g_autoptr(GVariant) owned_parameters = g_variant_ref_sink (parameters);
  GDBusConnection *connection;
  const char *interface_name;

  if (request->closed_seen || !model_request_is_exported (request))
    return;

  connection = g_dbus_interface_skeleton_get_connection (request->portal);
  if (connection == NULL)
    return;

  interface_name = g_dbus_interface_skeleton_get_info (request->portal)->name;
  g_dbus_connection_emit_signal (connection,
                                 xdp_app_info_get_sender (request->app_info),
                                 DESKTOP_DBUS_PATH,
                                 interface_name,
                                 signal_name,
                                 owned_parameters,
                                 NULL);
}

gboolean
model_request_flush (ModelRequest *request, GError **error)
{
  static const DexAsyncPairInfo flush =
    DEX_ASYNC_PAIR_INFO_BOOLEAN (g_dbus_connection_flush, g_dbus_connection_flush_finish);
  GDBusConnection *connection = g_dbus_interface_skeleton_get_connection (request->portal);
  if (!connection || request->closed_seen)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Request closed");
      return FALSE;
    }
  return dex_await (dex_future_first (dex_ref (DEX_FUTURE (request->closed)),
                                      dex_async_pair_new (connection, &flush), NULL), error);
}

static gboolean
error_is_cancelled (GError *error)
{
  g_autofree char *remote_error = NULL;

  if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED) ||
      g_error_matches (error,
                       XDG_DESKTOP_PORTAL_ERROR,
                       XDG_DESKTOP_PORTAL_ERROR_CANCELLED))
    return TRUE;

  remote_error = g_dbus_error_get_remote_error (error);
  return g_strcmp0 (remote_error, "org.freedesktop.portal.Error.Cancelled") == 0 ||
         g_strcmp0 (remote_error, "aileron.Inference.RequestCancelled") == 0;
}

void
model_request_emit_error (ModelRequest *request,
                          GError       *error)
{
  g_auto(GVariantBuilder) results =
    G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE_VARDICT);
  g_autoptr(GError) public_error = public_model_error (error);
  g_autofree char *remote_error = NULL;
  XdgDesktopPortalResponseEnum response;

  if (!model_request_is_exported (request))
    return;

  response = error_is_cancelled (error)
               ? XDG_DESKTOP_PORTAL_RESPONSE_CANCELLED
               : XDG_DESKTOP_PORTAL_RESPONSE_OTHER;
  remote_error = g_dbus_error_get_remote_error (public_error);
  if (remote_error)
    g_dbus_error_strip_remote_error (public_error);
  else if (public_error->domain == XDG_DESKTOP_PORTAL_ERROR)
    remote_error = g_dbus_error_encode_gerror (public_error);

  g_variant_builder_add (&results,
                         "{sv}",
                         "error",
                         g_variant_new_string (public_error->message));
  if (remote_error != NULL)
    g_variant_builder_add (&results,
                           "{sv}",
                           "error_name",
                           g_variant_new_string (remote_error));

  xdp_request_dex_emit_response (request->request, response, g_variant_builder_end (&results));
}

static gboolean
model_request_cancel_if_session_closed (ModelRequest *request)
{
  g_autoptr(GError) error = NULL;

  if (!request->session_closed_seen &&
      !xdp_session_dex_is_closed (request->session))
    return FALSE;

  error = g_error_new_literal (XDG_DESKTOP_PORTAL_ERROR,
                               XDG_DESKTOP_PORTAL_ERROR_CANCELLED,
                               "Session closed");
  model_request_emit_error (request, error);
  return TRUE;
}

gboolean
model_request_emit_session_response (ModelRequest  *request,
                                     XdpSessionDex *session)
{
  g_auto(GVariantBuilder) results =
    G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE_VARDICT);

  if (!model_request_is_exported (request))
    return FALSE;

  if (model_request_cancel_if_session_closed (request))
    return FALSE;

  g_variant_builder_add (&results,
                         "{sv}",
                         "session_handle",
                         g_variant_new_object_path (
                           xdp_session_dex_get_object_path (session)));
  xdp_request_dex_emit_response (request->request,
                                 XDG_DESKTOP_PORTAL_RESPONSE_SUCCESS,
                                 g_variant_builder_end (&results));
  return TRUE;
}

/* Use an explicit choice: dismissing a dialog must not record a denial. */
static gboolean
prompt_permission (ModelRequest *request, const char *parent, const char *capability, const char *use_case,
                   gboolean *allowed, GError **error)
{
  const char *app = xdp_app_info_get_id (request->app_info);
  static const struct { const char *id; const char *question; } permissions[] = {
    { "language.generate", N_("Allow %s to generate text with a local model?") },
    { "language.embed", N_("Allow %s to compute text embeddings?") },
    { "speech.transcribe", N_("Allow %s to transcribe speech?") },
    { "speech.translate", N_("Allow %s to translate speech into English?") },
    { "speech.synthesize", N_("Allow %s to synthesize speech?") },
    { "vision.image_to_text", N_("Allow %s to generate text from images?") },
    { "language.audio_input", N_("Allow %s to use audio in language prompts?") },
    { "vision.detect", N_("Allow %s to detect objects in images?") },
    { "vision.segment", N_("Allow %s to segment objects in images?") },
    { "vision.depth", N_("Allow %s to estimate depth in images?") },
  };
  g_autofree char *text = NULL;
  for (size_t i = 0; i < G_N_ELEMENTS (permissions); i++)
    if (g_str_equal (permissions[i].id, capability))
      text = g_strdup_printf (_(permissions[i].question), app);
  if (!text)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Unknown model capability");
      return FALSE;
    }
  if (g_str_equal (capability, "language.generate"))
    {
      static const struct { const char *id; const char *label; } tasks[] = {
        { "language.summarize", N_("Summarize text") },
        { "language.translate", N_("Translate text") },
        { "language.rephrase", N_("Rewrite text") },
        { "language.classify", N_("Classify text") },
        { "language.extract", N_("Extract information") },
        { "language.analyze", N_("Analyze text") },
      };
      const char *label = use_case;
      g_autofree char *question = NULL;

      for (size_t i = 0; i < G_N_ELEMENTS (tasks); i++)
        if (g_str_equal (tasks[i].id, use_case))
          label = _(tasks[i].label);
      question = g_steal_pointer (&text);
      text = g_strdup_printf (_("%s\n\nRequested task: %s\nThis permission covers summaries, translations, rewrites and other generated text."),
                              question, label);
    }
  XdpDbusImplAccess *access = xdp_context_get_access_impl (request->context);
  g_auto(GVariantBuilder) options = G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE_VARDICT);
  g_auto(GVariantBuilder) choices = G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE ("a(ssa(ss)s)"));
  g_autoptr(XdpDbusImplAccessAccessDialogResult) result = NULL;
  g_autoptr(GVariant) answers = NULL;
  const char *path = model_request_get_handle (request);
  const char *answer = NULL;

  if (!access)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "No Access portal backend");
      return FALSE;
    }

  g_variant_builder_add (&choices, "(ssa(ss)s)", "allow", _("Allow access"), NULL, "false");
  g_variant_builder_add (&options, "{sv}", "choices", g_variant_builder_end (&choices));
  g_variant_builder_add (&options, "{sv}", "grant_label", g_variant_new_string (_("Save decision")));
  g_variant_builder_add (&options, "{sv}", "deny_label", g_variant_new_string (_("Cancel")));
  result = dex_await_boxed (dex_future_first (dex_ref (DEX_FUTURE (request->closed)),
                              xdp_dbus_impl_access_call_access_dialog_future (
                                access, path, app, parent, _("Model access request"), text,
                                _("Save with access unchecked to deny future requests."),
                                g_variant_builder_end (&options)), NULL), error);
  if (request->closed_seen)
    {
      dex_future_disown (dex_dbus_connection_call (
        g_dbus_proxy_get_connection (G_DBUS_PROXY (access)),
        g_dbus_proxy_get_name (G_DBUS_PROXY (access)), path,
        "org.freedesktop.impl.portal.Request", "Close", NULL, G_VARIANT_TYPE_UNIT,
        G_DBUS_CALL_FLAGS_NONE, -1));
      return FALSE;
    }
  if (!result)
    return FALSE;
  if (result->response != XDG_DESKTOP_PORTAL_RESPONSE_SUCCESS)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Permission dialog closed");
      return FALSE;
    }

  answers = g_variant_lookup_value (result->results, "choices", G_VARIANT_TYPE ("a(ss)"));
  if (answers)
    {
      GVariantIter iter;
      const char *id;
      const char *value;

      g_variant_iter_init (&iter, answers);
      while (g_variant_iter_next (&iter, "(&s&s)", &id, &value))
        if (g_str_equal (id, "allow"))
          answer = value;
    }
  else
    g_variant_lookup (result->results, "allow", "&s", &answer);

  if (g_strcmp0 (answer, "true") != 0 && g_strcmp0 (answer, "false") != 0)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Missing model access decision");
      return FALSE;
    }
  *allowed = g_str_equal (answer, "true");
  return TRUE;
}

/* The private session ID is needed to retire a session created after the
 * caller disconnects. Bound the read separately from permission dialog time. */
static JsonObject *
create_daemon_session (ModelRequest *request, const char *method, JsonObject *args, GError **error)
{
  static DexLimiter *creating;
  g_autoptr(DexFuture) deadline = NULL;
  g_autoptr(JsonObject) reply = NULL;
  deadline = dex_timeout_new_seconds (30);
  if (!creating)
    creating = dex_limiter_new (8);
  if (!dex_await (dex_future_first (dex_ref (DEX_FUTURE (request->closed)),
                                    dex_ref (deadline), dex_limiter_acquire (creating), NULL), error))
    return NULL;
  reply = model_varlink_unary (method, args, deadline, error);
  dex_limiter_release (creating);
  return g_steal_pointer (&reply);
}

typedef enum {
  PERMISSION_PROMPT_OWNER_CLOSED,
  PERMISSION_PROMPT_DECISION_AVAILABLE,
} PermissionPromptOutcome;

static gboolean
should_retry_after_permission_prompt (ModelRequest *request, const char *parent, const char *use_case, GError **error)
{
  static DexLimiter *dialogs;
  static GHashTable *pending;
  g_autofree char *key = NULL;
  g_autoptr(DexPromise) finished = NULL;
  gboolean allowed = FALSE;
  gboolean retry = FALSE;
  DexFuture *closed = DEX_FUTURE (request->closed);
  g_autofree char *name = NULL;
  g_autofree char *capability = NULL;
  g_autoptr(JsonObject) lookup = NULL;
  g_autoptr(JsonObject) current = NULL;
  g_autoptr(DexFuture) lookup_deadline = NULL;
  g_autoptr(JsonObject) saved = NULL;
  g_autoptr(DexFuture) deadline = NULL;
  DexPromise *existing;
  gboolean decided;
  name = g_dbus_error_get_remote_error (*error);
  if (g_strcmp0 (name, "aileron.Inference.PermissionPromptRequired") != 0)
    return FALSE;
  g_dbus_error_strip_remote_error (*error);
  capability = g_strdup ((*error)->message);
  g_clear_error (error);

  if (!pending)
    pending = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, dex_unref);
  key = g_strdup_printf ("%s/%s", xdp_app_info_get_id (request->app_info), capability);
  while ((existing = g_hash_table_lookup (pending, key)) != NULL)
    {
      PermissionPromptOutcome outcome;
      outcome = dex_await_int (dex_future_first (dex_ref (closed), dex_ref (DEX_FUTURE (existing)), NULL), error);
      if (*error)
        return FALSE;
      if (outcome == PERMISSION_PROMPT_DECISION_AVAILABLE)
        return TRUE;
    }
  if (!dialogs)
    dialogs = dex_limiter_new (4);
  finished = dex_promise_new ();
  g_hash_table_insert (pending, g_strdup (key), dex_ref (finished));
  if (!dex_await (dex_future_first (dex_ref (closed), dex_limiter_acquire (dialogs), NULL), error))
    goto done;
  lookup = json_object_new ();
  json_object_set_string_member (lookup, "app_id", xdp_app_info_get_id (request->app_info));
  json_object_set_string_member (lookup, "capability", capability);
  lookup_deadline = dex_future_first (dex_ref (closed), dex_timeout_new_seconds (30), NULL);
  current = model_varlink_unary ("aileron.Permissions.GetAppPermission", lookup, lookup_deadline, error);
  if (!current)
    goto release;
  if (json_object_has_member (current, "allowed"))
    {
      retry = TRUE;
      goto release;
    }
  decided = prompt_permission (request, parent, capability, use_case, &allowed, error);
  if (!decided || request->closed_seen)
    goto release;

  json_object_set_boolean_member (lookup, "allowed", allowed);
  json_object_set_boolean_member (lookup, "only_if_unset", TRUE);
  deadline = dex_future_first (dex_ref (closed), dex_timeout_new_seconds (30), NULL);
  saved = model_varlink_unary ("aileron.Permissions.SetAppPermission", lookup, deadline, error);
  retry = saved && !request->closed_seen && allowed;
  if (!retry && !*error)
    g_dbus_error_set_dbus_error (error, "aileron.Inference.PermissionDenied",
                                 "aileron.Inference.PermissionDenied", NULL);
release:
  dex_limiter_release (dialogs);
done:
  g_hash_table_remove (pending, key);
  if (request->closed_seen)
    dex_promise_resolve_int (finished, PERMISSION_PROMPT_OWNER_CLOSED);
  else if (*error)
    dex_promise_reject (finished, g_error_copy (*error));
  else if (!retry)
    dex_promise_reject (finished, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "Permission request closed"));
  else
    dex_promise_resolve_int (finished, PERMISSION_PROMPT_DECISION_AVAILABLE);
  return retry;
}

static bool
open_daemon_session (ModelSession *session, ModelRequest *request, const char *parent_window,
                     const char *instructions, ModelSession *language_session, GError **error)
{
  g_autoptr(JsonObject) args = NULL;
  g_autoptr(JsonObject) reply = NULL;
  const char *app = xdp_app_info_get_id (request->app_info);
  const char *method;
  args = json_object_new ();
  json_object_set_string_member (args, "app_id", app);
  if (language_session)
    {
      method = "aileron.Inference.CreateSpokenReply";
      json_object_set_string_member (args, "language_session_id", language_session->daemon_id);
      json_object_set_int_member (args, "request_number", language_session->last_request_number);
    }
  else
    {
      method = "aileron.Inference.CreateSession";
      json_object_set_string_member (args, "use_case", session->use_case);
      json_object_set_string_member (args, "instructions", instructions);
    }
  reply = create_daemon_session (request, method, args, error);
  if (!reply && !request->closed_seen && should_retry_after_permission_prompt (request, parent_window, session->use_case, error))
    reply = create_daemon_session (request, method, args, error);
  if (reply)
    {
      session->parent_window = g_strdup (parent_window);
      session->daemon_id = g_strdup (json_object_get_string_member_with_default (reply, "session_id", NULL));
      JsonNode *scoped = json_object_get_member (reply, "request_scoped_cancellation");
      if (!session->daemon_id)
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Missing daemon session ID");
      else if (!language_session &&
               (!scoped || json_node_get_value_type (scoped) != G_TYPE_BOOLEAN || !json_node_get_boolean (scoped)))
        {
          end_session (session);
          g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                               "The model daemon does not support request-scoped cancellation");
        }
    }
  if (request->closed_seen)
    {
      end_session (session);
      return FALSE;
    }
  return *error == NULL;
}

gboolean
model_session_open (ModelSession *session, ModelRequest *request,
                    const char *parent_window, const char *instructions)
{
  g_autoptr(GError) error = NULL;
  if (open_daemon_session (session, request, parent_window, instructions, NULL, &error))
    return TRUE;
  if (request->closed_seen)
    {
      model_request_cancel_if_session_closed (request);
      return FALSE;
    }
  if (error)
    model_request_emit_error (request, error);
  return FALSE;
}

static char *
media_path (int fd)
{
  return g_strdup_printf ("/proc/%u/fd/%d", getpid (), fd);
}

void
model_request_set_media_path (ModelRequest *request, JsonObject *args, const char *name, XdpSealedFd *fd)
{
  g_autofree char *path = media_path (xdp_sealed_fd_get_fd (fd));
  request->has_media = TRUE;
  json_object_set_string_member (args, name, path);
}

void
model_request_set_media_paths (ModelRequest *request, JsonObject *args, GPtrArray *fds)
{
  JsonArray *paths = json_array_new ();
  for (size_t i = 0; i < fds->len; i++)
    {
      g_autofree char *path = media_path (xdp_sealed_fd_get_fd (g_ptr_array_index (fds, i)));
      json_array_add_string_element (paths, path);
    }
  request->has_media |= fds->len > 0;
  json_object_set_array_member (args, "media_paths", paths);
}

static gboolean
claim_media_slot (unsigned *pool, GError **error)
{
  if (*pool >= 16)
    {
      g_dbus_error_set_dbus_error (error, "aileron.Inference.ModelUnavailable",
                                   "Too many outstanding media requests", NULL);
      return FALSE;
    }
  (*pool)++;
  return TRUE;
}

static const char *
generation_input (JsonObject *args)
{
  const char *key;

  key = json_object_has_member (args, "input_json") ? "input_json" : "prompt";
  return json_object_get_string_member (args, key);
}

static gboolean
enable_media_input (ModelRequest *request, ModelSession *session, JsonObject *generation,
                    const char *method, GError **error)
{
  g_autoptr(JsonObject) args = NULL;
  g_autoptr(JsonObject) reply = NULL;
  g_autoptr(DexFuture) deadline = NULL;

  args = json_object_new ();
  json_object_set_string_member (args, "session_id", session->daemon_id);
  json_object_set_int_member (args, "media_count", json_array_get_length (json_object_get_array_member (generation, "media_paths")));
  json_object_set_string_member (args, "input_json", generation_input (generation));
  deadline = dex_future_first (dex_ref (DEX_FUTURE (request->closed)),
                               dex_timeout_new_seconds (30), NULL);
  reply = model_varlink_unary (method, args, deadline, error);
  return reply != NULL;
}

enum {
  PROMPT_IMAGE = 1 << 0,
  PROMPT_AUDIO = 1 << 1,
  OTHER_ANNOTATION_IMAGE = 1 << 2,
};

static unsigned
classify_part (JsonNode *node, int64_t *screenshot_index, size_t media_count)
{
  const char *type;

  if (!node || !JSON_NODE_HOLDS_OBJECT (node))
    return 0;
  type = json_object_get_string_member_with_default (json_node_get_object (node), "type", "");
  if (g_str_equal (type, "input_image"))
    {
      if (screenshot_index)
        {
          JsonObject *part;
          int64_t index;
          part = json_node_get_object (node);
          index = json_object_get_int_member_with_default (part, "fd_index", -1);
          if (index < 0 || (uint64_t) index >= media_count ||
              (*screenshot_index >= 0 && *screenshot_index != index) ||
              g_ascii_strcasecmp (json_object_get_string_member_with_default (part, "mime_type", ""), "image/png") != 0)
            return OTHER_ANNOTATION_IMAGE;
          *screenshot_index = index;
        }
      return PROMPT_IMAGE;
    }
  if (g_str_equal (type, "input_audio"))
    return PROMPT_AUDIO;
  return 0;
}

static unsigned
classify_prompt_media (JsonObject *args, int64_t *screenshot_index, GError **error)
{
  g_autoptr(JsonParser) parser = NULL;
  JsonNode *root;
  unsigned kinds = 0;
  size_t media_count;

  media_count = json_array_get_length (json_object_get_array_member (args, "media_paths"));
  parser = json_parser_new ();
  if (!json_parser_load_from_data (parser, generation_input (args), -1, NULL))
    {
      g_set_error_literal (error, XDG_DESKTOP_PORTAL_ERROR,
                           XDG_DESKTOP_PORTAL_ERROR_INVALID_ARGUMENT, "Invalid media prompt JSON");
      return 0;
    }
  root = json_parser_get_root (parser);
  if (root && JSON_NODE_HOLDS_ARRAY (root))
    {
      JsonArray *items;

      items = json_node_get_array (root);
      for (size_t i = 0; i < json_array_get_length (items); i++)
        {
          JsonNode *item;
          JsonNode *content;

          item = json_array_get_element (items, i);
          if (!JSON_NODE_HOLDS_OBJECT (item))
            continue;
          content = json_object_get_member (json_node_get_object (item), "content");
          if (content && JSON_NODE_HOLDS_ARRAY (content))
            {
              JsonArray *parts;

              parts = json_node_get_array (content);
              for (size_t j = 0; j < json_array_get_length (parts); j++)
                kinds |= classify_part (json_array_get_element (parts, j), screenshot_index, media_count);
            }
          else
            kinds |= classify_part (item, screenshot_index, media_count);
        }
    }
  if (screenshot_index && (!(kinds & PROMPT_IMAGE) || (kinds & OTHER_ANNOTATION_IMAGE)))
    {
      g_set_error_literal (error, XDG_DESKTOP_PORTAL_ERROR, XDG_DESKTOP_PORTAL_ERROR_INVALID_ARGUMENT,
                           "Annotation requires a single PNG screenshot");
      return 0;
    }
  if (kinds == 0)
    g_set_error_literal (error, XDG_DESKTOP_PORTAL_ERROR,
                         XDG_DESKTOP_PORTAL_ERROR_INVALID_ARGUMENT, "Missing media content parts");
  return kinds;
}

static gboolean
authorize_prompt_media (ModelRequest *request, ModelSession *session, JsonObject *args,
                        unsigned kinds, GError **error)
{
  static const struct {
    unsigned kind;
    const char *method;
  } media[] = {
    { PROMPT_IMAGE, "aileron.Inference.EnableImageInput" },
    { PROMPT_AUDIO, "aileron.Inference.EnableAudioInput" },
  };
  if (kinds & PROMPT_IMAGE)
    {
      if (!xdp_context_is_experimental_portal_enabled (request->context, "Vision1"))
        {
          g_set_error_literal (error, XDG_DESKTOP_PORTAL_ERROR, XDG_DESKTOP_PORTAL_ERROR_NOT_ALLOWED,
                               "Vision1 is disabled");
          return FALSE;
        }
      if (!xdp_entitlements_check (xdp_app_info_get_entitlements (request->app_info), error,
                                   XDP_ENTITLEMENT_VISION, 0))
        return FALSE;
    }
  for (size_t i = 0; i < G_N_ELEMENTS (media); i++)
    {
      if (!(kinds & media[i].kind))
        continue;
      const char *method = media[i].method;
      if (!enable_media_input (request, session, args, method, error) &&
          (request->closed_seen || !should_retry_after_permission_prompt (request, session->parent_window, session->use_case, error) ||
           !enable_media_input (request, session, args, method, error)))
        return FALSE;
    }
  return TRUE;
}

void
model_request_run (ModelRequest *request, ModelSession *session, const char *method, JsonObject *args)
{
  static DexLimiter *background;
  static unsigned active_prewarm, media_calls, pending_media_calls;
  DexLimiter *workers = data_workers ();
  g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) results = NULL;
  g_autoptr(ModelSession) speech = NULL;
  g_autoptr(GString) spoken_text = NULL;
  bool spoken = g_str_equal (method, "StreamSpokenResponse");
  bool generated;
  gboolean synth = g_str_equal (method, "StreamSynthesize");
  gboolean measuring = g_str_equal (method, "MeasureRequest");
  gboolean prewarming = g_str_equal (method, "Prewarm");
  gboolean prewarm_claimed = FALSE, synthesis_claimed = FALSE;
  unsigned *media_slot = NULL;
  unsigned prompt_media = 0;
  DexFuture *closed = DEX_FUTURE (request->closed);
  JsonNode *options = json_object_get_member (args, "options");

  if (spoken)
    {
      if (!xdp_context_is_experimental_portal_enabled (request->context, "SpokenLanguage1"))
        {
          g_set_error_literal (&error, XDG_DESKTOP_PORTAL_ERROR, XDG_DESKTOP_PORTAL_ERROR_NOT_ALLOWED,
                               "SpokenLanguage1 is disabled");
          goto out;
        }
      if (!xdp_entitlements_check (xdp_app_info_get_entitlements (request->app_info), &error,
                                   XDP_ENTITLEMENT_SPOKEN_LANGUAGE, 0))
        goto out;
    }
  /* Cancelled media calls release their inference slots immediately, but
   * keep their published descriptors until the peer replies or disconnects.
   * Bound those socket/descriptor lifetimes independently of inference. */
  if (request->has_media)
    {
      unsigned *pool = &media_calls;
      if (json_object_has_member (args, "media_paths") && !g_str_equal (method, "StreamTranscribeClips"))
        {
          prompt_media = classify_prompt_media (args, request->annotation_media ? &request->screenshot_index : NULL, &error);
          if (!prompt_media)
            goto out;
          if (spoken || (prompt_media & ~session->enabled_prompt_media))
            pool = &pending_media_calls;
        }
      if (!claim_media_slot (pool, &error))
        goto out;
      media_slot = pool;
    }
  if (synth)
    {
      if (session->synthesizing)
        {
          g_dbus_error_set_dbus_error (&error, "org.freedesktop.DBus.Error.Failed",
                                       "aileron.Inference.InvalidInput: synthesis already in progress", NULL);
          goto out;
        }
      session->synthesizing = synthesis_claimed = TRUE;
    }
  if (prewarming)
    {
      if (active_prewarm >= 4)
        {
          g_dbus_error_set_dbus_error (&error, "org.freedesktop.DBus.Error.Failed",
                                       "aileron.Inference.ModelUnavailable: too many concurrent Prewarm operations", NULL);
          goto out;
        }
      active_prewarm++;
      prewarm_claimed = TRUE;
    }
  /* Dispatch numbered requests in session order before taking a global worker. */
  if (!dex_await (dex_future_first (dex_ref (closed), dex_limiter_acquire (session->inference_slot), NULL), &error))
    goto out;
  request->session_slot = session->inference_slot;
  if (prompt_media)
    {
      if (!authorize_prompt_media (request, session, args, prompt_media, &error))
        goto out;
      session->enabled_prompt_media |= prompt_media;
    }
  if (session->ending)
    {
      g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Session is closing");
      goto out;
    }
  if (session->retry_cancel)
    {
      g_clear_pointer (&session->cancelling, dex_unref);
      session->cancelling = cancel_daemon_request (session);
      session->retry_cancel = FALSE;
    }
  if (session->cancelling && !dex_await (dex_future_first (
        dex_ref (closed), dex_ref (session->cancelling), NULL), &error))
    {
      if (!request->closed_seen)
        session->retry_cancel = TRUE;
      goto out;
    }
  if (request->closed_seen)
    goto out;
  json_object_set_string_member (args, "session_id", session->daemon_id);
  gboolean streaming = g_str_has_prefix (method, "Stream");
  if (!prewarming && !measuring)
    {
      if (session->last_request_number == G_MAXINT64)
        {
          g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_FAILED, "Session request numbers exhausted");
          goto out;
        }
      json_object_set_int_member (args, "request_number", ++session->last_request_number);
    }
  if (spoken)
    {
      speech = g_object_new (MODEL_TYPE_SESSION, NULL);
      speech->use_case = g_strdup ("speech.synthesize");
      if (!open_daemon_session (speech, request, session->parent_window, NULL, session, &error))
        goto out;
      spoken_text = g_string_new (NULL);
    }
  if (media_slot == &pending_media_calls)
    {
      if (!claim_media_slot (&media_calls, &error))
        goto out;
      pending_media_calls--;
      media_slot = &media_calls;
    }
  if (options && g_str_equal (json_object_get_string_member_with_default (
             json_node_get_object (options), "execution_mode", ""), "background"))
    {
      if (!background)
        background = dex_limiter_new (8);
      if (!dex_await (dex_future_first (dex_ref (closed), dex_limiter_acquire (background), NULL), &error))
        goto out;
      request->background_slot = background;
    }
  if (!dex_await (dex_future_first (dex_ref (closed), dex_limiter_acquire (workers), NULL), &error))
    goto out;
  request->worker_slot = workers;
  if (request->closed_seen || session->ending)
    goto out;
  /* MeasureRequest is unnumbered. Drain its reply with the session slot held
   * so a session-wide cancellation cannot affect a subsequent request. */
  request->awaiting_unary_reply = prewarming || measuring;
  if (!prewarming)
    request->active_session = session;
  model_request_emit_signal (request, "ModelLoading",
    g_variant_new ("(oos)", model_request_get_handle (request), request->session_handle, "preparing model"));
  generated = model_stream_call (request, speech ? "StreamResponse" : method, args, streaming,
                                 request->has_media || request->awaiting_unary_reply,
                                 closed, spoken_text, &results, &error);
  if (speech && generated && !request->closed_seen)
    {
      g_autoptr(JsonObject) synthesis = NULL;
      g_autoptr(JsonObject) settings = NULL;
      g_autoptr(GVariant) unused = NULL;
      synthesis = json_object_new ();
      settings = json_object_new ();
      json_object_set_string_member (settings, "voice_id", "");
      json_object_set_string_member (settings, "language_hint", "");
      json_object_set_string_member (settings, "execution_mode", json_object_get_string_member_with_default (
        json_node_get_object (options), "execution_mode", "interactive"));
      json_object_set_object_member (synthesis, "options", g_steal_pointer (&settings));
      json_object_set_string_member (synthesis, "text", spoken_text->str);
      json_object_set_string_member (synthesis, "session_id", speech->daemon_id);
      json_object_set_int_member (synthesis, "request_number", ++speech->last_request_number);
      request->active_session = speech;
      model_stream_call (request, "StreamSynthesize", synthesis, TRUE, FALSE, closed, NULL, &unused, &error);
    }
  request->awaiting_unary_reply = FALSE;
  request->active_session = NULL;

out:
  release_worker_slots (request);
  if (media_slot)
    (*media_slot)--;
  if (prewarm_claimed)
    active_prewarm--;
  if (synthesis_claimed)
    session->synthesizing = FALSE;
  if (request->request_closed_seen || model_request_cancel_if_session_closed (request))
    return;
  if (error)
    {
      if (g_str_equal (method, "StreamTranscribeClips"))
        model_report_clip_error (&error, json_array_get_length (json_object_get_array_member (args, "media_paths")));
      model_request_emit_error (request, error);
    }
  else
    xdp_request_dex_emit_response (request->request, XDG_DESKTOP_PORTAL_RESPONSE_SUCCESS, results);
}

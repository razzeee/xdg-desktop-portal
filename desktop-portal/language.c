/* SPDX-License-Identifier: LGPL-2.1-or-later
 * SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
 */

#include "config.h"

#include "language.h"

#include <gio/gio.h>
#include <gio/gunixfdlist.h>

#include "model-session.h"
#include "model-stream.h"
#include "xdp-app-info.h"
#include "xdp-context.h"
#include "xdp-dbus-experimental.h"
#include "xdp-utils.h"

typedef struct _Language Language;
typedef struct _LanguageClass LanguageClass;

struct _Language
{
  XdpDbusLanguage1Skeleton parent_instance;

  XdpContext *context;
  XdpSessionDexStore *sessions;
};

struct _LanguageClass
{
  XdpDbusLanguage1SkeletonClass parent_class;
};

GType language_get_type (void);

static void language_iface_init (XdpDbusLanguage1Iface *iface);

G_DEFINE_TYPE_WITH_CODE (Language, language, XDP_DBUS_TYPE_LANGUAGE1_SKELETON,
                         G_IMPLEMENT_INTERFACE (XDP_DBUS_TYPE_LANGUAGE1,
                                                language_iface_init))

G_DEFINE_AUTOPTR_CLEANUP_FUNC (Language, g_object_unref)

static const char * const language_use_cases[] = {
  "language.summarize",
  "language.translate",
  "language.rephrase",
  "language.classify",
  "language.extract",
  "language.analyze",
  "language.embed",
  NULL,
};

static const char * const language_generation_use_cases[] = {
  "language.summarize",
  "language.translate",
  "language.rephrase",
  "language.extract",
  "language.analyze",
  NULL,
};

static const char * const language_classify_use_cases[] = { "language.classify", NULL };

static const char * const language_embed_use_cases[] = {
  "language.embed",
  NULL,
};

static gboolean
handle_language_get_use_case_availability (XdpDbusLanguage1      *object,
                                           GDBusMethodInvocation *invocation,
                                           const char            *arg_use_case,
                                           GVariant              *arg_options)
{
  XdpAppInfo *app_info = xdp_invocation_get_app_info (invocation);
  g_autoptr(GVariant) availability = NULL;
  g_autoptr(GError) error = NULL;

  if (!model_availability_options_validate (arg_options, &error))
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  if (!model_use_case_is_supported (arg_use_case, language_use_cases))
    {
      availability = model_unsupported_use_case_availability (arg_use_case);

      xdp_dbus_language1_complete_get_use_case_availability (
        object,
        invocation,
        availability);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  availability = model_get_use_case_availability (
    xdp_app_info_get_id (app_info),
    arg_use_case,
    &error);
  if (availability == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  xdp_dbus_language1_complete_get_use_case_availability (
    object,
    invocation,
    availability);
  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

static gboolean
handle_language_create_session (XdpDbusLanguage1      *object,
                                GDBusMethodInvocation *invocation,
                                const char            *arg_parent_window,
                                const char            *arg_use_case,
                                const char            *arg_instructions,
                                GVariant              *arg_options)
{
  Language *language = (Language *) object;
  XdpAppInfo *app_info = xdp_invocation_get_app_info (invocation);
  g_autoptr(ModelSession) session = NULL;
  g_autoptr(ModelRequest) request = NULL;
  g_autoptr(GError) error = NULL;
  XdpSessionDex *session_dex;

  if (!model_validate_use_case_for_session (invocation,
                                            arg_use_case,
                                            language_use_cases))
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  if (!model_session_options_validate (arg_options, &error))
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  session = model_session_create (language->context,
                                  app_info,
                                  G_DBUS_INTERFACE_SKELETON (language),
                                  arg_use_case,
                                  arg_options,
                                  &error);
  if (session == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  session_dex = model_session_get_session (session);
  request = model_request_new (language->context,
                               app_info,
                               G_DBUS_INTERFACE_SKELETON (language),
                               session_dex,
                               arg_options,
                               &error);
  if (request == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  xdp_dbus_language1_complete_create_session (object,
                                             invocation,
                                             model_request_get_handle (request));

  if (!model_session_open (session, request, arg_parent_window, arg_instructions))
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  if (model_request_emit_session_response (request, session_dex))
    xdp_session_dex_store_take_session (language->sessions,
                                        g_steal_pointer (&session));

  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

static gboolean
handle_language_prewarm (XdpDbusLanguage1      *object,
                         GDBusMethodInvocation *invocation,
                         const char            *arg_session_handle,
                         GVariant              *arg_options)
{
  Language *language = (Language *) object;
  XdpAppInfo *app_info = xdp_invocation_get_app_info (invocation);
  g_autoptr(ModelSession) session = NULL;
  g_autoptr(ModelRequest) request = NULL;
  g_autoptr(GError) error = NULL;

  session = model_session_lookup (language->sessions,
                                  invocation,
                                  arg_session_handle);
  if (session == NULL)
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  if (!model_prewarm_options_validate (arg_options, &error))
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  request = model_request_new (language->context,
                               app_info,
                               G_DBUS_INTERFACE_SKELETON (language),
                               model_session_get_session (session),
                               arg_options,
                               &error);
  if (request == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  g_autoptr(JsonObject) args = json_object_new ();
  xdp_dbus_language1_complete_prewarm (object,
                                      invocation,
                                      model_request_get_handle (request));
  model_request_run (request, session, "Prewarm", args);

  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

static gboolean
handle_language_get_reasoning_capabilities (XdpDbusLanguage1      *object,
                                            GDBusMethodInvocation *invocation,
                                            const char            *arg_session_handle,
                                            GVariant              *arg_options)
{
  Language *language = (Language *) object;
  XdpAppInfo *app_info = xdp_invocation_get_app_info (invocation);
  g_autoptr(ModelSession) session = NULL;
  g_autoptr(ModelRequest) request = NULL;
  g_autoptr(GError) error = NULL;

  session = model_session_lookup (language->sessions, invocation, arg_session_handle);
  if (session == NULL)
    return G_DBUS_METHOD_INVOCATION_HANDLED;
  if (!model_session_ensure_use_case (invocation, session, "GetReasoningCapabilities",
                                      language_generation_use_cases))
    return G_DBUS_METHOD_INVOCATION_HANDLED;
  if (!model_prewarm_options_validate (arg_options, &error))
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }
  request = model_request_new (language->context, app_info,
                                G_DBUS_INTERFACE_SKELETON (language),
                                model_session_get_session (session), arg_options, &error);
  if (request == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }
  g_autoptr(JsonObject) args = json_object_new ();
  xdp_dbus_language1_complete_get_reasoning_capabilities (object, invocation,
                                                        model_request_get_handle (request));
  model_request_run (request, session, "GetReasoningCapabilities", args);
  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

static gboolean
handle_language_measure_request (XdpDbusLanguage1      *object,
                                 GDBusMethodInvocation *invocation,
                                 GUnixFDList           *fd_list,
                                 const char            *arg_session_handle,
                                 const char            *arg_input_json,
                                 GVariant              *arg_media_fds,
                                 gboolean              arg_guided,
                                 GVariant              *arg_fields,
                                 GVariant              *arg_tools,
                                 GVariant              *arg_options)
{
  Language *language = (Language *) object;
  XdpAppInfo *app_info = xdp_invocation_get_app_info (invocation);
  g_autoptr(ModelSession) session = NULL;
  g_autoptr(ModelRequest) request = NULL;
  g_autoptr(GVariant) options = NULL;
  g_autoptr(GPtrArray) sealed_fds = NULL;
  g_autoptr(JsonObject) args = NULL;
  g_autoptr(GError) error = NULL;

  session = model_session_lookup (language->sessions, invocation, arg_session_handle);
  if (session == NULL)
    return G_DBUS_METHOD_INVOCATION_HANDLED;
  if (!model_session_ensure_use_case (invocation, session, "MeasureRequest",
                                      language_generation_use_cases))
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  if (!arg_guided && (g_variant_n_children (arg_fields) != 0 ||
                      g_variant_n_children (arg_tools) != 0))
    {
      g_dbus_method_invocation_return_error_literal (invocation, G_DBUS_ERROR,
                                                      G_DBUS_ERROR_INVALID_ARGS,
                                                      "fields and tools require guided=true");
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  options = model_generation_options_from_vardict (arg_options, arg_guided, &error);
  if (options == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  sealed_fds = model_seal_fds (arg_media_fds, fd_list, &error);
  if (sealed_fds == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  request = model_request_new (language->context,
                                app_info,
                                G_DBUS_INTERFACE_SKELETON (language),
                                model_session_get_session (session),
                                arg_options,
                                &error);
  if (request == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  args = json_object_new ();
  json_object_set_string_member (args, "input_json", arg_input_json);
  json_object_set_boolean_member (args, "guided", arg_guided);
  json_object_set_member (args, "options", json_gvariant_serialize (options));
  model_request_set_media_paths (request, args, sealed_fds);
  model_set_guided_arguments (args, arg_fields, arg_tools, NULL);
  xdp_dbus_language1_complete_measure_request (object, invocation, NULL,
                                              model_request_get_handle (request));
  model_request_run (request, session, "MeasureRequest", args);

  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

static gboolean
handle_language_stream_response (XdpDbusLanguage1      *object,
                                 GDBusMethodInvocation *invocation,
                                 GUnixFDList           *fd_list,
                                 const char            *arg_session_handle,
                                 const char            *arg_input_json,
                                 GVariant              *arg_media_fds,
                                 GVariant              *arg_options)
{
  Language *language = (Language *) object;
  XdpAppInfo *app_info = xdp_invocation_get_app_info (invocation);
  g_autoptr(ModelSession) session = NULL;
  g_autoptr(ModelRequest) request = NULL;
  g_autoptr(GVariant) options = NULL;
  g_autoptr(GPtrArray) sealed_fds = NULL;
  g_autoptr(GError) error = NULL;

  session = model_session_lookup (language->sessions,
                                  invocation,
                                  arg_session_handle);
  if (session == NULL)
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  const char *method = g_dbus_method_invocation_get_method_name (invocation);
  gboolean annotate = g_str_equal (method, "StreamAnnotate");
  if (!model_session_ensure_use_case (invocation,
                                      session,
                                      method,
                                      language_generation_use_cases))
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  options = model_generation_options_from_vardict (arg_options, FALSE, &error);
  if (options == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  sealed_fds = model_seal_fds (arg_media_fds, fd_list, &error);
  if (!sealed_fds)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  request = model_request_new (language->context,
                               app_info,
                               G_DBUS_INTERFACE_SKELETON (language),
                               model_session_get_session (session),
                               arg_options,
                               &error);
  if (request == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  g_autoptr(JsonObject) args = json_object_new ();
  json_object_set_member (args, "options", json_gvariant_serialize (options));
  model_request_set_media_paths (request, args, sealed_fds);
  json_object_set_string_member (args, "input_json", arg_input_json);
  if (annotate)
    {
      xdp_dbus_language1_complete_stream_annotate (object, invocation, NULL, model_request_get_handle (request));
      if (!sealed_fds->len)
        {
          g_set_error_literal (&error, XDG_DESKTOP_PORTAL_ERROR, XDG_DESKTOP_PORTAL_ERROR_INVALID_ARGUMENT,
                               "Annotation requires a PNG screenshot");
          model_request_emit_error (request, error);
          return G_DBUS_METHOD_INVOCATION_HANDLED;
        }
      model_request_set_annotation_source (request, g_ptr_array_index (sealed_fds, 0));
    }
  else if (g_str_equal (method, "StreamSpokenResponse"))
    xdp_dbus_language1_complete_stream_spoken_response (object, invocation, NULL, model_request_get_handle (request));
  else
    xdp_dbus_language1_complete_stream_response (object, invocation, NULL, model_request_get_handle (request));
  model_request_run (request, session, method, args);

  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

static gboolean
handle_language_stream_respond_guided (XdpDbusLanguage1      *object,
                                       GDBusMethodInvocation *invocation,
                                       GUnixFDList           *fd_list,
                                       const char            *arg_session_handle,
                                       const char            *arg_prompt,
                                       GVariant              *arg_media_fds,
                                       GVariant              *arg_fields,
                                       GVariant              *arg_tools,
                                       GVariant              *arg_options)
{
  Language *language = (Language *) object;
  XdpAppInfo *app_info = xdp_invocation_get_app_info (invocation);
  g_autoptr(ModelSession) session = NULL;
  g_autoptr(ModelRequest) request = NULL;
  g_autoptr(GVariant) options = NULL;
  g_autoptr(GPtrArray) sealed_fds = NULL;
  g_autoptr(GError) error = NULL;

  session = model_session_lookup (language->sessions,
                                  invocation,
                                  arg_session_handle);
  if (session == NULL)
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  if (!model_session_ensure_use_case (invocation,
                                      session,
                                      "StreamRespondGuided",
                                      language_generation_use_cases))
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  options = model_generation_options_from_vardict (arg_options, TRUE, &error);
  if (options == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  sealed_fds = model_seal_fds (arg_media_fds, fd_list, &error);
  if (!sealed_fds)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  request = model_request_new (language->context,
                               app_info,
                               G_DBUS_INTERFACE_SKELETON (language),
                               model_session_get_session (session),
                               arg_options,
                               &error);
  if (request == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  g_autoptr(JsonObject) args = json_object_new ();
  json_object_set_member (args, "options", json_gvariant_serialize (options));
  model_request_set_media_paths (request, args, sealed_fds);
  json_object_set_string_member (args, "prompt", arg_prompt);
  model_set_guided_arguments (args, arg_fields, arg_tools, NULL);
  xdp_dbus_language1_complete_stream_respond_guided (
    object,
    invocation,
    NULL,
    model_request_get_handle (request));
  model_request_run (request, session, "StreamRespondGuided", args);

  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

static gboolean
handle_language_stream_submit_tool_results_guided (
  XdpDbusLanguage1       *object,
  GDBusMethodInvocation *invocation,
  GUnixFDList           *fd_list,
  const char            *arg_session_handle,
  const char            *arg_prompt,
  GVariant              *arg_media_fds,
  GVariant              *arg_results,
  GVariant              *arg_fields,
  GVariant              *arg_tools,
  GVariant              *arg_options)
{
  Language *language = (Language *) object;
  XdpAppInfo *app_info = xdp_invocation_get_app_info (invocation);
  g_autoptr(ModelSession) session = NULL;
  g_autoptr(ModelRequest) request = NULL;
  g_autoptr(GVariant) options = NULL;
  g_autoptr(GPtrArray) sealed_fds = NULL;
  g_autoptr(GError) error = NULL;

  session = model_session_lookup (language->sessions,
                                  invocation,
                                  arg_session_handle);
  if (session == NULL)
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  if (!model_session_ensure_use_case (
        invocation,
        session,
        "StreamSubmitToolResultsGuided",
        language_generation_use_cases))
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  options = model_generation_options_from_vardict (arg_options, TRUE, &error);
  if (options == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  sealed_fds = model_seal_fds (arg_media_fds, fd_list, &error);
  if (!sealed_fds)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  request = model_request_new (language->context,
                               app_info,
                               G_DBUS_INTERFACE_SKELETON (language),
                               model_session_get_session (session),
                               arg_options,
                               &error);
  if (request == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  g_autoptr(JsonObject) args = json_object_new ();
  json_object_set_member (args, "options", json_gvariant_serialize (options));
  model_request_set_media_paths (request, args, sealed_fds);
  json_object_set_string_member (args, "prompt", arg_prompt);
  model_set_guided_arguments (args, arg_fields, arg_tools, arg_results);
  xdp_dbus_language1_complete_stream_submit_tool_results_guided (
    object,
    invocation,
    NULL,
    model_request_get_handle (request));
  model_request_run (request, session, "StreamSubmitToolResultsGuided", args);

  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

static gboolean
run_text_request (XdpDbusLanguage1      *object,
                  GDBusMethodInvocation *invocation,
                  const char            *arg_session_handle,
                  GVariant              *arg_options,
                  const char            *method,
                  const char * const    *use_cases,
                  JsonObject            *args)
{
  Language *language = (Language *) object;
  XdpAppInfo *app_info = xdp_invocation_get_app_info (invocation);
  g_autoptr(ModelSession) session = NULL;
  g_autoptr(ModelRequest) request = NULL;
  g_autoptr(JsonObject) options = NULL;
  g_autoptr(GError) error = NULL;

  session = model_session_lookup (language->sessions,
                                  invocation,
                                  arg_session_handle);
  if (session == NULL)
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  if (!model_session_ensure_use_case (invocation,
                                      session,
                                      method,
                                      use_cases))
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  options = model_request_options_from_vardict (arg_options, &error);
  if (options == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  request = model_request_new (language->context,
                               app_info,
                               G_DBUS_INTERFACE_SKELETON (language),
                               model_session_get_session (session),
                               arg_options,
                               &error);
  if (request == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  json_object_set_object_member (args, "options", g_steal_pointer (&options));
  g_dbus_method_invocation_return_value (invocation, g_variant_new ("(o)", model_request_get_handle (request)));
  model_request_run (request, session, method, args);
  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

static gboolean
has_text (const char *text)
{
  if (text == NULL)
    return FALSE;

  for (; *text; text = g_utf8_next_char (text))
    if (!g_unichar_isspace (g_utf8_get_char (text)))
      return TRUE;

  return FALSE;
}

static gboolean
valid_question (JsonObject *question)
{
  const char *type;
  JsonNode *criteria;
  JsonObjectIter iter;
  const char *label;
  JsonNode *description;

  if (!has_text (json_object_get_string_member_with_default (question, "instructions", NULL)))
    return FALSE;

  type = json_object_get_string_member_with_default (question, "type", NULL);
  criteria = json_object_get_member (question, "criteria");
  if (g_strcmp0 (type, "noul") == 0)
    {
      JsonObject *options;

      if (criteria == NULL || JSON_NODE_HOLDS_NULL (criteria))
        return TRUE;
      if (!JSON_NODE_HOLDS_OBJECT (criteria))
        return FALSE;
      options = json_node_get_object (criteria);
      return json_object_get_size (options) == 2 &&
             json_object_get_string_member_with_default (options, "true", NULL) != NULL &&
             json_object_get_string_member_with_default (options, "false", NULL) != NULL;
    }
  if (g_strcmp0 (type, "score") == 0 && criteria != NULL && JSON_NODE_HOLDS_ARRAY (criteria))
    {
      JsonArray *levels;
      size_t length;

      levels = json_node_get_array (criteria);
      length = json_array_get_length (levels);
      if (length < 2 || length > 10)
        return FALSE;
      for (size_t i = 0; i < length; i++)
        if (json_node_get_value_type (json_array_get_element (levels, i)) != G_TYPE_STRING)
          return FALSE;
      return TRUE;
    }
  if (g_strcmp0 (type, "choice") != 0 || criteria == NULL || !JSON_NODE_HOLDS_OBJECT (criteria) ||
      json_object_get_size (json_node_get_object (criteria)) < 2 ||
      json_object_get_size (json_node_get_object (criteria)) > 52)
    return FALSE;
  json_object_iter_init (&iter, json_node_get_object (criteria));
  while (json_object_iter_next (&iter, &label, &description))
    if (!has_text (label) || (!JSON_NODE_HOLDS_NULL (description) &&
                              json_node_get_value_type (description) != G_TYPE_STRING))
      return FALSE;
  return TRUE;
}

static gboolean
valid_questions (const char *json)
{
  g_autoptr(JsonNode) root = NULL;
  JsonObjectIter iter;
  const char *name;
  JsonNode *question;

  root = json_from_string (json, NULL);
  if (root == NULL || !JSON_NODE_HOLDS_OBJECT (root) || json_object_get_size (json_node_get_object (root)) == 0)
    return FALSE;
  json_object_iter_init (&iter, json_node_get_object (root));
  while (json_object_iter_next (&iter, &name, &question))
    if (!has_text (name) || !JSON_NODE_HOLDS_OBJECT (question) ||
        !valid_question (json_node_get_object (question)))
      return FALSE;
  return TRUE;
}

static gboolean
handle_language_stream_embed (XdpDbusLanguage1      *object,
                              GDBusMethodInvocation *invocation,
                              const char            *session,
                              const char            *text,
                              GVariant              *options)
{
  g_autoptr(JsonObject) args = NULL;

  args = json_object_new ();
  json_object_set_string_member (args, "text", text);
  return run_text_request (object, invocation, session, options, "StreamEmbed",
                           language_embed_use_cases, args);
}

static gboolean
handle_language_stream_classify (XdpDbusLanguage1      *object,
                                 GDBusMethodInvocation *invocation,
                                 const char            *session,
                                 const char            *text,
                                 const char            *questions_json,
                                 GVariant              *options)
{
  g_autoptr(JsonObject) args = NULL;

  if (!has_text (text) || !valid_questions (questions_json))
    {
      g_dbus_method_invocation_return_error_literal (invocation, XDG_DESKTOP_PORTAL_ERROR,
                                                     XDG_DESKTOP_PORTAL_ERROR_INVALID_ARGUMENT,
                                                     "Classification requires text and a non-empty questions object");
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  args = json_object_new ();
  json_object_set_string_member (args, "text", text);
  json_object_set_string_member (args, "questions_json", questions_json);
  return run_text_request (object, invocation, session, options, "StreamClassify",
                           language_classify_use_cases, args);
}

static void
language_iface_init (XdpDbusLanguage1Iface *iface)
{
  iface->handle_get_use_case_availability = handle_language_get_use_case_availability;
  iface->handle_create_session = handle_language_create_session;
  iface->handle_prewarm = handle_language_prewarm;
  iface->handle_get_reasoning_capabilities = handle_language_get_reasoning_capabilities;
  iface->handle_measure_request = handle_language_measure_request;
  iface->handle_stream_response = handle_language_stream_response;
  iface->handle_stream_respond_guided = handle_language_stream_respond_guided;
  iface->handle_stream_annotate = handle_language_stream_response;
  iface->handle_stream_spoken_response = handle_language_stream_response;
  iface->handle_stream_submit_tool_results_guided = handle_language_stream_submit_tool_results_guided;
  iface->handle_stream_embed = handle_language_stream_embed;
  iface->handle_stream_classify = handle_language_stream_classify;
}

static void
language_dispose (GObject *object)
{
  Language *language = (Language *) object;

  g_clear_object (&language->sessions);

  G_OBJECT_CLASS (language_parent_class)->dispose (object);
}

static void
language_init (Language *language)
{
}

static void
language_class_init (LanguageClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->dispose = language_dispose;
}

static Language *
language_new (XdpContext *context)
{
  Language *language;

  language = g_object_new (language_get_type (), NULL);
  language->context = context;
  language->sessions = model_session_store_new ();

  xdp_dbus_language1_set_version (XDP_DBUS_LANGUAGE1 (language), 5);

  return language;
}

void
init_language (XdpContext *context)
{
  g_autoptr(Language) language = NULL;

  if (!xdp_context_is_experimental_portal_enabled (context, "Language1"))
    return;

  language = language_new (context);
  xdp_context_take_and_export_portal (
    context,
    G_DBUS_INTERFACE_SKELETON (g_steal_pointer (&language)),
    XDP_ENTITLEMENT_LANGUAGE,
    XDP_CONTEXT_EXPORT_FLAGS_RUN_IN_FIBER);
}

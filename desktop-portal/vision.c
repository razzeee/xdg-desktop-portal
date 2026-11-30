/* SPDX-License-Identifier: LGPL-2.1-or-later
 * SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
 */

#include "config.h"

#include "vision.h"

#include <gio/gio.h>
#include <gio/gunixfdlist.h>

#include "model-session.h"
#include "model-stream.h"
#include "xdp-app-info.h"
#include "xdp-context.h"
#include "xdp-dbus-experimental.h"
#include "xdp-utils.h"

typedef struct _Vision Vision;
typedef struct _VisionClass VisionClass;

struct _Vision
{
  XdpDbusVision1Skeleton parent_instance;

  XdpContext *context;
  XdpSessionDexStore *sessions;
};

struct _VisionClass
{
  XdpDbusVision1SkeletonClass parent_class;
};

GType vision_get_type (void);

static void vision_iface_init (XdpDbusVision1Iface *iface);

G_DEFINE_TYPE_WITH_CODE (Vision, vision, XDP_DBUS_TYPE_VISION1_SKELETON,
                         G_IMPLEMENT_INTERFACE (XDP_DBUS_TYPE_VISION1,
                                                vision_iface_init))

G_DEFINE_AUTOPTR_CLEANUP_FUNC (Vision, g_object_unref)

static const char * const vision_use_cases[] = {
  "vision.describe",
  "vision.ocr",
  "vision.detect",
  "vision.segment",
  "vision.depth",
  NULL,
};

static const char * const vision_describe_use_cases[] = {
  "vision.describe",
  NULL,
};

static const char * const vision_ocr_use_cases[] = {
  "vision.ocr",
  NULL,
};

static const char * const vision_detect_use_cases[] = {
  "vision.detect",
  NULL,
};

static const char * const vision_segment_use_cases[] = {
  "vision.segment",
  NULL,
};

static const char * const vision_depth_use_cases[] = {
  "vision.depth",
  NULL,
};

static gboolean
handle_vision_get_use_case_availability (XdpDbusVision1        *object,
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

  if (!model_use_case_is_supported (arg_use_case, vision_use_cases))
    {
      availability = model_unsupported_use_case_availability (arg_use_case);

      xdp_dbus_vision1_complete_get_use_case_availability (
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

  xdp_dbus_vision1_complete_get_use_case_availability (
    object,
    invocation,
    availability);
  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

static gboolean
handle_vision_create_session (XdpDbusVision1        *object,
                              GDBusMethodInvocation *invocation,
                              const char            *arg_parent_window,
                              const char            *arg_use_case,
                              const char            *arg_instructions,
                              GVariant              *arg_options)
{
  Vision *vision = (Vision *) object;
  XdpAppInfo *app_info = xdp_invocation_get_app_info (invocation);
  g_autoptr(ModelSession) session = NULL;
  g_autoptr(ModelRequest) request = NULL;
  g_autoptr(GError) error = NULL;
  XdpSessionDex *dex_session;

  if (!model_validate_use_case_for_session (invocation,
                                            arg_use_case,
                                            vision_use_cases))
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  if (!model_session_options_validate (arg_options, &error))
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  session = model_session_create (vision->context,
                                  app_info,
                                  G_DBUS_INTERFACE_SKELETON (object),
                                  arg_use_case,
                                  arg_options,
                                  &error);
  if (session == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  dex_session = model_session_get_session (session);
  request = model_request_new (vision->context,
                               app_info,
                               G_DBUS_INTERFACE_SKELETON (object),
                               dex_session,
                               arg_options,
                               &error);
  if (request == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  xdp_dbus_vision1_complete_create_session (object,
                                           invocation,
                                           model_request_get_handle (request));

  if (!model_session_open (session, request, arg_parent_window, arg_instructions))
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  if (model_request_emit_session_response (request, dex_session))
    xdp_session_dex_store_take_session (vision->sessions,
                                        g_steal_pointer (&session));

  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

static gboolean
handle_vision_prewarm (XdpDbusVision1        *object,
                       GDBusMethodInvocation *invocation,
                       const char            *arg_session_handle,
                       GVariant              *arg_options)
{
  Vision *vision = (Vision *) object;
  XdpAppInfo *app_info = xdp_invocation_get_app_info (invocation);
  g_autoptr(ModelSession) session = NULL;
  g_autoptr(ModelRequest) request = NULL;
  g_autoptr(GError) error = NULL;

  session = model_session_lookup (vision->sessions,
                                  invocation,
                                  arg_session_handle);
  if (session == NULL)
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  if (!model_prewarm_options_validate (arg_options, &error))
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  request = model_request_new (vision->context,
                               app_info,
                               G_DBUS_INTERFACE_SKELETON (object),
                               model_session_get_session (session),
                               arg_options,
                               &error);
  if (request == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  g_autoptr(JsonObject) args = json_object_new ();
  xdp_dbus_vision1_complete_prewarm (object,
                                    invocation,
                                    model_request_get_handle (request));
  model_request_run (request, session, "Prewarm", args);

  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

static JsonObject *
vision_stream_args (ModelRequest *request,
                    XdpSealedFd  *image,
                    const char   *instructions,
                    JsonObject   *options)
{
  JsonObject *args = json_object_new ();
  json_object_set_object_member (args, "options", json_object_ref (options));
  model_request_set_media_path (request, args, "image_path", image);
  json_object_set_string_member (args, "instructions", instructions);
  return args;
}

static gboolean
handle_vision_stream_describe (XdpDbusVision1        *object,
                               GDBusMethodInvocation *invocation,
                               GUnixFDList           *fd_list,
                               const char            *arg_session_handle,
                               GVariant              *arg_image_fd,
                               const char            *arg_instructions,
                               GVariant              *arg_options)
{
  Vision *vision = (Vision *) object;
  XdpAppInfo *app_info = xdp_invocation_get_app_info (invocation);
  g_autoptr(ModelSession) session = NULL;
  g_autoptr(ModelRequest) request = NULL;
  g_autoptr(JsonObject) options = NULL;
  g_autoptr(XdpSealedFd) sealed_image = NULL;
  g_autoptr(GError) error = NULL;

  session = model_session_lookup (vision->sessions,
                                  invocation,
                                  arg_session_handle);
  if (session == NULL)
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  if (!model_session_ensure_use_case (invocation,
                                      session,
                                      "StreamDescribe",
                                      vision_describe_use_cases))
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  options = model_request_options_from_vardict (arg_options, &error);
  if (options == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  sealed_image = model_seal_fd (arg_image_fd, fd_list, &error);
  if (!sealed_image)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  request = model_request_new (vision->context,
                               app_info,
                               G_DBUS_INTERFACE_SKELETON (object),
                               model_session_get_session (session),
                               arg_options,
                               &error);
  if (request == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  g_autoptr(JsonObject) args = vision_stream_args (request, sealed_image, arg_instructions, options);
  xdp_dbus_vision1_complete_stream_describe (
    object,
    invocation,
    NULL,
    model_request_get_handle (request));
  model_request_run (request, session, "StreamDescribe", args);

  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

static gboolean
handle_vision_stream_ocr (XdpDbusVision1        *object,
                          GDBusMethodInvocation *invocation,
                          GUnixFDList           *fd_list,
                          const char            *arg_session_handle,
                          GVariant              *arg_image_fd,
                          const char            *arg_instructions,
                          GVariant              *arg_options)
{
  Vision *vision = (Vision *) object;
  XdpAppInfo *app_info = xdp_invocation_get_app_info (invocation);
  g_autoptr(ModelSession) session = NULL;
  g_autoptr(ModelRequest) request = NULL;
  g_autoptr(JsonObject) options = NULL;
  g_autoptr(XdpSealedFd) sealed_image = NULL;
  g_autoptr(GError) error = NULL;

  session = model_session_lookup (vision->sessions,
                                  invocation,
                                  arg_session_handle);
  if (session == NULL)
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  if (!model_session_ensure_use_case (invocation,
                                      session,
                                      "StreamOcr",
                                      vision_ocr_use_cases))
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  options = model_request_options_from_vardict (arg_options, &error);
  if (options == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  sealed_image = model_seal_fd (arg_image_fd, fd_list, &error);
  if (!sealed_image)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  request = model_request_new (vision->context,
                               app_info,
                               G_DBUS_INTERFACE_SKELETON (object),
                               model_session_get_session (session),
                               arg_options,
                               &error);
  if (request == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  g_autoptr(JsonObject) args = vision_stream_args (request, sealed_image, arg_instructions, options);
  xdp_dbus_vision1_complete_stream_ocr (object,
                                       invocation,
                                       NULL,
                                       model_request_get_handle (request));
  model_request_run (request, session, "StreamOcr", args);

  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

static gboolean
handle_vision_stream_detect (XdpDbusVision1        *object,
                             GDBusMethodInvocation *invocation,
                             GUnixFDList           *fd_list,
                             const char            *arg_session_handle,
                             GVariant              *arg_image_fd,
                             const char            *arg_instructions,
                             GVariant              *arg_options)
{
  Vision *vision = (Vision *) object;
  XdpAppInfo *app_info = xdp_invocation_get_app_info (invocation);
  g_autoptr(ModelSession) session = NULL;
  g_autoptr(ModelRequest) request = NULL;
  g_autoptr(JsonObject) options = NULL;
  g_autoptr(XdpSealedFd) sealed_image = NULL;
  g_autoptr(GError) error = NULL;

  session = model_session_lookup (vision->sessions,
                                  invocation,
                                  arg_session_handle);
  if (session == NULL)
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  if (!model_session_ensure_use_case (invocation,
                                      session,
                                      "StreamDetect",
                                      vision_detect_use_cases))
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  options = model_request_options_from_vardict (arg_options, &error);
  if (options == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  sealed_image = model_seal_fd (arg_image_fd, fd_list, &error);
  if (!sealed_image)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  request = model_request_new (vision->context,
                               app_info,
                               G_DBUS_INTERFACE_SKELETON (object),
                               model_session_get_session (session),
                               arg_options,
                               &error);
  if (request == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  g_autoptr(JsonObject) args = vision_stream_args (request, sealed_image, arg_instructions, options);
  xdp_dbus_vision1_complete_stream_detect (object,
                                          invocation,
                                          NULL,
                                          model_request_get_handle (request));
  model_request_run (request, session, "StreamDetect", args);

  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

static gboolean
handle_vision_stream_segment (XdpDbusVision1        *object,
                              GDBusMethodInvocation *invocation,
                              GUnixFDList           *fd_list,
                              const char            *arg_session_handle,
                              GVariant              *arg_image_fd,
                              const char            *arg_instructions,
                              GVariant              *arg_options)
{
  Vision *vision = (Vision *) object;
  XdpAppInfo *app_info = xdp_invocation_get_app_info (invocation);
  g_autoptr(ModelSession) session = NULL;
  g_autoptr(ModelRequest) request = NULL;
  g_autoptr(JsonObject) options = NULL;
  g_autoptr(XdpSealedFd) sealed_image = NULL;
  g_autoptr(GError) error = NULL;

  session = model_session_lookup (vision->sessions,
                                  invocation,
                                  arg_session_handle);
  if (session == NULL)
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  if (!model_session_ensure_use_case (invocation,
                                      session,
                                      "StreamSegment",
                                      vision_segment_use_cases))
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  options = model_segment_options_from_vardict (arg_options, &error);
  if (options == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  sealed_image = model_seal_fd (arg_image_fd, fd_list, &error);
  if (!sealed_image)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  request = model_request_new (vision->context,
                               app_info,
                               G_DBUS_INTERFACE_SKELETON (object),
                               model_session_get_session (session),
                               arg_options,
                               &error);
  if (request == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  g_autoptr(JsonObject) args = vision_stream_args (request, sealed_image, arg_instructions, options);
  xdp_dbus_vision1_complete_stream_segment (object,
                                           invocation,
                                           NULL,
                                           model_request_get_handle (request));
  model_request_run (request, session, "StreamSegment", args);

  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

static gboolean
handle_vision_stream_depth (XdpDbusVision1        *object,
                            GDBusMethodInvocation *invocation,
                            GUnixFDList           *fd_list,
                            const char            *arg_session_handle,
                            GVariant              *arg_image_fd,
                            const char            *arg_instructions,
                            GVariant              *arg_options)
{
  Vision *vision = (Vision *) object;
  XdpAppInfo *app_info = xdp_invocation_get_app_info (invocation);
  g_autoptr(ModelSession) session = NULL;
  g_autoptr(ModelRequest) request = NULL;
  g_autoptr(JsonObject) options = NULL;
  g_autoptr(XdpSealedFd) sealed_image = NULL;
  g_autoptr(GError) error = NULL;

  session = model_session_lookup (vision->sessions,
                                  invocation,
                                  arg_session_handle);
  if (session == NULL)
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  if (!model_session_ensure_use_case (invocation,
                                      session,
                                      "StreamDepth",
                                      vision_depth_use_cases))
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  options = model_request_options_from_vardict (arg_options, &error);
  if (options == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  sealed_image = model_seal_fd (arg_image_fd, fd_list, &error);
  if (!sealed_image)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  request = model_request_new (vision->context,
                               app_info,
                               G_DBUS_INTERFACE_SKELETON (object),
                               model_session_get_session (session),
                               arg_options,
                               &error);
  if (request == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  g_autoptr(JsonObject) args = vision_stream_args (request, sealed_image, arg_instructions, options);
  xdp_dbus_vision1_complete_stream_depth (object,
                                         invocation,
                                         NULL,
                                         model_request_get_handle (request));
  model_request_run (request, session, "StreamDepth", args);

  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

static void
vision_iface_init (XdpDbusVision1Iface *iface)
{
  iface->handle_get_use_case_availability = handle_vision_get_use_case_availability;
  iface->handle_create_session = handle_vision_create_session;
  iface->handle_prewarm = handle_vision_prewarm;
  iface->handle_stream_describe = handle_vision_stream_describe;
  iface->handle_stream_ocr = handle_vision_stream_ocr;
  iface->handle_stream_detect = handle_vision_stream_detect;
  iface->handle_stream_segment = handle_vision_stream_segment;
  iface->handle_stream_depth = handle_vision_stream_depth;
}

static void
vision_dispose (GObject *object)
{
  Vision *vision = (Vision *) object;

  g_clear_object (&vision->sessions);

  G_OBJECT_CLASS (vision_parent_class)->dispose (object);
}

static void
vision_init (Vision *vision)
{
  vision->sessions = model_session_store_new ();
}

static void
vision_class_init (VisionClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->dispose = vision_dispose;
}

static Vision *
vision_new (XdpContext *context)
{
  Vision *vision;

  vision = g_object_new (vision_get_type (), NULL);
  vision->context = context;

  xdp_dbus_vision1_set_version (XDP_DBUS_VISION1 (vision), 1);

  return vision;
}

void
init_vision (XdpContext *context)
{
  g_autoptr(Vision) vision = NULL;

  if (!xdp_context_is_experimental_portal_enabled (context, "Vision1"))
    return;

  vision = vision_new (context);
  xdp_context_take_and_export_portal (
    context,
    G_DBUS_INTERFACE_SKELETON (g_steal_pointer (&vision)),
    XDP_ENTITLEMENT_VISION,
    XDP_CONTEXT_EXPORT_FLAGS_RUN_IN_FIBER);
}

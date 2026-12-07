/* SPDX-License-Identifier: LGPL-2.1-or-later
 * SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
 */
#include "config.h"
#include <stdbool.h>
#include <sys/stat.h>

#include <glycin.h>

#include "model-stream.h"
#include "xdp-utils.h"

JsonArray *
model_records_to_json (GVariant *rows, const char *const *keys, size_t n_keys)
{
  JsonArray *array = json_array_new ();
  if (!rows)
    return array;
  g_assert (g_variant_type_n_items (g_variant_type_element (g_variant_get_type (rows))) == n_keys);
  for (size_t i = 0; i < g_variant_n_children (rows); i++)
    {
      g_autoptr(GVariant) row = g_variant_get_child_value (rows, i);
      JsonObject *object = json_object_new ();
      for (size_t j = 0; j < n_keys; j++)
        {
          g_autoptr(GVariant) value = g_variant_get_child_value (row, j);
          json_object_set_member (object, keys[j], json_gvariant_serialize (value));
        }
      json_array_add_object_element (array, object);
    }
  return array;
}

void
model_set_guided_arguments (JsonObject *args, GVariant *fields, GVariant *tools, GVariant *results)
{
  static const char *const field_keys[] = {"name", "kind", "description", "required"};
  static const char *const tool_keys[] = {"name", "description", "schema_json"};
  static const char *const result_keys[] = {"id", "content", "content_json"};
  json_object_set_array_member (args, "fields", model_records_to_json (fields, field_keys, G_N_ELEMENTS (field_keys)));
  json_object_set_array_member (args, "tools", model_records_to_json (tools, tool_keys, G_N_ELEMENTS (tool_keys)));
  if (results)
    json_object_set_array_member (args, "results", model_records_to_json (results, result_keys, G_N_ELEMENTS (result_keys)));
}

typedef struct {
  ModelRequest *request;
  const char *method;
  const char *handle;
  const char *session;
  gboolean include_reasoning;
  char *snapshot;
  GString *spoken_text;
  GVariant *tools;
  GVariant *results;
  int64_t rate;
  int64_t channels;
  unsigned clip_count;
  unsigned next_clip;
  uint32_t screenshot_width;
  uint32_t screenshot_height;
} Stream;

static gboolean
invalid (GError **error, const char *reason)
{
  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, reason);
  return FALSE;
}

/* JSON-GLib's GVariant decoder coerces strings to numbers and booleans.
 * Check the wire types before handing it a validated reply. */
static gboolean
matches_type (JsonNode *node, const GVariantType *type)
{
  if (g_variant_type_is_container (type))
    {
      if (!JSON_NODE_HOLDS_ARRAY (node))
        return FALSE;
      JsonArray *array = json_node_get_array (node);
      size_t length = json_array_get_length (array);
      gboolean tuple = g_variant_type_is_tuple (type);
      if (tuple && length != g_variant_type_n_items (type))
        return FALSE;
      const GVariantType *child = tuple ? g_variant_type_first (type) : g_variant_type_element (type);
      for (size_t i = 0; i < length; i++)
        {
          if (!matches_type (json_array_get_element (array, i), child))
            return FALSE;
          if (tuple)
            child = g_variant_type_next (child);
        }
      return TRUE;
    }
  GType actual = json_node_get_value_type (node);
  switch (*g_variant_type_peek_string (type))
    {
    case 'd': return actual == G_TYPE_DOUBLE || actual == G_TYPE_INT64;
    case 'b': return actual == G_TYPE_BOOLEAN;
    case 's': return actual == G_TYPE_STRING;
    case 'i': return actual == G_TYPE_INT64 &&
                     json_node_get_int (node) >= G_MININT32 && json_node_get_int (node) <= G_MAXINT32;
    default: return FALSE;
    }
}

static GVariant *
decode_value (JsonNode *node, const char *signature, GError **error)
{
  if (!matches_type (node, G_VARIANT_TYPE (signature)))
    {
      invalid (error, "Invalid Varlink result type");
      return NULL;
    }
  GVariant *value = json_gvariant_deserialize (node, signature, error);
  return value ? g_variant_ref_sink (value) : NULL;
}

/* JSON-GLib represents tuples as arrays. Reorder record fields by name
 * before converting; JSON object iteration order is not part of the IDL. */
static JsonNode *
record_tuple (JsonNode *record, const char *const *keys)
{
  if (!record || !JSON_NODE_HOLDS_OBJECT (record))
    return NULL;
  g_autoptr(JsonArray) tuple = json_array_new ();
  for (size_t i = 0; keys[i]; i++)
    {
      JsonNode *field = json_object_get_member (json_node_get_object (record), keys[i]);
      if (!field)
        return NULL;
      json_array_add_element (tuple, json_node_copy (field));
    }
  return json_node_init_array (json_node_alloc (), tuple);
}

static GVariant *
records (JsonNode *node, const char *signature, const char *const *keys, GError **error)
{
  g_autoptr(JsonNode) reordered = NULL;
  const GVariantType *type = G_VARIANT_TYPE (signature);
  if (g_variant_type_is_array (type))
    {
      if (!node || !JSON_NODE_HOLDS_ARRAY (node))
        {
          invalid (error, "Expected a Varlink record array");
          return NULL;
        }
      JsonArray *source = json_node_get_array (node);
      g_autoptr(JsonArray) array = json_array_new ();
      for (size_t i = 0; i < json_array_get_length (source); i++)
        {
          JsonNode *row = record_tuple (json_array_get_element (source, i), keys);
          if (!row)
            {
              invalid (error, "Invalid Varlink record");
              return NULL;
            }
          json_array_add_element (array, row);
        }
      reordered = json_node_init_array (json_node_alloc (), array);
    }
  else
    reordered = record_tuple (node, keys);
  if (!reordered)
    {
      invalid (error, "Missing Varlink record");
      return NULL;
    }
  return decode_value (reordered, signature, error);
}

static void
emit_text (Stream *stream, const char *signal, const char *text, gboolean done)
{
  model_request_emit_signal (stream->request, signal,
                             g_variant_new ("(oosb)", stream->handle, stream->session, text, done));
}

static const char *
string_member (JsonObject *object, const char *key, const char *fallback)
{
  JsonNode *node = json_object_get_member (object, key);
  if (!node || JSON_NODE_HOLDS_NULL (node))
    return fallback;
  return json_node_get_value_type (node) == G_TYPE_STRING ? json_node_get_string (node) : NULL;
}

static int64_t
annotation_coordinate (JsonObject *box, const char *name)
{
  JsonNode *value;
  value = json_object_get_member (box, name);
  if (!value || json_node_get_value_type (value) != G_TYPE_INT64)
    return -1;
  return json_node_get_int (value);
}

static bool
annotation_reply (Stream *s, GError **error)
{
  g_autoptr(GError) cause = NULL;
  g_autoptr(JsonParser) parser = NULL;
  JsonNode *root, *regions;
  JsonObject *object;
  JsonArray *boxes;
  const char *answer;
  if (!s->snapshot)
    return invalid (error, "Missing annotation snapshot");
  parser = json_parser_new ();
  if (!json_parser_load_from_data (parser, s->snapshot, -1, &cause))
    {
      g_debug ("Invalid annotation snapshot: %s", cause->message);
      g_set_error_literal (error, XDG_DESKTOP_PORTAL_ERROR, XDG_DESKTOP_PORTAL_ERROR_FAILED,
                           "Invalid annotation snapshot");
      return false;
    }
  root = json_parser_get_root (parser);
  if (!root || !JSON_NODE_HOLDS_OBJECT (root))
    return invalid (error, "Invalid annotation snapshot");
  object = json_node_get_object (root);
  answer = string_member (object, "answer", NULL);
  regions = json_object_get_member (object, "regions");
  if (!answer || !regions || !JSON_NODE_HOLDS_ARRAY (regions))
    return invalid (error, "Missing annotation answer or regions");
  boxes = json_node_get_array (regions);
  if (json_array_get_length (boxes) > 32)
    return invalid (error, "Too many annotation regions");

  g_autoptr(GString) svg = NULL;
  svg = g_string_new (NULL);
  g_string_append_printf (svg, "<svg xmlns=\"http://www.w3.org/2000/svg\" "
                          "xmlns:xlink=\"http://www.w3.org/1999/xlink\" width=\"%u\" height=\"%u\" "
                          "viewBox=\"0 0 1000 1000\" preserveAspectRatio=\"none\">",
                          s->screenshot_width, s->screenshot_height);
  {
    g_autoptr(GBytes) bytes = NULL;
    g_autofree char *encoded = NULL;
    const uint8_t *png;
    size_t size;

    bytes = xdp_sealed_fd_get_bytes (model_request_get_annotation_source (s->request), &cause);
    if (!bytes)
      {
        g_debug ("Could not map screenshot: %s", cause->message);
        g_set_error_literal (error, XDG_DESKTOP_PORTAL_ERROR, XDG_DESKTOP_PORTAL_ERROR_FAILED, "Could not read screenshot");
        return false;
      }
    png = g_bytes_get_data (bytes, &size);
    encoded = g_base64_encode (png, size);
    g_string_append_printf (svg, "<image width=\"1000\" height=\"1000\" preserveAspectRatio=\"none\" "
                            "xlink:href=\"data:image/png;base64,%s\"/>", encoded);
  }
  for (size_t i = 0; i < json_array_get_length (boxes); i++)
    {
      JsonNode *node;
      JsonObject *box;
      int64_t left, top, right, bottom;
      node = json_array_get_element (boxes, i);
      if (!JSON_NODE_HOLDS_OBJECT (node))
        return invalid (error, "Invalid annotation region");
      box = json_node_get_object (node);
      left = annotation_coordinate (box, "xmin");
      top = annotation_coordinate (box, "ymin");
      right = annotation_coordinate (box, "xmax");
      bottom = annotation_coordinate (box, "ymax");
      if (left < 0 || top < 0 || right > 1000 || bottom > 1000 || right <= left || bottom <= top)
        return invalid (error, "Invalid annotation region");
      g_string_append_printf (svg, "<rect x=\"%d\" y=\"%d\" width=\"%d\" height=\"%d\" "
                              "fill=\"none\" stroke=\"#e01b24\" stroke-width=\"4\"/>",
                              (int) left, (int) top, (int) (right - left), (int) (bottom - top));
    }
  g_string_append (svg, "</svg>");
  g_autoptr(GBytes) document = NULL;
  g_autoptr(XdpSealedFd) image = NULL;
  document = g_string_free_to_bytes (g_steal_pointer (&svg));
  image = xdp_sealed_fd_new_from_bytes (document, &cause);
  if (!image || !model_request_emit_image (s->request, image, &cause))
    {
      if (g_error_matches (cause, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        g_set_error_literal (error, XDG_DESKTOP_PORTAL_ERROR, XDG_DESKTOP_PORTAL_ERROR_CANCELLED, "Request closed");
      else
        {
          g_debug ("Could not deliver annotated screenshot: %s", cause->message);
          g_set_error_literal (error, XDG_DESKTOP_PORTAL_ERROR, XDG_DESKTOP_PORTAL_ERROR_FAILED,
                               "Could not deliver annotated screenshot");
        }
      return false;
    }
  emit_text (s, "TokenReceived", answer, TRUE);
  return TRUE;
}

static gboolean
generation_reply (Stream *s, JsonObject *event, gboolean final, GError **error)
{
  const char *kind = string_member (event, "kind", NULL);
  const char *text = string_member (event, "text", "");
  const char *snapshot = string_member (event, "snapshot_json", "");
  if (!kind || !text || !snapshot)
    return invalid (error, "Invalid generation event strings");
  if (final != g_str_equal (kind, "completed"))
    return invalid (error, "Generation completion out of sequence");
  if (g_str_equal (kind, "answer"))
    {
      if (s->spoken_text)
        {
          if (strlen (text) > 16 * 1024 - s->spoken_text->len)
            return invalid (error, "Spoken answer exceeds 16384 UTF-8 bytes");
          g_string_append (s->spoken_text, text);
        }
      if (g_str_equal (s->method, "StreamResponse"))
        emit_text (s, "TokenReceived", text, FALSE);
    }
  else if (g_str_equal (kind, "reasoning"))
    {
      if (s->include_reasoning)
        model_request_emit_signal (s->request, "ReasoningReceived",
                                   g_variant_new ("(oos)", s->handle, s->session, text));
    }
  else if (g_str_equal (kind, "snapshot"))
    {
      if (s->snapshot && !g_str_equal (s->method, "StreamAnnotate"))
        emit_text (s, "GuidedSnapshotReceived", s->snapshot, FALSE);
      g_set_str (&s->snapshot, snapshot);
    }
  else if (g_str_equal (kind, "tool_calls"))
    {
      g_clear_pointer (&s->tools, g_variant_unref);
      JsonNode *calls = json_object_get_member (event, "tool_calls");
      if (!calls || JSON_NODE_HOLDS_NULL (calls))
        s->tools = g_variant_ref_sink (g_variant_new_array (G_VARIANT_TYPE ("(sss)"), NULL, 0));
      else
        s->tools = records (calls, "a(sss)", (const char *[]) {"id", "name", "arguments_json", NULL}, error);
      return s->tools != NULL;
    }
  else if (final)
    {
      g_auto(GVariantDict) results = G_VARIANT_DICT_INIT (NULL);
      JsonNode *reason = json_object_get_member (event, "finish_reason");
      JsonNode *usage = json_object_get_member (event, "usage");
      if (reason && !JSON_NODE_HOLDS_NULL (reason))
        {
          if (json_node_get_value_type (reason) != G_TYPE_STRING)
            return invalid (error, "Expected string finish reason");
          g_variant_dict_insert (&results, "finish_reason", "s", json_node_get_string (reason));
        }
      if (usage && !JSON_NODE_HOLDS_NULL (usage))
        {
          static const char *const keys[] = {"prompt_tokens", "completion_tokens", "total_tokens"};
          g_auto(GVariantDict) counts = G_VARIANT_DICT_INIT (NULL);
          if (!JSON_NODE_HOLDS_OBJECT (usage))
            return invalid (error, "Invalid generation usage");
          for (size_t i = 0; i < G_N_ELEMENTS (keys); i++)
            {
              JsonNode *count = json_object_get_member (json_node_get_object (usage), keys[i]);
              if (!count || JSON_NODE_HOLDS_NULL (count))
                continue;
              if (json_node_get_value_type (count) != G_TYPE_INT64)
                return invalid (error, "Expected integer token count");
              g_variant_dict_insert (&counts, keys[i], "x", json_node_get_int (count));
            }
          g_variant_dict_insert_value (&results, "usage", g_variant_dict_end (&counts));
        }
      s->results = g_variant_ref_sink (g_variant_dict_end (&results));
      if (g_str_equal (s->method, "StreamAnnotate"))
        {
          if (s->tools)
            return invalid (error, "Unexpected annotation tool call");
          return annotation_reply (s, error);
        }
      if (s->tools)
        model_request_emit_signal (s->request, "GuidedToolCallsReceived",
          g_variant_new ("(oo@a(sss)b)", s->handle, s->session, s->tools, TRUE));
      else if (g_str_equal (s->method, "StreamResponse"))
        emit_text (s, "TokenReceived", "", TRUE);
      else if (s->snapshot)
        emit_text (s, "GuidedSnapshotReceived", s->snapshot, TRUE);
      else
        return invalid (error, "Guided completion without a snapshot or tool calls");
    }
  else
    return invalid (error, "Unknown generation event");
  return TRUE;
}

static gboolean
invalid_audio (GError **error, const char *reason)
{
  g_autofree char *message = g_strconcat ("aileron.Inference.GenerationFailed: ", reason, NULL);
  g_dbus_error_set_dbus_error (error, "org.freedesktop.DBus.Error.Failed", message, NULL);
  return FALSE;
}

static gboolean
audio_reply (Stream *s, JsonObject *chunk, gboolean final, GError **error)
{
  const char *encoded = string_member (chunk, "audio_base64", NULL);
  const char *format = string_member (chunk, "sample_format", NULL);
  JsonNode *rate_node = json_object_get_member (chunk, "sample_rate");
  JsonNode *channels_node = json_object_get_member (chunk, "channels");
  if (!rate_node || json_node_get_value_type (rate_node) != G_TYPE_INT64 ||
      !channels_node || json_node_get_value_type (channels_node) != G_TYPE_INT64)
    return invalid_audio (error, "Expected integer sample rate and channel count");
  int64_t rate = json_node_get_int (rate_node);
  int64_t channels = json_node_get_int (channels_node);
  if (!encoded || strlen (encoded) > 349528 || g_strcmp0 (format, "s16le") != 0 ||
      rate < 8000 || rate > 192000 || channels < 1 || channels > 2 ||
      (s->rate && (rate != s->rate || channels != s->channels)))
    return invalid_audio (error, "Invalid synthesized audio metadata");
  size_t length;
  g_autofree uint8_t *pcm = g_base64_decode (encoded, &length);
  g_autofree char *canonical = g_base64_encode (pcm, length);
  if (!g_str_equal (encoded, canonical) || length > 262144 || length % (channels * 2) ||
      final != (length == 0) || (final && !s->rate))
    return invalid_audio (error, "Invalid synthesized audio frame");
  s->rate = rate;
  s->channels = channels;
  model_request_emit_signal (s->request, "AudioReceived",
    g_variant_new ("(oo@ayuusb)", s->handle, s->session,
                   g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE, pcm, length, 1),
                   (uint32_t) rate, (uint32_t) channels, format, final));
  return TRUE;
}

static gboolean
measurement_reply (Stream *stream, JsonObject *reply, GError **error)
{
  JsonNode *node = json_object_get_member (reply, "measurement");
  const char *names[] = { "input_tokens", "context_window_tokens", "requested_output_tokens" };
  g_auto(GVariantDict) dict = G_VARIANT_DICT_INIT (NULL);
  JsonObject *measurement;
  const char *kind;

  if (!node || !JSON_NODE_HOLDS_OBJECT (node))
    return invalid (error, "Missing request measurement");

  measurement = json_node_get_object (node);
  for (size_t i = 0; i < G_N_ELEMENTS (names); i++)
    {
      JsonNode *token_count = json_object_get_member (measurement, names[i]);
      int64_t minimum = i == 0 ? 0 : 1;

      if (!token_count || json_node_get_value_type (token_count) != G_TYPE_INT64 ||
          json_node_get_int (token_count) < minimum)
        return invalid (error, "Invalid token count in request measurement");

      g_variant_dict_insert (&dict, names[i], "x", json_node_get_int (token_count));
    }

  kind = json_object_get_string_member_with_default (measurement, "measurement_kind", NULL);
  if (g_strcmp0 (kind, "exact") != 0 && g_strcmp0 (kind, "estimate") != 0)
    return invalid (error, "Invalid request measurement kind");

  g_variant_dict_insert (&dict, "measurement_kind", "s", kind);
  stream->results = g_variant_ref_sink (g_variant_dict_end (&dict));
  return TRUE;
}

static gboolean
on_reply (JsonObject *reply, gboolean final, gpointer data, GError **error)
{
  Stream *s = data;
  const char *key, *signature, *signal;
  const char *const *keys;
  g_autoptr(GVariant) payload = NULL;
  if (g_str_equal (s->method, "Prewarm"))
    return TRUE;
  if (g_str_equal (s->method, "StreamClassify"))
    {
      const char *answers;
      g_auto(GVariantDict) dict = G_VARIANT_DICT_INIT (NULL);

      answers = json_object_get_string_member_with_default (reply, "answers_json", NULL);
      if (!answers || !final)
        return invalid (error, "Missing terminal classification answers");
      g_variant_dict_insert (&dict, "answers_json", "s", answers);
      s->results = g_variant_ref_sink (g_variant_dict_end (&dict));
      return TRUE;
    }
  if (g_str_equal (s->method, "MeasureRequest"))
    return measurement_reply (s, reply, error);
  if (g_str_equal (s->method, "GetReasoningCapabilities"))
    {
      JsonNode *node = json_object_get_member (reply, "capabilities");
      if (!node || !JSON_NODE_HOLDS_OBJECT (node))
        return invalid (error, "Missing reasoning capabilities");
      g_auto(GVariantDict) dict = G_VARIANT_DICT_INIT (NULL);
      const char *names[] = {"thinking_modes", "reasoning_efforts", "reasoning_output"};
      for (size_t i = 0; i < G_N_ELEMENTS (names); i++)
        {
          JsonNode *field = json_object_get_member (json_node_get_object (node), names[i]);
          if (!field)
            return invalid (error, "Incomplete reasoning capabilities");
          g_autoptr(GVariant) value = decode_value (field, i == 2 ? "b" : "as", error);
          if (!value)
            return FALSE;
          g_variant_dict_insert_value (&dict, names[i], value);
        }
      s->results = g_variant_ref_sink (g_variant_dict_end (&dict));
      return TRUE;
    }
  if (g_str_equal (s->method, "StreamResponse") || g_str_equal (s->method, "StreamAnnotate") ||
      g_str_has_suffix (s->method, "Guided"))
    {
      JsonNode *event = json_object_get_member (reply, "event");
      return event && JSON_NODE_HOLDS_OBJECT (event)
               ? generation_reply (s, json_node_get_object (event), final, error)
               : invalid (error, "Missing generation event");
    }
  if (g_str_equal (s->method, "StreamSynthesize"))
    {
      JsonNode *chunk = json_object_get_member (reply, "chunk");
      return chunk && JSON_NODE_HOLDS_OBJECT (chunk)
               ? audio_reply (s, json_node_get_object (chunk), final, error)
               : invalid_audio (error, "Missing audio chunk");
    }
  if (g_str_equal (s->method, "StreamTranscribeClips"))
    {
      JsonNode *index;
      const char *text;
      JsonNode *done;
      gboolean clip_done;

      index = json_object_get_member (reply, "clip_index");
      text = string_member (reply, "token", NULL);
      done = json_object_get_member (reply, "clip_done");
      if (!index || json_node_get_value_type (index) != G_TYPE_INT64 ||
          json_node_get_int (index) != s->next_clip || !text || !done ||
          json_node_get_value_type (done) != G_TYPE_BOOLEAN)
        return invalid (error, "Invalid clip transcription event");
      clip_done = json_node_get_boolean (done);
      if (final != (clip_done && s->next_clip + 1 == s->clip_count))
        return invalid (error, "Unexpected end of clip transcription");
      model_request_emit_signal (s->request, "ClipTranscriptionReceived",
                                 g_variant_new ("(oousb)", s->handle, s->session, s->next_clip, text, clip_done));
      if (clip_done)
        s->next_clip++;
      return TRUE;
    }
  if (g_str_equal (s->method, "StreamDescribe") || g_str_equal (s->method, "StreamOcr") ||
      g_str_equal (s->method, "StreamTranscribe"))
    {
      const char *token = json_object_get_string_member_with_default (reply, "token", NULL);
      if (!token)
        return invalid (error, "Missing text token");
      emit_text (s, g_str_equal (s->method, "StreamTranscribe") ? "TranscriptionReceived" :
                 "VisionTextReceived", token, final);
      return TRUE;
    }
  if (g_str_equal (s->method, "StreamEmbed"))
    {
      const char *id = json_object_get_string_member_with_default (reply, "embedding_pipeline_id", NULL);
      JsonNode *vector = json_object_get_member (reply, "embedding");
      if (!id || !vector)
        return invalid (error, "Incomplete embedding");
      payload = decode_value (vector, "ad", error);
      if (!payload)
        return FALSE;
      if (!final)
        return TRUE;
      model_request_emit_signal (s->request, "EmbeddingReceived",
        g_variant_new ("(oo@adsb)", s->handle, s->session, payload, id, TRUE));
      return TRUE;
    }
  static const char *const detection[] = {"label", "confidence", "x", "y", "width", "height", NULL};
  static const char *const mask[] = {"label", "confidence", "x", "y", "width", "height",
                                      "mask_base64", "mask_width", "mask_height", NULL};
  static const char *const depth[] = {"width", "height", "values", "unit", "minimum", "maximum", NULL};
  if (g_str_equal (s->method, "StreamDetect"))
    {
      key = "detections";
      signature = "a(sddddd)";
      signal = "VisionDetectionsReceived";
      keys = detection;
    }
  else if (g_str_equal (s->method, "StreamSegment"))
    {
      key = "masks";
      signature = "a(sdddddsii)";
      signal = "VisionMasksReceived";
      keys = mask;
    }
  else if (g_str_equal (s->method, "StreamDepth"))
    {
      key = "depth";
      signature = "(iiadsdd)";
      signal = "VisionDepthReceived";
      keys = depth;
    }
  else
    return invalid (error, "Unknown model stream method");
  payload = records (json_object_get_member (reply, key), signature, keys, error);
  if (!payload)
    return FALSE;
  if (!final)
    return TRUE;
  model_request_emit_signal (s->request, signal,
                             g_variant_new ("(oo*b)", s->handle, s->session, payload, final));
  return TRUE;
}

static gboolean
forward_reply (JsonObject *reply, gboolean final, gpointer data, GError **error)
{
  Stream *stream = data;
  if (!on_reply (reply, final, stream, error))
    return FALSE;
  /* Don't let a fast producer fill the D-Bus output queue. */
  return model_request_flush (stream->request, error);
}

void
model_report_clip_error (GError **error, unsigned int count)
{
  g_autoptr(GError) cause = NULL;
  g_autofree char *name = NULL;
  const char *message = "Transcription failed";
  XdgDesktopPortalErrorEnum code = XDG_DESKTOP_PORTAL_ERROR_FAILED;

  cause = g_steal_pointer (error);
  name = g_dbus_error_get_remote_error (cause);
  g_debug ("Batch transcription failed: %s", cause->message);
  if (g_error_matches (cause, G_IO_ERROR, G_IO_ERROR_CANCELLED) ||
      g_strcmp0 (name, "aileron.Inference.RequestCancelled") == 0)
    {
      code = XDG_DESKTOP_PORTAL_ERROR_CANCELLED;
      message = "Transcription cancelled";
    }
  else if (g_strcmp0 (name, "aileron.Inference.UnsupportedLanguage") == 0)
    {
      code = XDG_DESKTOP_PORTAL_ERROR_UNSUPPORTED_LANGUAGE;
      message = "Unsupported language";
    }
  else if (g_strcmp0 (name, "aileron.Inference.InvalidInput") == 0)
    {
      code = XDG_DESKTOP_PORTAL_ERROR_INVALID_ARGUMENT;
      message = "Invalid transcription input";
    }
  else if (g_strcmp0 (name, "aileron.Inference.SafetyRefusal") == 0)
    {
      code = XDG_DESKTOP_PORTAL_ERROR_SAFETY_REFUSAL;
      message = "Transcription refused";
    }
  else if (g_strcmp0 (name, "aileron.Inference.ContextWindowExceeded") == 0)
    {
      code = XDG_DESKTOP_PORTAL_ERROR_CONTEXT_WINDOW_EXCEEDED;
      message = "Input exceeds the context window";
    }
  g_dbus_error_strip_remote_error (cause);
  if (g_str_has_prefix (cause->message, "clip ") &&
      cause->message[5] >= '0' && cause->message[5] < '0' + (int) count &&
      cause->message[6] == ':')
    g_set_error (error, XDG_DESKTOP_PORTAL_ERROR, code, "clip %c: %s", cause->message[5], message);
  else
    g_set_error_literal (error, XDG_DESKTOP_PORTAL_ERROR, code, message);
}

static bool
validate_screenshot (Stream *stream, DexFuture *closed, GError **error)
{
  static const DexAsyncPairInfo load =
    DEX_ASYNC_PAIR_INFO_OBJECT (gly_loader_load_async, gly_loader_load_finish);
  static const DexAsyncPairInfo decode =
    DEX_ASYNC_PAIR_INFO_OBJECT (gly_image_next_frame_async, gly_image_next_frame_finish);
  g_autoptr(GBytes) bytes = NULL;
  g_autoptr(GlyLoader) loader = NULL;
  g_autoptr(GlyImage) image = NULL;
  g_autoptr(GlyFrame) frame = NULL;
  g_autoptr(GError) cause = NULL;
  XdpSealedFd *source;
  struct stat st;
  const uint8_t *png;
  size_t size;
  uint32_t width, height;
  source = model_request_get_annotation_source (stream->request);
  if (fstat (xdp_sealed_fd_get_fd (source), &st) < 0 || st.st_size < 45 || st.st_size > 7 * 1024 * 1024)
    {
      g_set_error_literal (error, XDG_DESKTOP_PORTAL_ERROR, XDG_DESKTOP_PORTAL_ERROR_INVALID_ARGUMENT,
                           "Expected a PNG screenshot no larger than 7 MiB");
      return false;
    }
  bytes = xdp_sealed_fd_get_bytes (source, &cause);
  if (!bytes)
    {
      g_debug ("Could not map screenshot: %s", cause->message);
      g_set_error_literal (error, XDG_DESKTOP_PORTAL_ERROR, XDG_DESKTOP_PORTAL_ERROR_FAILED, "Could not read screenshot");
      return false;
    }
  png = g_bytes_get_data (bytes, &size);
  if (memcmp (png, "\x89PNG\r\n\x1a\n", 8) != 0 ||
      memcmp (png + size - 12, "\0\0\0\0IEND\xae\x42\x60\x82", 12) != 0)
    {
      g_set_error_literal (error, XDG_DESKTOP_PORTAL_ERROR, XDG_DESKTOP_PORTAL_ERROR_INVALID_ARGUMENT,
                           "Expected a complete PNG screenshot");
      return false;
    }

  loader = gly_loader_new_for_bytes (bytes);
  gly_loader_set_sandbox_selector (loader, GLY_SANDBOX_SELECTOR_BWRAP);
  gly_loader_set_apply_transformations (loader, FALSE);
  image = dex_await_object (dex_future_first (dex_ref (closed), dex_async_pair_new (loader, &load), NULL), &cause);
  if (!image)
    goto decode_failed;
  width = gly_image_get_width (image);
  height = gly_image_get_height (image);
  if (!g_str_equal (gly_image_get_mime_type (image), "image/png") ||
      width == 0 || height == 0 || (uint64_t) width * height > 32 * 1024 * 1024)
    {
      g_set_error_literal (error, XDG_DESKTOP_PORTAL_ERROR, XDG_DESKTOP_PORTAL_ERROR_INVALID_ARGUMENT,
                           "Expected a PNG screenshot within the pixel limit");
      return false;
    }
  frame = dex_await_object (dex_future_first (dex_ref (closed), dex_async_pair_new (image, &decode), NULL), &cause);
  if (!frame)
    goto decode_failed;
  stream->screenshot_width = width;
  stream->screenshot_height = height;
  return true;

decode_failed:
  if (dex_future_is_rejected (closed))
    g_propagate_error (error, g_steal_pointer (&cause));
  else
    {
      g_debug ("Could not decode screenshot: %s", cause->message);
      g_set_error_literal (error, XDG_DESKTOP_PORTAL_ERROR, XDG_DESKTOP_PORTAL_ERROR_INVALID_ARGUMENT,
                           "Could not decode screenshot");
    }
  return false;
}

static bool
prepare_annotation (JsonObject *args, GError **error)
{
  JsonNode *root, *last_node;
  JsonArray *parts;
  JsonObject *last;
  g_autoptr(JsonParser) parser = NULL;
  parser = json_parser_new ();
  if (!json_parser_load_from_data (parser, json_object_get_string_member (args, "input_json"), -1, error))
    return FALSE;
  root = json_parser_get_root (parser);
  parts = json_node_get_array (root);
  last_node = json_array_get_element (parts, json_array_get_length (parts) - 1);
  if (!JSON_NODE_HOLDS_OBJECT (last_node))
    return invalid (error, "Invalid screenshot prompt");
  last = json_node_get_object (last_node);
  if (json_object_has_member (last, "role"))
    {
      if (g_str_equal (json_object_get_string_member_with_default (last, "role", ""), "user"))
        parts = json_object_get_array_member (last, "content");
      else
        {
          g_autoptr(JsonObject) user = NULL;
          g_autoptr(JsonArray) content = NULL;
          user = json_object_new ();
          content = json_array_new ();
          json_object_set_string_member (user, "role", "user");
          JsonArray *messages = parts;
          parts = content;
          json_object_set_array_member (user, "content", g_steal_pointer (&content));
          json_array_add_object_element (messages, g_steal_pointer (&user));
        }
    }
  if (!parts)
    return invalid (error, "Invalid screenshot prompt");
  g_autoptr(JsonObject) instruction = NULL;
  instruction = json_object_new ();
  json_object_set_string_member (instruction, "type", "input_text");
  json_object_set_string_member (instruction, "text",
    "Answer the question and locate the relevant objects on the screenshot. "
    "Give each bounding box as ymin, xmin, ymax, xmax, normalized to 0-1000 "
    "from the top and left of the image. Use an empty regions array if there is nothing to highlight.");
  json_array_add_object_element (parts, g_steal_pointer (&instruction));
  g_autofree char *prompt = NULL;
  prompt = json_to_string (root, FALSE);
  json_object_set_string_member (args, "input_json", prompt);
#define POSITION "{\"type\":\"integer\",\"minimum\":0,\"maximum\":999}"
#define EXTENT "{\"type\":\"integer\",\"minimum\":1,\"maximum\":1000}"
  json_object_set_string_member (json_object_get_object_member (args, "options"), "response_schema",
    "{\"type\":\"object\",\"required\":[\"answer\",\"regions\"],\"additionalProperties\":false,"
    "\"properties\":{\"answer\":{\"type\":\"string\"},\"regions\":{\"type\":\"array\",\"maxItems\":32,"
    "\"items\":{\"type\":\"object\",\"required\":[\"ymin\",\"xmin\",\"ymax\",\"xmax\"],"
    "\"additionalProperties\":false,\"properties\":{\"ymin\":" POSITION ",\"xmin\":" POSITION
    ",\"ymax\":" EXTENT ",\"xmax\":" EXTENT "}}}}}");
#undef EXTENT
#undef POSITION
  return TRUE;
}

gboolean
model_stream_call (ModelRequest *request, const char *method, JsonObject *args, gboolean streaming,
                   gboolean retain_until_reply, DexFuture *closed, GString *spoken_text,
                   GVariant **results, GError **error)
{
  bool annotate = g_str_equal (method, "StreamAnnotate");
  g_autofree char *name = NULL;
  Stream stream = { .request = request, .method = method, .spoken_text = spoken_text,
                    .handle = model_request_get_handle (request),
                    .session = model_request_get_session_handle (request) };
  if (annotate && (!validate_screenshot (&stream, closed, error) || !prepare_annotation (args, error)))
    return FALSE;
  name = g_strconcat ("aileron.Inference.", annotate ? "StreamResponse" : method, NULL);
  if (g_str_equal (method, "StreamTranscribeClips"))
    stream.clip_count = json_array_get_length (json_object_get_array_member (args, "media_paths"));
  JsonNode *options = json_object_get_member (args, "options");
  if (options)
    stream.include_reasoning = json_object_get_boolean_member_with_default (
      json_node_get_object (options), "include_reasoning", FALSE);
  gboolean ok = model_varlink_call (name, args, streaming, retain_until_reply,
                                    closed, forward_reply, &stream, error);
  g_free (stream.snapshot);
  g_clear_pointer (&stream.tools, g_variant_unref);
  *results = stream.results;
  return ok;
}

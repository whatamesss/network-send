/* Copyright 2026 network-send contributors. SPDX-License-Identifier: MIT */

#include "config_atom.h"
#include "ring.h"
#include "sender.h"

#include <lv2/atom/atom.h>
#include <lv2/atom/forge.h>
#include <lv2/atom/util.h>
#include <lv2/core/lv2.h>
#include <lv2/options/options.h>
#include <lv2/parameters/parameters.h>
#include <lv2/state/state.h>
#include <lv2/urid/urid.h>

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define NS_PLUGIN_URI "urn:whatamesss:lv2:network-send"
#define NS_SINK_STATE_KEY NS_PLUGIN_URI "#sinkName"
#define NS_SERVER_STATE_KEY NS_PLUGIN_URI "#serverAddress"

#define NS_DEFAULT_SAMPLE_RATE 48000.0
#define NS_MAX_SAMPLE_RATE 1536000.0

#define NS_MIN_BUFFER_MS 20.0f
#define NS_MAX_BUFFER_MS 2000.0f
#define NS_DEFAULT_BUFFER_MS 200.0f

#define NS_MIN_GAIN_DB (-60.0f)
#define NS_MAX_GAIN_DB 12.0f
#define NS_DEFAULT_GAIN_DB 0.0f

/* ln(10) / 20: converts decibels to a linear amplitude factor. */
#define NS_DB_TO_LINEAR 0.11512925464970229f

enum {
  PORT_AUDIO_IN_L = 0,
  PORT_AUDIO_IN_R,
  PORT_AUDIO_OUT_L,
  PORT_AUDIO_OUT_R,
  PORT_BUFFER_MS,
  PORT_GAIN_DB,
  PORT_MUTE,
  PORT_AUTO_RECONNECT,
  PORT_CONNECTION_STATUS,
  PORT_DROPOUT_COUNT,
  PORT_CONFIG_IN,
  PORT_CONFIG_OUT,
  PORT_BYPASS,
  PORT_COUNT
};

typedef struct {
  ns_ring*   ring;
  ns_sender* sender;
  double     sample_rate;
  size_t     max_frames;

  const float* audio_in_l;
  const float* audio_in_r;
  float*       audio_out_l;
  float*       audio_out_r;

  const float* buffer_ms;
  const float* gain_db;
  const float* mute;
  const float* auto_reconnect;
  const float* bypass;
  float*       connection_status;
  float*       dropout_count;

  const LV2_Atom_Sequence* config_in;
  LV2_Atom_Sequence*       config_out;
  uint32_t                 config_out_capacity;
  LV2_URID_Map*            map;
  LV2_Atom_Forge           forge;
  bool                     atom_ready;
  bool                     config_dirty;
  int                      last_status_sent;
  uint32_t                 atom_Sequence;
  uint32_t                 atom_Object;
  uint32_t                 atom_String;
  uint32_t                 atom_Int;
  uint32_t                 config_type;
  uint32_t                 config_host;
  uint32_t                 config_sink;
  uint32_t                 config_status;
  uint32_t                 config_request;
} ns_plugin;

static const LV2_Feature* find_feature(const LV2_Feature* const* features,
                                       const char*                uri) {
  if (!features) {
    return NULL;
  }
  for (size_t i = 0; features[i]; ++i) {
    if (features[i]->URI && strcmp(features[i]->URI, uri) == 0) {
      return features[i];
    }
  }
  return NULL;
}

static double clamp_sample_rate(double sample_rate) {
  if (!isfinite(sample_rate) || sample_rate <= 0.0) {
    return NS_DEFAULT_SAMPLE_RATE;
  }
  if (sample_rate > NS_MAX_SAMPLE_RATE) {
    return NS_MAX_SAMPLE_RATE;
  }
  return sample_rate;
}

static double sample_rate_from_options(const LV2_Feature* const* features,
                                       double                   host_rate) {
  double sample_rate = host_rate;

  const LV2_Feature* options_feature =
    find_feature(features, LV2_OPTIONS__options);
  const LV2_Feature* map_feature = find_feature(features, LV2_URID__map);
  if (!options_feature || !map_feature || !options_feature->data ||
      !map_feature->data) {
    return clamp_sample_rate(sample_rate);
  }

  const LV2_Options_Option* options = options_feature->data;
  const LV2_URID_Map*       map     = map_feature->data;
  const LV2_URID sample_rate_key =
    map->map(map->handle, LV2_PARAMETERS__sampleRate);
  const LV2_URID float_type = map->map(map->handle, LV2_ATOM__Float);
  if (sample_rate_key == 0 || float_type == 0) {
    return clamp_sample_rate(sample_rate);
  }

  /* The option array is terminated by an all-zero option. */
  for (size_t i = 0; i < 128 && options[i].key != 0; ++i) {
    const LV2_Options_Option* option = &options[i];
    if (option->context == LV2_OPTIONS_INSTANCE && option->subject == 0 &&
        option->key == sample_rate_key && option->type == float_type &&
        option->size == sizeof(float) && option->value) {
      float value = 0.0f;
      memcpy(&value, option->value, sizeof(value));
      if (isfinite(value) && value > 0.0f) {
        sample_rate = (double)value;
      }
      break;
    }
  }

  return clamp_sample_rate(sample_rate);
}

static size_t frames_for_ms(double sample_rate, float milliseconds) {
  double frames = sample_rate * (double)milliseconds / 1000.0;
  if (frames < 1.0) {
    frames = 1.0;
  }
  return (size_t)(frames + 0.5);
}

static float clamp_float(float value, float minimum, float maximum) {
  if (value < minimum) {
    return minimum;
  }
  if (value > maximum) {
    return maximum;
  }
  return value;
}

static float finite_or(float value, float fallback) {
  return isfinite(value) ? value : fallback;
}

static LV2_Handle instantiate(const LV2_Descriptor*     descriptor,
                              double                    rate,
                              const char*               bundle_path,
                              const LV2_Feature* const* features) {
  (void)descriptor;
  (void)bundle_path;

  ns_plugin* self = calloc(1, sizeof(*self));
  if (!self) {
    return NULL;
  }

  self->sample_rate = sample_rate_from_options(features, rate);
  self->last_status_sent = -1;

  const LV2_Feature* map_feature = find_feature(features, LV2_URID__map);
  if (map_feature && map_feature->data) {
    self->map = (LV2_URID_Map*)map_feature->data;
    self->atom_Sequence = self->map->map(self->map->handle, LV2_ATOM__Sequence);
    self->atom_Object = self->map->map(self->map->handle, LV2_ATOM__Object);
    self->atom_String = self->map->map(self->map->handle, LV2_ATOM__String);
    self->atom_Int = self->map->map(self->map->handle, LV2_ATOM__Int);
    self->config_type = self->map->map(self->map->handle, NS_CONFIG_URI);
    self->config_host = self->map->map(self->map->handle, NS_CONFIG_HOST_URI);
    self->config_sink = self->map->map(self->map->handle, NS_CONFIG_SINK_URI);
    self->config_status =
      self->map->map(self->map->handle, NS_CONFIG_STATUS_URI);
    self->config_request =
      self->map->map(self->map->handle, NS_CONFIG_REQUEST_URI);
    self->atom_ready =
      self->atom_Sequence && self->atom_Object && self->atom_String &&
      self->atom_Int && self->config_type && self->config_host &&
      self->config_sink && self->config_status && self->config_request;
    if (self->atom_ready) {
      lv2_atom_forge_init(&self->forge, self->map);
      self->config_dirty = true;
    }
  }

  const double max_frames_real =
    self->sample_rate * (double)NS_MAX_BUFFER_MS / 1000.0;
  self->max_frames = (size_t)max_frames_real;
  if ((double)self->max_frames < max_frames_real) {
    self->max_frames += 1;
  }
  if (self->max_frames == 0) {
    self->max_frames = 1;
  }

  self->ring = calloc(1, sizeof(*self->ring));
  if (!self->ring || !ns_ring_init(self->ring, self->max_frames)) {
    free(self->ring);
    free(self);
    return NULL;
  }
  ns_ring_set_capacity(
    self->ring,
    frames_for_ms(self->sample_rate, NS_DEFAULT_BUFFER_MS));

  self->sender = ns_sender_new(
    self->ring, self->sample_rate, NS_DEFAULT_SINK_NAME, features);
  if (!self->sender) {
    ns_ring_destroy(self->ring);
    free(self->ring);
    free(self);
    return NULL;
  }

  return self;
}

static void connect_port(LV2_Handle instance,
                         uint32_t   port,
                         void*      data) {
  ns_plugin* self = instance;
  switch ((int)port) {
  case PORT_AUDIO_IN_L:
    self->audio_in_l = data;
    break;
  case PORT_AUDIO_IN_R:
    self->audio_in_r = data;
    break;
  case PORT_AUDIO_OUT_L:
    self->audio_out_l = data;
    break;
  case PORT_AUDIO_OUT_R:
    self->audio_out_r = data;
    break;
  case PORT_BUFFER_MS:
    self->buffer_ms = data;
    break;
  case PORT_GAIN_DB:
    self->gain_db = data;
    break;
  case PORT_MUTE:
    self->mute = data;
    break;
  case PORT_AUTO_RECONNECT:
    self->auto_reconnect = data;
    break;
  case PORT_CONNECTION_STATUS:
    self->connection_status = data;
    break;
  case PORT_DROPOUT_COUNT:
    self->dropout_count = data;
    break;
  case PORT_CONFIG_IN:
    self->config_in = (const LV2_Atom_Sequence*)data;
    break;
  case PORT_CONFIG_OUT:
    self->config_out = (LV2_Atom_Sequence*)data;
    break;
  case PORT_BYPASS:
    self->bypass = data;
    break;
  default:
    break;
  }
}

static bool atom_string_value(const LV2_Atom* atom,
                              uint32_t        string_type,
                              bool            allow_empty,
                              char*           out,
                              size_t          out_size) {
  if (!atom || atom->type != string_type || atom->size == 0) {
    return false;
  }
  const char* const string = (const char*)LV2_ATOM_BODY_CONST(atom);
  if (string[atom->size - 1] != '\0') {
    return false;
  }
  const size_t length = strnlen(string, atom->size);
  if (length >= out_size || (length == 0 && !allow_empty)) {
    return false;
  }
  memcpy(out, string, length);
  out[length] = '\0';
  return true;
}

static void process_config_event(ns_plugin* self, const LV2_Atom* atom) {
  if (!self->atom_ready || !atom || atom->type != self->atom_Object ||
      atom->size < sizeof(LV2_Atom_Object_Body)) {
    return;
  }
  const LV2_Atom_Object* object = (const LV2_Atom_Object*)atom;
  if (object->body.otype != self->config_type) {
    return;
  }

  const LV2_Atom* host = NULL;
  const LV2_Atom* sink = NULL;
  lv2_atom_object_get(object,
                      self->config_host, &host,
                      self->config_sink, &sink,
                      0);
  char host_value[NS_SERVER_ADDRESS_MAX];
  if (atom_string_value(host,
                        self->atom_String,
                        true,
                        host_value,
                        sizeof(host_value))) {
    (void)ns_sender_set_server_address(self->sender, host_value);
  }
  char sink_value[NS_SINK_NAME_MAX];
  if (atom_string_value(sink,
                        self->atom_String,
                        true,
                        sink_value,
                        sizeof(sink_value))) {
    (void)ns_sender_set_sink_name(self->sender, sink_value);
  }
  self->config_dirty = true;
}

static void process_config_in(ns_plugin* self) {
  if (!self->atom_ready || !self->config_in ||
      self->config_in->atom.type != self->atom_Sequence) {
    return;
  }
  const LV2_Atom_Sequence* sequence = self->config_in;
  LV2_ATOM_SEQUENCE_FOREACH(sequence, event) {
    process_config_event(self, &event->body);
  }
}

static void send_config_out(ns_plugin* self, int status) {
  if (!self->atom_ready || !self->config_out) {
    return;
  }
  if (self->config_out->atom.size > self->config_out_capacity) {
    self->config_out_capacity = self->config_out->atom.size;
  }
  const uint32_t capacity = self->config_out_capacity;
  if (capacity < sizeof(LV2_Atom_Sequence) + 64) {
    return;
  }

  lv2_atom_forge_set_buffer(
    &self->forge, (uint8_t*)self->config_out, capacity);
  LV2_Atom_Forge_Frame sequence_frame;
  if (!lv2_atom_forge_sequence_head(&self->forge, &sequence_frame, 0)) {
    return;
  }

  const bool send_config = self->config_dirty;
  const bool status_changed = status != self->last_status_sent;
  if (!send_config && !status_changed) {
    return;
  }

  char host[NS_SERVER_ADDRESS_MAX];
  char sink[NS_SINK_NAME_MAX];
  if (send_config) {
    (void)ns_sender_get_server_address(self->sender, host, sizeof(host));
    (void)ns_sender_get_sink_name(self->sender, sink, sizeof(sink));
  }

  lv2_atom_forge_frame_time(&self->forge, 0);
  LV2_Atom_Forge_Frame object_frame;
  LV2_Atom_Forge_Ref ref = lv2_atom_forge_object(
    &self->forge, &object_frame, 0, self->config_type);
  if (!ref) {
    return;
  }
  if (send_config) {
    lv2_atom_forge_key(&self->forge, self->config_host);
    lv2_atom_forge_string(
      &self->forge, host, (uint32_t)strlen(host));
    lv2_atom_forge_key(&self->forge, self->config_sink);
    lv2_atom_forge_string(
      &self->forge, sink, (uint32_t)strlen(sink));
  }
  lv2_atom_forge_key(&self->forge, self->config_status);
  lv2_atom_forge_int(&self->forge, status);
  lv2_atom_forge_pop(&self->forge, &object_frame);

  self->config_dirty = false;
  self->last_status_sent = status;
}

static void activate(LV2_Handle instance) {
  ns_plugin* self = instance;

  /* The host normally sets controls before activate; honour the current
   * values where the ports are already connected. */
  if (self->auto_reconnect) {
    const float reconnect =
      finite_or(*self->auto_reconnect, 1.0f);
    ns_sender_set_auto_reconnect(self->sender, reconnect >= 0.5f);
  }
  if (self->buffer_ms) {
    const float milliseconds = clamp_float(
      finite_or(*self->buffer_ms, NS_DEFAULT_BUFFER_MS),
      NS_MIN_BUFFER_MS,
      NS_MAX_BUFFER_MS);
    ns_ring_set_capacity(
      self->ring, frames_for_ms(self->sample_rate, milliseconds));
  }

  const float bypass =
    finite_or(self->bypass ? *self->bypass : 0.0f, 0.0f);
  ns_sender_set_enabled(self->sender, bypass < 0.5f);

  ns_ring_reset(self->ring);
  (void)ns_sender_start(self->sender);
}

static void run(LV2_Handle instance, uint32_t sample_count) {
  ns_plugin* self = instance;
  if (!self || sample_count == 0) {
    return;
  }

  process_config_in(self);

  const float buffer_ms = clamp_float(
    finite_or(self->buffer_ms ? *self->buffer_ms : NS_DEFAULT_BUFFER_MS,
              NS_DEFAULT_BUFFER_MS),
    NS_MIN_BUFFER_MS,
    NS_MAX_BUFFER_MS);
  ns_ring_set_capacity(
    self->ring, frames_for_ms(self->sample_rate, buffer_ms));

  const float reconnect =
    finite_or(self->auto_reconnect ? *self->auto_reconnect : 1.0f, 1.0f);
  ns_sender_set_auto_reconnect(self->sender, reconnect >= 0.5f);

  const float bypass =
    finite_or(self->bypass ? *self->bypass : 0.0f, 0.0f);
  const bool bypassed = bypass >= 0.5f;
  ns_sender_set_enabled(self->sender, !bypassed);

  const float* const in_l  = self->audio_in_l;
  const float* const in_r  = self->audio_in_r;
  float* const       out_l = self->audio_out_l;
  float* const       out_r = self->audio_out_r;
  const size_t       bytes = (size_t)sample_count * sizeof(float);

  /* Treat a mono connection (one side unconnected) as a centered stereo
   * source so the plugin also works on mono host channels. */
  const float* const left  = in_l ? in_l : in_r;
  const float* const right = in_r ? in_r : in_l;

  /* Pass-through first: local playback is never interrupted or altered by
   * the network copy, gain, or mute. */
  if (out_l) {
    if (left) {
      if (out_l != left) {
        memcpy(out_l, left, bytes);
      }
    } else {
      memset(out_l, 0, bytes);
    }
  }
  if (out_r) {
    if (right) {
      if (out_r != right) {
        memcpy(out_r, right, bytes);
      }
    } else {
      memset(out_r, 0, bytes);
    }
  }

  /* Queue the processed network copy.  Mute and gain affect only this copy. */
  const float mute = finite_or(self->mute ? *self->mute : 0.0f, 0.0f);
  if (left && right && mute < 0.5f && !bypassed) {
    const float gain_db = clamp_float(
      finite_or(self->gain_db ? *self->gain_db : NS_DEFAULT_GAIN_DB,
                NS_DEFAULT_GAIN_DB),
      NS_MIN_GAIN_DB,
      NS_MAX_GAIN_DB);
    const float gain = expf(gain_db * NS_DB_TO_LINEAR);
    (void)ns_ring_push(self->ring, left, right, sample_count, gain);
  }

  const int status = bypassed
                       ? (int)NS_STATUS_DISCONNECTED
                       : (int)ns_sender_status(self->sender);
  if (self->connection_status) {
    *self->connection_status = (float)status;
  }
  if (self->dropout_count) {
    *self->dropout_count = (float)ns_ring_overruns(self->ring);
  }
  send_config_out(self, status);
}

static void deactivate(LV2_Handle instance) {
  ns_plugin* self = instance;
  ns_sender_stop(self->sender);
  if (self->connection_status) {
    *self->connection_status = (float)NS_STATUS_DISCONNECTED;
  }
  self->last_status_sent = -1;
  send_config_out(self, (int)NS_STATUS_DISCONNECTED);
}

static void cleanup(LV2_Handle instance) {
  ns_plugin* self = instance;
  if (!self) {
    return;
  }
  ns_sender_free(self->sender);
  ns_ring_destroy(self->ring);
  free(self->ring);
  free(self);
}

static LV2_State_Status state_string_value(const LV2_Atom* atom,
                                           uint32_t        string_type,
                                           bool            allow_empty,
                                           char*           out,
                                           size_t          out_size) {
  if (!atom || atom->type != string_type || atom->size == 0) {
    return LV2_STATE_ERR_BAD_TYPE;
  }
  const char* const string =
    (const char*)(const void*)((const uint8_t*)atom + sizeof(LV2_Atom));
  if (string[atom->size - 1] != '\0') {
    return LV2_STATE_ERR_BAD_TYPE;
  }
  const size_t length = strnlen(string, atom->size);
  if (length >= out_size || (length == 0 && !allow_empty)) {
    return LV2_STATE_ERR_BAD_TYPE;
  }
  memcpy(out, string, length);
  out[length] = '\0';
  return LV2_STATE_SUCCESS;
}

static LV2_State_Status state_save(LV2_Handle                instance,
                                   LV2_State_Store_Function  store,
                                   LV2_State_Handle          handle,
                                   uint32_t                  flags,
                                   const LV2_Feature* const* features) {
  (void)flags;
  ns_plugin* self = instance;

  const LV2_Feature* map_feature = find_feature(features, LV2_URID__map);
  if (!map_feature || !map_feature->data) {
    return LV2_STATE_ERR_NO_FEATURE;
  }
  LV2_URID_Map* map = map_feature->data;

  const LV2_URID plugin_urid = map->map(map->handle, NS_PLUGIN_URI);
  const LV2_URID sink_key    = map->map(map->handle, NS_SINK_STATE_KEY);
  const LV2_URID server_key  = map->map(map->handle, NS_SERVER_STATE_KEY);
  if (plugin_urid == 0 || sink_key == 0 || server_key == 0) {
    return LV2_STATE_ERR_UNKNOWN;
  }

  char sink_name[NS_SINK_NAME_MAX];
  char server_address[NS_SERVER_ADDRESS_MAX];
  (void)ns_sender_get_sink_name(
    self->sender, sink_name, sizeof(sink_name));
  (void)ns_sender_get_server_address(
    self->sender, server_address, sizeof(server_address));

  _Alignas(8) uint8_t buffer[4096];
  LV2_Atom_Forge forge;
  lv2_atom_forge_init(&forge, map);
  lv2_atom_forge_set_buffer(&forge, buffer, sizeof(buffer));

  LV2_Atom_Forge_Frame frame;
  LV2_Atom_Forge_Ref ref =
    lv2_atom_forge_object(&forge, &frame, 0, plugin_urid);
  if (!ref) {
    return LV2_STATE_ERR_NO_SPACE;
  }

  const bool wrote =
    lv2_atom_forge_key(&forge, sink_key) &&
    lv2_atom_forge_string(
      &forge, sink_name, (uint32_t)strlen(sink_name)) &&
    lv2_atom_forge_key(&forge, server_key) &&
    lv2_atom_forge_string(
      &forge, server_address, (uint32_t)strlen(server_address));
  lv2_atom_forge_pop(&forge, &frame);
  if (!wrote) {
    return LV2_STATE_ERR_NO_SPACE;
  }

  const LV2_Atom* atom = lv2_atom_forge_deref(&forge, ref);
  if (!atom) {
    return LV2_STATE_ERR_NO_SPACE;
  }
  return store(handle,
               plugin_urid,
               atom,
               lv2_atom_total_size(atom),
               forge.Object,
               LV2_STATE_IS_POD | LV2_STATE_IS_PORTABLE);
}

static LV2_State_Status state_restore(LV2_Handle                  instance,
                                      LV2_State_Retrieve_Function retrieve,
                                      LV2_State_Handle            handle,
                                      uint32_t                    flags,
                                      const LV2_Feature* const*   features) {
  (void)flags;
  ns_plugin* self = instance;

  const LV2_Feature* map_feature = find_feature(features, LV2_URID__map);
  if (!map_feature || !map_feature->data) {
    return LV2_STATE_ERR_NO_FEATURE;
  }
  const LV2_URID_Map* map = map_feature->data;

  const LV2_URID plugin_urid  = map->map(map->handle, NS_PLUGIN_URI);
  const LV2_URID sink_key     = map->map(map->handle, NS_SINK_STATE_KEY);
  const LV2_URID server_key   = map->map(map->handle, NS_SERVER_STATE_KEY);
  const LV2_URID object_type  = map->map(map->handle, LV2_ATOM__Object);
  const LV2_URID string_type  = map->map(map->handle, LV2_ATOM__String);
  if (plugin_urid == 0 || sink_key == 0 || server_key == 0 ||
      object_type == 0 || string_type == 0) {
    return LV2_STATE_ERR_UNKNOWN;
  }

  size_t   size  = 0;
  uint32_t type  = 0;
  uint32_t value_flags = 0;
  const void* value =
    retrieve(handle, plugin_urid, &size, &type, &value_flags);

  /* An empty state resets the configuration to the compiled-in defaults. */
  if (!value) {
    (void)ns_sender_set_sink_name(self->sender, NS_DEFAULT_SINK_NAME);
    (void)ns_sender_set_server_address(
      self->sender, NS_DEFAULT_SERVER_HOST);
    self->config_dirty = true;
    return LV2_STATE_SUCCESS;
  }
  if (type != object_type || size < sizeof(LV2_Atom)) {
    return LV2_STATE_ERR_BAD_TYPE;
  }

  const LV2_Atom* atom = value;
  if (atom->type != object_type || atom->size > size - sizeof(LV2_Atom)) {
    return LV2_STATE_ERR_BAD_TYPE;
  }

  const LV2_Atom* sink_atom = NULL;
  const LV2_Atom* server_atom = NULL;
  lv2_atom_object_get(
    (const LV2_Atom_Object*)atom,
    sink_key, &sink_atom,
    server_key, &server_atom,
    0);

  char sink_name[NS_SINK_NAME_MAX];
  char server_address[NS_SERVER_ADDRESS_MAX];
  LV2_State_Status status = LV2_STATE_SUCCESS;

  if (sink_atom) {
    status = state_string_value(
      sink_atom, string_type, true, sink_name, sizeof(sink_name));
    if (status != LV2_STATE_SUCCESS) {
      return status;
    }
  } else {
    memcpy(sink_name, NS_DEFAULT_SINK_NAME, strlen(NS_DEFAULT_SINK_NAME) + 1);
  }

  if (server_atom) {
    status = state_string_value(
      server_atom, string_type, true, server_address, sizeof(server_address));
    if (status != LV2_STATE_SUCCESS) {
      return status;
    }
  } else {
    memcpy(server_address,
           NS_DEFAULT_SERVER_HOST,
           strlen(NS_DEFAULT_SERVER_HOST) + 1);
  }

  if (!ns_sender_set_sink_name(self->sender, sink_name)) {
    return LV2_STATE_ERR_UNKNOWN;
  }
  if (!ns_sender_set_server_address(self->sender, server_address)) {
    return LV2_STATE_ERR_UNKNOWN;
  }
  self->config_dirty = true;
  return LV2_STATE_SUCCESS;
}

static const LV2_State_Interface state_interface = {
  .save    = state_save,
  .restore = state_restore,
};

static const void* extension_data(const char* uri) {
  if (strcmp(uri, LV2_STATE__interface) == 0) {
    return &state_interface;
  }
  return NULL;
}

static const LV2_Descriptor descriptor = {
  .URI            = NS_PLUGIN_URI,
  .instantiate    = instantiate,
  .connect_port   = connect_port,
  .activate       = activate,
  .run            = run,
  .deactivate     = deactivate,
  .cleanup        = cleanup,
  .extension_data = extension_data,
};

LV2_SYMBOL_EXPORT const LV2_Descriptor* lv2_descriptor(uint32_t index) {
  return index == 0 ? &descriptor : NULL;
}

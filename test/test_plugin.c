/* Copyright 2026 network-send contributors. SPDX-License-Identifier: MIT */

#include <lv2/atom/atom.h>
#include <lv2/atom/forge.h>
#include <lv2/atom/util.h>
#include <lv2/core/lv2.h>
#include <lv2/options/options.h>
#include <lv2/parameters/parameters.h>
#include <lv2/state/state.h>
#include <lv2/urid/urid.h>

#include "sender.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PLUGIN_URI "urn:whatamesss:lv2:network-send"
#define SINK_KEY PLUGIN_URI "#sinkName"
#define SERVER_KEY PLUGIN_URI "#serverAddress"
#define DEFAULT_SINK ""
#define DEFAULT_SERVER "hisense"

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
};

static int failures = 0;

#define CHECK(condition)                                                     \
  do {                                                                       \
    if (!(condition)) {                                                      \
      fprintf(stderr, "%s:%d: CHECK failed: %s\n",                           \
              __FILE__, __LINE__, #condition);                               \
      ++failures;                                                            \
    }                                                                        \
  } while (0)

typedef struct {
  LV2_URID count;
  char*    uris[128];
} FakeMap;

static LV2_URID fake_map_uri(void* handle, const char* uri) {
  FakeMap* map = handle;
  for (LV2_URID i = 0; i < map->count; ++i) {
    if (strcmp(map->uris[i], uri) == 0) {
      return i + 1;
    }
  }
  if (map->count >= 128) {
    return 0;
  }
  const size_t length = strlen(uri);
  char* copy = malloc(length + 1);
  if (!copy) {
    return 0;
  }
  memcpy(copy, uri, length + 1);
  map->uris[map->count] = copy;
  ++map->count;
  return map->count;
}

static void fake_map_clear(FakeMap* map) {
  for (LV2_URID i = 0; i < map->count; ++i) {
    free(map->uris[i]);
  }
  memset(map, 0, sizeof(*map));
}

typedef struct {
  FakeMap           map;
  LV2_URID_Map      map_iface;
  LV2_Feature       map_feature;
  float             sample_rate;
  LV2_Options_Option options[2];
  LV2_Feature       options_feature;
  const LV2_Feature* features[3];
} TestFeatures;

static void features_init(TestFeatures* test, float sample_rate) {
  memset(test, 0, sizeof(*test));
  test->map_iface.handle = &test->map;
  test->map_iface.map = fake_map_uri;
  test->map_feature.URI = LV2_URID__map;
  test->map_feature.data = &test->map_iface;

  test->sample_rate = sample_rate;
  test->options[0].context = LV2_OPTIONS_INSTANCE;
  test->options[0].subject = 0;
  test->options[0].key = fake_map_uri(&test->map, LV2_PARAMETERS__sampleRate);
  test->options[0].size = sizeof(float);
  test->options[0].type = fake_map_uri(&test->map, LV2_ATOM__Float);
  test->options[0].value = &test->sample_rate;
  test->options[1] = (LV2_Options_Option){0};
  test->options_feature.URI = LV2_OPTIONS__options;
  test->options_feature.data = test->options;

  test->features[0] = &test->map_feature;
  test->features[1] = &test->options_feature;
  test->features[2] = NULL;
}

static void features_clear(TestFeatures* test) {
  fake_map_clear(&test->map);
}

typedef struct {
  const LV2_Descriptor* descriptor;
  LV2_Handle            handle;

  float in_l[64];
  float in_r[64];
  float out_l[64];
  float out_r[64];

  float buffer_ms;
  float gain_db;
  float mute;
  float auto_reconnect;
  float bypass;
  float connection_status;
  float dropout_count;

  _Alignas(8) uint8_t config_in_data[4096];
  _Alignas(8) uint8_t config_out_data[4096];
} Rig;

static const LV2_Descriptor* plugin_descriptor(void) {
  const LV2_Descriptor* descriptor = lv2_descriptor(0);
  CHECK(descriptor != NULL);
  CHECK(lv2_descriptor(1) == NULL);
  if (descriptor) {
    CHECK(strcmp(descriptor->URI, PLUGIN_URI) == 0);
  }
  return descriptor;
}

static void rig_init(Rig*            rig,
                     TestFeatures*   features,
                     float           sample_rate,
                     float           buffer_ms,
                     float           gain_db,
                     float           mute,
                     float           auto_reconnect) {
  memset(rig, 0, sizeof(*rig));
  rig->descriptor = plugin_descriptor();
  if (!rig->descriptor) {
    return;
  }
  rig->handle = rig->descriptor->instantiate(
    rig->descriptor, sample_rate, "/tmp/network-send.lv2", features->features);
  CHECK(rig->handle != NULL);
  if (!rig->handle) {
    return;
  }

  rig->buffer_ms = buffer_ms;
  rig->gain_db = gain_db;
  rig->mute = mute;
  rig->auto_reconnect = auto_reconnect;

  rig->descriptor->connect_port(rig->handle, PORT_AUDIO_IN_L, rig->in_l);
  rig->descriptor->connect_port(rig->handle, PORT_AUDIO_IN_R, rig->in_r);
  rig->descriptor->connect_port(rig->handle, PORT_AUDIO_OUT_L, rig->out_l);
  rig->descriptor->connect_port(rig->handle, PORT_AUDIO_OUT_R, rig->out_r);
  rig->descriptor->connect_port(rig->handle, PORT_BUFFER_MS, &rig->buffer_ms);
  rig->descriptor->connect_port(rig->handle, PORT_GAIN_DB, &rig->gain_db);
  rig->descriptor->connect_port(rig->handle, PORT_MUTE, &rig->mute);
  rig->descriptor->connect_port(
    rig->handle, PORT_AUTO_RECONNECT, &rig->auto_reconnect);
  rig->descriptor->connect_port(
    rig->handle, PORT_CONNECTION_STATUS, &rig->connection_status);
  rig->descriptor->connect_port(
    rig->handle, PORT_DROPOUT_COUNT, &rig->dropout_count);
  const LV2_URID atom_sequence =
    fake_map_uri(&features->map, LV2_ATOM__Sequence);
  LV2_Atom_Sequence* config_in = (LV2_Atom_Sequence*)rig->config_in_data;
  config_in->atom.type = atom_sequence;
  config_in->atom.size = sizeof(LV2_Atom_Sequence_Body);
  config_in->body.unit = 0;
  config_in->body.pad = 0;
  LV2_Atom_Sequence* config_out = (LV2_Atom_Sequence*)rig->config_out_data;
  config_out->atom.type = atom_sequence;
  config_out->atom.size = sizeof(rig->config_out_data);
  rig->descriptor->connect_port(
    rig->handle, 10, rig->config_in_data);
  rig->descriptor->connect_port(
    rig->handle, 11, rig->config_out_data);
  rig->descriptor->connect_port(rig->handle, 12, &rig->bypass);
}

static void rig_cleanup(Rig* rig) {
  if (rig->handle) {
    rig->descriptor->cleanup(rig->handle);
    rig->handle = NULL;
  }
}

static void rig_fill_input(Rig* rig, uint32_t frames) {
  for (uint32_t i = 0; i < frames; ++i) {
    rig->in_l[i] = sinf((float)i * 0.17f);
    rig->in_r[i] = cosf((float)i * 0.11f);
    rig->out_l[i] = 12345.0f;
    rig->out_r[i] = -12345.0f;
  }
}

static void rig_run(Rig* rig, uint32_t frames) {
  rig->descriptor->run(rig->handle, frames);
}

static void test_passthrough_controls_and_dropouts(void) {
  TestFeatures features;
  features_init(&features, 1000.0f);

  Rig rig;
  rig_init(&rig, &features, 1000.0f, 20.0f, 0.0f, 0.0f, 1.0f);

  /* At 1 kHz a 20 ms ring holds 20 frames. */
  rig_fill_input(&rig, 10);
  rig_run(&rig, 10);
  CHECK(memcmp(rig.out_l, rig.in_l, 10 * sizeof(float)) == 0);
  CHECK(memcmp(rig.out_r, rig.in_r, 10 * sizeof(float)) == 0);
  CHECK(rig.connection_status == 0.0f);
  CHECK(rig.dropout_count == 0.0f);

  /* Gain and mute must never alter the local pass-through output. */
  rig.gain_db = -12.0f;
  rig.mute = 1.0f;
  rig_fill_input(&rig, 16);
  rig_run(&rig, 16);
  CHECK(memcmp(rig.out_l, rig.in_l, 16 * sizeof(float)) == 0);
  CHECK(memcmp(rig.out_r, rig.in_r, 16 * sizeof(float)) == 0);
  CHECK(rig.dropout_count == 0.0f);

  /* Unmuted, 30 frames only partially fit: 10 free frames, 20 dropped. */
  rig.mute = 0.0f;
  rig.gain_db = -6.0f;
  rig_fill_input(&rig, 30);
  rig_run(&rig, 30);
  CHECK(memcmp(rig.out_l, rig.in_l, 30 * sizeof(float)) == 0);
  CHECK(memcmp(rig.out_r, rig.in_r, 30 * sizeof(float)) == 0);
  CHECK(rig.dropout_count == 1.0f);

  rig_fill_input(&rig, 30);
  rig_run(&rig, 30);
  CHECK(rig.dropout_count == 2.0f);
  CHECK(memcmp(rig.out_l, rig.in_l, 30 * sizeof(float)) == 0);
  CHECK(memcmp(rig.out_r, rig.in_r, 30 * sizeof(float)) == 0);

  /* Bypass stops queueing the network copy but preserves pass-through. */
  rig.bypass = 1.0f;
  rig_fill_input(&rig, 30);
  rig_run(&rig, 30);
  CHECK(rig.dropout_count == 2.0f);
  CHECK(rig.connection_status == 0.0f);
  CHECK(memcmp(rig.out_l, rig.in_l, 30 * sizeof(float)) == 0);
  CHECK(memcmp(rig.out_r, rig.in_r, 30 * sizeof(float)) == 0);

  rig_cleanup(&rig);
  features_clear(&features);
}

static void test_mono_channel_fallback(void) {
  TestFeatures features;
  features_init(&features, 1000.0f);

  Rig rig;
  rig_init(&rig, &features, 1000.0f, 20.0f, 0.0f, 0.0f, 1.0f);
  rig.descriptor->connect_port(rig.handle, PORT_AUDIO_IN_R, NULL);

  /* Mono input to stereo outputs duplicates the signal to the right side. */
  rig_fill_input(&rig, 10);
  rig_run(&rig, 10);
  CHECK(memcmp(rig.out_l, rig.in_l, 10 * sizeof(float)) == 0);
  CHECK(memcmp(rig.out_r, rig.in_l, 10 * sizeof(float)) == 0);

  /* Mono in/out with the right output unconnected still passes audio. */
  rig.descriptor->connect_port(rig.handle, PORT_AUDIO_OUT_R, NULL);
  rig_fill_input(&rig, 10);
  rig_run(&rig, 10);
  CHECK(memcmp(rig.out_l, rig.in_l, 10 * sizeof(float)) == 0);

  rig_cleanup(&rig);
  features_clear(&features);
}

static void check_server_address(const char* host,
                                 const char* expected) {
  char out[NS_SERVER_ADDRESS_MAX + 64];
  ns_sender_format_server_address(host, out, sizeof(out));
  if (strcmp(out, expected) != 0) {
    fprintf(stderr,
            "server address for \"%s\": got \"%s\", expected \"%s\"\n",
            host ? host : "(null)", out, expected);
  }
  CHECK(strcmp(out, expected) == 0);
}

static void test_server_address_formatting(void) {
  check_server_address(NULL, "tcp:hisense:4713");
  check_server_address("", "tcp:hisense:4713");
  check_server_address("  hisense  ", "tcp:hisense:4713");
  check_server_address("192.0.2.10", "tcp:192.0.2.10:4713");
  check_server_address("example.test:4714", "tcp:example.test:4714");
  check_server_address("tcp:hisense:4713", "tcp:hisense:4713");
  check_server_address("unix:/run/pulse/native", "unix:/run/pulse/native");

  /* IPv6 literals must use libpulse's tcp6: protocol; tcp: is IPv4-only. */
  check_server_address("[::1]", "tcp6:[::1]:4713");
  check_server_address("[::1]:4714", "tcp6:[::1]:4714");
  check_server_address("::1", "tcp6:[::1]:4713");
  check_server_address("fe80::1", "tcp6:[fe80::1]:4713");
  check_server_address("tcp6:[::1]:4714", "tcp6:[::1]:4714");
}

static void test_sample_rate_sources(void) {
  TestFeatures features;
  features_init(&features, 1000.0f);

  /* The options sample rate takes precedence over the instantiate rate. */
  Rig rig;
  rig_init(&rig, &features, 8000.0f, 20.0f, 0.0f, 0.0f, 1.0f);
  rig_fill_input(&rig, 30);
  rig_run(&rig, 30);
  CHECK(rig.dropout_count == 1.0f);
  rig_cleanup(&rig);

  /* Without options, the instantiate rate is used. */
  TestFeatures no_options;
  features_init(&no_options, 1000.0f);
  no_options.features[1] = NULL;
  rig_init(&rig, &no_options, 1000.0f, 20.0f, 0.0f, 0.0f, 1.0f);
  rig_fill_input(&rig, 30);
  rig_run(&rig, 30);
  CHECK(rig.dropout_count == 1.0f);
  rig_cleanup(&rig);
  features_clear(&no_options);

  /* With neither a valid options value nor a valid rate, 48 kHz is used. */
  TestFeatures invalid;
  features_init(&invalid, 0.0f);
  invalid.features[1] = NULL;
  rig_init(&rig, &invalid, 0.0f, 20.0f, 0.0f, 0.0f, 1.0f);
  rig_fill_input(&rig, 30);
  rig_run(&rig, 30);
  CHECK(rig.dropout_count == 0.0f);
  rig_cleanup(&rig);
  features_clear(&invalid);

  features_clear(&features);
}

typedef struct {
  _Alignas(8) uint8_t data[4096];
  size_t   size;
  uint32_t key;
  uint32_t type;
  bool     has;
} StateStore;

static LV2_State_Status fake_store(LV2_State_Handle handle,
                                   uint32_t         key,
                                   const void*      value,
                                   size_t           size,
                                   uint32_t         type,
                                   uint32_t         flags) {
  (void)flags;
  StateStore* store = handle;
  if (size > sizeof(store->data)) {
    return LV2_STATE_ERR_NO_SPACE;
  }
  memcpy(store->data, value, size);
  store->size = size;
  store->key = key;
  store->type = type;
  store->has = true;
  return LV2_STATE_SUCCESS;
}

static const void* fake_retrieve(LV2_State_Handle handle,
                                 uint32_t         key,
                                 size_t*          size,
                                 uint32_t*        type,
                                 uint32_t*        flags) {
  StateStore* store = handle;
  if (!store->has || store->key != key) {
    return NULL;
  }
  if (size) {
    *size = store->size;
  }
  if (type) {
    *type = store->type;
  }
  if (flags) {
    *flags = 0;
  }
  return store->data;
}

static void extract_state_string(TestFeatures*     features,
                                 const StateStore* store,
                                 const char*       key_uri,
                                 char*             out,
                                 size_t            out_size) {
  const LV2_URID plugin_urid =
    fake_map_uri(&features->map, PLUGIN_URI);
  const LV2_URID prop_key =
    fake_map_uri(&features->map, key_uri);
  const LV2_URID object_type =
    fake_map_uri(&features->map, LV2_ATOM__Object);
  const LV2_URID string_type =
    fake_map_uri(&features->map, LV2_ATOM__String);

  out[0] = '\0';
  CHECK(store->has);
  CHECK(store->key == plugin_urid);
  CHECK(store->type == object_type);
  CHECK(store->size >= sizeof(LV2_Atom));
  if (store->size < sizeof(LV2_Atom)) {
    return;
  }

  const LV2_Atom* atom = (const LV2_Atom*)store->data;
  CHECK(atom->type == object_type);
  CHECK((size_t)atom->size <= store->size - sizeof(LV2_Atom));

  const LV2_Atom* value_atom = NULL;
  lv2_atom_object_get(
    (const LV2_Atom_Object*)atom, prop_key, &value_atom, 0);
  CHECK(value_atom != NULL);
  if (!value_atom) {
    return;
  }
  CHECK(value_atom->type == string_type);
  if (value_atom->type != string_type || value_atom->size == 0) {
    return;
  }
  const char* string =
    (const char*)(const void*)((const uint8_t*)value_atom +
                               sizeof(LV2_Atom));
  CHECK(string[value_atom->size - 1] == '\0');
  const size_t copy = value_atom->size < out_size
                        ? (size_t)value_atom->size
                        : out_size - 1;
  memcpy(out, string, copy);
  out[copy] = '\0';
}

static void build_state(TestFeatures* features,
                        StateStore*   store,
                        const char*   sink_name,
                        const char*   server_address) {
  const LV2_URID plugin_urid =
    fake_map_uri(&features->map, PLUGIN_URI);
  const LV2_URID sink_key =
    fake_map_uri(&features->map, SINK_KEY);
  const LV2_URID server_key =
    fake_map_uri(&features->map, SERVER_KEY);
  LV2_URID_Map map_iface = features->map_iface;

  LV2_Atom_Forge forge;
  lv2_atom_forge_init(&forge, &map_iface);
  memset(store, 0, sizeof(*store));
  lv2_atom_forge_set_buffer(&forge, store->data, sizeof(store->data));

  LV2_Atom_Forge_Frame frame;
  LV2_Atom_Forge_Ref ref =
    lv2_atom_forge_object(&forge, &frame, 0, plugin_urid);
  CHECK(ref != 0);
  if (sink_name) {
    CHECK(lv2_atom_forge_key(&forge, sink_key));
    CHECK(lv2_atom_forge_string(
      &forge, sink_name, (uint32_t)strlen(sink_name)));
  }
  if (server_address) {
    CHECK(lv2_atom_forge_key(&forge, server_key));
    CHECK(lv2_atom_forge_string(
      &forge, server_address, (uint32_t)strlen(server_address)));
  }
  lv2_atom_forge_pop(&forge, &frame);

  const LV2_Atom* atom = lv2_atom_forge_deref(&forge, ref);
  CHECK(atom != NULL);
  if (!atom) {
    return;
  }
  store->size = lv2_atom_total_size(atom);
  store->key = plugin_urid;
  store->type = forge.Object;
  store->has = true;
}

static void test_activate_deactivate_lifecycle(void) {
  TestFeatures features;
  features_init(&features, 1000.0f);

  Rig rig;
  rig_init(&rig, &features, 1000.0f, 20.0f, 0.0f, 0.0f, 1.0f);

  /* Keep the default direct server config away from any real audio server. */
  const LV2_State_Interface* state =
    rig.descriptor->extension_data(LV2_STATE__interface);
  CHECK(state != NULL);
  if (state) {
    StateStore isolated;
    build_state(&features, &isolated, DEFAULT_SINK,
                "unix:/nonexistent/network-send-test.sock");
    CHECK(state->restore(
            rig.handle, fake_retrieve, &isolated, 0, features.features) ==
          LV2_STATE_SUCCESS);
  }

  rig_fill_input(&rig, 30);
  rig_run(&rig, 30);
  CHECK(rig.dropout_count == 1.0f);

  rig.descriptor->activate(rig.handle);

  /* The configured server does not exist, so the sender cannot connect here
   * even if the user has a live audio server. */
  struct timespec delay = {.tv_sec = 0, .tv_nsec = 100000000L};
  nanosleep(&delay, NULL);
  CHECK(rig.connection_status != 2.0f);

  /* Activation resets the ring and the dropout counter. */
  rig_fill_input(&rig, 30);
  rig_run(&rig, 30);
  CHECK(rig.dropout_count == 1.0f);
  CHECK(memcmp(rig.out_l, rig.in_l, 30 * sizeof(float)) == 0);

  rig.descriptor->deactivate(rig.handle);
  rig_fill_input(&rig, 8);
  rig_run(&rig, 8);
  CHECK(rig.connection_status == 0.0f);

  /* A second activate is a clean restart. */
  rig.descriptor->activate(rig.handle);
  rig.descriptor->deactivate(rig.handle);
  CHECK(rig.connection_status == 0.0f);

  rig_cleanup(&rig);
  features_clear(&features);
}

static void test_state_save_restore(void) {
  TestFeatures features;
  features_init(&features, 48000.0f);

  Rig rig;
  rig_init(&rig, &features, 48000.0f, 200.0f, 0.0f, 0.0f, 1.0f);

  const LV2_State_Interface* state =
    rig.descriptor->extension_data(LV2_STATE__interface);
  CHECK(state != NULL);
  CHECK(rig.descriptor->extension_data("urn:example:unknown") == NULL);
  if (!state) {
    rig_cleanup(&rig);
    features_clear(&features);
    return;
  }

  StateStore store;
  memset(&store, 0, sizeof(store));
  char sink[256];
  char server[512];

  /* Default state includes both sink and direct PulseAudio server. */
  CHECK(state->save(
          rig.handle, fake_store, &store, 0, features.features) ==
        LV2_STATE_SUCCESS);
  extract_state_string(&features, &store, SINK_KEY, sink, sizeof(sink));
  extract_state_string(&features, &store, SERVER_KEY, server, sizeof(server));
  CHECK(strcmp(sink, DEFAULT_SINK) == 0);
  CHECK(strcmp(server, DEFAULT_SERVER) == 0);

  const StateStore default_store = store;

  /* Restoring the saved atom reproduces the same state bytes. */
  CHECK(state->restore(
          rig.handle, fake_retrieve, &store, 0, features.features) ==
        LV2_STATE_SUCCESS);
  StateStore round_trip;
  memset(&round_trip, 0, sizeof(round_trip));
  CHECK(state->save(
          rig.handle, fake_store, &round_trip, 0, features.features) ==
        LV2_STATE_SUCCESS);
  CHECK(round_trip.size == default_store.size);
  CHECK(memcmp(round_trip.data, default_store.data, round_trip.size) == 0);

  /* Custom sink and server host. */
  StateStore custom;
  build_state(&features, &custom, "custom.remote_sink",
              "10.0.0.25");
  CHECK(state->restore(
          rig.handle, fake_retrieve, &custom, 0, features.features) ==
        LV2_STATE_SUCCESS);
  memset(&store, 0, sizeof(store));
  CHECK(state->save(
          rig.handle, fake_store, &store, 0, features.features) ==
        LV2_STATE_SUCCESS);
  extract_state_string(&features, &store, SINK_KEY, sink, sizeof(sink));
  extract_state_string(&features, &store, SERVER_KEY, server, sizeof(server));
  CHECK(strcmp(sink, "custom.remote_sink") == 0);
  CHECK(strcmp(server, "10.0.0.25") == 0);

  /* An empty server host selects the grey default host (hisense). */
  StateStore local;
  build_state(&features, &local, "custom.remote_sink", "");
  CHECK(state->restore(
          rig.handle, fake_retrieve, &local, 0, features.features) ==
        LV2_STATE_SUCCESS);
  memset(&store, 0, sizeof(store));
  CHECK(state->save(
          rig.handle, fake_store, &store, 0, features.features) ==
        LV2_STATE_SUCCESS);
  extract_state_string(&features, &store, SERVER_KEY, server, sizeof(server));
  CHECK(strcmp(server, DEFAULT_SERVER) == 0);

  /* Older state without a server key defaults back to the configured server. */
  StateStore legacy;
  build_state(&features, &legacy, "legacy.remote_sink", NULL);
  CHECK(state->restore(
          rig.handle, fake_retrieve, &legacy, 0, features.features) ==
        LV2_STATE_SUCCESS);
  memset(&store, 0, sizeof(store));
  CHECK(state->save(
          rig.handle, fake_store, &store, 0, features.features) ==
        LV2_STATE_SUCCESS);
  extract_state_string(&features, &store, SINK_KEY, sink, sizeof(sink));
  extract_state_string(&features, &store, SERVER_KEY, server, sizeof(server));
  CHECK(strcmp(sink, "legacy.remote_sink") == 0);
  CHECK(strcmp(server, DEFAULT_SERVER) == 0);

  /* An empty state falls back to both compiled-in defaults. */
  StateStore empty;
  memset(&empty, 0, sizeof(empty));
  CHECK(state->restore(
          rig.handle, fake_retrieve, &empty, 0, features.features) ==
        LV2_STATE_SUCCESS);
  memset(&store, 0, sizeof(store));
  CHECK(state->save(
          rig.handle, fake_store, &store, 0, features.features) ==
        LV2_STATE_SUCCESS);
  extract_state_string(&features, &store, SINK_KEY, sink, sizeof(sink));
  extract_state_string(&features, &store, SERVER_KEY, server, sizeof(server));
  CHECK(strcmp(sink, DEFAULT_SINK) == 0);
  CHECK(strcmp(server, DEFAULT_SERVER) == 0);

  /* A property with the wrong atom type is rejected. */
  StateStore wrong;
  memset(&wrong, 0, sizeof(wrong));
  wrong.has = true;
  wrong.key = fake_map_uri(&features.map, PLUGIN_URI);
  wrong.type = fake_map_uri(&features.map, LV2_ATOM__String);
  memcpy(wrong.data, "x", 2);
  wrong.size = 2;
  CHECK(state->restore(
          rig.handle, fake_retrieve, &wrong, 0, features.features) ==
        LV2_STATE_ERR_BAD_TYPE);

  /* An empty object state is accepted and restores defaults. */
  StateStore malformed;
  memset(&malformed, 0, sizeof(malformed));
  malformed.has = true;
  malformed.key = fake_map_uri(&features.map, PLUGIN_URI);
  malformed.type = fake_map_uri(&features.map, LV2_ATOM__Object);
  malformed.size = sizeof(LV2_Atom);
  LV2_Atom* malformed_atom = (LV2_Atom*)malformed.data;
  malformed_atom->type = malformed.type;
  malformed_atom->size = 0;
  CHECK(state->restore(
          rig.handle, fake_retrieve, &malformed, 0, features.features) ==
        LV2_STATE_SUCCESS);

  /* State requires the URID map feature. */
  const LV2_Feature* no_map[] = {&features.options_feature, NULL};
  CHECK(state->save(rig.handle, fake_store, &store, 0, no_map) ==
        LV2_STATE_ERR_NO_FEATURE);
  CHECK(state->restore(rig.handle, fake_retrieve, &store, 0, no_map) ==
        LV2_STATE_ERR_NO_FEATURE);

  rig_cleanup(&rig);
  features_clear(&features);
}

static void test_config_atom_io(void) {
  TestFeatures features;
  features_init(&features, 48000.0f);

  Rig rig;
  rig_init(&rig, &features, 48000.0f, 200.0f, 0.0f, 0.0f, 1.0f);

  const LV2_URID atom_Sequence =
    fake_map_uri(&features.map, LV2_ATOM__Sequence);
  const LV2_URID atom_Object =
    fake_map_uri(&features.map, LV2_ATOM__Object);
  const LV2_URID atom_String =
    fake_map_uri(&features.map, LV2_ATOM__String);
  const LV2_URID config_type =
    fake_map_uri(&features.map, "urn:whatamesss:lv2:network-send#config");
  const LV2_URID host_key =
    fake_map_uri(&features.map, "urn:whatamesss:lv2:network-send#host");
  const LV2_URID sink_key =
    fake_map_uri(&features.map, "urn:whatamesss:lv2:network-send#sink");

  LV2_Atom_Forge forge;
  lv2_atom_forge_init(&forge, &features.map_iface);
  lv2_atom_forge_set_buffer(&forge, rig.config_in_data,
                            sizeof(rig.config_in_data));
  LV2_Atom_Forge_Frame seq_frame;
  CHECK(lv2_atom_forge_sequence_head(&forge, &seq_frame, 0));
  lv2_atom_forge_frame_time(&forge, 0);
  LV2_Atom_Forge_Frame obj_frame;
  CHECK(lv2_atom_forge_object(&forge, &obj_frame, 0, config_type));
  CHECK(lv2_atom_forge_key(&forge, host_key));
  CHECK(lv2_atom_forge_string(&forge, "192.0.2.10", 10));
  CHECK(lv2_atom_forge_key(&forge, sink_key));
  CHECK(lv2_atom_forge_string(&forge, "remote.test_sink", 16));
  lv2_atom_forge_pop(&forge, &obj_frame);

  LV2_Atom_Sequence* config_out =
    (LV2_Atom_Sequence*)rig.config_out_data;
  config_out->atom.type = atom_Sequence;
  config_out->atom.size = sizeof(rig.config_out_data);

  rig_fill_input(&rig, 8);
  rig_run(&rig, 8);

  bool found = false;
  char host[256] = "";
  char sink[256] = "";
  const LV2_Atom_Sequence* output =
    (const LV2_Atom_Sequence*)rig.config_out_data;
  CHECK(output->atom.type == atom_Sequence);
  if (output->atom.type == atom_Sequence) {
    LV2_ATOM_SEQUENCE_FOREACH(output, ev) {
      const LV2_Atom* atom = &ev->body;
      if (atom->type != atom_Object ||
          atom->size < sizeof(LV2_Atom_Object_Body)) {
        continue;
      }
      const LV2_Atom_Object* obj = (const LV2_Atom_Object*)atom;
      if (obj->body.otype != config_type) {
        continue;
      }
      const LV2_Atom* value = NULL;
      lv2_atom_object_get(obj, host_key, &value, 0);
      if (value && value->type == atom_String) {
        const char* s = (const char*)LV2_ATOM_BODY_CONST(value);
        const size_t n = strnlen(s, value->size);
        if (n < sizeof(host)) {
          memcpy(host, s, n);
          host[n] = '\0';
        }
      }
      value = NULL;
      lv2_atom_object_get(obj, sink_key, &value, 0);
      if (value && value->type == atom_String) {
        const char* s = (const char*)LV2_ATOM_BODY_CONST(value);
        const size_t n = strnlen(s, value->size);
        if (n < sizeof(sink)) {
          memcpy(sink, s, n);
          sink[n] = '\0';
        }
      }
      found = true;
    }
  }
  CHECK(found);
  CHECK(strcmp(host, "192.0.2.10") == 0);
  CHECK(strcmp(sink, "remote.test_sink") == 0);

  rig_cleanup(&rig);
  features_clear(&features);
}

int main(void) {
  /* Keep libpulse away from any real user audio server. */
  setenv("PULSE_SERVER", "unix:/nonexistent/network-send-test.sock", 1);

  test_passthrough_controls_and_dropouts();
  test_mono_channel_fallback();
  test_server_address_formatting();
  test_sample_rate_sources();
  test_activate_deactivate_lifecycle();
  test_state_save_restore();
  test_config_atom_io();

  if (failures != 0) {
    fprintf(stderr, "%d check(s) failed\n", failures);
    return 1;
  }
  printf("plugin tests passed\n");
  return 0;
}

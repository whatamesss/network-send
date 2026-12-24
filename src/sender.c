/* Copyright 2026 network-send contributors. SPDX-License-Identifier: MIT */

#include "sender.h"

#include <lv2/log/log.h>
#include <lv2/urid/urid.h>
#include <pulse/pulseaudio.h>

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* How long the sender polls libpulse between servicing the stream. */
#define NS_POLL_INTERVAL_MS 5

/* A connection attempt may not hang forever if the server stops answering. */
#define NS_CONNECT_TIMEOUT_MS 5000

/* Reconnection backoff after a failure. */
#define NS_BACKOFF_INITIAL_MS 500
#define NS_BACKOFF_MAX_MS 5000

/* Granularity for noticing stop/config/auto-reconnect changes while waiting. */
#define NS_WAIT_SLICE_MS 50

/* Requested target latency for the PulseAudio playback stream.  The ring
 * buffer is the place where larger stalls are absorbed. */
#define NS_STREAM_TARGET_USEC 50000

/* Frames copied out of the ring per pa_stream_write() call. */
#define NS_WRITE_CHUNK_FRAMES 1024

struct ns_sender {
  ns_ring* ring;
  double   sample_rate;

  pthread_t       thread;
  bool            thread_started;
  pthread_mutex_t lock;
  pthread_cond_t  wake;

  _Atomic bool     stop;
  _Atomic bool     enabled;
  _Atomic bool     auto_reconnect;
  _Atomic uint32_t status;
  _Atomic uint32_t config_generation;
  char             sink_name[NS_SINK_NAME_MAX];
  char             server_address[NS_SERVER_ADDRESS_MAX];

  bool              has_log;
  const LV2_Log_Log* log;
  LV2_Log_Handle     log_handle;
  LV2_URID           log_warning_urid;
};

typedef struct {
  bool context_ready;
  bool context_failed;
  bool stream_ready;
  bool stream_failed;
  bool mainloop_failed;
  int  error;
} pulse_attempt;

typedef struct {
  pa_mainloop* mainloop;
  pa_context*  context;
  pa_stream*   stream;
  pulse_attempt state;
} pulse_connection;

static uint64_t monotonic_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000U + (uint64_t)ts.tv_nsec / 1000000U;
}

static bool is_stopping(const ns_sender* sender) {
  return atomic_load_explicit(&sender->stop, memory_order_relaxed);
}

static bool auto_reconnect_enabled(const ns_sender* sender) {
  return atomic_load_explicit(&sender->auto_reconnect, memory_order_relaxed);
}

static bool sender_enabled(const ns_sender* sender) {
  return atomic_load_explicit(&sender->enabled, memory_order_relaxed);
}

static void set_status(ns_sender* sender, ns_connection_status status) {
  atomic_store_explicit(&sender->status, (uint32_t)status, memory_order_release);
}

static uint32_t config_generation(const ns_sender* sender) {
  return atomic_load_explicit(&sender->config_generation,
                              memory_order_acquire);
}

static void sender_log(ns_sender* sender, LV2_URID type, const char* fmt, ...) {
  if (!sender->has_log || !sender->log || !sender->log->vprintf) {
    return;
  }
  va_list ap;
  va_start(ap, fmt);
  sender->log->vprintf(sender->log_handle, type, fmt, ap);
  va_end(ap);
}

/*
 * Sleep for at most `ms` milliseconds, waking early when stop is requested or
 * the condition is signalled (which happens on sink configuration changes).
 * Returns true if the sender is stopping.
 */
static bool sender_wait(ns_sender* sender, uint32_t ms) {
  struct timespec deadline;
  clock_gettime(CLOCK_MONOTONIC, &deadline);
  deadline.tv_sec += (time_t)(ms / 1000U);
  deadline.tv_nsec += (long)(ms % 1000U) * 1000000L;
  if (deadline.tv_nsec >= 1000000000L) {
    deadline.tv_sec += 1;
    deadline.tv_nsec -= 1000000000L;
  }

  pthread_mutex_lock(&sender->lock);
  while (!is_stopping(sender)) {
    const int rc =
      pthread_cond_timedwait(&sender->wake, &sender->lock, &deadline);
    if (rc == ETIMEDOUT) {
      break;
    }
  }
  const bool stopped = is_stopping(sender);
  pthread_mutex_unlock(&sender->lock);
  return stopped;
}

static size_t copy_locked_string(const char* source,
                                 char*       out,
                                 size_t      out_size) {
  const size_t length = strlen(source);
  if (out && out_size > 0) {
    const size_t copy = length < out_size - 1 ? length : out_size - 1;
    memcpy(out, source, copy);
    out[copy] = '\0';
  }
  return length;
}

static void trim_host_text(const char* input, char* out, size_t out_size) {
  if (!out || out_size == 0) {
    return;
  }
  if (!input) {
    input = "";
  }
  while (*input == ' ' || *input == '\t' || *input == '\r' || *input == '\n') {
    ++input;
  }
  size_t length = strlen(input);
  while (length > 0 &&
         (input[length - 1] == ' ' || input[length - 1] == '\t' ||
          input[length - 1] == '\r' || input[length - 1] == '\n')) {
    --length;
  }
  const size_t copy = length < out_size - 1 ? length : out_size - 1;
  memcpy(out, input, copy);
  out[copy] = '\0';
}

static void normalize_host_text(const char* input, char* out, size_t out_size) {
  char trimmed[NS_SERVER_ADDRESS_MAX];
  trim_host_text(input, trimmed, sizeof(trimmed));
  if (trimmed[0] == '\0' ||
      strcmp(trimmed, NS_DEFAULT_SERVER_HOST) == 0 ||
      strcmp(trimmed, NS_DEFAULT_SERVER_ADDRESS) == 0) {
    snprintf(out, out_size, "%s", NS_DEFAULT_SERVER_HOST);
  } else {
    snprintf(out, out_size, "%s", trimmed);
  }
}

static bool has_server_scheme(const char* host) {
  return strncmp(host, "tcp:", 4) == 0 ||
         strncmp(host, "tcp4:", 5) == 0 ||
         strncmp(host, "tcp6:", 5) == 0 ||
         strncmp(host, "unix:", 5) == 0;
}

/*
 * Convert the configured host into a libpulse server string.  Plain hostnames
 * and IPv4 addresses use TCP port 4713; IPv6 literals use tcp6: (libpulse's
 * tcp: protocol is IPv4-only).  An explicit host:port, bracketed IPv6 literal,
 * or full tcp:/tcp4:/tcp6:/unix: address is accepted.
 */
void ns_sender_format_server_address(const char* host,
                                     char*       out,
                                     size_t      out_size) {
  if (!out || out_size == 0) {
    return;
  }
  char trimmed[NS_SERVER_ADDRESS_MAX];
  trim_host_text(host, trimmed, sizeof(trimmed));
  if (trimmed[0] == '\0') {
    snprintf(out, out_size, "%s", NS_DEFAULT_SERVER_ADDRESS);
    return;
  }
  if (has_server_scheme(trimmed)) {
    snprintf(out, out_size, "%s", trimmed);
    return;
  }

  if (trimmed[0] == '[') {
    const char* close = strchr(trimmed, ']');
    if (close && close[1] == ':') {
      snprintf(out, out_size, "tcp6:%s", trimmed);
    } else {
      snprintf(out, out_size, "tcp6:%s:%d", trimmed, NS_DEFAULT_SERVER_PORT);
    }
    return;
  }

  size_t colons = 0;
  for (const char* p = trimmed; *p; ++p) {
    if (*p == ':') {
      ++colons;
    }
  }
  if (colons == 0) {
    snprintf(out, out_size, "tcp:%s:%d", trimmed, NS_DEFAULT_SERVER_PORT);
  } else if (colons == 1) {
    snprintf(out, out_size, "tcp:%s", trimmed);
  } else {
    snprintf(out, out_size, "tcp6:[%s]:%d",
             trimmed, NS_DEFAULT_SERVER_PORT);
  }
}

static uint32_t snapshot_config(ns_sender* sender,
                                char*      sink_out,
                                size_t     sink_size,
                                char*      server_out,
                                size_t     server_size) {
  pthread_mutex_lock(&sender->lock);
  const uint32_t generation =
    atomic_load_explicit(&sender->config_generation, memory_order_acquire);
  copy_locked_string(sender->sink_name, sink_out, sink_size);
  copy_locked_string(sender->server_address, server_out, server_size);
  pthread_mutex_unlock(&sender->lock);
  return generation;
}

static void context_state_callback(pa_context* context, void* userdata) {
  pulse_attempt* state = userdata;
  switch (pa_context_get_state(context)) {
  case PA_CONTEXT_READY:
    state->context_ready = true;
    break;
  case PA_CONTEXT_FAILED:
    state->context_failed = true;
    if (state->error == 0) {
      state->error = pa_context_errno(context);
    }
    break;
  case PA_CONTEXT_TERMINATED:
    state->context_failed = true;
    break;
  default:
    break;
  }
}

static void stream_state_callback(pa_stream* stream, void* userdata) {
  pulse_attempt* state = userdata;
  switch (pa_stream_get_state(stream)) {
  case PA_STREAM_READY:
    state->stream_ready = true;
    break;
  case PA_STREAM_FAILED:
    state->stream_failed = true;
    if (state->error == 0) {
      state->error = pa_context_errno(pa_stream_get_context(stream));
    }
    break;
  case PA_STREAM_TERMINATED:
    state->stream_failed = true;
    break;
  default:
    break;
  }
}

static void connection_close(pulse_connection* connection) {
  if (connection->stream) {
    pa_stream_set_state_callback(connection->stream, NULL, NULL);
    pa_stream_disconnect(connection->stream);
    pa_stream_unref(connection->stream);
    connection->stream = NULL;
  }
  if (connection->context) {
    pa_context_set_state_callback(connection->context, NULL, NULL);
    pa_context_disconnect(connection->context);
    pa_context_unref(connection->context);
    connection->context = NULL;
  }
  if (connection->mainloop) {
    pa_mainloop_free(connection->mainloop);
    connection->mainloop = NULL;
  }
  memset(&connection->state, 0, sizeof(connection->state));
}

static bool pump_mainloop(pulse_connection* connection) {
  int retval = 0;
  if (pa_mainloop_iterate(connection->mainloop, 0, &retval) < 0) {
    connection->state.mainloop_failed = true;
    if (connection->state.error == 0) {
      connection->state.error = PA_ERR_UNKNOWN;
    }
    return false;
  }
  return true;
}

/*
 * Poll libpulse without blocking until the context is ready (want_stream is
 * false) or the playback stream is ready (want_stream is true), or until the
 * attempt fails, times out, is stopped, or the sink configuration changes.
 */
static bool pump_until_ready(ns_sender*        sender,
                             pulse_connection* connection,
                             uint32_t          generation,
                             bool              want_stream,
                             uint64_t          deadline) {
  pulse_attempt* state = &connection->state;
  while (!is_stopping(sender) && sender_enabled(sender) &&
         config_generation(sender) == generation) {
    if (!pump_mainloop(connection)) {
      return false;
    }

    if (state->context_failed || state->mainloop_failed) {
      return false;
    }
    if (want_stream) {
      if (state->stream_failed) {
        return false;
      }
      if (state->stream_ready) {
        return true;
      }
    } else if (state->context_ready) {
      return true;
    }

    if (monotonic_ms() >= deadline) {
      if (state->error == 0) {
        state->error = PA_ERR_TIMEOUT;
      }
      return false;
    }
    if (sender_wait(sender, NS_POLL_INTERVAL_MS)) {
      return false;
    }
  }
  return false;
}

/* Returns true if a playback stream reached PA_STREAM_READY.  On failure,
 * connection->state.error holds a PulseAudio error code. */
static bool connection_open(ns_sender*        sender,
                            pulse_connection* connection,
                            const char*       sink_name,
                            const char*       server_address,
                            uint32_t          generation) {
  pulse_attempt* state = &connection->state;
  memset(connection, 0, sizeof(*connection));

  connection->mainloop = pa_mainloop_new();
  if (!connection->mainloop) {
    state->error = PA_ERR_UNKNOWN;
    return false;
  }

  connection->context =
    pa_context_new(pa_mainloop_get_api(connection->mainloop), "Network Send");
  if (!connection->context) {
    state->error = PA_ERR_UNKNOWN;
    return false;
  }
  pa_context_set_state_callback(
    connection->context, context_state_callback, state);

  /* Talk to the configured PulseAudio server; plain hostnames/IPs use TCP
   * port 4713.  Never autospawn a plain PulseAudio daemon. */
  char pulse_server[NS_SERVER_ADDRESS_MAX + 64];
  ns_sender_format_server_address(
    server_address, pulse_server, sizeof(pulse_server));
  if (pa_context_connect(connection->context,
                         pulse_server,
                         PA_CONTEXT_NOAUTOSPAWN,
                         NULL) < 0) {
    state->error = pa_context_errno(connection->context);
    return false;
  }

  uint64_t deadline = monotonic_ms() + NS_CONNECT_TIMEOUT_MS;
  if (!pump_until_ready(sender, connection, generation, false, deadline)) {
    return false;
  }

  double rate = sender->sample_rate;
  if (!isfinite(rate) || rate < 1.0) {
    rate = 48000.0;
  }
  if (rate > 1536000.0) {
    rate = 1536000.0;
  }

  pa_sample_spec spec;
  spec.format   = PA_SAMPLE_FLOAT32NE;
  spec.rate     = (uint32_t)(rate + 0.5);
  spec.channels = 2;

  pa_channel_map channel_map;
  pa_channel_map_init_stereo(&channel_map);

  connection->stream =
    pa_stream_new(connection->context, "Network Send", &spec, &channel_map);
  if (!connection->stream) {
    state->error = pa_context_errno(connection->context);
    return false;
  }
  pa_stream_set_state_callback(
    connection->stream, stream_state_callback, state);

  pa_buffer_attr attributes;
  attributes.maxlength = (uint32_t)-1;
  attributes.tlength =
    (uint32_t)pa_usec_to_bytes(NS_STREAM_TARGET_USEC, &spec);
  attributes.prebuf  = (uint32_t)-1;
  attributes.minreq  = (uint32_t)-1;
  attributes.fragsize = (uint32_t)-1;

  /* An empty sink name connects to the configured server's default sink. */
  const char* const target_sink =
    sink_name && sink_name[0] != '\0' ? sink_name : NULL;
  if (pa_stream_connect_playback(connection->stream,
                                 target_sink,
                                 &attributes,
                                 PA_STREAM_ADJUST_LATENCY,
                                 NULL,
                                 NULL) < 0) {
    state->error = pa_context_errno(connection->context);
    return false;
  }

  deadline = monotonic_ms() + NS_CONNECT_TIMEOUT_MS;
  return pump_until_ready(sender, connection, generation, true, deadline);
}

/*
 * Service a connected stream until it fails, the sender stops, or the sink
 * configuration changes.  Audio is pulled from the ring only when the
 * PulseAudio stream can accept it.
 */
static void stream_audio(ns_sender*        sender,
                         pulse_connection* connection,
                         uint32_t          generation) {
  pulse_attempt* state = &connection->state;
  const size_t frame_bytes = 2 * sizeof(float);
  float pcm[NS_WRITE_CHUNK_FRAMES * 2];

  /* Anything queued before the connection was established is stale; begin
   * with the newest audio.  The consumer owns tail, so this is race-free. */
  (void)ns_ring_discard_pending(sender->ring);
  uint64_t seen_overruns = ns_ring_overruns(sender->ring);

  while (!is_stopping(sender) && sender_enabled(sender) &&
         config_generation(sender) == generation) {
    if (!pump_mainloop(connection)) {
      return;
    }
    if (state->context_failed || state->stream_failed ||
        state->mainloop_failed) {
      return;
    }

    const pa_stream_state_t stream_state =
      pa_stream_get_state(connection->stream);
    if (stream_state == PA_STREAM_FAILED ||
        stream_state == PA_STREAM_TERMINATED) {
      if (state->error == 0) {
        state->error = pa_context_errno(connection->context);
      }
      return;
    }
    if (stream_state != PA_STREAM_READY) {
      if (sender_wait(sender, NS_POLL_INTERVAL_MS)) {
        return;
      }
      continue;
    }

    /* On overflow the producer dropped incoming audio and bumped the event
     * count.  Discard the stale backlog so the stream resumes at the live
     * edge instead of replaying old audio. */
    const uint64_t overruns = ns_ring_overruns(sender->ring);
    if (overruns != seen_overruns) {
      (void)ns_ring_discard_pending(sender->ring);
      seen_overruns = overruns;
    }

    size_t writable = pa_stream_writable_size(connection->stream);
    if (writable == (size_t)-1) {
      state->error = pa_context_errno(connection->context);
      return;
    }

    size_t frames = writable / frame_bytes;
    bool   wrote  = false;
    while (frames > 0) {
      const size_t chunk =
        frames < NS_WRITE_CHUNK_FRAMES ? frames : NS_WRITE_CHUNK_FRAMES;
      const size_t got = ns_ring_pop(sender->ring, pcm, chunk);
      if (got == 0) {
        break;
      }
      if (pa_stream_write(connection->stream,
                          pcm,
                          got * frame_bytes,
                          NULL,
                          0,
                          PA_SEEK_RELATIVE) < 0) {
        state->error = pa_context_errno(connection->context);
        return;
      }
      frames -= got;
      wrote = true;
    }

    if (!wrote && sender_wait(sender, NS_POLL_INTERVAL_MS)) {
      return;
    }
  }
}

static void log_failure(ns_sender* sender,
                        const char* sink_name,
                        const char* server_address,
                        int         error) {
  if (error == 0) {
    error = PA_ERR_UNKNOWN;
  }
  sender_log(sender,
             sender->log_warning_urid,
             "Network Send: sink \"%s\" on \"%s\": %s",
             sink_name,
             server_address[0] ? server_address : "(default)",
             pa_strerror(error));
}

/*
 * Wait while automatic reconnection is disabled and the sink configuration is
 * unchanged.  Returns when stopping, when configuration changes, or when
 * automatic reconnection is enabled again.
 */
static void wait_while_reconnect_disabled(ns_sender* sender,
                                          uint32_t   generation) {
  while (!is_stopping(sender) &&
         config_generation(sender) == generation &&
         !auto_reconnect_enabled(sender)) {
    (void)sender_wait(sender, NS_WAIT_SLICE_MS);
  }
}

static void* sender_thread(void* argument) {
  ns_sender* sender = argument;
  uint32_t backoff_ms = NS_BACKOFF_INITIAL_MS;
  bool first_attempt = true;

  while (!is_stopping(sender)) {
    if (!sender_enabled(sender)) {
      set_status(sender, NS_STATUS_DISCONNECTED);
      first_attempt = true;
      backoff_ms = NS_BACKOFF_INITIAL_MS;
      (void)sender_wait(sender, NS_WAIT_SLICE_MS);
      continue;
    }

    char sink_name[NS_SINK_NAME_MAX];
    char server_address[NS_SERVER_ADDRESS_MAX];
    const uint32_t generation =
      snapshot_config(sender,
                      sink_name,
                      sizeof(sink_name),
                      server_address,
                      sizeof(server_address));

    if (first_attempt) {
      set_status(sender, NS_STATUS_CONNECTING);
    } else {
      set_status(sender, NS_STATUS_RECONNECTING);
    }

    pulse_connection connection;
    const bool connected = connection_open(
      sender, &connection, sink_name, server_address, generation);
    first_attempt = false;

    if (connected && !is_stopping(sender) && sender_enabled(sender) &&
        config_generation(sender) == generation) {
      set_status(sender, NS_STATUS_CONNECTED);
      backoff_ms = NS_BACKOFF_INITIAL_MS;
      sender_log(sender,
                 sender->log_warning_urid,
                 "Network Send: connected to sink \"%s\" on \"%s\"",
                 sink_name,
                 server_address[0] ? server_address : "(default)");
      stream_audio(sender, &connection, generation);
    }

    const int error = connection.state.error;
    connection_close(&connection);

    if (is_stopping(sender)) {
      break;
    }
    if (!sender_enabled(sender)) {
      set_status(sender, NS_STATUS_DISCONNECTED);
      backoff_ms = NS_BACKOFF_INITIAL_MS;
      first_attempt = true;
      continue;
    }

    /* A sink change is an explicit request to reconnect, even when automatic
     * reconnection is disabled.  Do it immediately without logging a fault. */
    if (config_generation(sender) != generation) {
      backoff_ms = NS_BACKOFF_INITIAL_MS;
      first_attempt = true;
      continue;
    }

    log_failure(sender, sink_name, server_address, error);

    if (!auto_reconnect_enabled(sender)) {
      set_status(sender, NS_STATUS_ERROR);
      wait_while_reconnect_disabled(sender, generation);
      if (is_stopping(sender)) {
        break;
      }
      backoff_ms = NS_BACKOFF_INITIAL_MS;
      first_attempt = true;
      continue;
    }

    set_status(sender, NS_STATUS_RECONNECTING);

    /* Wait for the backoff deadline, waking early for stop, a sink change, or
     * automatic reconnection being switched off. */
    const uint64_t deadline = monotonic_ms() + backoff_ms;
    while (!is_stopping(sender) &&
           config_generation(sender) == generation &&
           auto_reconnect_enabled(sender)) {
      const uint64_t now = monotonic_ms();
      if (now >= deadline) {
        break;
      }
      const uint64_t remaining = deadline - now;
      const uint32_t slice =
        remaining < NS_WAIT_SLICE_MS ? (uint32_t)remaining : NS_WAIT_SLICE_MS;
      (void)sender_wait(sender, slice);
    }

    if (is_stopping(sender)) {
      break;
    }
    if (config_generation(sender) != generation) {
      backoff_ms = NS_BACKOFF_INITIAL_MS;
      first_attempt = true;
      continue;
    }
    if (!auto_reconnect_enabled(sender)) {
      set_status(sender, NS_STATUS_ERROR);
      wait_while_reconnect_disabled(sender, generation);
      if (is_stopping(sender)) {
        break;
      }
      backoff_ms = NS_BACKOFF_INITIAL_MS;
      first_attempt = true;
      continue;
    }

    backoff_ms *= 2U;
    if (backoff_ms > NS_BACKOFF_MAX_MS) {
      backoff_ms = NS_BACKOFF_MAX_MS;
    }
  }

  set_status(sender, NS_STATUS_DISCONNECTED);
  return NULL;
}

ns_sender* ns_sender_new(ns_ring*                 ring,
                         double                   sample_rate,
                         const char*              default_sink_name,
                         const LV2_Feature* const* features) {
  if (!ring || !isfinite(sample_rate) || sample_rate <= 0.0) {
    return NULL;
  }
  if (!default_sink_name ||
      strlen(default_sink_name) >= NS_SINK_NAME_MAX) {
    default_sink_name = NS_DEFAULT_SINK_NAME;
  }

  ns_sender* sender = calloc(1, sizeof(*sender));
  if (!sender) {
    return NULL;
  }
  sender->ring        = ring;
  sender->sample_rate = sample_rate;
  atomic_init(&sender->stop, false);
  atomic_init(&sender->enabled, true);
  atomic_init(&sender->auto_reconnect, true);
  atomic_init(&sender->status, NS_STATUS_DISCONNECTED);
  atomic_init(&sender->config_generation, 1);
  memcpy(sender->sink_name, default_sink_name, strlen(default_sink_name) + 1);
  memcpy(sender->server_address,
         NS_DEFAULT_SERVER_HOST,
         strlen(NS_DEFAULT_SERVER_HOST) + 1);

  pthread_condattr_t cond_attr;
  if (pthread_mutex_init(&sender->lock, NULL) != 0) {
    free(sender);
    return NULL;
  }
  if (pthread_condattr_init(&cond_attr) != 0) {
    pthread_mutex_destroy(&sender->lock);
    free(sender);
    return NULL;
  }
  if (pthread_condattr_setclock(&cond_attr, CLOCK_MONOTONIC) != 0 ||
      pthread_cond_init(&sender->wake, &cond_attr) != 0) {
    pthread_condattr_destroy(&cond_attr);
    pthread_mutex_destroy(&sender->lock);
    free(sender);
    return NULL;
  }
  pthread_condattr_destroy(&cond_attr);

  const LV2_Log_Log* log = NULL;
  const LV2_URID_Map* map = NULL;
  if (features) {
    for (size_t i = 0; features[i]; ++i) {
      if (strcmp(features[i]->URI, LV2_LOG__log) == 0) {
        log = (const LV2_Log_Log*)features[i]->data;
      } else if (strcmp(features[i]->URI, LV2_URID__map) == 0) {
        map = (const LV2_URID_Map*)features[i]->data;
      }
    }
  }
  if (log && map && log->vprintf) {
    const LV2_URID warning_urid = map->map(map->handle, LV2_LOG__Warning);
    if (warning_urid != 0) {
      sender->has_log          = true;
      sender->log              = log;
      sender->log_handle       = log->handle;
      sender->log_warning_urid = warning_urid;
    }
  }

  return sender;
}

void ns_sender_free(ns_sender* sender) {
  if (!sender) {
    return;
  }
  ns_sender_stop(sender);
  pthread_cond_destroy(&sender->wake);
  pthread_mutex_destroy(&sender->lock);
  free(sender);
}

bool ns_sender_start(ns_sender* sender) {
  if (!sender) {
    return false;
  }
  if (sender->thread_started) {
    return true;
  }
  atomic_store_explicit(&sender->stop, false, memory_order_relaxed);
  set_status(sender, NS_STATUS_CONNECTING);
  if (pthread_create(&sender->thread, NULL, sender_thread, sender) != 0) {
    set_status(sender, NS_STATUS_ERROR);
    return false;
  }
  sender->thread_started = true;
  return true;
}

void ns_sender_stop(ns_sender* sender) {
  if (!sender || !sender->thread_started) {
    return;
  }

  pthread_mutex_lock(&sender->lock);
  atomic_store_explicit(&sender->stop, true, memory_order_release);
  pthread_cond_broadcast(&sender->wake);
  pthread_mutex_unlock(&sender->lock);

  (void)pthread_join(sender->thread, NULL);
  sender->thread_started = false;
  set_status(sender, NS_STATUS_DISCONNECTED);
}

bool ns_sender_set_sink_name(ns_sender* sender, const char* name) {
  if (!sender) {
    return false;
  }
  if (!name) {
    name = "";
  }
  const size_t length = strlen(name);
  if (length >= NS_SINK_NAME_MAX) {
    return false;
  }

  pthread_mutex_lock(&sender->lock);
  if (strcmp(sender->sink_name, name) != 0) {
    memcpy(sender->sink_name, name, length + 1);
    atomic_fetch_add_explicit(
      &sender->config_generation, 1, memory_order_release);
    pthread_cond_broadcast(&sender->wake);
  }
  pthread_mutex_unlock(&sender->lock);
  return true;
}

size_t ns_sender_get_sink_name(const ns_sender* sender,
                               char*            out,
                               size_t           out_size) {
  if (!sender) {
    return 0;
  }
  ns_sender* mutable_sender = (ns_sender*)sender;
  pthread_mutex_lock(&mutable_sender->lock);
  const size_t length =
    copy_locked_string(mutable_sender->sink_name, out, out_size);
  pthread_mutex_unlock(&mutable_sender->lock);
  return length;
}

bool ns_sender_set_server_address(ns_sender* sender, const char* address) {
  if (!sender) {
    return false;
  }
  char normalized[NS_SERVER_ADDRESS_MAX];
  normalize_host_text(address, normalized, sizeof(normalized));
  const size_t length = strlen(normalized);

  pthread_mutex_lock(&sender->lock);
  if (strcmp(sender->server_address, normalized) != 0) {
    memcpy(sender->server_address, normalized, length + 1);
    atomic_fetch_add_explicit(
      &sender->config_generation, 1, memory_order_release);
    pthread_cond_broadcast(&sender->wake);
  }
  pthread_mutex_unlock(&sender->lock);
  return true;
}

size_t ns_sender_get_server_address(const ns_sender* sender,
                                    char*            out,
                                    size_t           out_size) {
  if (!sender) {
    return 0;
  }
  ns_sender* mutable_sender = (ns_sender*)sender;
  pthread_mutex_lock(&mutable_sender->lock);
  const size_t length =
    copy_locked_string(mutable_sender->server_address, out, out_size);
  pthread_mutex_unlock(&mutable_sender->lock);
  return length;
}

ns_connection_status ns_sender_status(const ns_sender* sender) {
  if (!sender) {
    return NS_STATUS_DISCONNECTED;
  }
  return (ns_connection_status)atomic_load_explicit(&sender->status,
                                                    memory_order_acquire);
}

void ns_sender_set_auto_reconnect(ns_sender* sender, bool enabled) {
  if (!sender) {
    return;
  }
  atomic_store_explicit(&sender->auto_reconnect, enabled, memory_order_relaxed);
}

void ns_sender_set_enabled(ns_sender* sender, bool enabled) {
  if (!sender) {
    return;
  }
  atomic_store_explicit(&sender->enabled, enabled, memory_order_relaxed);
}

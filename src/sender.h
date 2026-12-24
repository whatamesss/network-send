/* Copyright 2026 network-send contributors. SPDX-License-Identifier: MIT */

#ifndef NETWORK_SEND_SENDER_H
#define NETWORK_SEND_SENDER_H

#include "ring.h"

#include <lv2/core/lv2.h>

#include <stdbool.h>
#include <stddef.h>

#define NS_SINK_NAME_MAX 256
#define NS_SERVER_ADDRESS_MAX 512
#define NS_DEFAULT_SINK_NAME ""
#define NS_DEFAULT_SERVER_HOST "hisense"
#define NS_DEFAULT_SERVER_PORT 4713
#define NS_DEFAULT_SERVER_ADDRESS "tcp:hisense:4713"

/* Values written to the connection_status output control port. */
typedef enum {
  NS_STATUS_DISCONNECTED = 0,
  NS_STATUS_CONNECTING   = 1,
  NS_STATUS_CONNECTED    = 2,
  NS_STATUS_RECONNECTING = 3,
  NS_STATUS_ERROR        = 4
} ns_connection_status;

typedef struct ns_sender ns_sender;

/* Non-realtime construction/destruction.  The sender is initially stopped and
 * defaults to automatic reconnection enabled. */
ns_sender* ns_sender_new(ns_ring*                 ring,
                         double                   sample_rate,
                         const char*              default_sink_name,
                         const LV2_Feature* const* features);
void       ns_sender_free(ns_sender* sender);

/* Start the dedicated background streaming thread, or stop and join it. */
bool ns_sender_start(ns_sender* sender);
void ns_sender_stop(ns_sender* sender);

/* Thread-safe sink configuration.  Changing the name while connected makes
 * the sender reconnect to the new sink.  An empty name selects the server's
 * default sink.  Returns false for an over-long name. */
bool   ns_sender_set_sink_name(ns_sender* sender, const char* name);
size_t ns_sender_get_sink_name(const ns_sender* sender,
                               char*             out,
                               size_t            out_size);

/* PulseAudio server host or address.  A plain hostname or IP is connected as
 * tcp:<host>:4713; IPv6 literals use tcp6:<host>:4713, host:port and full
 * libpulse addresses such as "tcp:host:port", "tcp6:[::1]:4713" or
 * "unix:/path" are also accepted.  An empty value selects the default host
 * (hisense).  Changing the address while connected makes the sender
 * reconnect. */
bool   ns_sender_set_server_address(ns_sender* sender, const char* address);
size_t ns_sender_get_server_address(const ns_sender* sender,
                                    char*             out,
                                    size_t            out_size);

/* Convert a configured host into a libpulse server address string. */
void   ns_sender_format_server_address(const char* host,
                                       char*       out,
                                       size_t      out_size);

ns_connection_status ns_sender_status(const ns_sender* sender);
void                 ns_sender_set_auto_reconnect(ns_sender* sender,
                                                  bool       enabled);
void                 ns_sender_set_enabled(ns_sender* sender, bool enabled);

#endif /* NETWORK_SEND_SENDER_H */

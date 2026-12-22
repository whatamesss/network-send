/* Copyright 2026 network-send contributors. SPDX-License-Identifier: MIT */

#ifndef NETWORK_SEND_RING_H
#define NETWORK_SEND_RING_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Single-producer / single-consumer lock-free ring of interleaved stereo
 * float frames.
 *
 * Producer: LV2 run() on the audio thread.  Consumer: the network sender
 * thread.  The producer owns head, the consumer owns tail; both are 64-bit
 * monotonic frame counters.  The storage is allocated once at instantiate
 * time and the effective capacity can be changed at run time without
 * allocation.
 *
 * If the effective capacity is full, the producer keeps the frames that fit
 * and drops the rest of the incoming block, bumping the overrun event count.
 * The consumer notices the overrun and discards its stale backlog so that it
 * resumes with the newest audio instead of replaying old audio.
 */
typedef struct {
  float*              frames; /* allocated_frames * 2 floats */
  size_t              allocated_frames;
  size_t              mask;
  _Atomic uint64_t    head;
  _Atomic uint64_t    tail;
  _Atomic uint64_t    capacity;
  _Atomic uint64_t    overruns;
} ns_ring;

bool   ns_ring_init(ns_ring* ring, size_t max_frames);
void   ns_ring_destroy(ns_ring* ring);

/* Both sides must be stopped while resetting. */
void   ns_ring_reset(ns_ring* ring);

/* Effective capacity in frames.  Safe while producer and consumer run. */
void   ns_ring_set_capacity(ns_ring* ring, size_t frames);
size_t ns_ring_capacity(const ns_ring* ring);

/* Producer side.  Scales L/R by gain while copying into the ring and returns
 * the number of frames actually queued.  Frames are interleaved internally. */
size_t ns_ring_push(ns_ring*       ring,
                    const float*   left,
                    const float*   right,
                    size_t         frames,
                    float          gain);

/* Consumer side.  Copies up to max_frames interleaved stereo frames to out
 * and returns the number copied. */
size_t ns_ring_pop(ns_ring* ring, float* out, size_t max_frames);

/* Consumer side.  Drops all unread frames and returns how many were dropped. */
size_t ns_ring_discard_pending(ns_ring* ring);

/* Number of overflow events (one per push call that dropped at least one
 * frame).  Safe to call from any thread. */
uint64_t ns_ring_overruns(const ns_ring* ring);

#endif /* NETWORK_SEND_RING_H */

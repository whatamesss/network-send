/* Copyright 2026 network-send contributors. SPDX-License-Identifier: MIT */

#include "ring.h"

#include <stdlib.h>
#include <string.h>

static size_t next_power_of_two(size_t value) {
  size_t result = 1;
  while (result < value) {
    if (result > SIZE_MAX / 2) {
      return 0;
    }
    result <<= 1;
  }
  return result;
}

bool ns_ring_init(ns_ring* ring, size_t max_frames) {
  if (!ring || max_frames == 0) {
    return false;
  }
  memset(ring, 0, sizeof(*ring));

  const size_t allocated = next_power_of_two(max_frames);
  if (allocated == 0 || allocated > SIZE_MAX / (2 * sizeof(float))) {
    return false;
  }

  float* frames = calloc(allocated * 2, sizeof(float));
  if (!frames) {
    return false;
  }

  ring->frames           = frames;
  ring->allocated_frames = allocated;
  ring->mask             = allocated - 1;
  atomic_init(&ring->head, 0);
  atomic_init(&ring->tail, 0);
  atomic_init(&ring->capacity, max_frames);
  atomic_init(&ring->overruns, 0);
  return true;
}

void ns_ring_destroy(ns_ring* ring) {
  if (!ring) {
    return;
  }
  free(ring->frames);
  ring->frames           = NULL;
  ring->allocated_frames = 0;
  ring->mask             = 0;
}

void ns_ring_reset(ns_ring* ring) {
  if (!ring) {
    return;
  }
  atomic_store_explicit(&ring->head, 0, memory_order_relaxed);
  atomic_store_explicit(&ring->tail, 0, memory_order_relaxed);
  atomic_store_explicit(&ring->overruns, 0, memory_order_relaxed);
}

void ns_ring_set_capacity(ns_ring* ring, size_t frames) {
  if (!ring) {
    return;
  }
  if (frames == 0) {
    frames = 1;
  }
  if (frames > ring->allocated_frames) {
    frames = ring->allocated_frames;
  }
  atomic_store_explicit(&ring->capacity, (uint64_t)frames, memory_order_relaxed);
}

size_t ns_ring_capacity(const ns_ring* ring) {
  if (!ring) {
    return 0;
  }
  uint64_t capacity =
    atomic_load_explicit(&ring->capacity, memory_order_relaxed);
  if (capacity > ring->allocated_frames) {
    capacity = ring->allocated_frames;
  }
  return (size_t)capacity;
}

size_t ns_ring_push(ns_ring*     ring,
                    const float* left,
                    const float* right,
                    size_t       frames,
                    float        gain) {
  if (!ring || !ring->frames || !left || !right || frames == 0) {
    return 0;
  }

  const uint64_t head =
    atomic_load_explicit(&ring->head, memory_order_relaxed);
  const uint64_t tail =
    atomic_load_explicit(&ring->tail, memory_order_acquire);
  const uint64_t used   = head - tail;
  uint64_t       cap    = atomic_load_explicit(&ring->capacity,
                                               memory_order_relaxed);
  if (cap > ring->allocated_frames) {
    cap = ring->allocated_frames;
  }

  const uint64_t free_frames = used < cap ? cap - used : 0;
  const size_t   to_write =
    frames < free_frames ? frames : (size_t)free_frames;

  float* const data = ring->frames;
  const size_t mask = ring->mask;

  if (to_write > 0) {
    if (gain == 1.0f) {
      for (size_t i = 0; i < to_write; ++i) {
        const size_t slot = (size_t)((head + i) & mask) * 2;
        data[slot]        = left[i];
        data[slot + 1]    = right[i];
      }
    } else if (gain == 0.0f) {
      for (size_t i = 0; i < to_write; ++i) {
        const size_t slot = (size_t)((head + i) & mask) * 2;
        data[slot]        = 0.0f;
        data[slot + 1]    = 0.0f;
      }
    } else {
      for (size_t i = 0; i < to_write; ++i) {
        const size_t slot = (size_t)((head + i) & mask) * 2;
        data[slot]        = left[i] * gain;
        data[slot + 1]    = right[i] * gain;
      }
    }
    atomic_store_explicit(
      &ring->head, head + to_write, memory_order_release);
  }

  if (to_write < frames) {
    atomic_fetch_add_explicit(&ring->overruns, 1, memory_order_acq_rel);
  }

  return to_write;
}

size_t ns_ring_pop(ns_ring* ring, float* out, size_t max_frames) {
  if (!ring || !ring->frames || !out || max_frames == 0) {
    return 0;
  }

  const uint64_t head =
    atomic_load_explicit(&ring->head, memory_order_acquire);
  const uint64_t tail =
    atomic_load_explicit(&ring->tail, memory_order_relaxed);
  const uint64_t available = head - tail;
  if (available == 0) {
    return 0;
  }

  size_t to_read = max_frames;
  if ((uint64_t)to_read > available) {
    to_read = (size_t)available;
  }

  const size_t start = (size_t)(tail & ring->mask);
  const size_t first = (to_read < ring->allocated_frames - start)
                         ? to_read
                         : ring->allocated_frames - start;
  const size_t frame_values = sizeof(float) * 2;

  memcpy(out, &ring->frames[start * 2], first * frame_values);
  if (to_read > first) {
    memcpy(&out[first * 2],
           ring->frames,
           (to_read - first) * frame_values);
  }

  atomic_store_explicit(
    &ring->tail, tail + to_read, memory_order_release);
  return to_read;
}

size_t ns_ring_discard_pending(ns_ring* ring) {
  if (!ring) {
    return 0;
  }
  const uint64_t head =
    atomic_load_explicit(&ring->head, memory_order_acquire);
  const uint64_t tail =
    atomic_load_explicit(&ring->tail, memory_order_relaxed);
  if (head == tail) {
    return 0;
  }
  atomic_store_explicit(&ring->tail, head, memory_order_release);
  return (size_t)(head - tail);
}

uint64_t ns_ring_overruns(const ns_ring* ring) {
  if (!ring) {
    return 0;
  }
  return atomic_load_explicit(&ring->overruns, memory_order_acquire);
}

/* Copyright 2026 network-send contributors. SPDX-License-Identifier: MIT */

#include "ring.h"

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static int failures = 0;

#define CHECK(condition)                                                     \
  do {                                                                       \
    if (!(condition)) {                                                      \
      fprintf(stderr, "%s:%d: CHECK failed: %s\n",                           \
              __FILE__, __LINE__, #condition);                               \
      ++failures;                                                            \
    }                                                                        \
  } while (0)

static bool near(float a, float b) {
  return fabsf(a - b) < 1e-6f;
}

static void test_capacity_and_reset(void) {
  ns_ring ring;
  CHECK(ns_ring_init(&ring, 10));
  CHECK(ring.allocated_frames == 16);
  CHECK(ns_ring_capacity(&ring) == 10);

  ns_ring_set_capacity(&ring, 7);
  CHECK(ns_ring_capacity(&ring) == 7);

  ns_ring_set_capacity(&ring, 1000);
  CHECK(ns_ring_capacity(&ring) == 16);

  ns_ring_set_capacity(&ring, 0);
  CHECK(ns_ring_capacity(&ring) == 1);

  ns_ring_destroy(&ring);
  CHECK(!ns_ring_init(&ring, 0));
}

static void test_push_pop_scaling_and_wrap(void) {
  ns_ring ring;
  CHECK(ns_ring_init(&ring, 8));
  ns_ring_set_capacity(&ring, 8);

  float left[16];
  float right[16];
  for (size_t i = 0; i < 16; ++i) {
    left[i] = (float)(i + 1);
    right[i] = -(float)(i + 1);
  }

  CHECK(ns_ring_push(&ring, left, right, 5, 0.5f) == 5);
  CHECK(ns_ring_overruns(&ring) == 0);

  float out[32];
  CHECK(ns_ring_pop(&ring, out, 3) == 3);
  for (size_t i = 0; i < 3; ++i) {
    CHECK(near(out[i * 2], left[i] * 0.5f));
    CHECK(near(out[i * 2 + 1], right[i] * 0.5f));
  }

  /* Two frames remain; add six more to fill the ring across the wrap. */
  CHECK(ns_ring_push(&ring, left + 5, right + 5, 6, 2.0f) == 6);
  CHECK(ns_ring_overruns(&ring) == 0);

  CHECK(ns_ring_pop(&ring, out, 16) == 8);
  for (size_t i = 0; i < 2; ++i) {
    CHECK(near(out[i * 2], left[i + 3] * 0.5f));
    CHECK(near(out[i * 2 + 1], right[i + 3] * 0.5f));
  }
  for (size_t i = 0; i < 6; ++i) {
    CHECK(near(out[(i + 2) * 2], left[i + 5] * 2.0f));
    CHECK(near(out[(i + 2) * 2 + 1], right[i + 5] * 2.0f));
  }

  CHECK(ns_ring_pop(&ring, out, 16) == 0);
  CHECK(ns_ring_push(&ring, left, right, 4, 0.0f) == 4);
  CHECK(ns_ring_pop(&ring, out, 16) == 4);
  for (size_t i = 0; i < 8; ++i) {
    CHECK(near(out[i], 0.0f));
  }

  ns_ring_destroy(&ring);
}

static void test_overflow_and_discard(void) {
  ns_ring ring;
  CHECK(ns_ring_init(&ring, 8));
  ns_ring_set_capacity(&ring, 8);

  float left[16];
  float right[16];
  for (size_t i = 0; i < 16; ++i) {
    left[i] = (float)i;
    right[i] = (float)(i + 100);
  }

  CHECK(ns_ring_push(&ring, left, right, 6, 1.0f) == 6);
  CHECK(ns_ring_push(&ring, left + 6, right + 6, 4, 1.0f) == 2);
  CHECK(ns_ring_overruns(&ring) == 1);

  /* First 6 frames plus the first 2 of the overflowing block fit. */
  float out[32];
  CHECK(ns_ring_pop(&ring, out, 16) == 8);
  for (size_t i = 0; i < 6; ++i) {
    CHECK(near(out[i * 2], left[i]));
    CHECK(near(out[i * 2 + 1], right[i]));
  }
  CHECK(near(out[12], left[6]));
  CHECK(near(out[13], right[6]));
  CHECK(near(out[14], left[7]));
  CHECK(near(out[15], right[7]));

  /* Full ring: nothing fits and a further overflow event is recorded. */
  CHECK(ns_ring_push(&ring, left, right, 8, 1.0f) == 8);
  CHECK(ns_ring_push(&ring, left, right, 4, 1.0f) == 0);
  CHECK(ns_ring_overruns(&ring) == 2);

  CHECK(ns_ring_push(&ring, left, right, 0, 1.0f) == 0);
  CHECK(ns_ring_overruns(&ring) == 2);

  CHECK(ns_ring_discard_pending(&ring) == 8);
  CHECK(ns_ring_push(&ring, left, right, 5, 1.0f) == 5);
  CHECK(ns_ring_discard_pending(&ring) == 5);
  CHECK(ns_ring_pop(&ring, out, 8) == 0);

  ns_ring_reset(&ring);
  CHECK(ns_ring_overruns(&ring) == 0);
  CHECK(ns_ring_pop(&ring, out, 8) == 0);

  ns_ring_destroy(&ring);
}

static void test_capacity_shrink_preserves_data(void) {
  ns_ring ring;
  CHECK(ns_ring_init(&ring, 8));
  ns_ring_set_capacity(&ring, 8);

  float left[8];
  float right[8];
  for (size_t i = 0; i < 8; ++i) {
    left[i] = (float)i;
    right[i] = (float)i;
  }

  CHECK(ns_ring_push(&ring, left, right, 6, 1.0f) == 6);
  ns_ring_set_capacity(&ring, 4);
  CHECK(ns_ring_push(&ring, left, right, 4, 1.0f) == 0);
  CHECK(ns_ring_overruns(&ring) == 1);

  float out[16];
  CHECK(ns_ring_pop(&ring, out, 16) == 6);
  CHECK(near(out[0], 0.0f));
  CHECK(near(out[10], 5.0f));

  ns_ring_destroy(&ring);
}

typedef struct {
  ns_ring*     ring;
  atomic_bool  stop;
  int          failures;
} stress_context;

static void* stress_consumer(void* argument) {
  stress_context* context = argument;
  float out[2 * 127];
  float previous = -1.0f;

  for (;;) {
    const size_t got = ns_ring_pop(context->ring, out, 127);
    for (size_t i = 0; i < got; ++i) {
      const float left = out[i * 2];
      const float right = out[i * 2 + 1];
      /* Every frame carries an exact index relationship, so a torn or mixed
       * frame is detected immediately.  Values are strictly increasing even
       * across producer drops and consumer resyncs. */
      if (!(left > previous) || right != -left - 0.5f) {
        ++context->failures;
      }
      previous = left;
    }
    if (got == 0 && atomic_load(&context->stop)) {
      break;
    }
  }
  return NULL;
}

static void test_threaded_spsc(void) {
  ns_ring ring;
  CHECK(ns_ring_init(&ring, 4096));
  ns_ring_set_capacity(&ring, 4096);

  stress_context context;
  context.ring = &ring;
  atomic_init(&context.stop, false);
  context.failures = 0;

  pthread_t consumer;
  CHECK(pthread_create(&consumer, NULL, stress_consumer, &context) == 0);

  float left[64];
  float right[64];
  const uint32_t total = 200000;
  for (uint32_t base = 0; base < total; base += 64) {
    for (uint32_t i = 0; i < 64; ++i) {
      const float value = (float)(base + i);
      left[i] = value;
      right[i] = -value - 0.5f;
    }
    (void)ns_ring_push(&ring, left, right, 64, 1.0f);
    if ((base & 0x3ff) == 0) {
      /* Give the consumer a chance to run, but also exercise full-ring
       * operation by not yielding on most iterations. */
      struct timespec pause = {.tv_sec = 0, .tv_nsec = 100000};
      nanosleep(&pause, NULL);
    }
  }
  atomic_store(&context.stop, true);
  CHECK(pthread_join(consumer, NULL) == 0);
  CHECK(context.failures == 0);

  ns_ring_destroy(&ring);
}

int main(void) {
  test_capacity_and_reset();
  test_push_pop_scaling_and_wrap();
  test_overflow_and_discard();
  test_capacity_shrink_preserves_data();
  test_threaded_spsc();

  if (failures != 0) {
    fprintf(stderr, "%d check(s) failed\n", failures);
    return 1;
  }
  printf("ring tests passed\n");
  return 0;
}

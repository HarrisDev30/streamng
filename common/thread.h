#ifndef THREAD_H
#define THREAD_H

/* Threads with an explicit stack size. The PS5's default thread stack is far
 * smaller than a PC's (8 MB), and RNNoise alone needs 64-96 KB of stack: v7.5
 * and v7.6 crashed on the console the moment noise removal ran on a default
 * stack. Every thread that does real work starts through here. */
#include <pthread.h>
#include <stddef.h>

static inline int thread_start(pthread_t *t, void *(*fn)(void *), void *arg, size_t stack_bytes) {
  pthread_attr_t at;
  pthread_attr_init(&at);
  pthread_attr_setstacksize(&at, stack_bytes);
  int rc = pthread_create(t, &at, fn, arg);
  pthread_attr_destroy(&at);
  return rc;
}

#define STACK_AUDIO (1024 * 1024) /* AAC encoder + mic mixer + RNNoise */
#define STACK_WORK (512 * 1024)   /* video, network, TLS, controller */

#endif

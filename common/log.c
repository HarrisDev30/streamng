/* slog() to stdout + a log file, and console notifications. The notification
 * request struct follows geodox/ps5-discord-ng (MIT, see
 * common/LICENSE.ps5-discord-ng). */
#include "stream_log.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef struct notify_request {
  char useless1[45];
  char message[3075];
} notify_request_t;
int sceKernelSendNotificationRequest(int, notify_request_t *, size_t, int);

static FILE *g_log;
static pthread_mutex_t g_log_mtx = PTHREAD_MUTEX_INITIALIZER;
static char g_path[256];
static long g_size;          /* bytes in the current file */
static int g_line_start = 1; /* the next byte starts a line (gets a time stamp) */
static volatile int g_debug;

#define ROTATE_AT_OPEN (512 * 1024)
#define ROTATE_WHILE_RUNNING (2 * 1024 * 1024)

/* daemon.log -> daemon.log.1 (replacing the older one). */
static void rotate_locked(void) {
  char old[300];
  snprintf(old, sizeof old, "%s.1", g_path);
  rename(g_path, old);
}

/* Append, so a crash leaves the previous run's lines for the next boot to
 * read; start a new file once it passes 512 KB (the old one becomes .1). A
 * run that writes a lot (detailed logging) moves on to a new file at 2 MB. */
void log_open(const char *path) {
  struct stat st;
  snprintf(g_path, sizeof g_path, "%s", path);
  if (stat(path, &st) == 0 && st.st_size > ROTATE_AT_OPEN) rotate_locked();
  g_log = fopen(path, "a");
  g_size = stat(path, &st) == 0 ? (long)st.st_size : 0;
  if (g_log) {
    g_size += fprintf(g_log, "\n===== log opened (unix time %ld, times below are UTC) =====\n", (long)time(NULL));
    fflush(g_log);
  }
  g_line_start = 1;
}

/* Force what's logged so far onto the disk (for startup checkpoints). */
void log_sync(void) {
  pthread_mutex_lock(&g_log_mtx);
  if (g_log) {
    fflush(g_log);
    fsync((fileno)(g_log)); /* the function, not the macro: no __isthreaded import */
  }
  pthread_mutex_unlock(&g_log_mtx);
}

void log_close(void) {
  pthread_mutex_lock(&g_log_mtx);
  if (g_log) fclose(g_log);
  g_log = NULL;
  pthread_mutex_unlock(&g_log_mtx);
}

void log_set_debug(int on) { g_debug = on ? 1 : 0; }
int log_debug_on(void) { return g_debug; }

void slog(const char *fmt, ...) {
  va_list ap;
  pthread_mutex_lock(&g_log_mtx);
  va_start(ap, fmt);
  vprintf(fmt, ap);
  va_end(ap);
  if (g_log) {
    if (g_line_start) { /* UTC time of day, worked out here: no extra system imports */
      long t = (long)(time(NULL) % 86400);
      g_size += fprintf(g_log, "%02ld:%02ld:%02ld ", t / 3600, t / 60 % 60, t % 60);
    }
    va_start(ap, fmt);
    int n = vfprintf(g_log, fmt, ap);
    va_end(ap);
    if (n > 0) g_size += n;
    size_t fl = strlen(fmt);
    g_line_start = fl > 0 && fmt[fl - 1] == '\n';
    fflush(g_log);
    if (g_size > ROTATE_WHILE_RUNNING && g_line_start) {
      fclose(g_log);
      rotate_locked();
      g_log = fopen(g_path, "a");
      g_size = 0;
      if (g_log) {
        g_size += fprintf(g_log, "===== log continued from %s.1 (unix time %ld) =====\n", g_path, (long)time(NULL));
        fflush(g_log);
      }
    }
  }
  pthread_mutex_unlock(&g_log_mtx);
}

void notify(const char *fmt, ...) {
  notify_request_t req;
  va_list ap;
  memset(&req, 0, sizeof req);
  va_start(ap, fmt);
  vsnprintf(req.message, sizeof req.message, fmt, ap);
  va_end(ap);
  sceKernelSendNotificationRequest(0, &req, sizeof req, 0);
}

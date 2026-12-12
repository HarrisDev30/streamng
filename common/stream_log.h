#ifndef STREAM_LOG_H
#define STREAM_LOG_H

/* Minimal stand-in for ps5-discord-ng's stream_log: slog() goes to stdout and
 * to the capture-dump log file opened by log_open(). */
void log_open(const char *path);
void log_close(void);
void log_sync(void); /* flush the log to disk (startup checkpoints) */
void slog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void notify(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* Detailed logging (the "Detailed logging" setting, for bug reports): dlog()
 * lines are tagged [dbg] and cost only a flag check while it is off. */
void log_set_debug(int on);
int log_debug_on(void);
#define dlog(fmt, ...)                                       \
  do {                                                       \
    if (log_debug_on()) slog("[dbg] " fmt, ##__VA_ARGS__); \
  } while (0)

#endif

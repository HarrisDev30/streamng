#ifndef DIAG_H
#define DIAG_H

/* Bug reports: console facts, a scrubber that takes personal details out of
 * log text, and the Markdown report the control page shows (laid out for a
 * GitHub issue). Nothing here is sent anywhere: the page shows the report and
 * the person copies it.
 *
 * diag_sys.c has the PS5-only parts (model, firmware, temperatures, process
 * list); the PC test build stubs them. */

#include <stddef.h>
#include <stdint.h>

/* ---- PS5 side (diag_sys.c) ---- */
typedef struct {
  char model[32];   /* raw model name, e.g. "CFI-7016" ("" if unknown) */
  uint32_t fw_raw;  /* kernel_get_fw_version(): 0x1360xxxx is 13.60 */
  int cpu_temp;     /* degrees C, -1 unknown */
  int soc_temp;     /* degrees C, -1 unknown */
  long cpu_mhz;     /* -1 unknown */
} diag_console_t;
void diag_console(diag_console_t *c);
/* Running process names, NUL-separated into out; returns how many (-1 on error). */
int diag_processes(char *out, size_t cap);

/* ---- portable ---- */
/* "PS5 Pro (CFI-70xx)": the series and disc or digital, without the region digits. */
void diag_model_text(const char *raw, char *out, size_t cap);
void diag_fw_text(uint32_t fw_raw, char *out, size_t cap);

#define DIAG_MAX_WORDS 24
typedef struct {
  const char *word[DIAG_MAX_WORDS]; /* replaced wherever it appears (any case) */
  const char *tag[DIAG_MAX_WORDS];  /* ...with this, e.g. "<twitch-user>" */
  int n;
} diag_scrub_t;
/* Add a word to take out (ignored if shorter than 3 characters). */
void diag_scrub_add(diag_scrub_t *s, const char *word, const char *tag);
/* One line of log text in, the same line with personal details replaced out. */
void diag_scrub(const diag_scrub_t *s, const char *in, char *out, size_t cap);

typedef struct {
  const char *version;     /* "7.6-faac" */
  const char *settings_md; /* Markdown table rows ("| name | value |\n"), safe to show */
  const char *stream_md;   /* the stream right now, same format */
  const char *log_path;    /* daemon.log (daemon.log.1 is read too) */
  const char *boot_log;    /* boot.log */
  long uptime_s;           /* daemon running for */
  int debug_on;
  long debug_left_s;
  diag_scrub_t scrub;
} diag_report_in_t;
/* The whole report as Markdown (malloc'd, under 60,000 characters). */
char *diag_report(const diag_report_in_t *in);

/* One line for the log: console model, firmware and what's running alongside. */
void diag_log_console(void);

#endif

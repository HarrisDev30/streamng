/* PC test for the bug report (common/diag.c): runs the scrubber over log
 * lines full of made-up secrets and fails if any get through, then builds a
 * whole report from a made-up log and checks it the same way.
 *
 *   cc -O1 -Wall -Wextra -Icommon tools/diag_test.c common/diag.c -o diag_test && ./diag_test [report.md]
 */
#include "diag.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Stand-ins for the PS5 parts. */
void diag_console(diag_console_t *c) {
  memset(c, 0, sizeof *c);
  snprintf(c->model, sizeof c->model, "CFI-7016");
  c->fw_raw = 0x13600000;
  c->cpu_temp = 61;
  c->soc_temp = 70;
  c->cpu_mhz = 3850;
}
int diag_processes(char *out, size_t cap) {
  static const char l[] = "kernel\0SceSysCore.elf\0SceShellUI\0eboot.bin\0elfldr.elf\0kstuff\0twitch-ng76.elf\0ftpsrv.elf\0";
  if (cap < sizeof l) return -1;
  memcpy(out, l, sizeof l);
  return 8;
}
void slog(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vprintf(fmt, ap);
  va_end(ap);
}

/* Made-up secrets: none of these may appear in scrubbed text. */
static const char *secret[] = {"CoolStreamer99", "coolstreamer99", "123456789", "abcdefghij0123456789abcdefgh",
                               "live_987654321_AbCdEfGhIjKlMnOpQrStUvWxYz", "192.168.1.50", "10.0.0.5",
                               "203.0.113.77", "myhouse.duckdns.org", "me@example.com", "Grandma Birthday",
                               "a1b2c3d4e5f6a1b2c3d4e5f6a1", "fe80::1c2b:3a4d:5e6f", "aa:bb:cc:dd:ee:ff",
                               "secretrefresh0123456789abcdef", "dev1ce0code9xyz", "MyHouse.DuckDNS.org", NULL};
/* Must still be there afterwards. */
static const char *keep[] = {"live-sjc.twitch.tv", "a.rtmps.youtube.com", "1.1.1.1", "127.0.0.1", "daemon.log",
                             "settings.json", "v7.6", "twitch-ng76.elf", "12:34:56", "PPSA01234", "443",
                             "1920x1080@59.94", "NetStream.Publish.Start", NULL};

static const char *lines[] = {
    "12:34:56 [twitch] logged in as CoolStreamer99",
    "[twitch] secrets loaded (stream key set, client id set, login coolstreamer99)",
    "[dbg] [twitch] GET /users?login=someoneelse&id=123456789 -> 200",
    "[dbg] [twitch] PATCH /channels?broadcaster_id=123456789 -> 204 (88 ms)",
    "[stream] twitch: rtmps://live-sjc.twitch.tv:443/app/live_987654321_AbCdEfGhIjKlMnOpQrStUvWxYz",
    "[stream] youtube: rtmps://a.rtmps.youtube.com:443/live2?key=a1b2c3d4e5f6a1b2c3d4e5f6a1",
    "[rtmp] connecting to myhouse.duckdns.org (203.0.113.77:1935 via 1.1.1.1, plain), app 'live2'",
    "[rtmp] connecting to live-sjc.twitch.tv (52.223.1.2:443 via system DNS, TLS), app 'app'",
    "[http] quit requested from 192.168.1.50",
    "[dbg] http POST /api/settings from 10.0.0.5:51234",
    "[boot] client abcdefghij0123456789abcdefgh refresh_token=secretrefresh0123456789abcdef",
    "[twitch] device_code=dev1ce0code9xyz polling",
    "[scenes] s2 saved (\"Grandma Birthday\", audio game)",
    "[net] via fe80::1c2b:3a4d:5e6f mac aa:bb:cc:dd:ee:ff",
    "contact me@example.com about daemon.log and settings.json",
    "[game] now playing Astro Bot (PPSA01234) on 127.0.0.1, v7.6 build twitch-ng76.elf.",
    "[stream] starting: 1920x1080@59.94 6000 kbps + AAC 160 kbps -> youtube",
    "[rtmp] status: NetStream.Publish.Start",
    "[rtmp] connecting to MyHouse.DuckDNS.org (8.8.8.8:443)",
    NULL};

static int check(const char *label, const char *text) {
  int bad = 0;
  for (int i = 0; secret[i]; i++)
    if (strstr(text, secret[i])) printf("LEAK in %s: %s\n", label, secret[i]), bad++;
  return bad;
}

int main(int argc, char **argv) {
  diag_scrub_t s = {.n = 0};
  diag_scrub_add(&s, "CoolStreamer99", "<twitch-user>");
  diag_scrub_add(&s, "123456789", "<twitch-id>");
  diag_scrub_add(&s, "abcdefghij0123456789abcdefgh", "<client-id>");
  diag_scrub_add(&s, "Grandma Birthday", "<scene name>");
  diag_scrub_add(&s, "ab", "<too short, ignored>");

  int bad = 0;
  char out[2048], joined[16384] = "";
  for (int i = 0; lines[i]; i++) {
    diag_scrub(&s, lines[i], out, sizeof out);
    printf("  %s\n> %s\n", lines[i], out);
    bad += check("line", out);
    strncat(joined, out, sizeof joined - strlen(joined) - 2);
    strcat(joined, "\n");
  }
  for (int i = 0; keep[i]; i++)
    if (!strstr(joined, keep[i])) printf("LOST (should be kept): %s\n", keep[i]), bad++;

  char model[96], fw[16];
  static const struct { const char *raw, *want; } models[] = {
      {"CFI-1015A", "PS5 (original), disc (CFI-10xxA)"}, {"CFI-1216B", "PS5 (original), digital (CFI-12xxB)"},
      {"CFI-2015", "PS5 Slim (CFI-20xx)"}, {"CFI-2016B", "PS5 Slim, digital (CFI-20xxB)"},
      {"CFI-7016", "PS5 Pro (CFI-70xx)"}, {"CFI-7021B", "PS5 Pro (CFI-70xxB)"},
      {"CFI-7116", "PS5 Pro (CFI-71xx)"}, {"CFI-2116B", "PS5 Slim, digital (CFI-21xxB)"},
      {"", "unknown model"}, {"DFI-T1000AA", "unknown model"}, {NULL, NULL}};
  for (int i = 0; models[i].raw; i++) {
    diag_model_text(models[i].raw, model, sizeof model);
    if (strcmp(model, models[i].want)) printf("MODEL %s -> %s (want %s)\n", models[i].raw, model, models[i].want), bad++;
  }
  diag_fw_text(0x13600000, fw, sizeof fw);
  if (strcmp(fw, "13.60")) printf("FW -> %s\n", fw), bad++;
  diag_fw_text(0x09400000, fw, sizeof fw);
  if (strcmp(fw, "9.40")) printf("FW -> %s\n", fw), bad++;

  /* A whole report from a made-up log with two runs, the first one crashing. */
  char dir[] = "/tmp/diag_testXXXXXX";
  if (!mkdtemp(dir)) return 2;
  char lp[300], bp[300];
  snprintf(lp, sizeof lp, "%s/daemon.log", dir);
  snprintf(bp, sizeof bp, "%s/boot.log", dir);
  FILE *f = fopen(lp, "w");
  fprintf(f, "\n===== log opened (unix time 1765400000, times below are UTC) =====\n");
  for (int k = 0; k < 400; k++)
    for (int i = 0; lines[i]; i++) fprintf(f, "01:00:%02d %s\n", k % 60, lines[i]);
  fprintf(f, "01:02:03 [out twitch] connection lost: write failed; reconnecting\n");
  fprintf(f, "01:02:04 [code] ```oops``` fence\n");
  fprintf(f, "\n===== log opened (unix time 1765400100, times below are UTC) =====\n");
  fprintf(f, "02:00:00 twitch-ng v7.6 starting\n02:00:01 [twitch] logged in as CoolStreamer99\n");
  fclose(f);
  f = fopen(bp, "w");
  fprintf(f, "1765400100 v7.6 1 process started\n1765400101 v7.6 6 control page up, all started\n");
  fclose(f);

  diag_report_in_t in = {.version = "7.6-test",
                         .settings_md = "| Twitch | on, logged in |\n| DNS server for streaming | public (1.1.1.1) |\n",
                         .stream_md = "| State | not streaming |\n",
                         .log_path = lp,
                         .boot_log = bp,
                         .uptime_s = 4000,
                         .debug_on = 1,
                         .debug_left_s = 200000,
                         .scrub = s};
  char *rep = diag_report(&in);
  if (!rep) return 2;
  bad += check("report", rep);
  size_t len = strlen(rep);
  int fences = 0;
  for (const char *p = rep; (p = strstr(p, "```")); p += 3) fences++;
  printf("\nreport: %zu characters, %d code fences%s\n", len, fences, fences % 2 ? " (UNBALANCED)" : "");
  if (len > 60000 || fences % 2) bad++;
  if (!strstr(rep, "ended without a clean exit")) printf("previous-run crash not reported\n"), bad++;
  if (!strstr(rep, "PS5 Pro (CFI-70xx)") || !strstr(rep, "| Firmware | 13.60 |")) printf("console rows wrong\n"), bad++;
  if (!strstr(rep, "`elfldr.elf`, `kstuff`, `ftpsrv.elf`")) printf("payload list wrong\n"), bad++;
  if (argc > 1) {
    FILE *o = fopen(argv[1], "w");
    if (o) fputs(rep, o), fclose(o);
  }
  free(rep);
  unlink(lp);
  unlink(bp);
  rmdir(dir);
  printf("%s (%d problems)\n", bad ? "FAILED" : "PASSED", bad);
  return bad ? 1 : 0;
}

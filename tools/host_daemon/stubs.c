/* PC stand-ins for the PS5-only parts of twitch-ng, so the real main.c,
 * scenes.c, web server and page run on a PC for testing (tools/host_daemon/run.sh).
 * The streamer is simulated: no capture, nothing is sent anywhere. */
#include "diag.h"
#include "game_detect.h"
#include "https.h"
#include "scene_enc.h"
#include "stream_log.h"
#include "stream_avcap.h"
#include "streamer.h"
#include "twitch_api.h"
#include "vault.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* The log goes to stdout and, like on the PS5, to daemon.log (bug reports read it). */
static FILE *g_logf;
static int g_dbg;
void log_open(const char *path) {
  g_logf = fopen(path, "a");
  if (g_logf) fprintf(g_logf, "\n===== log opened (unix time %ld, times below are UTC) =====\n", (long)time(NULL));
}
void log_close(void) {
  if (g_logf) fclose(g_logf);
  g_logf = NULL;
}
void log_sync(void) { fflush(stdout); }
void log_set_debug(int on) { g_dbg = on; }
int log_debug_on(void) { return g_dbg; }
void slog(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vprintf(fmt, ap);
  va_end(ap);
  fflush(stdout);
  if (g_logf) {
    long t = (long)(time(NULL) % 86400);
    fprintf(g_logf, "%02ld:%02ld:%02ld ", t / 3600, t / 60 % 60, t % 60);
    va_start(ap, fmt);
    vfprintf(g_logf, fmt, ap);
    va_end(ap);
    fflush(g_logf);
  }
}

/* Console facts for the bug report: a made-up PS5 Pro on 13.60. */
void diag_console(diag_console_t *c) {
  memset(c, 0, sizeof *c);
  snprintf(c->model, sizeof c->model, "CFI-7016");
  c->fw_raw = 0x13600000;
  c->cpu_temp = 58;
  c->soc_temp = 66;
  c->cpu_mhz = 3850;
}
int diag_processes(char *out, size_t cap) {
  static const char l[] = "kernel\0SceSysCore.elf\0SceShellUI\0elfldr.elf\0kstuff\0twitch-ng.elf\0";
  if (cap < sizeof l) return -1;
  memcpy(out, l, sizeof l);
  return 6;
}
void notify(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  printf("[notify] ");
  vprintf(fmt, ap);
  printf("\n");
  va_end(ap);
  fflush(stdout);
}

int game_detect(char *tid, size_t tc, char *name, size_t nc) {
  snprintf(tid, tc, "PPSA00000");
  snprintf(name, nc, "Test Game");
  return 1;
}

static vault_t g_v = {.stream_key = "test-key-not-real", .client_id = "x", .login = "hosttester", .display_name = "HostTester", .user_id = "11223344"};
static pthread_mutex_t g_vm = PTHREAD_MUTEX_INITIALIZER;
void twitch_init(void) {}
vault_t *twitch_vault_lock(void) { pthread_mutex_lock(&g_vm); return &g_v; }
void twitch_vault_unlock(int save) { (void)save; pthread_mutex_unlock(&g_vm); }
int twitch_login_start(char *u, size_t uc, char *uri, size_t urc, char *m, size_t mc) {
  (void)u; (void)uc; (void)uri; (void)urc;
  snprintf(m, mc, "not on a PC");
  return -1;
}
void twitch_login_state(char *o, size_t c, char *u, size_t uc, char *uri, size_t urc) {
  (void)u; (void)uc; (void)uri; (void)urc;
  snprintf(o, c, "idle");
}
void twitch_logout(void) {}
int twitch_logged_in(void) { return 0; }
int twitch_helix(const char *m, const char *p, const char *b, char **r) { (void)m; (void)p; (void)b; *r = NULL; return 401; }
void twitch_keepalive(void) {}
void url_encode(const char *in, char *out, size_t cap) { snprintf(out, cap, "%s", in); }
int vault_save_secret(const char *path, const void *d, size_t n) { (void)path; (void)d; (void)n; return 0; }
int vault_load_secret(const char *path, void *d, size_t n) { (void)path; memset(d, 0, n); return -1; }

/* ---- simulated streamer ---- */
static int g_running, g_brb, g_auto = 1;
static time_t g_t0;
static pthread_mutex_t g_sm = PTHREAD_MUTEX_INITIALIZER;
static struct { scene_clip_t *clip; int audio; char id[24]; } g_slot[STREAMER_SLOTS];

static int g_height;
int streamer_start(const streamer_cfg_t *c) {
  if (g_running) return -1;
  g_height = c->height;
  printf("[sim] stream start: %d destination(s), %dp at %ld kbps\n", c->n_out, c->height, c->bitrate_kbps);
  g_running = 1;
  g_t0 = time(NULL);
  return 0;
}
void streamer_stop(const char *why) {
  if (g_running) printf("[sim] stream stop: %s\n", why);
  g_running = 0;
}
void streamer_status(streamer_status_t *s) {
  memset(s, 0, sizeof *s);
  s->running = g_running;
  if (!g_running) return;
  s->height = g_height == 1440 ? 1440 : 1080;
  s->connected = s->tls = 1;
  s->uptime_s = time(NULL) - g_t0;
  s->fps = 59.9;
  s->kbps = g_brb ? 900 : 6100;
  s->paused = g_brb;
  s->brb_manual = g_brb;
  s->brb_reason = g_brb ? 1 : 0;
  s->n_out = 1;
  snprintf(s->out[0].name, sizeof s->out[0].name, "twitch");
  s->out[0].connected = s->out[0].tls = 1;
  s->out[0].kbps = s->kbps;
  if (g_brb) {
    pthread_mutex_lock(&g_sm);
    snprintf(s->scene, sizeof s->scene, "%s", g_slot[STREAMER_SLOT_MANUAL].id);
    pthread_mutex_unlock(&g_sm);
  }
}
void streamer_set_brb(int on) {
  if (on != g_brb) printf("[sim] manual scene %s\n", on ? "ON" : "off (game)");
  g_brb = on;
}
void streamer_set_auto_brb(int on) { g_auto = on; }
void streamer_set_transitions(int on) { printf("[sim] transitions %s\n", on ? "on" : "off"); }
void streamer_set_scene(int slot, scene_clip_t *clip, scene_clip_t *in, scene_clip_t *clip_hi, scene_clip_t *in_hi,
                        int audio, const char *id) {
  if (in) printf("[sim] slot %d fade-in: %d frames\n", slot, in->frames);
  if (clip_hi) printf("[sim] slot %d 1440p: %d frames, fade-in %d frames\n", slot, clip_hi->frames, in_hi ? in_hi->frames : 0);
  if (clip_hi) scene_clip_free(clip_hi);
  free(clip_hi);
  if (in_hi) scene_clip_free(in_hi);
  free(in_hi);
  if (in) scene_clip_free(in);
  free(in);
  static const char *sn[] = {"manual", "away", "blocked"};
  static const char *an[] = {"silent", "game", "mic"};
  printf("[sim] slot %s <- %s (%s, %d frames)\n", sn[slot], id, an[audio], clip ? clip->frames : 120);
  pthread_mutex_lock(&g_sm);
  scene_clip_t *old = g_slot[slot].clip;
  g_slot[slot].clip = clip;
  g_slot[slot].audio = audio;
  snprintf(g_slot[slot].id, sizeof g_slot[slot].id, "%s", id);
  pthread_mutex_unlock(&g_sm);
  if (old) scene_clip_free(old);
  free(old);
}
void streamer_set_mic(int on) { (void)on; }
void streamer_set_mic_mute(int m) { (void)m; }
int streamer_mic_muted(void) { return 0; }
int streamer_mic_unavailable(void) { return 0; }
void streamer_set_mic_levels(float a, float b) { (void)a; (void)b; }
void streamer_set_duck_timing(int a, int h, int r, float v) { (void)a; (void)h; (void)r; (void)v; }
void streamer_set_noise_removal(int on) { printf("[sim] noise removal %s\n", on ? "on" : "off"); }

/* The 1440p audio probe needs the PS5's capture: on a PC it only cues. */
int stream_avcap_audio_probe(uint32_t ra, int quiet_ms, int talk_ms, void (*cue)(const char *msg),
                             const char *dump_dir) {
  (void)dump_dir;
  (void)quiet_ms;
  (void)talk_ms;
  if (cue) cue("Audio probe: not on a PC");
  printf("[sim] audio probe for RA %u: no capture on a PC\n", ra);
  return -1;
}
void streamer_set_audio_swap(int on) { printf("[sim] audio swap test %s\n", on ? "on" : "off"); }
int stream_avcap_ra_probe(const uint32_t *claims, int nclaims, int watch_s) {
  for (int i = 0; i < nclaims; i++) printf("[sim] probe would claim %u\n", claims[i]);
  if (watch_s) printf("[sim] probe would watch %d s\n", watch_s); printf("[sim] resource profile probe: not on a PC\n"); return -1; }
void streamer_set_test_hi30(int on) { printf("[sim] 1440p30 test %s\n", on ? "on" : "off"); }
void stream_avcap_set_hi_profile(uint32_t ra) { printf("[sim] 1440p profile %u\n", ra); }
uint32_t stream_avcap_hi_profile(void) { return 11u; }

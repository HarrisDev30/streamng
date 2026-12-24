/* Bug reports: the scrubber, the console summary and the Markdown report.
 * See diag.h. Plain C with no PS5 calls, so the PC tests run this exact code. */
#ifdef DIR
#undef DIR /* the PC test build passes the data folder as DIR; here it's <dirent.h>'s type */
#endif
#include "diag.h"
#include "stream_log.h"

#include <ctype.h>
#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define REPORT_MAX 60000 /* GitHub takes 65,536 characters in an issue */
#define LOG_LINES_MAX 1500
#define LOG_READ_MAX (600 * 1024)

/* ---------------- console text ---------------- */

void diag_model_text(const char *raw, char *out, size_t cap) {
  const char *p = raw ? strstr(raw, "CFI-") : NULL;
  if (!p || !isdigit((unsigned char)p[4]) || !isdigit((unsigned char)p[5])) {
    snprintf(out, cap, "unknown model");
    return;
  }
  int series = (p[4] - '0') * 10 + (p[5] - '0');
  char letter = isdigit((unsigned char)p[6]) && isdigit((unsigned char)p[7]) ? p[8] : 0;
  int pro = series >= 70 && series <= 79; /* CFI-70xx, and the CFI-71xx revision */
  const char *type = series >= 10 && series <= 12 ? "PS5 (original)"
                     : series >= 20 && series <= 29 ? "PS5 Slim"
                     : pro                          ? "PS5 Pro"
                                                    : "PS5 (unknown series)";
  const char *drive = pro ? "" : letter == 'A' ? ", disc" : letter == 'B' ? ", digital" : "";
  /* The last two digits are the region: left out. */
  if (letter >= 'A' && letter <= 'Z')
    snprintf(out, cap, "%s%s (CFI-%c%cxx%c)", type, drive, p[4], p[5], letter);
  else
    snprintf(out, cap, "%s%s (CFI-%c%cxx)", type, drive, p[4], p[5]);
}

void diag_fw_text(uint32_t fw, char *out, size_t cap) {
  if (!fw) snprintf(out, cap, "unknown");
  else snprintf(out, cap, "%x.%02x", (fw >> 24) & 0xff, (fw >> 16) & 0xff);
}

/* ---------------- scrubber ---------------- */

typedef struct {
  char *b;
  size_t n, cap;
} sbuf_t;

static void put(sbuf_t *o, const char *s, size_t len) {
  for (size_t i = 0; i < len && o->n + 1 < o->cap; i++) o->b[o->n++] = s[i];
  if (o->cap) o->b[o->n] = 0;
}
static void puts_(sbuf_t *o, const char *s) { put(o, s, strlen(s)); }

void diag_scrub_add(diag_scrub_t *s, const char *word, const char *tag) {
  if (!word || strlen(word) < 3 || s->n >= DIAG_MAX_WORDS) return;
  s->word[s->n] = word;
  s->tag[s->n] = tag;
  s->n++;
}

static int ci_match(const char *a, const char *w, size_t wl) {
  for (size_t i = 0; i < wl; i++)
    if (!a[i] || tolower((unsigned char)a[i]) != tolower((unsigned char)w[i])) return 0;
  return 1;
}

/* Pass 1: known words (login, display name, IDs, scene names). */
static void pass_words(const diag_scrub_t *s, const char *in, sbuf_t *o) {
  for (const char *p = in; *p;) {
    int hit = 0;
    for (int i = 0; s && i < s->n; i++) {
      size_t wl = strlen(s->word[i]);
      /* whole words only, so a number ID doesn't match inside a longer number */
      if ((p == in || !isalnum((unsigned char)p[-1])) && ci_match(p, s->word[i], wl) && !isalnum((unsigned char)p[wl])) {
        puts_(o, s->tag[i]);
        p += wl;
        hit = 1;
        break;
      }
    }
    if (!hit) put(o, p++, 1);
  }
}

static int valch(char c) { return c && !isspace((unsigned char)c) && !strchr("&\"',;)]}>", c); }

/* Past one value, including any <tag> an earlier pass put inside it. */
static const char *skip_value(const char *p) {
  int in_tag = 0;
  while (*p) {
    if (*p == '<') in_tag = 1;
    else if (*p == '>' && in_tag) in_tag = 0;
    else if (!in_tag && !valch(*p)) break;
    p++;
  }
  return p;
}

/* Pass 2: "logged in as NAME", name=VALUE pairs that carry IDs or secrets,
 * and anything after the app in an rtmp(s):// URL (that's the stream key). */
static void pass_pairs(const char *in, sbuf_t *o) {
  static const char *keys[] = {"login=", "user_id=", "broadcaster_id=", "moderator_id=", "sender_id=",
                               "message_id=", "client_id=", "client_secret=", "access_token=", "refresh_token=",
                               "device_code=", "code=", "key=", "token=", "secret=", NULL};
  for (const char *p = in; *p;) {
    if (ci_match(p, "logged in as ", 13)) {
      puts_(o, "logged in as <twitch-user>");
      p = skip_value(p + 13);
      continue;
    }
    int hit = 0;
    if (p == in || (!isalnum((unsigned char)p[-1]) && p[-1] != '_')) { /* a whole name only */
      for (int i = 0; keys[i]; i++) {
        size_t kl = strlen(keys[i]);
        if (ci_match(p, keys[i], kl)) {
          put(o, p, kl);
          p += kl;
          if (valch(*p) || *p == '<') puts_(o, strstr(keys[i], "id=") || !strcmp(keys[i], "login=") ? "<id>" : "<redacted>");
          p = skip_value(p);
          hit = 1;
          break;
        }
      }
    }
    if (hit) continue;
    if (ci_match(p, "rtmp://", 7) || ci_match(p, "rtmps://", 8)) {
      const char *q = strstr(p, "://") + 3;
      while (*q && *q != '/' && valch(*q)) q++; /* host[:port] */
      if (*q == '/') {
        q++;
        while (*q && *q != '/' && *q != '?' && valch(*q)) q++; /* app */
      }
      put(o, p, (size_t)(q - p));
      p = q;
      if (*p == '/' || *p == '?') {
        puts_(o, "/<key>");
        p = skip_value(p);
      }
      continue;
    }
    put(o, p++, 1);
  }
}

static int tokch(char c) { return isalnum((unsigned char)c) || (c && strchr("._%+@:-", c)); }

static int parse_ipv4(const char *s, size_t len, unsigned char ip[4]) {
  char t[24];
  if (len >= sizeof t) return 0;
  memcpy(t, s, len);
  t[len] = 0;
  int a, b, c, d;
  char tail;
  if (sscanf(t, "%d.%d.%d.%d%c", &a, &b, &c, &d, &tail) != 4) return 0;
  if (a < 0 || a > 255 || b < 0 || b > 255 || c < 0 || c > 255 || d < 0 || d > 255) return 0;
  for (size_t i = 0; i < len; i++)
    if (!isdigit((unsigned char)t[i]) && t[i] != '.') return 0;
  ip[0] = (unsigned char)a, ip[1] = (unsigned char)b, ip[2] = (unsigned char)c, ip[3] = (unsigned char)d;
  return 1;
}

static const char *ip_tag(const unsigned char ip[4], char *keep, size_t kcap) {
  /* Well-known public DNS servers say something useful and nothing personal. */
  static const char *dns[] = {"1.1.1.1", "1.0.0.1", "8.8.8.8", "8.8.4.4", "9.9.9.9", "149.112.112.112",
                              "208.67.222.222", "208.67.220.220", NULL};
  snprintf(keep, kcap, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
  for (int i = 0; dns[i]; i++)
    if (!strcmp(keep, dns[i])) return keep;
  if (ip[0] == 127 || (ip[0] == 0 && !ip[1] && !ip[2] && !ip[3])) return keep;
  if (ip[0] == 10 || (ip[0] == 172 && ip[1] >= 16 && ip[1] <= 31) || (ip[0] == 192 && ip[1] == 168) ||
      (ip[0] == 169 && ip[1] == 254) || (ip[0] == 100 && ip[1] >= 64 && ip[1] <= 127))
    return "<lan-ip>";
  return "<public-ip>";
}

static int host_allowed(const char *h, size_t len) {
  static const char *ok[] = {"twitch.tv", "live-video.net", "ttvnw.net", "jtvnw.net", "youtube.com", "google.com",
                             "googleapis.com", "gstatic.com", "facebook.com", "fbcdn.net", "tiktok.com", "tiktokv.com",
                             "tiktokcdn.com", "byteoversea.com", "github.com", "githubusercontent.com", NULL};
  for (int i = 0; ok[i]; i++) {
    size_t l = strlen(ok[i]);
    if (len == l && ci_match(h, ok[i], l)) return 1;
    if (len > l && h[len - l - 1] == '.' && ci_match(h + len - l, ok[i], l)) return 1;
  }
  return 0;
}

/* A name.name.tld that isn't a file name or a version. */
static int looks_like_host(const char *s, size_t len) {
  static const char *ext[] = {"log",  "json", "elf", "bin", "sprx", "prx", "txt", "ini", "mp4", "png", "jpg",
                              "jpeg", "gif",  "md",  "html", "htm", "flv", "csv", "f32", "wav", "pkg", "self",
                              "so",   "zip",  "tar", "gz",   "dat", "cfg", "xml", "js",  "css", "sh",  "py", NULL};
  const char *dot = NULL;
  for (size_t i = 0; i < len; i++) {
    if (s[i] == '.') dot = s + i;
    else if (!isalnum((unsigned char)s[i]) && s[i] != '-') return 0;
  }
  if (!dot || dot == s) return 0;
  size_t tl = len - (size_t)(dot + 1 - s);
  if (tl < 2 || tl > 24) return 0;
  for (size_t i = 0; i < tl; i++)
    if (!isalpha((unsigned char)dot[1 + i])) return 0;
  for (int i = 0; ext[i]; i++)
    if (tl == strlen(ext[i]) && ci_match(dot + 1, ext[i], tl)) return 0;
  int upper = 0;
  for (size_t i = 0; i < len; i++) upper |= isupper((unsigned char)s[i]) != 0;
  if (!upper) return 1;
  /* Mixed case (NetStream.Publish.Start) is a host only with a common ending. */
  static const char *tld[] = {"com", "net", "org", "tv", "io", "me", "gg", "co", "us", "uk", "de", "ca",
                              "info", "dev", "app", "xyz", "live", "online", "site", NULL};
  for (int i = 0; tld[i]; i++)
    if (tl == strlen(tld[i]) && ci_match(dot + 1, tld[i], tl)) return 1;
  return 0;
}

static void scrub_token(const char *s, size_t len, sbuf_t *o) {
  /* Trailing punctuation belongs to the sentence. */
  size_t tail = 0;
  while (len > 0 && strchr(".:-", s[len - 1])) len--, tail++;
  const char *after = s + len;
  if (!len) {
    put(o, after, tail);
    return;
  }
  /* address:port */
  size_t base = len;
  const char *colon = memchr(s, ':', len);
  int one_colon = colon && !memchr(colon + 1, ':', len - (size_t)(colon + 1 - s));
  if (one_colon) {
    int digits = colon + 1 < s + len;
    for (const char *q = colon + 1; q < s + len; q++) digits &= isdigit((unsigned char)*q) != 0;
    if (digits) base = (size_t)(colon - s);
  }
  unsigned char ip[4];
  char keep[24];
  const char *at = memchr(s, '@', len);
  int colons = 0, hexonly = 1, letters = 0, digitsn = 0;
  for (size_t i = 0; i < len; i++) {
    char c = s[i];
    if (c == ':') colons++;
    else if (!isxdigit((unsigned char)c)) hexonly = 0;
    if (isalpha((unsigned char)c)) letters++;
    if (isdigit((unsigned char)c)) digitsn++;
  }
  if (at && at > s && looks_like_host(at + 1, len - (size_t)(at + 1 - s))) {
    puts_(o, "<email>");
  } else if (parse_ipv4(s, base, ip)) {
    puts_(o, ip_tag(ip, keep, sizeof keep));
    put(o, s + base, len - base);
  } else if (colons >= 3 && hexonly) {
    puts_(o, "<addr>"); /* IPv6 or MAC */
  } else if (looks_like_host(s, base)) {
    if (host_allowed(s, base)) put(o, s, base);
    else puts_(o, "<host>");
    put(o, s + base, len - base);
  } else if (len >= 24 && letters && digitsn && !memchr(s, '.', len) && !memchr(s, ':', len)) {
    puts_(o, "<redacted>"); /* looks like a key or token */
  } else {
    put(o, s, len);
  }
  put(o, after, tail);
}

/* Pass 3: addresses, host names, emails and token-like strings. */
static void pass_tokens(const char *in, sbuf_t *o) {
  for (const char *p = in; *p;) {
    if (*p == '<') { /* a tag from an earlier pass */
      const char *e = strchr(p, '>');
      if (e) {
        put(o, p, (size_t)(e + 1 - p));
        p = e + 1;
        continue;
      }
    }
    if (tokch(*p)) {
      const char *q = p;
      while (tokch(*q)) q++;
      scrub_token(p, (size_t)(q - p), o);
      p = q;
    } else {
      put(o, p++, 1);
    }
  }
}

void diag_scrub(const diag_scrub_t *s, const char *in, char *out, size_t cap) {
  size_t n = strlen(in) * 2 + 64;
  char *a = malloc(n), *b = malloc(n);
  if (!a || !b) {
    snprintf(out, cap, "<line left out>");
    free(a);
    free(b);
    return;
  }
  sbuf_t o1 = {a, 0, n}, o2 = {b, 0, n}, o3 = {out, 0, cap};
  a[0] = b[0] = 0;
  pass_words(s, in, &o1);
  pass_pairs(a, &o2);
  if (cap) out[0] = 0;
  pass_tokens(b, &o3);
  free(a);
  free(b);
}

/* ---------------- jailbreak evidence ---------------- */

typedef struct {
  const char *label;
  char kind; /* 'p' process name contains, 'f' file or folder exists, 'd' a /data entry starts with */
  const char *what;
} marker_t;

/* What each tool leaves behind, from its own source code. A match is
 * evidence, not proof: the report says what was seen and asks the person. */
static const marker_t g_markers[] = {
#include "diag_markers.h"
    {NULL, 0, NULL}};

/* An entry in /data whose name starts with `prefix`. */
static int data_has_prefix(const char *prefix) {
  DIR *d = opendir("/data");
  if (!d) return 0;
  int hit = 0;
  struct dirent *e;
  while (!hit && (e = readdir(d))) hit = !strncmp(e->d_name, prefix, strlen(prefix));
  closedir(d);
  return hit;
}

static int proc_has(const char *procs, int n, const char *what) {
  size_t wl = strlen(what);
  const char *p = procs;
  for (int i = 0; i < n; i++) {
    for (const char *q = p; *q; q++)
      if (ci_match(q, what, wl)) return 1;
    p += strlen(p) + 1;
  }
  return 0;
}

static int is_system_proc(const char *name) {
  static const char *pre[] = {"Sce", "sce", "eboot", "kernel", "idle", "init", "audit", "mini-syscore",
                              "twitch-ng", "Shell", "Gnm", "Agc", "orbis", "prospero", "webrtc_daemon", NULL};
  static const char *exact[] = {"usb", "pagedaemon", "localpagedaemon", "rand_harvestq", "cam", "geom", "intr",
                                "swapper", "vmdaemon", "bufdaemon", "syncer", "vnlru", "acpi", "crypto", NULL};
  for (int i = 0; pre[i]; i++)
    if (!strncmp(name, pre[i], strlen(pre[i]))) return 1;
  for (int i = 0; exact[i]; i++)
    if (!strcmp(name, exact[i])) return 1;
  return 0;
}

/* ---------------- report helpers ---------------- */

typedef struct {
  char *b;
  size_t n, cap;
} str_t;

static void sadd(str_t *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sadd(str_t *s, const char *fmt, ...) {
  va_list ap;
  for (;;) {
    va_start(ap, fmt);
    int w = vsnprintf(s->b + s->n, s->cap - s->n, fmt, ap);
    va_end(ap);
    if (w < 0) return;
    if ((size_t)w < s->cap - s->n) {
      s->n += (size_t)w;
      return;
    }
    size_t nc = s->cap * 2 + (size_t)w;
    char *nb = realloc(s->b, nc);
    if (!nb) return;
    s->b = nb;
    s->cap = nc;
  }
}

/* Unix time -> "2026-12-11 01:23 UTC", without gmtime (no new imports). */
static void utc_text(long t, char *out, size_t cap) {
  long days = t / 86400, sec = t % 86400;
  long z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097;
  long doe = z - era * 146097, yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  long y = yoe + era * 400, doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
  long d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9;
  snprintf(out, cap, "%04ld-%02ld-%02ld %02ld:%02ld UTC", y + (m <= 2), m, d, sec / 3600, sec / 60 % 60);
}

static void dur_text(long s, char *out, size_t cap) {
  if (s < 0) s = 0;
  if (s >= 86400) snprintf(out, cap, "%ld d %ld h", s / 86400, s / 3600 % 24);
  else if (s >= 3600) snprintf(out, cap, "%ld h %ld min", s / 3600, s / 60 % 60);
  else snprintf(out, cap, "%ld min", s / 60);
}

/* The last `max` bytes of a file (whole lines only when cut). */
static char *read_tail(const char *path, long max, long *len_out) {
  *len_out = 0;
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  fseek(f, 0, SEEK_END);
  long size = ftell(f), start = size > max ? size - max : 0;
  fseek(f, start, SEEK_SET);
  char *b = malloc((size_t)(size - start) + 1);
  if (!b) {
    fclose(f);
    return NULL;
  }
  long n = (long)fread(b, 1, (size_t)(size - start), f);
  fclose(f);
  b[n] = 0;
  if (start > 0) {
    char *nl = strchr(b, '\n');
    if (nl) {
      n -= (long)(nl + 1 - b);
      memmove(b, nl + 1, (size_t)n + 1);
    }
  }
  *len_out = n;
  return b;
}

/* Split in place into lines; returns the count. */
static int split_lines(char *b, char ***lines_out) {
  int n = 0, cap = 1024;
  char **v = malloc(sizeof(char *) * (size_t)cap);
  for (char *p = b; v && p && *p;) {
    char *nl = strchr(p, '\n');
    if (nl) *nl = 0;
    if (n == cap) {
      char **nv = realloc(v, sizeof(char *) * (size_t)(cap *= 2));
      if (!nv) break;
      v = nv;
    }
    v[n++] = p;
    p = nl ? nl + 1 : NULL;
  }
  *lines_out = v;
  return v ? n : 0;
}

static int problem_line(const char *l) {
  static const char *w[] = {"fail", "error", "lost", "refused", "rejected", "can't", "cannot", "could not",
                            "timed out", "timeout", "denied", "invalid", "not available", "stopped working",
                            "busy", "crash", "FAIL", NULL};
  if (strstr(l, "[live ") || strstr(l, "[end ")) return strstr(l, "DOWN") != NULL;
  if (strstr(l, "[dbg]")) return 0;
  for (int i = 0; w[i]; i++)
    for (const char *p = l; *p; p++)
      if (ci_match(p, w[i], strlen(w[i]))) return 1;
  return 0;
}

/* Text inside a ``` block must not close it. */
static void fence_safe(char *l) {
  for (char *p = l; (p = strstr(p, "```"));) p[0] = p[1] = p[2] = '\'';
}

/* ---------------- the report ---------------- */

char *diag_report(const diag_report_in_t *in) {
  str_t r = {malloc(16384), 0, 16384};
  if (!r.b) return NULL;
  r.b[0] = 0;
  char t1[96], t2[96], line[2048];

  diag_console_t c;
  diag_console(&c);
  char model[96], fw[16];
  diag_model_text(c.model, model, sizeof model);
  diag_fw_text(c.fw_raw, fw, sizeof fw);

  /* The log: daemon.log.1 then daemon.log, up to LOG_READ_MAX in all. */
  char p1[300];
  snprintf(p1, sizeof p1, "%s.1", in->log_path);
  long l_cur = 0, l_old = 0;
  char *cur = read_tail(in->log_path, LOG_READ_MAX, &l_cur);
  char *old = l_cur < LOG_READ_MAX ? read_tail(p1, LOG_READ_MAX - l_cur, &l_old) : NULL;
  char *all = malloc((size_t)(l_cur + l_old) + 2);
  if (all) {
    all[0] = 0;
    if (old) memcpy(all, old, (size_t)l_old), all[l_old] = 0;
    if (cur) memcpy(all + l_old, cur, (size_t)l_cur + 1);
  }
  free(cur);
  free(old);
  char **lines = NULL;
  int nl = all ? split_lines(all, &lines) : 0;

  /* Previous run: did it end with "[http] exiting"? */
  int last_open = -1, prev_open = -1;
  for (int i = 0; i < nl; i++)
    if (strstr(lines[i], "===== log opened")) prev_open = last_open, last_open = i;
  const char *prev = "not in the log";
  if (last_open > 0 && prev_open >= 0) {
    int j = last_open - 1;
    while (j > prev_open && !lines[j][0]) j--;
    prev = strstr(lines[j], "[http] exiting") ? "ended cleanly"
                                              : "ended without a clean exit (a crash, or the console was turned off)";
  }

  /* Header */
  sadd(&r, "## twitch-ng bug report\n\n");
  sadd(&r, "<!-- Read this report before you post it. It leaves out stream keys, your Twitch name, IP addresses "
           "and the console's serial number; remove anything else you don't want public. -->\n\n");
  sadd(&r, "| | |\n|---|---|\n");
  sadd(&r, "| twitch-ng | %s |\n", in->version);
  sadd(&r, "| Console | %s |\n", model);
  sadd(&r, "| Firmware | %s |\n", fw);
  dur_text(in->uptime_s, t1, sizeof t1);
  sadd(&r, "| twitch-ng running for | %s |\n", t1);
  sadd(&r, "| Previous run | %s |\n", prev);
  dur_text(in->debug_left_s, t2, sizeof t2);
  if (in->debug_on) sadd(&r, "| Detailed logging | on (%s left) |\n", t2);
  else sadd(&r, "| Detailed logging | off |\n");
  utc_text((long)time(NULL), t1, sizeof t1);
  sadd(&r, "| Report made | %s |\n\n", t1);

  /* Jailbreak and payloads */
  char *procs = malloc(16384);
  int np = procs ? diag_processes(procs, 16384) : -1;
  sadd(&r, "### Jailbreak and payloads\n\n");
  sadd(&r, "**How did you jailbreak, and what do you load?** _(please fill in, e.g. \"Y2JB, then kstuff and "
           "etaHEN from the autoloader\")_\n\n");
  int found = 0;
  for (int i = 0; g_markers[i].label; i++) {
    const marker_t *m = &g_markers[i];
    struct stat st;
    int hit = m->kind == 'p' ? (np > 0 && proc_has(procs, np, m->what))
              : m->kind == 'f' ? stat(m->what, &st) == 0
              : m->kind == 'd' ? data_has_prefix(m->what)
                               : 0;
    if (!hit) continue;
    sadd(&r, "%s- %s: %s `%s`\n", found ? "" : "Seen on the console (a hint, not proof):\n\n", m->label,
         m->kind == 'p' ? "running, process" : m->kind == 'f' ? "folder or file (may be from an earlier setup)"
                                                              : "in /data (may be from an earlier setup)",
         m->what);
    found++;
  }
  if (!found) sadd(&r, "Nothing known was seen on the console.\n");
  if (np > 0) {
    sadd(&r, "\nProcesses that aren't the PS5's own: ");
    int k = 0;
    const char *p = procs;
    for (int i = 0; i < np; i++, p += strlen(p) + 1) {
      if (is_system_proc(p)) continue;
      int dup = 0;
      const char *q = procs;
      for (int j = 0; j < i; j++, q += strlen(q) + 1) dup |= !strcmp(p, q);
      if (dup) continue;
      diag_scrub(&in->scrub, p, line, sizeof line);
      sadd(&r, "%s`%s`", k++ ? ", " : "", line);
    }
    sadd(&r, "%s\n\n<details><summary>All processes (%d)</summary>\n\n```text\n", k ? "" : "none", np);
    p = procs;
    for (int i = 0; i < np; i++, p += strlen(p) + 1) {
      diag_scrub(&in->scrub, p, line, sizeof line);
      fence_safe(line);
      sadd(&r, "%s\n", line);
    }
    sadd(&r, "```\n\n</details>\n\n");
  } else {
    sadd(&r, "\nThe process list could not be read.\n\n");
  }
  free(procs);

  /* Settings and stream */
  sadd(&r, "### Settings\n\n| Setting | Value |\n|---|---|\n%s\n", in->settings_md ? in->settings_md : "");
  sadd(&r, "### Stream right now\n\n| | |\n|---|---|\n%s", in->stream_md ? in->stream_md : "");
  if (c.cpu_temp >= 0 || c.soc_temp >= 0 || c.cpu_mhz > 0)
    sadd(&r, "| Console | CPU %d °C, SoC %d °C, CPU clock %ld MHz |\n", c.cpu_temp, c.soc_temp, c.cpu_mhz);
  sadd(&r, "\n");

  /* Recent problems: from this run and the one before. */
  int from = prev_open >= 0 ? prev_open : 0, cnt = 0, idx[20];
  for (int i = nl - 1; i >= from && cnt < 20; i--)
    if (problem_line(lines[i])) idx[cnt++] = i;
  sadd(&r, "### Recent problems in the log\n\n");
  if (!cnt) {
    sadd(&r, "None found.\n\n");
  } else {
    sadd(&r, "```text\n");
    for (int i = cnt - 1; i >= 0; i--) {
      diag_scrub(&in->scrub, lines[idx[i]], line, sizeof line);
      fence_safe(line);
      sadd(&r, "%s\n", line);
    }
    sadd(&r, "```\n\n");
  }

  /* boot.log: startup steps, last few */
  long bl = 0;
  char *boot = in->boot_log ? read_tail(in->boot_log, 2048, &bl) : NULL;
  char **bv = NULL;
  int bn = boot ? split_lines(boot, &bv) : 0;
  if (bn > 0) {
    sadd(&r, "<details><summary>Startup steps (boot.log)</summary>\n\n```text\n");
    for (int i = bn > 12 ? bn - 12 : 0; i < bn; i++) {
      char *sp = strchr(bv[i], ' ');
      long t = atol(bv[i]);
      if (sp && t > 0) utc_text(t, t1, sizeof t1);
      diag_scrub(&in->scrub, sp ? sp + 1 : bv[i], line, sizeof line);
      fence_safe(line);
      sadd(&r, "%s %s\n", sp && t > 0 ? t1 : "", line);
    }
    sadd(&r, "```\n\n</details>\n\n");
  }
  free(bv);
  free(boot);

  /* The log tail, as much as fits. */
  const char *foot = "```\n\n</details>\n";
  long budget = REPORT_MAX - (long)r.n - 200 - (long)strlen(foot);
  int first = nl, used = 0;
  long sum = 0;
  char **sl = calloc((size_t)(nl > 0 ? nl : 1), sizeof(char *));
  for (int i = nl - 1; sl && i >= 0 && used < LOG_LINES_MAX; i--) {
    diag_scrub(&in->scrub, lines[i], line, sizeof line);
    fence_safe(line);
    long ll = (long)strlen(line) + 1;
    if (sum + ll > budget) break;
    sl[i] = strdup(line);
    sum += ll;
    first = i;
    used++;
  }
  sadd(&r, "<details><summary>Log: last %d lines of daemon.log (times are UTC)</summary>\n\n```text\n", used);
  for (int i = first; sl && i < nl; i++) {
    if (sl[i]) sadd(&r, "%s\n", sl[i]);
    free(sl[i]);
  }
  sadd(&r, "%s", foot);
  free(sl);
  free(lines);
  free(all);
  return r.b;
}

void diag_log_console(void) {
  diag_console_t c;
  diag_console(&c);
  char model[96], fw[16];
  diag_model_text(c.model, model, sizeof model);
  diag_fw_text(c.fw_raw, fw, sizeof fw);
  slog("[console] %s, firmware %s\n", model, fw);
}

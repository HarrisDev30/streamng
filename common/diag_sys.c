/* PS5 side of the bug report: model, firmware, temperatures and the process
 * list. Never reads the serial number or any console or account ID. */
#include "diag.h"

#include <ps5/kernel.h>

#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <unistd.h>

int sceKernelGetHwModelName(char *);
int sceKernelGetCpuTemperature(int *);
int sceKernelGetSocSensorTemperature(int, int *);
long sceKernelGetCpuFrequency(void);

void diag_console(diag_console_t *c) {
  memset(c, 0, sizeof *c);
  char m[256] = "";
  if (sceKernelGetHwModelName(m) == 0) {
    m[sizeof m - 1] = 0;
    strncpy(c->model, m, sizeof c->model - 1);
  }
  c->fw_raw = kernel_get_fw_version();
  int t = 0;
  c->cpu_temp = sceKernelGetCpuTemperature(&t) == 0 ? t : -1;
  t = 0;
  c->soc_temp = sceKernelGetSocSensorTemperature(0, &t) == 0 ? t : -1;
  long hz = sceKernelGetCpuFrequency();
  c->cpu_mhz = hz > 0 ? hz / 1000000 : -1;
}

int diag_processes(char *out, size_t cap) {
  int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
  size_t len = 0;
  if (cap) out[0] = 0;
  if (sysctl(mib, 4, NULL, &len, NULL, 0) != 0 || !len) return -1;
  len += 16 * sizeof(struct kinfo_proc); /* room for processes started meanwhile */
  char *buf = malloc(len);
  if (!buf) return -1;
  if (sysctl(mib, 4, buf, &len, NULL, 0) != 0) {
    free(buf);
    return -1;
  }
  int n = 0;
  size_t used = 0;
  for (size_t off = 0; off + sizeof(int) <= len;) {
    struct kinfo_proc *ki = (struct kinfo_proc *)(buf + off);
    if (ki->ki_structsize <= 0) break;
    off += (size_t)ki->ki_structsize;
    /* Loaders start us as "payload.elf"; name ourselves so we don't count as an unknown payload. */
    const char *nm = ki->ki_pid == getpid() ? "twitch-ng (this payload)" : ki->ki_comm;
    size_t l = ki->ki_pid == getpid() ? strlen(nm) : strnlen(nm, sizeof ki->ki_comm);
    if (!l || used + l + 2 > cap) continue;
    memcpy(out + used, nm, l);
    used += l;
    out[used++] = 0;
    n++;
  }
  if (used < cap) out[used] = 0;
  free(buf);
  return n;
}

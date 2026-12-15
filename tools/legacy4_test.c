/* PC test for common/avcap_legacy4.c: the 4.x OpenVideo request must match,
 * byte for byte, the builder the reporter of GitHub issue #1 ran on 4.03
 * (copied below as the reference), and the 1440p variant may only differ in
 * the resolution fields.
 *   cc -O2 -Wall -Wextra -I common tools/legacy4_test.c common/avcap_legacy4.c -o /tmp/legacy4_test && /tmp/legacy4_test */
#include "avcap_legacy4.h"

#include <stdio.h>
#include <string.h>

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

/* Reference: build_legacy4_request() from issue #1's stream_avcap.c (180 = their RA_FID_LEGACY4). */
static void ref_request(uint8_t *blk, uint32_t res_code, uint32_t fps_code, uint32_t fps_num, uint32_t bitrate,
                        uint32_t vout_mode) {
  put64(blk + 0x000, 0x230);
  put64(blk + 0x008, 0x28);
  put32(blk + 0x014, 2);
  put32(blk + 0x018, res_code);
  put32(blk + 0x01c, fps_code);
  put32(blk + 0x028, 180);
  put64(blk + 0x090, 0x68);
  put64(blk + 0x098, 0x20);
  put32(blk + 0x0a0, bitrate);
  put32(blk + 0x0a4, bitrate);
  put32(blk + 0x0a8, (uint32_t)(((uint64_t)bitrate * 1001ULL) / ((uint64_t)fps_num * 1000ULL)));
  put32(blk + 0x0ac, 35);
  put32(blk + 0x0b0, 51);
  put64(blk + 0x148, 0xe8);
  put64(blk + 0x150, 0x40);
  put32(blk + 0x168, res_code == 4u ? 1920u : 1280u);
  put32(blk + 0x16c, res_code == 4u ? 1080u : 720u);
  put64(blk + 0x190, 0x88);
  memset(blk + 0x198, 0xff, 0x80);
  put32(blk + 0x218, vout_mode);
  put32(blk + 0x21c, 2);
  put64(blk + 0x220, 0x10);
  put32(blk + 0x228, 1);
  blk[0x22c] = 1;
}

int main(void) {
  int fails = 0, checks = 0;
  const uint32_t rates[] = {3000000, 6000000, 8000000, 15000000, 20000000};
  const uint32_t modes[] = {0, 1, 2, 3, 0x10};
  for (uint32_t res = 3; res <= 4; res++)
    for (uint32_t f = 0; f <= 1; f++)
      for (size_t r = 0; r < sizeof rates / sizeof *rates; r++)
        for (size_t m = 0; m < sizeof modes / sizeof *modes; m++) {
          uint8_t a[0x300] = {0}, b[0x300] = {0};
          uint32_t fps = f ? 60 : 30;
          avcap_legacy4_request(a, res, f, fps, rates[r], modes[m], 180);
          ref_request(b, res, f, fps, rates[r], modes[m]);
          checks++;
          if (memcmp(a, b, sizeof a)) {
            fails++;
            printf("MISMATCH res %u fps %u rate %u mode %#x\n", res, fps, rates[r], modes[m]);
          }
        }
  /* 1440p: same as the 1080p request except the resolution code and size, nothing past 0x230 */
  uint8_t h[0x300] = {0}, k[0x300] = {0};
  avcap_legacy4_request(h, 5, 1, 60, 15000000, 0x10, 180);
  avcap_legacy4_request(k, 4, 1, 60, 15000000, 0x10, 180);
  checks++;
  if (get32(h + 0x018) != 5 || get32(h + 0x168) != 2560 || get32(h + 0x16c) != 1440) {
    fails++;
    printf("1440p fields wrong\n");
  }
  put32(h + 0x018, 4);
  put32(h + 0x168, 1920);
  put32(h + 0x16c, 1080);
  checks++;
  if (memcmp(h, k, sizeof h)) {
    fails++;
    printf("1440p request differs elsewhere\n");
  }
  for (int i = LEGACY4_REQ_SIZE; i < 0x300; i++)
    if (h[i]) {
      fails++;
      printf("byte written past 0x230 at %#x\n", i);
      break;
    }
  printf("%d/%d checks passed\n", checks - fails, checks);
  return fails ? 1 : 0;
}

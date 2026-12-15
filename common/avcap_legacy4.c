#include "avcap_legacy4.h"

#include <string.h>

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

void avcap_legacy4_request(uint8_t *blk, uint32_t res_code, uint32_t fps_code, uint32_t fps_num, uint32_t bitrate,
                           uint32_t vout_mode, uint32_t ra) {
  put64(blk + 0x000, LEGACY4_REQ_SIZE);
  put64(blk + 0x008, 0x28);
  put32(blk + 0x014, LEGACY4_PURPOSE);
  put32(blk + 0x018, res_code);
  put32(blk + 0x01c, fps_code);
  put32(blk + 0x028, ra);

  /* rate control */
  put64(blk + 0x090, 0x68);
  put64(blk + 0x098, 0x20);
  put32(blk + 0x0a0, bitrate); /* average */
  put32(blk + 0x0a4, bitrate); /* peak */
  put32(blk + 0x0a8, (uint32_t)(((uint64_t)bitrate * 1001ULL) / ((uint64_t)fps_num * 1000ULL)));
  put32(blk + 0x0ac, 0x23); /* smallest QP (35), as on 13.60 */
  put32(blk + 0x0b0, 0x33); /* largest QP (51) */

  /* image and picture size */
  put64(blk + 0x148, 0xe8);
  put64(blk + 0x150, 0x40);
  put32(blk + 0x168, res_code >= 5u ? 2560u : res_code == 4u ? 1920u : 1280u);
  put32(blk + 0x16c, res_code >= 5u ? 1440u : res_code == 4u ? 1080u : 720u);
  put64(blk + 0x190, 0x88);
  memset(blk + 0x198, 0xff, 0x80);

  put32(blk + 0x218, vout_mode);
  put32(blk + 0x21c, 2); /* mask mode */
  put64(blk + 0x220, 0x10);
  put32(blk + 0x228, 1);
  blk[0x22c] = 1;
}

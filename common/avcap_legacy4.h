/* Firmware 4.x (4.00-4.51) OpenVideo request for libSceAvcap2.
 * Contributed for 4.03 in GitHub issue #1; the layout is from PBS-Payload's
 * 4.03 offset profile as documented in ProsperoSunshine issue #75 (both
 * GPL-3.0; offsets and constants only). No PS5 headers, so it builds on a PC
 * for tools/legacy4_test.c. */
#pragma once
#include <stdint.h>

#define LEGACY4_PURPOSE 2u /* Remote Play */
#define LEGACY4_REQ_SIZE 0x230u

/* Fill the first 0x230 bytes of a ZEROED blk. res_code 3/4/5 = 720p/1080p/1440p
 * (1440p is untested on 4.x: the streamer falls back to 1080p if refused). */
void avcap_legacy4_request(uint8_t *blk, uint32_t res_code, uint32_t fps_code, uint32_t fps_num, uint32_t bitrate,
                           uint32_t vout_mode, uint32_t ra);

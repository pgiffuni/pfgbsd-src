/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Test-only crc32c provider for running the ext2 growfs tests on
 * hosts without the FreeBSD libkern implementation.  Production
 * builds link calculate_crc32c() from sys/libkern/gsb_crc32.c via
 * libext2fs; this file exists only so the shared ext2_csum.c can
 * be exercised by the test driver elsewhere.  Reflected
 * Castagnoli, raw-update form (no final xor), table generated
 * from the polynomial.
 */
#include <stdint.h>

static uint32_t tab[256];
static int tab_ready;

uint32_t
calculate_crc32c(uint32_t crc, const unsigned char *buf, unsigned int len)
{

	if (!tab_ready) {
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t c = i;

			for (int k = 0; k < 8; k++)
				c = (c & 1) ? (c >> 1) ^ 0x82F63B78u : (c >> 1);
			tab[i] = c;
		}
		tab_ready = 1;
	}
	while (len--)
		crc = tab[(crc ^ *buf++) & 0xff] ^ (crc >> 8);
	return (crc);
}

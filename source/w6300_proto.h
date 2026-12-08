/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef W6300_PROTO_H
#define W6300_PROTO_H

/* Pure wire helpers, shared by the driver and host-side boundary tests. */
#define W6300_BUFFER_SIZE 32768U
#define W6300_FRAME_MAX 1514U
#define W6300_FRAME_MIN 14U

static inline unsigned int w6300_ring_chunk(unsigned int ptr, unsigned int len)
{
	unsigned int remain = W6300_BUFFER_SIZE - (ptr & (W6300_BUFFER_SIZE - 1));

	return len < remain ? len : remain;
}

static inline void w6300_header(unsigned char *h, unsigned int block,
				unsigned int addr, int write, int quad)
{
	h[0] = (quad ? 0x80 : 0) | (write ? 0x20 : 0) | (block & 0x1f);
	h[1] = addr >> 8;
	h[2] = addr;
	h[3] = 0; /* Eight dummy bits: eight clocks in SPI, two in QSPI. */
}

/* PACKET INFO includes its own two bytes, as in ioLibrary recvfrom().
 * Return 0 for an incomplete frame, -1 for an invalid length.
 */
static inline int w6300_frame_size(const unsigned char *data, unsigned int len)
{
	unsigned int total;

	if (len < 2)
		return 0;
	total = ((unsigned int)data[0] << 8) | data[1];
	if (total < W6300_FRAME_MIN + 2 || total > W6300_FRAME_MAX + 2)
		return -1;
	return total <= len ? (int)total : 0;
}
#endif

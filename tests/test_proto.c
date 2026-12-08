/* SPDX-License-Identifier: GPL-2.0-only */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../source/w6300_proto.h"

static void wire_tests(void)
{
	unsigned char h[4];

	w6300_header(h, 3, 0x1234, 0, 1);
	assert(!memcmp(h, (unsigned char[]){0x83, 0x12, 0x34, 0}, 4));
	w6300_header(h, 2, 0xfffe, 1, 1);
	assert(!memcmp(h, (unsigned char[]){0xa2, 0xff, 0xfe, 0}, 4));
	w6300_header(h, 1, 0x0224, 0, 0);
	assert(!memcmp(h, (unsigned char[]){1, 2, 0x24, 0}, 4));
}

static void ring_tests(void)
{
	unsigned int p, len;

	assert(w6300_ring_chunk(32767, 100) == 1);
	assert(w6300_ring_chunk(65535, 100) == 1);
	assert(w6300_ring_chunk(65536, 100) == 100);
	for (p = 0; p < 65536; p += 7) {
		unsigned int remain = 32768, cursor = p, count = 0;

		while (remain) {
			len = w6300_ring_chunk(cursor, remain);
			assert(len > 0 && len <= remain);
			assert((cursor & 32767) + len <= 32768);
			remain -= len;
			cursor = (cursor + len) & 65535;
			count++;
		}
		assert(count <= 2);
		assert(cursor == ((p + 32768) & 65535));
	}
}

static void frame_tests(void)
{
	unsigned char stream[4096] = {0};
	unsigned int sizes[] = {62, 1516, 102}, i, pos = 0, cut;
	int n;

	assert(w6300_frame_size(stream, 0) == 0);
	assert(w6300_frame_size(stream, 1) == 0);
	assert(w6300_frame_size(stream, 2) == -1);
	for (i = 0; i < 3; i++) {
		stream[pos] = sizes[i] >> 8;
		stream[pos + 1] = sizes[i];
		pos += sizes[i];
	}
	/* Every split point: retained partial bytes plus the next collection
	 * must yield exactly the same three frames, including split headers.
	 */
	for (cut = 0; cut <= pos; cut++) {
		unsigned int off = 0, frames = 0;

		while ((n = w6300_frame_size(stream + off, cut - off)) > 0) {
			assert((unsigned int)n == sizes[frames++]);
			off += n;
		}
		assert(n == 0);
		while ((n = w6300_frame_size(stream + off, pos - off)) > 0) {
			assert((unsigned int)n == sizes[frames++]);
			off += n;
		}
		assert(n == 0 && off == pos && frames == 3);
	}
	stream[0] = 0xff;
	stream[1] = 0xff;
	assert(w6300_frame_size(stream, sizeof(stream)) == -1);
	stream[0] = 0;
	stream[1] = 15;
	assert(w6300_frame_size(stream, sizeof(stream)) == -1);
}

int main(void)
{
	wire_tests();
	ring_tests();
	frame_tests();
	puts("PASS: wire headers, 16-bit pointer wrap, ring boundaries, all frame split points");
	return 0;
}

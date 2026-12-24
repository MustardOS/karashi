#include "unpack.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static const uint8_t deflated[] = {
	0x33, 0x50, 0x48, 0xca, 0x2f, 0x29, 0xc9, 0x49, 0x2d, 0x56, 0xc8, 0x4f,
	0x53, 0xc8, 0xcd, 0xcc, 0xc9, 0xb6, 0x56, 0x30, 0xc4, 0x14, 0x32, 0xc2,
	0x14, 0x32, 0xc6, 0x14, 0x32, 0xc1, 0x14, 0x32, 0xc5, 0x14, 0x32, 0xc3,
	0x14, 0x32, 0xc7, 0x14, 0xb2, 0xc0, 0x14, 0x32, 0x18, 0x09, 0x4e, 0x05,
	0x00
};

static const uint8_t lzma[] = {
	0x00, 0x18, 0x08, 0x08, 0xc7, 0xe2, 0x21, 0x98, 0x9a, 0x0a, 0x4e, 0x5b,
	0x92, 0xad, 0x9f, 0x07, 0x50, 0x03, 0x94, 0xe7, 0x50, 0xd8, 0x33, 0x76,
	0x9d, 0x39, 0x97, 0xb9, 0x0a, 0x73, 0x2b, 0x9e, 0xb9, 0x5b, 0xe3, 0x4c,
	0x73, 0xee, 0x24, 0x6b, 0x77, 0x03, 0x77, 0xff, 0x26, 0xf1, 0xeb, 0xed,
	0x83, 0xff, 0xff, 0x05, 0xb0, 0x00, 0x00
};

static const uint8_t flac[] = {
	0xff, 0xf8, 0x69, 0x18, 0x00, 0x0f, 0x92, 0x12, 0x00, 0x00, 0x01, 0xd7,
	0x49, 0xe4, 0x17, 0x36, 0x55, 0x74, 0x94, 0x4d, 0x2e, 0x0e, 0xef, 0xca,
	0x55, 0x62, 0xcd, 0x00, 0xfb, 0x2e, 0x09, 0xc9
};


static void expected_text(char *text, size_t length) {
	size_t used = 0;
	unsigned index;

	for (index = 0; index < 24; index++) {
		char line[32];
		int size = snprintf(line, sizeof(line), "%u bottles of milk; ", index % 9);
		size_t part = (size_t) size < length - used ? (size_t) size : length - used;
		memcpy(text + used, line, part);
		used += part;
	}
	assert(used == length);
}

static void test_damage(void) {
	static uint8_t damaged[sizeof(deflated) > sizeof(lzma) ? sizeof(deflated) : sizeof(lzma)];
	static uint8_t target[400];
	int16_t samples[32];
	unsigned bit;

	for (bit = 0; bit < sizeof(deflated) * 8; bit++) {
		memcpy(damaged, deflated, sizeof(deflated));
		damaged[bit / 8] ^= (uint8_t) (1u << (bit & 7));
		karashi_unpack_deflate(damaged, sizeof(deflated), target, sizeof(target));
	}
	for (bit = 0; bit < sizeof(lzma) * 8; bit++) {
		memcpy(damaged, lzma, sizeof(lzma));
		damaged[bit / 8] ^= (uint8_t) (1u << (bit & 7));
		karashi_unpack_lzma(damaged, sizeof(lzma), target, sizeof(target));
	}
	for (bit = 0; bit < sizeof(flac) * 8; bit++) {
		memcpy(damaged, flac, sizeof(flac));
		damaged[bit / 8] ^= (uint8_t) (1u << (bit & 7));
		karashi_unpack_flac(damaged, sizeof(flac), samples, 16);
	}
	assert(!karashi_unpack_deflate(deflated, 10, target, sizeof(target)));
	assert(!karashi_unpack_flac(flac, 10, samples, 16));
}

int main(void) {
	char text[400];
	uint8_t target[400];
	int16_t samples[32];
	int index;

	expected_text(text, sizeof(text));
	assert(karashi_unpack_deflate(deflated, sizeof(deflated), target, sizeof(target)));
	assert(!memcmp(target, text, sizeof(text)));
	memset(target, 0, sizeof(target));
	assert(karashi_unpack_lzma(lzma, sizeof(lzma), target, sizeof(target)));
	assert(!memcmp(target, text, sizeof(text)));
	assert(karashi_unpack_flac(flac, sizeof(flac), samples, 16));
	for (index = 0; index < 16; index++) {
		assert(samples[index * 2] == 100 * index - index * index * 7);
		assert(samples[index * 2 + 1] == -1234);
	}
	test_damage();
	puts("Deflate, LZMA and FLAC unpacking, and damaged data: pass");
	return 0;
}

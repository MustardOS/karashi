#ifndef KARASHI_DISC_TEST_H
#define KARASHI_DISC_TEST_H

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define TEST_SECTORS 400
#define TEST_AUDIO 600

static char test_folder[256];

static const char *test_path(const char *name) {
	static char path[320];

	snprintf(path, sizeof(path), "%s/%s", test_folder, name);
	return path;
}

static void make_test_disc(const uint8_t *start, size_t size) {
	static uint8_t sector[2352];
	FILE *file;
	unsigned index;
	unsigned place;

	snprintf(test_folder, sizeof(test_folder), "%s/karashi-disc-XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
	assert(mkdtemp(test_folder));
	file = fopen(test_path("data.iso"), "wb");
	assert(file && size <= 16 * 2048);
	for (index = 0; index < 16 * 2048; index++) fputc(index < size ? start[index] : 0, file);
	for (index = 16; index < TEST_SECTORS; index++) {
		for (place = 0; place < 2048; place += 4) {
			fputc(0xc0, file);
			fputc(place >> 2 & 0xff, file);
			fputc(index >> 8, file);
			fputc(index & 0xff, file);
		}
	}
	assert(!fclose(file));
	file = fopen(test_path("audio.bin"), "wb");
	assert(file);
	for (index = 0; index < TEST_AUDIO; index++) {
		for (place = 0; place < sizeof(sector); place += 4) {
			sector[place] = 0x00;
			sector[place + 1] = 0x20;
			sector[place + 2] = 0x00;
			sector[place + 3] = 0xe0;
		}
		assert(fwrite(sector, sizeof(sector), 1, file) == 1);
	}
	assert(!fclose(file));
	file = fopen(test_path("disc.cue"), "wb");
	assert(file);
	fputs("FILE \"data.iso\" BINARY\n  TRACK 01 MODE1/2048\n    INDEX 01 00:00:00\n"
	      "FILE \"audio.bin\" BINARY\n  TRACK 02 AUDIO\n    PREGAP 00:02:00\n    INDEX 01 00:00:00\n", file);
	assert(!fclose(file));
}

static void remove_test_disc(void) {
	unlink(test_path("data.iso"));
	unlink(test_path("audio.bin"));
	unlink(test_path("disc.cue"));
	assert(!rmdir(test_folder));
}

#endif

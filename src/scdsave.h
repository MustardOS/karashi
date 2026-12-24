#ifndef KARASHI_SCDSAVE_H
#define KARASHI_SCDSAVE_H

#include <stdbool.h>
#include <stdint.h>

#define KARASHI_SCDSAVE_BLOCK 64
#define KARASHI_SCDSAVE_PLAIN 32

struct karashi_m68k;

struct karashi_scdsave {
	struct karashi_m68k *cpu;
	uint8_t *data;
	uint32_t size;
	uint32_t place;
};

void karashi_scdsave_format(uint8_t *data, uint32_t size, bool used);
void karashi_scdsave_encode(const uint8_t *plain, uint8_t *block);
bool karashi_scdsave_decode(const uint8_t *block, uint8_t *plain);
bool karashi_scdsave_call(const struct karashi_scdsave *save);

#endif

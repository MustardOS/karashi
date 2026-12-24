#include "scdsave.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "m68k.h"

static const uint8_t coded[] = {
	0xd2, 0xbe, 0xf0, 0x03, 0x00, 0x41, 0x21, 0x0f, 0x06, 0x03, 0x53, 0x1b,
	0x05, 0xc3, 0x81, 0x27, 0x0a, 0x82, 0xb1, 0x33, 0x0c, 0x41, 0xe1, 0x3f,
	0x12, 0x05, 0x11, 0x4b, 0x12, 0xc5, 0x42, 0x55, 0x17, 0x84, 0x72, 0x60,
	0x18, 0x47, 0xa3, 0x6f, 0x1d, 0x06, 0xd1, 0x7b, 0x1d, 0xc9, 0xd2, 0x00,
	0x66, 0xd1, 0x11, 0xca, 0x95, 0x2d, 0x71, 0x1d, 0x9c, 0x8b, 0x90, 0xa6,
	0x7e, 0xd2, 0x53, 0x09
};

static uint8_t memory[0x10000];
static uint8_t backup[0x2000];

static uint8_t read_memory(void *context, uint32_t address) {
	(void) context;
	return memory[address & 0xffff];
}

static void write_memory(void *context, uint32_t address, uint8_t value) {
	(void) context;
	memory[address & 0xffff] = value;
}

static bool call(struct karashi_m68k *cpu, unsigned function, uint32_t source, uint32_t target, uint32_t option) {
	struct karashi_scdsave save = {cpu, backup, sizeof(backup), 0xfe0000};

	cpu->d[0] = function;
	cpu->d[1] = option;
	cpu->a[0] = source;
	cpu->a[1] = target;
	return karashi_scdsave_call(&save);
}

int main(void) {
	enum { START, STATUS, SEARCH, READ, WRITE, DELETE, FORMAT, LIST, VERIFY };
	static struct karashi_m68k cpu;
	uint8_t plain[32];
	uint8_t block[64];
	unsigned index;

	for (index = 0; index < 32; index++) plain[index] = (uint8_t) index;
	karashi_scdsave_encode(plain, block);
	assert(!memcmp(block, coded, sizeof(coded)));
	memset(plain, 0, sizeof(plain));
	assert(karashi_scdsave_decode(coded, plain));
	for (index = 0; index < 32; index++) assert(plain[index] == index);
	block[0] ^= 0x80;
	assert(!karashi_scdsave_decode(block, plain));

	cpu.bus.read = read_memory;
	cpu.bus.write = write_memory;
	assert(!call(&cpu, START, 0x1000, 0x2000, 0));
	assert(call(&cpu, FORMAT, 0, 0, 0));
	assert(call(&cpu, START, 0x1000, 0x2000, 0));

	memcpy(memory + 0x3000, "KARASHI_ONE\0\0\2", 14);
	for (index = 0; index < 64; index++) memory[0x4000 + index] = (uint8_t) (index * 5);
	assert(!call(&cpu, SEARCH, 0x3000, 0, 0));
	assert(call(&cpu, WRITE, 0x3000, 0x4000, 0));
	assert(call(&cpu, SEARCH, 0x3000, 0, 0));
	assert((cpu.d[0] & 0xffff) == 2);
	assert(call(&cpu, VERIFY, 0x3000, 0x4000, 0));
	assert(call(&cpu, READ, 0x3000, 0x5000, 0));
	assert(!memcmp(memory + 0x5000, memory + 0x4000, 64));
	memory[0x4005] ^= 1;
	assert(!call(&cpu, VERIFY, 0x3000, 0x4000, 0));
	assert(call(&cpu, DELETE, 0x3000, 0, 0));
	assert(!call(&cpu, READ, 0x3000, 0x5000, 0));
	puts("Mega-CD backup RAM block code, format, write, read, verify and delete: pass");
	return 0;
}

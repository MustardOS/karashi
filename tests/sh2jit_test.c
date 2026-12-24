#include "sh2.h"
#include "sh2jit.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MEMORY 0x4000u
#define DATA 0x2000u
#define FRAME 0x2000u
#define CODE 0x06001000u
#define BOOT 0x800u
#define BOOT_CODE 0x20000400u
#define ROUNDS 40000u

static uint8_t memory[2][MEMORY];
static uint8_t frame[2][FRAME];
static uint8_t start[MEMORY];
static uint8_t boot[BOOT];
static struct karashi_sh2 cpu[2];
static uint32_t seed = 0x1234567;

static uint32_t random32(void) {
	seed ^= seed << 13;
	seed ^= seed >> 17;
	seed ^= seed << 5;
	return seed;
}

static uint16_t bus_read16(void *context, uint32_t address) {
	(void) context;
	return (uint16_t) (address * 7);
}

static uint8_t bus_read8(void *context, uint32_t address) {
	(void) context;
	return (uint8_t) (address * 3);
}

static uint32_t bus_read32(void *context, uint32_t address) {
	(void) context;
	return address * 11;
}

static void overlay(void *context, uint32_t address, uint32_t value, unsigned size) {
	uint8_t *data = (uint8_t *) context + (address & (FRAME - 1));

	if ((address >> 24) != 4) return;
	while (size--) {
		uint8_t part = (uint8_t) (value >> (size * 8));
		if (part || !(address & 0x20000)) *data = part;
		data++;
	}
}

static void bus_write8(void *context, uint32_t address, uint8_t value) {
	if (value) overlay(context, address, value, 1);
}

static void bus_write16(void *context, uint32_t address, uint16_t value) {
	overlay(context, address, value, 2);
}

static void bus_write32(void *context, uint32_t address, uint32_t value) {
	overlay(context, address, value, 4);
}

static void prepare(unsigned index) {
	struct karashi_sh2_bus bus;

	memset(&bus, 0, sizeof(bus));
	bus.context = frame[index];
	bus.write = bus_write8;
	bus.write16 = bus_write16;
	bus.write32 = bus_write32;
	bus.read = bus_read8;
	bus.read16 = bus_read16;
	bus.read32 = bus_read32;
	bus.direct[0x04] = frame[index];
	bus.direct_mask[0x04] = FRAME - 1;
	bus.direct_write[0x04] = KARASHI_SH2_STORE_OVERLAY;
	bus.direct[0x06] = memory[index];
	bus.direct_mask[0x06] = MEMORY - 1;
	bus.direct_write[0x06] = KARASHI_SH2_STORE_PLAIN;
	bus.boot = boot;
	bus.boot_mask = BOOT - 1;
	karashi_sh2_init(&cpu[index], &bus);
}

static uint32_t address(void) {
	uint32_t value = random32();
	if ((value & 0x1f0000) == 0) return 0xffffff40 + (random32() & 0x3f & (value & 0x3000 ? ~3u : ~0u));
	uint32_t base = (value & 0x700) == 0 ? 0x04000000 : (value & 0x700) == 0x100 ? 0xc0000000 : (value & 0x700) == 0x200 ? 0x24020000 : 0x06000000 + DATA;
	return base + (random32() & 0x1fff & ((value & 0x3000) ? ~3u : ~0u));
}

static uint32_t elapsed(const struct karashi_sh2 *unit) {
	return unit->frt_counter * 8u + unit->frt_clock + unit->timer_debt;
}

static void compare(const char *stage, const uint16_t *code, unsigned count) {
	unsigned index;
	bool same = !memcmp(cpu[0].r, cpu[1].r, sizeof(cpu[0].r)) && cpu[0].pc == cpu[1].pc && cpu[0].pr == cpu[1].pr
	            && cpu[0].gbr == cpu[1].gbr && cpu[0].vbr == cpu[1].vbr && cpu[0].mach == cpu[1].mach
	            && cpu[0].macl == cpu[1].macl && cpu[0].sr == cpu[1].sr && cpu[0].cycles == cpu[1].cycles
	            && cpu[0].delay_pending == cpu[1].delay_pending && !cpu[0].stores == !cpu[1].stores
	            && (!cpu[0].delay_pending || cpu[0].delay_target == cpu[1].delay_target)
	            && cpu[0].polling == cpu[1].polling && elapsed(&cpu[0]) == elapsed(&cpu[1])
	            && !memcmp(memory[0], memory[1], MEMORY) && !memcmp(frame[0], frame[1], sizeof(frame[0]))
	            && !memcmp(cpu[0].break_control, cpu[1].break_control, sizeof(cpu[0].break_control))
	            && !memcmp(cpu[0].cache_ram, cpu[1].cache_ram, sizeof(cpu[0].cache_ram));
	if (same) return;
	printf("%s differs:", stage);
	for (index = 0; index < count; index++) printf(" %04x", code[index]);
	printf("\n");
	for (index = 0; index < 16; index++) {
		if (cpu[0].r[index] != cpu[1].r[index]) printf("r%u %08x %08x\n", index, cpu[0].r[index], cpu[1].r[index]);
	}
	printf("pc %08x %08x sr %x %x pr %x %x mac %x:%x %x:%x cycles %llu %llu stores %llu %llu delay %d %d poll %d %d memory %d %d %d\n",
	       cpu[0].pc, cpu[1].pc, cpu[0].sr, cpu[1].sr, cpu[0].pr, cpu[1].pr, cpu[0].mach, cpu[0].macl, cpu[1].mach,
	       cpu[1].macl, (unsigned long long) cpu[0].cycles, (unsigned long long) cpu[1].cycles,
	       (unsigned long long) cpu[0].stores, (unsigned long long) cpu[1].stores, cpu[0].delay_pending,
	       cpu[1].delay_pending, cpu[0].polling, cpu[1].polling, memcmp(memory[0], memory[1], MEMORY) != 0,
	       memcmp(frame[0], frame[1], sizeof(frame[0])) != 0, memcmp(cpu[0].cache_ram, cpu[1].cache_ram, 4096) != 0);
	exit(1);
}

static void run_case(const char *stage, const uint16_t *code, unsigned count, unsigned cycles, struct karashi_sh2_jit *jit) {
	uint32_t registers[16];
	uint32_t others[5];
	uint32_t breaks[16];
	uint32_t origin = random32() & 3 ? CODE : BOOT_CODE;
	unsigned index;
	unsigned side;

	for (index = 0; index < 16; index++) registers[index] = random32() & 1 ? address() : random32() & 2 ? random32() : random32() & 0xff;
	for (index = 0; index < 5; index++) others[index] = random32();
	for (index = 0; index < 16; index++) breaks[index] = random32();
	if (random32() & 1) others[0] = address();
	memcpy(boot, start, BOOT);
	for (index = 0; index < count; index++) {
		boot[(BOOT_CODE & (BOOT - 1)) + index * 2] = (uint8_t) (code[index] >> 8);
		boot[(BOOT_CODE & (BOOT - 1)) + index * 2 + 1] = (uint8_t) code[index];
	}
	for (side = 0; side < 2; side++) {
		struct karashi_sh2 *unit = &cpu[side];
		memcpy(memory[side], start, MEMORY);
		for (index = 0; index < count; index++) {
			memory[side][(CODE & (MEMORY - 1)) + index * 2] = (uint8_t) (code[index] >> 8);
			memory[side][(CODE & (MEMORY - 1)) + index * 2 + 1] = (uint8_t) code[index];
		}
		memset(frame[side], 0x5a, sizeof(frame[side]));
		karashi_sh2_reset(unit);
		memcpy(unit->r, registers, sizeof(registers));
		memcpy(unit->break_control, breaks, sizeof(breaks));
		unit->pc = origin;
		unit->gbr = others[0];
		unit->vbr = others[1];
		unit->mach = others[2];
		unit->macl = others[3];
		unit->pr = origin + 8;
		unit->sr = others[4] & 0x3f3;
		unit->interrupt_check = false;
	}
	karashi_sh2_jit_flush(jit);
	while (cpu[0].cycles < cycles && karashi_sh2_step(&cpu[0]) && !cpu[0].idle && !cpu[0].polling) continue;
	karashi_sh2_run(&cpu[1], cycles);
	compare(stage, code, count);
}

int main(void) {
	struct karashi_sh2_jit *jit = karashi_sh2_recompiler();
	uint32_t opcode;
	unsigned round;
	unsigned index;

	if (!jit) {
		puts("SH-2 recompiler: not available on this machine");
		return 0;
	}
	for (index = 0; index < DATA; index++) start[index] = index & 1 ? 0x09 : 0x00;
	for (; index < MEMORY; index++) start[index] = (uint8_t) random32();
	prepare(0);
	prepare(1);
	karashi_sh2_jit_attach(jit, &cpu[1], 1);
	for (opcode = 0; opcode < 0xf000; opcode++) {
		uint16_t code[4] = {(uint16_t) opcode, 0x0009, 0x0009, 0x0009};
		if ((opcode & 0xf0ff) == 0x001b || (opcode & 0xff00) == 0xc300) continue;
		if ((opcode >> 12) >= 7 && (random32() & 15)) continue;
		run_case("one instruction", code, 4, 1, jit);
		run_case("with delay slot", code, 4, 3, jit);
	}
	for (round = 0; round < ROUNDS; round++) {
		uint16_t code[16];
		for (index = 0; index < 16; index++) {
			do {
				code[index] = (uint16_t) random32();
			} while (code[index] >= 0xf000 || (code[index] & 0xf0ff) == 0x001b || (code[index] & 0xff00) == 0xc300
			         || (index & 1 && (code[index] >> 12) >= 10 && (code[index] >> 12) <= 11));
			if ((code[index] >> 12) == 8 && (code[index] >> 8 & 15) >= 9) code[index] = (uint16_t) ((code[index] & 0xff00) | (0xfa + (random32() & 7)));
		}
		run_case("sequence", code, 16, 4 + random32() % 60, jit);
	}
	karashi_sh2_jit_attach(NULL, &cpu[1], 1);
	karashi_sh2_jit_close(jit);
	puts("SH-2 recompiler agrees with the interpreter: pass");
	return 0;
}

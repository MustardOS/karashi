#ifndef KARASHI_SH2JIT_H
#define KARASHI_SH2JIT_H

#include "sh2.h"

struct karashi_sh2_jit;

enum karashi_sh2_jit_reason {
	KARASHI_SH2_JIT_LEAVE = 0,
	KARASHI_SH2_JIT_LEAVE_DELAY,
	KARASHI_SH2_JIT_POLL,
	KARASHI_SH2_JIT_STORING,
	KARASHI_SH2_JIT_SLOW,
	KARASHI_SH2_JIT_SLOW_DELAY,
	KARASHI_SH2_JIT_EDGE,
	KARASHI_SH2_JIT_MISS
};

struct karashi_sh2_jit_lane {
	const void *resume;
	struct karashi_sh2 *cpu;
	uint32_t pc;
	uint32_t after;
	uint32_t delay;
	uint32_t truth;
	int32_t cycles;
	uint32_t unused[7];
};

struct karashi_sh2_jit_frame {
	uint64_t stores;
	uint64_t end;
	const struct karashi_sh2 *sleeper;
	const uint32_t *watch[KARASHI_SH2_WATCHES];
	uint32_t seen[KARASHI_SH2_WATCHES];
	uint32_t *site;
	int32_t left;
	int32_t start;
	int32_t spare;
	uint32_t reason;
	uint32_t pc;
	uint32_t after;
	uint32_t branch;
	uint32_t paired;
	uint32_t turn;
	int32_t quantum;
	int32_t limit;
	uint32_t kick;
	uint32_t generation;
	uint64_t base;
	struct karashi_sh2_jit_lane lane[2];
};

#define KARASHI_SH2_JIT_KICK 0x10000

typedef uint64_t (*karashi_sh2_jit_access_t)(
	struct karashi_sh2 *cpu, uint32_t address, uint32_t value, uint32_t size, struct karashi_sh2_jit_frame *frame, int32_t left
);

struct karashi_sh2_jit *karashi_sh2_jit_open(karashi_sh2_jit_access_t read, karashi_sh2_jit_access_t write);
struct karashi_sh2_jit *karashi_sh2_recompiler(void);
void karashi_sh2_jit_close(struct karashi_sh2_jit *jit);
unsigned karashi_sh2_jit_generation(const struct karashi_sh2_jit *jit);
void karashi_sh2_jit_flush(struct karashi_sh2_jit *jit);
void karashi_sh2_jit_attach(struct karashi_sh2_jit *jit, struct karashi_sh2 *cpu, unsigned index);
void karashi_sh2_jit_age(struct karashi_sh2_jit *jit);
void karashi_sh2_jit_written(struct karashi_sh2_jit *jit, const uint8_t *marks, uint32_t offset);
const void *karashi_sh2_jit_find(
	struct karashi_sh2_jit *jit, const struct karashi_sh2 *cpu, uint32_t pc, uint32_t *site
);
const void *karashi_sh2_jit_find_slot(struct karashi_sh2_jit *jit, const struct karashi_sh2 *cpu);
void karashi_sh2_jit_enter(
	const struct karashi_sh2_jit *jit, struct karashi_sh2 *cpu, const void *code, struct karashi_sh2_jit_frame *frame
);

#endif

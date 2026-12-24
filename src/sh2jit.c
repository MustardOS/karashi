#define _DEFAULT_SOURCE
#include "sh2jit.h"

#if defined(__aarch64__) && defined(__linux__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__

#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#define CODE_SIZE (4u << 20)
#define CODE_MARGIN 65536u
#define ENTRY_COUNT (1u << 23)
#define ENTRY_SIZE (ENTRY_COUNT * sizeof(uint32_t))
#define BOOT_SIZE 0x4000u
#define GRANULES (0x40000u >> KARASHI_SH2_GRANULE_SHIFT)
#define CACHE_GRANULES (KARASHI_SH2_CACHE_RAM >> KARASHI_SH2_GRANULE_SHIFT)
#define GRANULE_SIZE (1u << KARASHI_SH2_GRANULE_SHIFT)
#define GRANULE_LIMIT 3
#define STRIKE_LIMIT 5
#define AGE_FRAMES 32
#define OVERLAYS 24
#define OVERLAY_LIMIT (OVERLAYS * 2)
#define BLOCK_LIMIT 64
#define SLOT_COUNT 1024
#define STUB_LIMIT (BLOCK_LIMIT * 16)

enum jit_map {
	MAP_ROM = 0,
	MAP_ROM_THROUGH,
	MAP_SDRAM,
	MAP_SDRAM_THROUGH,
	MAP_BOOT,
	MAP_NONE = MAP_BOOT + 4,
	MAP_OVERLAY,
	MAP_COUNT = MAP_OVERLAY + 2 * OVERLAYS
};

enum host_register {
	W0 = 0,
	W1 = 1,
	W2 = 2,
	W3 = 3,
	AFTER = 4,
	FRAME = 5,
	STORES = 6,
	SPARE = 7,
	W16 = 16,
	AREAS = 17,
	TRUTH = 27,
	LEFT = 28,
	CPU = 29,
	LINK = 30,
	ZERO = 31
};

enum condition { EQ, NE, CS, CC, MI, PL, VS, VC, HI, LS, GE, LT, GT, LE };

enum stub_kind { STUB_READ, STUB_SLOW, STUB_SLOW_DELAY, STUB_EXPIRED, STUB_DELAY, STUB_LINK };

struct stub {
	enum stub_kind kind;
	uint32_t *site;
	uint32_t *resume;
	uint32_t pc;
	uint32_t after;
	bool dynamic;
	bool slot;
	uint8_t size;
	uint8_t to;
};

struct slot {
	const uint32_t *code;
	const uint32_t *entries;
	uint32_t pc;
	uint32_t target;
};

struct overlay {
	uint8_t copy[KARASHI_SH2_CACHE_RAM];
	uint8_t marks[CACHE_GRANULES];
	uint32_t used;
	bool live;
};

struct karashi_sh2_jit {
	uint32_t *code;
	uint32_t *next;
	uint32_t *blocks;
	uint32_t *entries[MAP_COUNT];
	struct karashi_sh2_area boot[2];
	uint32_t *log;
	size_t logged;
	size_t log_size;
	uint32_t *routine_expire;
	uint32_t *routine_expire_delay;
	uint32_t *routine_rotate;
	uint32_t *routine_exit;
	uint32_t *routine_slow;
	uint32_t *routine_slow_delay;
	uint32_t *routine_back;
	uint32_t *routine_back_delay;
	uint32_t *routine_dynamic;
	uint32_t *routine_miss;
	uint32_t *routine_store[3];
	uint32_t *routine_read[3];
	karashi_sh2_jit_access_t read;
	karashi_sh2_jit_access_t write;
	void (*enter)(struct karashi_sh2 *cpu, const void *code, struct karashi_sh2_jit_frame *frame);
	struct stub stubs[STUB_LIMIT];
	unsigned stub_count;
	struct slot slots[SLOT_COUNT];
	unsigned generation;
	uint8_t marks[GRANULES];
	uint8_t heat[GRANULES];
	uint8_t strikes[GRANULES];
	unsigned frames;
	uint8_t cache_heat[2][CACHE_GRANULES];
	struct karashi_sh2 *cpus[2];
	struct overlay overlays[2 * OVERLAYS];
	struct overlay *last[2];
	uint32_t clock;
};

#define OFFSET(member) ((unsigned) offsetof(struct karashi_sh2, member))
#define FIELD(member) ((unsigned) offsetof(struct karashi_sh2_jit_frame, member))
#define LANE(member) ((unsigned) (offsetof(struct karashi_sh2_jit_frame, lane) + offsetof(struct karashi_sh2_jit_lane, member)))
#define AREA(member) ((unsigned) offsetof(struct karashi_sh2_area, member))

_Static_assert(KARASHI_SH2_JIT_LEAVE == 0 && KARASHI_SH2_JIT_LEAVE_DELAY == 1, "the delay flag doubles as the reason");
_Static_assert(sizeof(struct karashi_sh2_jit_lane) == 64, "lanes are indexed by shifting");
_Static_assert(offsetof(struct karashi_sh2_jit_lane, after) == offsetof(struct karashi_sh2_jit_lane, pc) + 4, "lane pair");
_Static_assert(offsetof(struct karashi_sh2_jit_lane, truth) == offsetof(struct karashi_sh2_jit_lane, delay) + 4, "lane pair");
_Static_assert(sizeof(struct karashi_sh2_area) == 32, "area entries are indexed by shifting");
_Static_assert(offsetof(struct karashi_sh2_area, store) == offsetof(struct karashi_sh2_area, mask) + 4, "area pair");
_Static_assert(KARASHI_SH2_STORE_PLAIN == 1 && KARASHI_SH2_STORE_OVERLAY == 2, "the store kind is tested by bit");
_Static_assert(offsetof(struct karashi_sh2, macl) == offsetof(struct karashi_sh2, mach) + 4, "accumulator pair");

static void put(struct karashi_sh2_jit *jit, uint32_t word) {
	*jit->next++ = word;
}

static unsigned guest(unsigned index) {
	return index < 8 ? 8 + index : 11 + index;
}

static void move(struct karashi_sh2_jit *jit, unsigned to, unsigned from) {
	if (to != from) put(jit, 0x2a0003e0u | from << 16 | to);
}

static void constant(struct karashi_sh2_jit *jit, unsigned to, uint32_t value) {
	if (!(value >> 16)) put(jit, 0x52800000u | value << 5 | to);
	else if (!(value & 0xffff)) put(jit, 0x52a00000u | (value >> 16) << 5 | to);
	else if ((value >> 16) == 0xffff) put(jit, 0x12800000u | (~value & 0xffff) << 5 | to);
	else {
		put(jit, 0x52800000u | (value & 0xffff) << 5 | to);
		put(jit, 0x72a00000u | (value >> 16) << 5 | to);
	}
}

#define THREE(name, base) \
	static void name(struct karashi_sh2_jit *jit, unsigned to, unsigned left, unsigned right) { \
		put(jit, (base) | right << 16 | left << 5 | to); \
	}
THREE(add, 0x0b000000u)
THREE(adds, 0x2b000000u)
THREE(sub, 0x4b000000u)
THREE(subs, 0x6b000000u)
THREE(and, 0x0a000000u)
THREE(ands, 0x6a000000u)
THREE(orr, 0x2a000000u)
THREE(eor, 0x4a000000u)
THREE(bic, 0x0a200000u)
THREE(add64, 0x8b000000u)
THREE(subs64, 0xeb000000u)
THREE(multiply, 0x1b007c00u)
THREE(multiply_signed, 0x9b207c00u)
THREE(multiply_unsigned, 0x9ba07c00u)
THREE(load8, 0x38606800u)
THREE(load16, 0x78606800u)
THREE(load32, 0xb8606800u)
THREE(store8, 0x38206800u)
THREE(store16, 0x78206800u)
THREE(store32, 0xb8206800u)
#undef THREE

static void add_constant(struct karashi_sh2_jit *jit, unsigned to, unsigned from, int32_t value) {
	if (value >= 0) put(jit, 0x11000000u | (uint32_t) value << 10 | from << 5 | to);
	else put(jit, 0x51000000u | (uint32_t) -value << 10 | from << 5 | to);
}

static void compare_constant(struct karashi_sh2_jit *jit, unsigned from, int32_t value) {
	if (value >= 0) put(jit, 0x7100001fu | (uint32_t) value << 10 | from << 5);
	else put(jit, 0x3100001fu | (uint32_t) -value << 10 | from << 5);
}

static void field(struct karashi_sh2_jit *jit, unsigned to, unsigned from, unsigned low, unsigned width) {
	put(jit, 0x53000000u | low << 16 | (low + width - 1) << 10 | from << 5 | to);
}

static void field_signed(struct karashi_sh2_jit *jit, unsigned to, unsigned from, unsigned low, unsigned width) {
	put(jit, 0x13000000u | low << 16 | (low + width - 1) << 10 | from << 5 | to);
}

static void insert(struct karashi_sh2_jit *jit, unsigned to, unsigned from, unsigned low, unsigned width) {
	put(jit, 0x33000000u | ((32 - low) & 31) << 16 | (width - 1) << 10 | from << 5 | to);
}

static void shift_left(struct karashi_sh2_jit *jit, unsigned to, unsigned from, unsigned amount) {
	put(jit, 0x53000000u | ((32 - amount) & 31) << 16 | (31 - amount) << 10 | from << 5 | to);
}

static void shift_right(struct karashi_sh2_jit *jit, unsigned to, unsigned from, unsigned amount) {
	field(jit, to, from, amount, 32 - amount);
}

static void extract(struct karashi_sh2_jit *jit, unsigned to, unsigned high, unsigned low, unsigned amount) {
	put(jit, 0x13800000u | low << 16 | amount << 10 | high << 5 | to);
}

static void high_half(struct karashi_sh2_jit *jit, unsigned to, unsigned from) {
	put(jit, 0xd360fc00u | from << 5 | to);
}

static void set_condition(struct karashi_sh2_jit *jit, unsigned to, enum condition when) {
	put(jit, 0x1a9f07e0u | ((unsigned) when ^ 1u) << 12 | to);
}

static void load_word(struct karashi_sh2_jit *jit, unsigned to, unsigned base, unsigned offset) {
	put(jit, 0xb9400000u | (offset / 4) << 10 | base << 5 | to);
}

static void store_word(struct karashi_sh2_jit *jit, unsigned from, unsigned base, unsigned offset) {
	put(jit, 0xb9000000u | (offset / 4) << 10 | base << 5 | from);
}

static void load_long(struct karashi_sh2_jit *jit, unsigned to, unsigned base, unsigned offset) {
	put(jit, 0xf9400000u | (offset / 8) << 10 | base << 5 | to);
}

static void store_long(struct karashi_sh2_jit *jit, unsigned from, unsigned base, unsigned offset) {
	put(jit, 0xf9000000u | (offset / 8) << 10 | base << 5 | from);
}

static void load_pair(struct karashi_sh2_jit *jit, unsigned first, unsigned second, unsigned base, unsigned offset) {
	put(jit, 0x29400000u | ((offset / 4) & 0x7f) << 15 | second << 10 | base << 5 | first);
}

static void store_pair(struct karashi_sh2_jit *jit, unsigned first, unsigned second, unsigned base, unsigned offset) {
	put(jit, 0x29000000u | ((offset / 4) & 0x7f) << 15 | second << 10 | base << 5 | first);
}

static void patch(uint32_t *site, const uint32_t *target) {
	uint32_t distance = (uint32_t) (target - site);

	if ((*site & 0x7c000000u) == 0x14000000u) *site = (*site & 0xfc000000u) | (distance & 0x03ffffffu);
	else if ((*site & 0x7e000000u) == 0x36000000u) *site = (*site & 0xfff8001fu) | (distance & 0x3fffu) << 5;
	else *site = (*site & 0xff00001fu) | (distance & 0x7ffffu) << 5;
}

static uint32_t *jump(struct karashi_sh2_jit *jit, const uint32_t *target) {
	uint32_t *site = jit->next;
	put(jit, 0x14000000u);
	if (target) patch(site, target);
	return site;
}

static void call(struct karashi_sh2_jit *jit, const uint32_t *target) {
	uint32_t *site = jit->next;
	put(jit, 0x94000000u);
	patch(site, target);
}

static uint32_t *jump_when(struct karashi_sh2_jit *jit, enum condition when, const uint32_t *target) {
	uint32_t *site = jit->next;
	put(jit, 0x54000000u | when);
	if (target) patch(site, target);
	return site;
}

static uint32_t *jump_zero(struct karashi_sh2_jit *jit, unsigned from, bool zero, bool wide) {
	uint32_t *site = jit->next;
	put(jit, (zero ? 0x34000000u : 0x35000000u) | (wide ? 0x80000000u : 0) | from);
	return site;
}

static uint32_t *jump_bit(struct karashi_sh2_jit *jit, unsigned from, unsigned bit, bool set) {
	uint32_t *site = jit->next;
	put(jit, (set ? 0x37000000u : 0x36000000u) | (bit >> 5) << 31 | (bit & 31) << 19 | from);
	return site;
}

static void here(struct karashi_sh2_jit *jit, uint32_t *site) {
	patch(site, jit->next);
}

static void leave_with(struct karashi_sh2_jit *jit, enum karashi_sh2_jit_reason reason) {
	constant(jit, W0, reason);
	jump(jit, jit->routine_exit);
}

static void emit_status(struct karashi_sh2_jit *jit, unsigned to) {
	load_word(jit, to, CPU, OFFSET(sr));
	orr(jit, to, to, TRUTH);
}

static void emit_enter(struct karashi_sh2_jit *jit) {
	unsigned index;

	jit->enter = (void (*)(struct karashi_sh2 *, const void *, struct karashi_sh2_jit_frame *)) (uintptr_t) jit->next;
	put(jit, 0xa9ba53f3u); /* stp x19, x20, [sp, #-96]! */
	put(jit, 0xa9015bf5u); /* stp x21, x22, [sp, #16] */
	put(jit, 0xa90263f7u); /* stp x23, x24, [sp, #32] */
	put(jit, 0xa9036bf9u); /* stp x25, x26, [sp, #48] */
	put(jit, 0xa90473fbu); /* stp x27, x28, [sp, #64] */
	put(jit, 0xa9057bfdu); /* stp x29, x30, [sp, #80] */
	put(jit, 0xaa0003fdu); /* mov x29, x0 */
	put(jit, 0xaa0203e5u); /* mov x5, x2 */
	put(jit, 0xaa0103f0u); /* mov x16, x1 */
	for (index = 0; index < 16; index += 2) {
		load_pair(jit, guest(index), guest(index + 1), CPU, OFFSET(r) + index * 4);
	}
	load_word(jit, W0, CPU, OFFSET(sr));
	field(jit, TRUTH, W0, 0, 1);
	insert(jit, W0, ZERO, 0, 1);
	store_word(jit, W0, CPU, OFFSET(sr));
	load_long(jit, STORES, CPU, OFFSET(stores));
	load_word(jit, LEFT, FRAME, FIELD(left));
	load_word(jit, SPARE, FRAME, FIELD(spare));
	load_word(jit, AFTER, FRAME, FIELD(after));
	constant(jit, W0, OFFSET(area));
	add64(jit, AREAS, CPU, W0);
	put(jit, 0xd61f0000u | W16 << 5);

	jit->routine_exit = jit->next;
	store_word(jit, W0, FRAME, FIELD(reason));
	store_word(jit, W1, FRAME, FIELD(pc));
	store_word(jit, W2, FRAME, FIELD(branch));
	store_word(jit, AFTER, FRAME, FIELD(after));
	load_word(jit, W0, FRAME, FIELD(kick));
	add(jit, LEFT, LEFT, W0);
	store_word(jit, LEFT, FRAME, FIELD(left));
	store_word(jit, SPARE, FRAME, FIELD(spare));
	for (index = 0; index < 16; index += 2) {
		store_pair(jit, guest(index), guest(index + 1), CPU, OFFSET(r) + index * 4);
	}
	emit_status(jit, W0);
	store_word(jit, W0, CPU, OFFSET(sr));
	store_long(jit, STORES, CPU, OFFSET(stores));
	put(jit, 0xa9457bfdu); /* ldp x29, x30, [sp, #80] */
	put(jit, 0xa94473fbu); /* ldp x27, x28, [sp, #64] */
	put(jit, 0xa9436bf9u); /* ldp x25, x26, [sp, #48] */
	put(jit, 0xa94263f7u); /* ldp x23, x24, [sp, #32] */
	put(jit, 0xa9415bf5u); /* ldp x21, x22, [sp, #16] */
	put(jit, 0xa8c653f3u); /* ldp x19, x20, [sp], #96 */
	put(jit, 0xd65f03c0u);
}

static uint32_t *emit_expire(struct karashi_sh2_jit *jit, enum karashi_sh2_jit_reason reason) {
	uint32_t *entry = jit->next;
	uint32_t *narrow;
	uint32_t *calm;
	uint32_t *stored[KARASHI_SH2_WATCHES + 1];
	unsigned index;
	uint32_t *alone;
	uint32_t *kicked;

	load_word(jit, W0, FRAME, FIELD(kick));
	kicked = jump_zero(jit, W0, false, false);
	compare_constant(jit, SPARE, KARASHI_SH2_QUANTUM);
	narrow = jump_when(jit, LT, NULL);
	load_long(jit, W0, FRAME, FIELD(stores));
	subs64(jit, ZERO, W0, STORES);
	calm = jump_when(jit, EQ, NULL);
	load_long(jit, W0, FRAME, FIELD(sleeper));
	stored[0] = jump_zero(jit, W0, true, true);
	for (index = 0; index < KARASHI_SH2_WATCHES; index++) {
		load_long(jit, W16, FRAME, FIELD(watch) + index * 8);
		load_word(jit, W0, W16, 0);
		load_word(jit, W2, FRAME, FIELD(seen) + index * 4);
		subs(jit, ZERO, W0, W2);
		stored[index + 1] = jump_when(jit, NE, NULL);
	}
	store_long(jit, STORES, FRAME, FIELD(stores));
	here(jit, calm);
	add_constant(jit, SPARE, SPARE, -KARASHI_SH2_QUANTUM);
	add_constant(jit, LEFT, LEFT, KARASHI_SH2_QUANTUM);
	load_word(jit, W0, FRAME, FIELD(start));
	add_constant(jit, W0, W0, KARASHI_SH2_QUANTUM);
	store_word(jit, W0, FRAME, FIELD(start));
	load_long(jit, W0, FRAME, FIELD(end));
	put(jit, 0x91000000u | KARASHI_SH2_QUANTUM << 10 | W0 << 5 | W0);
	store_long(jit, W0, FRAME, FIELD(end));
	compare_constant(jit, LEFT, 0);
	jump_when(jit, LE, entry);
	put(jit, 0xd65f03c0u);
	here(jit, narrow);
	for (index = 0; index <= KARASHI_SH2_WATCHES; index++) here(jit, stored[index]);
	load_word(jit, W0, FRAME, FIELD(paired));
	alone = jump_zero(jit, W0, true, false);
	constant(jit, W2, reason == KARASHI_SH2_JIT_LEAVE_DELAY);
	jump(jit, jit->routine_rotate);
	here(jit, alone);
	here(jit, kicked);
	leave_with(jit, reason);
	return entry;
}

static void select_lane(struct karashi_sh2_jit *jit) {
	put(jit, 0x8b000000u | W3 << 16 | 6 << 10 | FRAME << 5 | W16);
}

static void emit_rotate(struct karashi_sh2_jit *jit) {
	uint32_t *second;
	uint32_t *behind;
	uint32_t *first;
	uint32_t *stop;
	uint32_t *change;
	unsigned index;

	jit->routine_rotate = jit->next;
	load_word(jit, W3, FRAME, FIELD(turn));
	select_lane(jit);
	store_long(jit, LINK, W16, LANE(resume));
	store_pair(jit, W1, AFTER, W16, LANE(pc));
	store_pair(jit, W2, TRUTH, W16, LANE(delay));
	load_word(jit, W0, FRAME, FIELD(quantum));
	sub(jit, W1, W0, LEFT);
	store_word(jit, W1, W16, LANE(cycles));
	for (index = 0; index < 16; index += 2) {
		store_pair(jit, guest(index), guest(index + 1), CPU, OFFSET(r) + index * 4);
	}
	store_long(jit, STORES, CPU, OFFSET(stores));
	second = jump_zero(jit, W3, false, false);
	load_word(jit, W2, FRAME, LANE(cycles) + 64);
	constant(jit, W3, 1);
	subs(jit, ZERO, W2, W0);
	behind = jump_when(jit, LT, NULL);
	here(jit, second);
	load_word(jit, W1, FRAME, LANE(cycles));
	load_word(jit, W2, FRAME, LANE(cycles) + 64);
	subs(jit, ZERO, W1, W2);
	put(jit, 0x1a800000u | W2 << 16 | LT << 12 | W1 << 5 | W0);
	add_constant(jit, W0, W0, KARASHI_SH2_QUANTUM);
	load_word(jit, W3, FRAME, FIELD(limit));
	subs(jit, ZERO, W0, W3);
	stop = jump_when(jit, GE, NULL);
	store_word(jit, W0, FRAME, FIELD(quantum));
	constant(jit, W3, 1);
	subs(jit, ZERO, W1, W0);
	first = jump_when(jit, GE, NULL);
	constant(jit, W3, 0);
	move(jit, W2, W1);
	here(jit, first);
	here(jit, behind);
	load_word(jit, W1, FRAME, FIELD(turn));
	sub(jit, LEFT, W0, W2);
	subs(jit, ZERO, W1, W3);
	change = jump_when(jit, NE, NULL);
	put(jit, 0xd65f03c0u);
	here(jit, change);
	store_word(jit, W3, FRAME, FIELD(turn));
	select_lane(jit);
	load_long(jit, CPU, W16, LANE(cpu));
	load_pair(jit, W1, AFTER, W16, LANE(pc));
	load_pair(jit, W2, TRUTH, W16, LANE(delay));
	load_long(jit, LINK, W16, LANE(resume));
	load_long(jit, STORES, CPU, OFFSET(stores));
	for (index = 0; index < 16; index += 2) {
		load_pair(jit, guest(index), guest(index + 1), CPU, OFFSET(r) + index * 4);
	}
	constant(jit, W0, OFFSET(area));
	add64(jit, AREAS, CPU, W0);
	put(jit, 0xd61f0000u | LINK << 5);
	here(jit, stop);
	load_pair(jit, W1, AFTER, W16, LANE(pc));
	load_word(jit, W0, W16, LANE(delay));
	jump(jit, jit->routine_exit);
}

static void emit_back(struct karashi_sh2_jit *jit) {
	uint32_t *other[12];
	uint32_t *fresh;
	uint32_t *storing = NULL;
	uint32_t *settled;
	uint32_t *again;
	uint32_t *first;
	uint32_t *snapshot;
	unsigned variant;
	unsigned count;
	unsigned index;

	first = jit->next;
	constant(jit, W0, KARASHI_SH2_STORING_ROUNDS);
	store_word(jit, W0, CPU, OFFSET(storing));
	snapshot = jit->next;
	emit_status(jit, W0);
	store_word(jit, W1, CPU, OFFSET(poll_pc));
	store_word(jit, W0, CPU, OFFSET(poll_sr));
	store_long(jit, STORES, CPU, OFFSET(poll_stores));
	for (index = 0; index < 16; index += 2) {
		store_pair(jit, guest(index), guest(index + 1), CPU, OFFSET(poll_regs) + index * 4);
	}
	put(jit, 0xd65f03c0u);
	for (variant = 0; variant < 2; variant++) {
		if (variant) jit->routine_back_delay = jit->next;
		else jit->routine_back = jit->next;
		count = 0;
		load_word(jit, W0, CPU, OFFSET(poll_pc));
		subs(jit, ZERO, W0, W1);
		fresh = jump_when(jit, NE, NULL);
		patch(fresh, first);
		load_long(jit, W0, CPU, OFFSET(poll_stores));
		subs64(jit, ZERO, W0, STORES);
		if (variant) other[count++] = jump_when(jit, NE, NULL);
		else storing = jump_when(jit, NE, NULL);
		again = jit->next;
		for (index = 0; index < 16; index += 2) {
			load_pair(jit, W0, W3, CPU, OFFSET(poll_regs) + index * 4);
			subs(jit, ZERO, W0, guest(index));
			put(jit, 0x7a400000u | guest(index + 1) << 16 | EQ << 12 | W3 << 5);
			other[count++] = jump_when(jit, NE, NULL);
		}
		emit_status(jit, W0);
		load_word(jit, W3, CPU, OFFSET(poll_sr));
		subs(jit, ZERO, W0, W3);
		other[count++] = jump_when(jit, NE, NULL);
		if (!variant) {
			load_word(jit, W0, CPU, OFFSET(storing));
			settled = jump_zero(jit, W0, false, false);
			leave_with(jit, KARASHI_SH2_JIT_STORING);
			here(jit, settled);
		}
		leave_with(jit, KARASHI_SH2_JIT_POLL);
		for (index = 0; index < count; index++) {
			if (variant) here(jit, other[index]);
			else patch(other[index], first);
		}
		if (variant) leave_with(jit, KARASHI_SH2_JIT_EDGE);
		else {
			here(jit, storing);
			load_word(jit, W0, CPU, OFFSET(storing));
			add_constant(jit, W0, W0, -1);
			store_word(jit, W0, CPU, OFFSET(storing));
			patch(jump_zero(jit, W0, false, false), snapshot);
			jump(jit, again);
		}
	}
}

static void emit_area(struct karashi_sh2_jit *jit) {
	shift_right(jit, W1, W0, 24);
	put(jit, 0x8b000000u | W1 << 16 | 5 << 10 | AREAS << 5 | W1);
}

static void emit_dynamic(struct karashi_sh2_jit *jit) {
	uint32_t *edge;
	uint32_t *expired;
	uint32_t *odd;
	uint32_t *no_map;
	uint32_t *no_code;
	uint32_t *resume;

	jit->routine_dynamic = jit->next;
	sub(jit, W0, W2, AFTER);
	add_constant(jit, W0, W0, -1);
	compare_constant(jit, W0, 48);
	edge = jump_when(jit, CC, NULL);
	compare_constant(jit, LEFT, 0);
	expired = jump_when(jit, LE, NULL);
	resume = jit->next;
	odd = jump_bit(jit, AFTER, 0, true);
	move(jit, W0, AFTER);
	emit_area(jit);
	load_long(jit, W1, W1, AREA(entries));
	no_map = jump_zero(jit, W1, true, true);
	field(jit, W0, AFTER, 1, 23);
	put(jit, 0xb8607800u | W0 << 16 | W1 << 5 | W0);
	no_code = jump_zero(jit, W0, true, false);
	{
		int32_t distance = (int32_t) ((const uint8_t *) jit->code - (const uint8_t *) jit->next);
		put(jit, 0x10000000u | ((uint32_t) distance & 3) << 29 | ((uint32_t) (distance >> 2) & 0x7ffff) << 5 | W1);
	}
	add64(jit, W0, W0, W1);
	put(jit, 0xd61f0000u | W0 << 5);
	here(jit, odd);
	here(jit, no_map);
	here(jit, no_code);
	move(jit, W1, AFTER);
	leave_with(jit, KARASHI_SH2_JIT_MISS);
	here(jit, edge);
	move(jit, W1, AFTER);
	add_constant(jit, W2, W2, -2);
	leave_with(jit, KARASHI_SH2_JIT_EDGE);
	here(jit, expired);
	move(jit, W1, AFTER);
	call(jit, jit->routine_expire);
	jump(jit, resume);
	jit->routine_miss = jit->next;
	store_long(jit, W2, FRAME, FIELD(site));
	leave_with(jit, KARASHI_SH2_JIT_MISS);
}

static void emit_break_read(struct karashi_sh2_jit *jit, unsigned size) {
	uint32_t *other;

	add_constant(jit, W3, W0, 0xc0);
	compare_constant(jit, W3, 0x40);
	other = jump_when(jit, CS, NULL);
	if (size == 2) put(jit, 0x521f0000u | W3 << 5 | W3);
	constant(jit, W2, OFFSET(break_control));
	add64(jit, W2, CPU, W2);
	put(jit, (size == 2 ? 0x78e06800u : 0xb8606800u) | W3 << 16 | W2 << 5 | W0);
	put(jit, 0xd65f03c0u);
	here(jit, other);
}

static void emit_access(struct karashi_sh2_jit *jit, karashi_sh2_jit_access_t access, unsigned size) {
	uint64_t address = (uint64_t) (uintptr_t) access;
	unsigned index;

	if (access == jit->read && size > 1) emit_break_read(jit, size);
	put(jit, 0xa9bd7be4u); /* stp x4, x30, [sp, #-48]! */
	put(jit, 0xa9011fe5u); /* stp x5, x7, [sp, #16] */
	put(jit, 0xf90013f0u); /* str x16, [sp, #32] */
	for (index = 0; index < 8; index += 2) {
		store_pair(jit, guest(index), guest(index + 1), CPU, OFFSET(r) + index * 4);
	}
	store_long(jit, STORES, CPU, OFFSET(stores));
	move(jit, 2, W1);
	move(jit, 1, W0);
	constant(jit, 3, size);
	put(jit, 0xaa0503e4u); /* mov x4, x5 */
	move(jit, 5, LEFT);
	put(jit, 0xaa1d03e0u); /* mov x0, x29 */
	put(jit, 0xd2800000u | (uint32_t) (address & 0xffff) << 5 | W16);
	put(jit, 0xf2a00000u | (uint32_t) (address >> 16 & 0xffff) << 5 | W16);
	put(jit, 0xf2c00000u | (uint32_t) (address >> 32 & 0xffff) << 5 | W16);
	put(jit, 0xf2e00000u | (uint32_t) (address >> 48) << 5 | W16);
	put(jit, 0xd63f0000u | W16 << 5);
	for (index = 0; index < 8; index += 2) {
		load_pair(jit, guest(index), guest(index + 1), CPU, OFFSET(r) + index * 4);
	}
	load_long(jit, STORES, CPU, OFFSET(stores));
	put(jit, 0xf94013f0u); /* ldr x16, [sp, #32] */
	put(jit, 0xa9411fe5u); /* ldp x5, x7, [sp, #16] */
	put(jit, 0xa8c37be4u); /* ldp x4, x30, [sp], #48 */
	constant(jit, W2, OFFSET(area));
	add64(jit, AREAS, CPU, W2);
	high_half(jit, W1, W0);
	field(jit, W2, W1, 0, 1);
	sub(jit, W3, W1, W2);
	sub(jit, LEFT, LEFT, W3);
	if (access == jit->write) put(jit, 0x52000000u | W2 << 5 | W0);
	put(jit, 0xd65f03c0u);
}

static void emit_store(struct karashi_sh2_jit *jit, unsigned size) {
	uint32_t *misaligned = NULL;
	uint32_t *special;
	uint32_t *marked;
	uint32_t *unmarked;
	uint32_t *plain;
	uint32_t *slow;
	uint32_t *narrow;
	uint32_t *finish;
	unsigned part;

	jit->routine_store[size >> 1] = jit->next;
	if (size == 2) misaligned = jump_bit(jit, W0, 0, true);
	if (size == 4) {
		put(jit, 0x7200041fu | W0 << 5); /* tst w0, #3 */
		misaligned = jump_when(jit, NE, NULL);
	}
	shift_right(jit, W2, W0, 24);
	put(jit, 0x8b000000u | W2 << 16 | 5 << 10 | AREAS << 5 | W2);
	put(jit, 0xa9400000u | W3 << 10 | W2 << 5 | W16);
	special = jump_bit(jit, W3, 32, false);
	and(jit, W0, W0, W3);
	load_long(jit, W2, W2, AREA(marks));
	unmarked = jump_zero(jit, W2, true, true);
	shift_right(jit, W3, W0, KARASHI_SH2_GRANULE_SHIFT);
	load8(jit, W2, W2, W3);
	marked = jump_zero(jit, W2, false, false);
	here(jit, unmarked);
	plain = jit->next;
	if (size == 1) store8(jit, W1, W16, W0);
	else if (size == 2) {
		put(jit, 0x5ac00400u | W1 << 5 | W1);
		store16(jit, W1, W16, W0);
	} else {
		put(jit, 0x5ac00800u | W1 << 5 | W1);
		store32(jit, W1, W16, W0);
	}
	put(jit, 0x91000400u | STORES << 5 | STORES);
	constant(jit, W0, 0);
	put(jit, 0xd65f03c0u);
	here(jit, special);
	slow = jump_bit(jit, W3, 33, false);
	narrow = size > 1 ? jump_bit(jit, W0, 17, true) : NULL;
	and(jit, W0, W0, W3);
	if (size > 1) {
		jump(jit, plain);
		here(jit, narrow);
		and(jit, W0, W0, W3);
	}
	put(jit, 0x8b000000u | W0 << 16 | W16 << 5 | W16);
	for (part = 0; part < size; part++) {
		field(jit, W2, W1, (size - 1 - part) * 8, 8);
		finish = jump_zero(jit, W2, true, false);
		put(jit, 0x39000000u | part << 10 | W16 << 5 | W2);
		here(jit, finish);
	}
	put(jit, 0x91000400u | STORES << 5 | STORES);
	constant(jit, W0, 0);
	put(jit, 0xd65f03c0u);
	here(jit, slow);
	emit_access(jit, jit->write, size);
	if (misaligned) here(jit, misaligned);
	here(jit, marked);
	constant(jit, W0, 1);
	put(jit, 0xd65f03c0u);
}

struct karashi_sh2_jit *karashi_sh2_jit_open(karashi_sh2_jit_access_t read, karashi_sh2_jit_access_t write) {
	struct karashi_sh2_jit *jit = calloc(1, sizeof(*jit));
	unsigned index;

	if (!jit) return NULL;
	jit->code = mmap(NULL, CODE_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (jit->code == MAP_FAILED) jit->code = NULL;
	for (index = 0; index < MAP_COUNT && jit->code; index++) {
		jit->entries[index] = mmap(NULL, ENTRY_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (jit->entries[index] == MAP_FAILED) {
			jit->entries[index] = NULL;
			break;
		}
	}
	jit->log_size = CODE_SIZE / 16;
	jit->log = malloc(jit->log_size * sizeof(*jit->log));
	if (!jit->code || index < MAP_COUNT || !jit->log) {
		karashi_sh2_jit_close(jit);
		return NULL;
	}
	jit->next = jit->code;
	jit->read = read;
	jit->write = write;
	emit_enter(jit);
	emit_rotate(jit);
	jit->routine_expire = emit_expire(jit, KARASHI_SH2_JIT_LEAVE);
	jit->routine_expire_delay = emit_expire(jit, KARASHI_SH2_JIT_LEAVE_DELAY);
	jit->routine_slow = jit->next;
	leave_with(jit, KARASHI_SH2_JIT_SLOW);
	jit->routine_slow_delay = jit->next;
	leave_with(jit, KARASHI_SH2_JIT_SLOW_DELAY);
	emit_back(jit);
	emit_dynamic(jit);
	for (index = 1; index <= 4; index <<= 1) {
		jit->routine_read[index >> 1] = jit->next;
		emit_access(jit, read, index);
	}
	emit_store(jit, 1);
	emit_store(jit, 2);
	emit_store(jit, 4);
	jit->blocks = jit->next;
	__builtin___clear_cache((char *) jit->code, (char *) jit->next);
	return jit;
}

void karashi_sh2_jit_close(struct karashi_sh2_jit *jit) {
	unsigned index;

	if (!jit) return;
	if (jit->code) munmap(jit->code, CODE_SIZE);
	for (index = 0; index < MAP_COUNT; index++) {
		if (jit->entries[index]) munmap(jit->entries[index], ENTRY_SIZE);
	}
	free(jit->log);
	free(jit);
}

static void bind_overlay(struct karashi_sh2_jit *jit, unsigned side, struct overlay *overlay) {
	struct karashi_sh2 *cpu = jit->cpus[side];
	unsigned region;

	if (!cpu) return;
	if (overlay) jit->last[side] = overlay;
	cpu->bus.cache_marks = overlay ? overlay->marks : NULL;
	cpu->bus.cache_entries = jit->entries[overlay ? MAP_OVERLAY + (unsigned) (overlay - jit->overlays) : MAP_NONE];
	for (region = 0xc0; region < 0xe0; region++) {
		cpu->area[region].entries = cpu->bus.cache_entries;
		cpu->area[region].marks = cpu->bus.cache_marks;
	}
	jit->generation++;
}

static void discard(struct karashi_sh2_jit *jit) {
	size_t index;

	for (index = 0; index < jit->logged; index++) {
		jit->entries[jit->log[index] >> 24][jit->log[index] & (ENTRY_COUNT - 1)] = 0;
	}
	jit->logged = 0;
	jit->generation++;
	jit->next = jit->blocks;
	memset(jit->slots, 0, sizeof(jit->slots));
	memset(jit->marks, 0, sizeof(jit->marks));
	for (index = 0; index < 2 * OVERLAYS; index++) jit->overlays[index].live = false;
	jit->last[0] = jit->last[1] = NULL;
	bind_overlay(jit, 0, NULL);
	bind_overlay(jit, 1, NULL);
}

unsigned karashi_sh2_jit_generation(const struct karashi_sh2_jit *jit) {
	return jit->generation;
}

void karashi_sh2_jit_flush(struct karashi_sh2_jit *jit) {
	if (!jit) return;
	discard(jit);
	memset(jit->heat, 0, sizeof(jit->heat));
	memset(jit->strikes, 0, sizeof(jit->strikes));
	memset(jit->cache_heat, 0, sizeof(jit->cache_heat));
}

void karashi_sh2_jit_attach(struct karashi_sh2_jit *jit, struct karashi_sh2 *cpu, unsigned index) {
	struct karashi_sh2_bus *bus = &cpu->bus;
	unsigned region;

	cpu->jit = jit;
	for (region = 0; region < 32; region++) bus->marks[region] = NULL;
	memset(bus->entries, 0, sizeof(bus->entries));
	bus->cache_entries = NULL;
	bus->cache_marks = NULL;
	if (jit) {
		jit->cpus[index & 1] = cpu;
		bus->entries[0][0x00] = jit->entries[MAP_BOOT + (index & 1) * 2];
		bus->entries[1][0x00] = jit->entries[MAP_BOOT + (index & 1) * 2 + 1];
		bus->entries[0][0x02] = jit->entries[MAP_ROM];
		bus->entries[1][0x02] = jit->entries[MAP_ROM_THROUGH];
		bus->entries[0][0x06] = jit->entries[MAP_SDRAM];
		bus->entries[1][0x06] = jit->entries[MAP_SDRAM_THROUGH];
		bus->marks[0x06] = jit->marks;
		bus->cache_entries = jit->entries[MAP_NONE];
	}
	karashi_sh2_bind(cpu);
}

void karashi_sh2_jit_written(struct karashi_sh2_jit *jit, const uint8_t *marks, uint32_t offset) {
	uint32_t granule = offset >> KARASHI_SH2_GRANULE_SHIFT;

	if (!marks[granule]) return;
	if (marks != jit->marks) {
		bind_overlay(jit, marks >= jit->overlays[OVERLAYS].copy, NULL);
		return;
	}
	if (jit->heat[granule] < GRANULE_LIMIT && ++jit->heat[granule] == GRANULE_LIMIT) {
		jit->heat[granule] = (uint8_t) (GRANULE_LIMIT << jit->strikes[granule]);
		if (jit->strikes[granule] < STRIKE_LIMIT) jit->strikes[granule]++;
	}
	discard(jit);
}

void karashi_sh2_jit_age(struct karashi_sh2_jit *jit) {
	size_t index;

	if (!jit || ++jit->frames % AGE_FRAMES) return;
	for (index = 0; index < sizeof(jit->heat); index++) jit->heat[index] >>= 1;
	for (index = 0; index < sizeof(jit->cache_heat); index++) jit->cache_heat[index / CACHE_GRANULES][index % CACHE_GRANULES] >>= 1;
}

void karashi_sh2_jit_enter(
	const struct karashi_sh2_jit *jit, struct karashi_sh2 *cpu, const void *code, struct karashi_sh2_jit_frame *frame
) {
	jit->enter(cpu, code, frame);
}

struct source {
	const struct karashi_sh2_area *area;
	struct overlay *overlay;
	uint8_t *marks;
	const uint8_t *heat;
	uint8_t limit;
	uint32_t top;
};

struct place {
	uint32_t pc;
	uint32_t after;
	bool slot;
	bool dynamic;
};

static bool usable(const struct source *source, uint32_t pc) {
	uint32_t offset = pc & source->area->mask;

	if ((pc & 0xff000000) != source->top) return false;
	if (!(source->top & 0xdf000000)) return (pc & 0xffffff) < BOOT_SIZE;
	return !source->marks || source->heat[offset >> KARASHI_SH2_GRANULE_SHIFT] < source->limit;
}

static void note(const struct source *source, uint32_t pc) {
	uint32_t granule = (pc & source->area->mask) >> KARASHI_SH2_GRANULE_SHIFT;

	if (!source->marks || source->marks[granule]) return;
	source->marks[granule] = 1;
	if (source->overlay) {
		uint32_t start = granule << KARASHI_SH2_GRANULE_SHIFT;
		memcpy(source->overlay->copy + start, source->area->base + start, GRANULE_SIZE);
	}
}

static uint32_t word_at(const struct source *source, uint32_t pc) {
	const uint8_t *data = source->area->base + (pc & source->area->mask);

	note(source, pc);
	return (uint32_t) (data[0] << 8 | data[1]);
}

static void stub(
	struct karashi_sh2_jit *jit, enum stub_kind kind, uint32_t *site, uint32_t pc, const struct place *place
) {
	struct stub *item = &jit->stubs[jit->stub_count++];

	item->kind = kind;
	item->site = site;
	item->resume = jit->next;
	item->pc = pc;
	item->after = place ? place->after : 0;
	item->dynamic = place && place->dynamic;
	item->slot = place && place->slot;
}

static void slow_at(struct karashi_sh2_jit *jit, uint32_t *site, const struct place *place) {
	stub(jit, place->slot ? STUB_SLOW_DELAY : STUB_SLOW, site, place->pc, place);
}

static void read_value(struct karashi_sh2_jit *jit, unsigned to, unsigned size, const struct place *place) {
	struct stub *outside;

	emit_area(jit);
	put(jit, 0xa9400000u | W3 << 10 | W1 << 5 | W2);
	outside = &jit->stubs[jit->stub_count];
	stub(jit, STUB_READ, jump_zero(jit, W2, true, true), place->pc, place);
	outside->size = (uint8_t) size;
	outside->to = (uint8_t) to;
	if (size == 2) slow_at(jit, jump_bit(jit, W0, 0, true), place);
	if (size == 4) {
		put(jit, 0x7200041fu | W0 << 5);
		slow_at(jit, jump_when(jit, NE, NULL), place);
	}
	and(jit, W0, W0, W3);
	if (size == 1) put(jit, 0x38e06800u | W0 << 16 | W2 << 5 | to);
	else if (size == 2) {
		load16(jit, W0, W2, W0);
		put(jit, 0x5ac00400u | W0 << 5 | W0);
		field_signed(jit, to, W0, 0, 16);
	} else {
		load32(jit, W0, W2, W0);
		put(jit, 0x5ac00800u | W0 << 5 | to);
	}
	outside->resume = jit->next;
}

static void write_value(struct karashi_sh2_jit *jit, unsigned size, const struct place *place) {
	call(jit, jit->routine_store[size >> 1]);
	slow_at(jit, jump_zero(jit, W0, false, false), place);
}

static bool logical_constant(unsigned kind, uint32_t value) {
	(void) kind;
	return value == 0xff || value == 1 || value == 3 || value == 7 || value == 15 || value == 31 || value == 63
	       || value == 127;
}

static void with_constant(struct karashi_sh2_jit *jit, unsigned kind, unsigned to, unsigned from, uint32_t value) {
	static const uint32_t immediate[4] = {0x12000000u, 0x52000000u, 0x32000000u, 0x72000000u};
	static const uint32_t registers[4] = {0x0a000000u, 0x4a000000u, 0x2a000000u, 0x6a000000u};

	if (logical_constant(kind, value)) {
		unsigned width = 0;
		while (value >> width & 1) width++;
		put(jit, immediate[kind] | (width - 1) << 10 | from << 5 | to);
		return;
	}
	constant(jit, W0, value);
	put(jit, registers[kind] | W0 << 16 | from << 5 | to);
}

static int simple(struct karashi_sh2_jit *jit, const struct source *source, const struct place *place, uint32_t opcode) {
	unsigned n = opcode >> 8 & 15;
	unsigned m = opcode >> 4 & 15;
	unsigned d = opcode & 15;
	unsigned rn = guest(n);
	unsigned rm = guest(m);
	unsigned r0 = guest(0);
	unsigned low = opcode & 0xff;
	uint32_t pc = place->pc;
	uint32_t code_base = place->slot ? place->after + 2 : pc + 4;
	bool loose = place->slot && place->dynamic;

	switch ((opcode >> 8 & 0xf0) | d) {
		case 0x02:
			if (m == 0) {
				emit_status(jit, rn);
				return 1;
			}
			if (m > 2) return 0;
			load_word(jit, rn, CPU, m == 1 ? OFFSET(gbr) : OFFSET(vbr));
			return 1;
		case 0x04:
		case 0x05:
		case 0x06:
			add(jit, W0, r0, rn);
			move(jit, W1, rm);
			write_value(jit, 1u << (d - 4), place);
			return 1;
		case 0x07:
			multiply(jit, W0, rn, rm);
			store_word(jit, W0, CPU, OFFSET(macl));
			return 2;
		case 0x08:
			if (opcode == 0x0008) constant(jit, TRUTH, 0);
			else if (opcode == 0x0018) constant(jit, TRUTH, 1);
			else if (opcode == 0x0028) store_pair(jit, ZERO, ZERO, CPU, OFFSET(mach));
			else return 0;
			return 1;
		case 0x09:
			if (opcode == 0x0009) return 1;
			if (m == 2) {
				move(jit, rn, TRUTH);
				return 1;
			}
			if (opcode != 0x0019) return 0;
			load_word(jit, W0, CPU, OFFSET(sr));
			insert(jit, W0, ZERO, 8, 2);
			store_word(jit, W0, CPU, OFFSET(sr));
			constant(jit, TRUTH, 0);
			return 1;
		case 0x0a:
			if (m > 2) return 0;
			load_word(jit, rn, CPU, m == 0 ? OFFSET(mach) : m == 1 ? OFFSET(macl) : OFFSET(pr));
			return 1;
		case 0x0c:
		case 0x0d:
		case 0x0e:
			add(jit, W0, r0, rm);
			read_value(jit, rn, 1u << (d - 12), place);
			return 1;
		case 0x0f:
		case 0x4f: {
			unsigned size = d == 15 && (opcode >> 12) == 0 ? 4 : 2;
			if (n == m) return 0;
			load_word(jit, W0, CPU, OFFSET(sr));
			slow_at(jit, jump_bit(jit, W0, 1, true), place);
			move(jit, W0, rn);
			read_value(jit, W16, size, place);
			move(jit, W0, rm);
			read_value(jit, W3, size, place);
			load_pair(jit, W1, W2, CPU, OFFSET(mach));
			put(jit, 0xaa000000u | W1 << 16 | 32 << 10 | W2 << 5 | W2);
			put(jit, 0x9b200000u | W3 << 16 | W2 << 10 | W16 << 5 | W0);
			high_half(jit, W1, W0);
			store_pair(jit, W1, W0, CPU, OFFSET(mach));
			add_constant(jit, rn, rn, (int32_t) size);
			add_constant(jit, rm, rm, (int32_t) size);
			return 3;
		}
		case 0x20:
		case 0x21:
		case 0x22:
			move(jit, W0, rn);
			move(jit, W1, rm);
			write_value(jit, 1u << d, place);
			return 1;
		case 0x24:
		case 0x25:
		case 0x26:
			add_constant(jit, W0, rn, -(int32_t) (1u << (d - 4)));
			move(jit, W1, rm);
			write_value(jit, 1u << (d - 4), place);
			add_constant(jit, rn, rn, -(int32_t) (1u << (d - 4)));
			return 1;
		case 0x27:
			load_word(jit, W0, CPU, OFFSET(sr));
			shift_right(jit, W1, rn, 31);
			shift_right(jit, W2, rm, 31);
			insert(jit, W0, W1, 8, 1);
			insert(jit, W0, W2, 9, 1);
			store_word(jit, W0, CPU, OFFSET(sr));
			eor(jit, TRUTH, W1, W2);
			return 1;
		case 0x28: ands(jit, ZERO, rn, rm); set_condition(jit, TRUTH, EQ); return 1;
		case 0x29: and(jit, rn, rn, rm); return 1;
		case 0x2a: eor(jit, rn, rn, rm); return 1;
		case 0x2b: orr(jit, rn, rn, rm); return 1;
		case 0x2c:
			eor(jit, W0, rn, rm);
			constant(jit, W1, 0x01010101);
			sub(jit, W1, W0, W1);
			bic(jit, W1, W1, W0);
			constant(jit, W2, 0x80808080);
			ands(jit, ZERO, W1, W2);
			set_condition(jit, TRUTH, NE);
			return 1;
		case 0x2d: extract(jit, rn, rm, rn, 16); return 1;
		case 0x2e:
			field(jit, W0, rn, 0, 16);
			field(jit, W1, rm, 0, 16);
			multiply(jit, W0, W0, W1);
			store_word(jit, W0, CPU, OFFSET(macl));
			return 2;
		case 0x2f:
			field_signed(jit, W0, rn, 0, 16);
			field_signed(jit, W1, rm, 0, 16);
			multiply(jit, W0, W0, W1);
			store_word(jit, W0, CPU, OFFSET(macl));
			return 2;
		case 0x30: subs(jit, ZERO, rn, rm); set_condition(jit, TRUTH, EQ); return 1;
		case 0x32: subs(jit, ZERO, rn, rm); set_condition(jit, TRUTH, CS); return 1;
		case 0x33: subs(jit, ZERO, rn, rm); set_condition(jit, TRUTH, GE); return 1;
		case 0x36: subs(jit, ZERO, rn, rm); set_condition(jit, TRUTH, HI); return 1;
		case 0x37: subs(jit, ZERO, rn, rm); set_condition(jit, TRUTH, GT); return 1;
		case 0x34: {
			uint32_t *other;
			uint32_t *done;
			if (n == m) return 0;
			load_word(jit, W0, CPU, OFFSET(sr));
			shift_right(jit, W2, rn, 31);
			put(jit, 0x2a000000u | rn << 16 | 1 << 10 | TRUTH << 5 | W1);
			put(jit, 0x4a400000u | W0 << 16 | 1 << 10 | W0 << 5 | W3);
			other = jump_bit(jit, W3, 8, true);
			subs(jit, rn, W1, rm);
			set_condition(jit, W3, CC);
			done = jump(jit, NULL);
			here(jit, other);
			adds(jit, rn, W1, rm);
			set_condition(jit, W3, CS);
			here(jit, done);
			eor(jit, W3, W3, W2);
			put(jit, 0x52000000u | W3 << 5 | TRUTH);
			field(jit, W1, W0, 9, 1);
			eor(jit, W1, W1, W3);
			insert(jit, W0, W1, 8, 1);
			store_word(jit, W0, CPU, OFFSET(sr));
			return 1;
		}
		case 0x35:
		case 0x3d:
			if (d == 5) multiply_unsigned(jit, W0, rn, rm);
			else multiply_signed(jit, W0, rn, rm);
			high_half(jit, W1, W0);
			store_pair(jit, W1, W0, CPU, OFFSET(mach));
			return 2;
		case 0x38: sub(jit, rn, rn, rm); return 1;
		case 0x3a:
			add64(jit, W0, rm, TRUTH);
			subs64(jit, ZERO, rn, W0);
			set_condition(jit, TRUTH, CC);
			sub(jit, rn, rn, W0);
			return 1;
		case 0x3b: subs(jit, rn, rn, rm); set_condition(jit, TRUTH, VS); return 1;
		case 0x3c: add(jit, rn, rn, rm); return 1;
		case 0x3e:
			add64(jit, W0, rn, rm);
			add64(jit, W0, W0, TRUTH);
			move(jit, rn, W0);
			high_half(jit, TRUTH, W0);
			return 1;
		case 0x3f: adds(jit, rn, rn, rm); set_condition(jit, TRUTH, VS); return 1;
		case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x15: case 0x16: case 0x17:
		case 0x18: case 0x19: case 0x1a: case 0x1b: case 0x1c: case 0x1d: case 0x1e: case 0x1f:
			add_constant(jit, W0, rn, (int32_t) (d * 4));
			move(jit, W1, rm);
			write_value(jit, 4, place);
			return 1;
		case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57:
		case 0x58: case 0x59: case 0x5a: case 0x5b: case 0x5c: case 0x5d: case 0x5e: case 0x5f:
			add_constant(jit, W0, rm, (int32_t) (d * 4));
			read_value(jit, rn, 4, place);
			return 1;
		case 0x60:
		case 0x61:
		case 0x62:
			move(jit, W0, rm);
			read_value(jit, rn, 1u << d, place);
			return 1;
		case 0x63: move(jit, rn, rm); return 1;
		case 0x64:
		case 0x65:
		case 0x66:
			move(jit, W0, rm);
			if (n == m) read_value(jit, rn, 1u << (d - 4), place);
			else {
				read_value(jit, rn, 1u << (d - 4), place);
				add_constant(jit, rm, rm, (int32_t) (1u << (d - 4)));
			}
			return 1;
		case 0x67: put(jit, 0x2a2003e0u | rm << 16 | rn); return 1;
		case 0x68:
			put(jit, 0x5ac00400u | rm << 5 | W0);
			move(jit, rn, rm);
			insert(jit, rn, W0, 0, 16);
			return 1;
		case 0x69: extract(jit, rn, rm, rm, 16); return 1;
		case 0x6a:
			orr(jit, W1, rm, TRUTH);
			sub(jit, W0, ZERO, rm);
			sub(jit, rn, W0, TRUTH);
			compare_constant(jit, W1, 0);
			set_condition(jit, TRUTH, NE);
			return 1;
		case 0x6b: sub(jit, rn, ZERO, rm); return 1;
		case 0x6c: field(jit, rn, rm, 0, 8); return 1;
		case 0x6d: field(jit, rn, rm, 0, 16); return 1;
		case 0x6e: field_signed(jit, rn, rm, 0, 8); return 1;
		case 0x6f: field_signed(jit, rn, rm, 0, 16); return 1;
		default: break;
	}
	switch (opcode >> 12) {
		case 4:
			switch (low) {
				case 0x00:
				case 0x20: shift_right(jit, TRUTH, rn, 31); shift_left(jit, rn, rn, 1); return 1;
				case 0x04: shift_right(jit, TRUTH, rn, 31); extract(jit, rn, rn, rn, 31); return 1;
				case 0x24:
					shift_right(jit, W0, rn, 31);
					put(jit, 0x2a000000u | rn << 16 | 1 << 10 | TRUTH << 5 | rn);
					move(jit, TRUTH, W0);
					return 1;
				case 0x01: field(jit, TRUTH, rn, 0, 1); shift_right(jit, rn, rn, 1); return 1;
				case 0x05: field(jit, TRUTH, rn, 0, 1); extract(jit, rn, rn, rn, 1); return 1;
				case 0x21: field(jit, TRUTH, rn, 0, 1); field_signed(jit, rn, rn, 1, 31); return 1;
				case 0x25: field(jit, W0, rn, 0, 1); extract(jit, rn, TRUTH, rn, 1); move(jit, TRUTH, W0); return 1;
				case 0x02:
				case 0x12:
				case 0x22:
					add_constant(jit, W0, rn, -4);
					load_word(jit, W1, CPU, low == 0x02 ? OFFSET(mach) : low == 0x12 ? OFFSET(macl) : OFFSET(pr));
					write_value(jit, 4, place);
					add_constant(jit, rn, rn, -4);
					return 1;
				case 0x06:
				case 0x16:
				case 0x26:
					move(jit, W0, rn);
					read_value(jit, W0, 4, place);
					store_word(jit, W0, CPU, low == 0x06 ? OFFSET(mach) : low == 0x16 ? OFFSET(macl) : OFFSET(pr));
					add_constant(jit, rn, rn, 4);
					return 1;
				case 0x08: shift_left(jit, rn, rn, 2); return 1;
				case 0x18: shift_left(jit, rn, rn, 8); return 1;
				case 0x28: shift_left(jit, rn, rn, 16); return 1;
				case 0x09: shift_right(jit, rn, rn, 2); return 1;
				case 0x19: shift_right(jit, rn, rn, 8); return 1;
				case 0x29: shift_right(jit, rn, rn, 16); return 1;
				case 0x0a: store_word(jit, rn, CPU, OFFSET(mach)); return 1;
				case 0x1a: store_word(jit, rn, CPU, OFFSET(macl)); return 1;
				case 0x2a: store_word(jit, rn, CPU, OFFSET(pr)); return 1;
				case 0x1e: store_word(jit, rn, CPU, OFFSET(gbr)); return 1;
				case 0x2e: store_word(jit, rn, CPU, OFFSET(vbr)); return 1;
				case 0x10: put(jit, 0x71000400u | rn << 5 | rn); set_condition(jit, TRUTH, EQ); return 1;
				case 0x11: compare_constant(jit, rn, 0); set_condition(jit, TRUTH, GE); return 1;
				case 0x15: compare_constant(jit, rn, 0); set_condition(jit, TRUTH, GT); return 1;
				default: return 0;
			}
		case 7: add_constant(jit, rn, rn, (int8_t) low); return 1;
		case 8:
			switch (n) {
				case 0x0:
				case 0x1:
					add_constant(jit, W0, rm, (int32_t) (d << n));
					move(jit, W1, r0);
					write_value(jit, 1u << n, place);
					return 1;
				case 0x4:
				case 0x5:
					add_constant(jit, W0, rm, (int32_t) (d << (n - 4)));
					read_value(jit, r0, 1u << (n - 4), place);
					return 1;
				case 0x8: compare_constant(jit, r0, (int8_t) low); set_condition(jit, TRUTH, EQ); return 1;
				default: return 0;
			}
		case 9: {
			uint32_t where = code_base + low * 2;
			if (loose) return 0;
			if (usable(source, where)) constant(jit, rn, (uint32_t) (int32_t) (int16_t) word_at(source, where));
			else {
				constant(jit, W0, where);
				read_value(jit, rn, 2, place);
			}
			return 1;
		}
		case 12:
			switch (n) {
				case 0x0:
				case 0x1:
				case 0x2:
					load_word(jit, W0, CPU, OFFSET(gbr));
					add_constant(jit, W0, W0, (int32_t) (low << n));
					move(jit, W1, r0);
					write_value(jit, 1u << n, place);
					return 1;
				case 0x4:
				case 0x5:
				case 0x6:
					load_word(jit, W0, CPU, OFFSET(gbr));
					add_constant(jit, W0, W0, (int32_t) (low << (n - 4)));
					read_value(jit, r0, 1u << (n - 4), place);
					return 1;
				case 0x7:
					if (loose) return 0;
					constant(jit, r0, (code_base & ~3u) + low * 4);
					return 1;
				case 0x8: with_constant(jit, 3, ZERO, r0, low); set_condition(jit, TRUTH, EQ); return 1;
				case 0x9: with_constant(jit, 0, r0, r0, low); return 1;
				case 0xa: with_constant(jit, 1, r0, r0, low); return 1;
				case 0xb: with_constant(jit, 2, r0, r0, low); return 1;
				default: return 0;
			}
		case 13: {
			uint32_t where = (code_base & ~3u) + low * 4;
			if (loose) return 0;
			if (usable(source, where) && usable(source, where + 2)) {
				constant(jit, rn, word_at(source, where) << 16 | word_at(source, where + 2));
			} else {
				constant(jit, W0, where);
				read_value(jit, rn, 4, place);
			}
			return 1;
		}
		case 14: constant(jit, rn, (uint32_t) (int32_t) (int8_t) low); return 1;
		default: return 0;
	}
}

static void spend(struct karashi_sh2_jit *jit, int cost, uint32_t pc) {
	put(jit, 0x71000000u | (uint32_t) cost << 10 | LEFT << 5 | LEFT);
	stub(jit, STUB_EXPIRED, jump_when(jit, LE, NULL), pc, NULL);
}

static bool delay_loop(const struct source *source, uint32_t target, uint32_t branch) {
	uint32_t opcode;
	unsigned counters = 0;

	if (!usable(source, target) || !usable(source, branch + 2)) return true;
	opcode = word_at(source, branch);
	if ((opcode >> 8) != 0x8b && ((opcode >> 8) != 0x8f || word_at(source, branch + 2) != 0x0009)) return false;
	for (; target < branch; target += 2) {
		if (!usable(source, target)) return true;
		opcode = word_at(source, target);
		if ((opcode & 0xf0ff) == 0x4010) counters++;
		else if (opcode != 0x0009) return false;
	}
	return counters == 1;
}

static bool branches(uint32_t opcode) {
	uint32_t low = opcode & 0xff;

	switch (opcode >> 12) {
		case 0: return low == 0x03 || low == 0x23 || low == 0x0b || low == 0x1b || low == 0x2b;
		case 4: return low == 0x0b || low == 0x2b || low == 0x0e;
		case 8: return (opcode >> 8 & 15) >= 9;
		case 10:
		case 11:
		case 15: return true;
		case 12: return (opcode >> 8 & 15) == 3;
		default: return false;
	}
}

static bool stores_plainly(uint32_t opcode) {
	uint32_t n = opcode >> 8 & 15;
	uint32_t d = opcode & 15;

	switch (opcode >> 12) {
		case 0: return d >= 4 && d <= 6;
		case 1: return true;
		case 2: return d <= 2;
		case 8: return n <= 1;
		case 12: return n <= 2;
		default: return false;
	}
}

static uint32_t changes(uint32_t opcode) {
	uint32_t n = 1u << (opcode >> 8 & 15);
	uint32_t m = 1u << (opcode >> 4 & 15);
	uint32_t d = opcode & 15;

	switch (opcode >> 12) {
		case 1: return 0;
		case 2: return d == 7 || d == 8 || d == 12 || d >= 14 ? 0 : n;
		case 3: return d <= 3 || (d >= 5 && d <= 7) || d == 13 ? 0 : n;
		case 5:
		case 7:
		case 9:
		case 13:
		case 14: return n;
		case 8:
		case 12: return 1;
		default: return n | m | 1;
	}
}

static bool never_waits(const struct source *source, uint32_t target, uint32_t branch) {
	uint32_t counted = 0;
	uint32_t changed = 0;
	uint32_t last = branch;
	uint32_t opcode;

	if (!usable(source, branch)) return false;
	opcode = word_at(source, branch);
	if ((opcode >> 12) == 10 || (opcode >> 8 & 0xfd) == 0x8d) last += 2;
	for (; target <= last; target += 2) {
		if (target == branch) continue;
		if (!usable(source, target)) return false;
		opcode = word_at(source, target);
		if (branches(opcode)) return false;
		if (stores_plainly(opcode)) return true;
		if ((opcode & 0xf0ff) == 0x4010 || ((opcode >> 12) == 7 && opcode & 0xff)) {
			uint32_t counter = 1u << (opcode >> 8 & 15);
			changed |= counted & counter;
			counted |= counter;
		} else changed |= changes(opcode);
	}
	return (counted & ~changed) != 0;
}

static void land(
	struct karashi_sh2_jit *jit, const struct source *source, uint32_t target, uint32_t from, uint32_t branch, int cost
) {
	if (from - target - 1 < 48) {
		bool delays = delay_loop(source, target, branch);
		add_constant(jit, LEFT, LEFT, -cost);
		if (!delays && never_waits(source, target, branch)) {
			constant(jit, W1, 1);
			store_word(jit, W1, CPU, OFFSET(poll_pc));
		} else {
			constant(jit, W1, target);
			constant(jit, W2, branch);
			call(jit, delays ? jit->routine_back_delay : jit->routine_back);
		}
		compare_constant(jit, LEFT, 0);
		stub(jit, STUB_EXPIRED, jump_when(jit, LE, NULL), target, NULL);
	} else spend(jit, cost, target);
	stub(jit, STUB_LINK, jump(jit, NULL), target, NULL);
}

static void delay_slot(
	struct karashi_sh2_jit *jit, const struct source *source, uint32_t slot_pc, uint32_t target, bool dynamic
) {
	struct place place = {slot_pc, target, true, dynamic};
	uint32_t opcode = word_at(source, slot_pc);
	int cost;

	cost = simple(jit, source, &place, opcode);
	if (!cost) {
		slow_at(jit, jump(jit, NULL), &place);
		return;
	}
	if (!dynamic) {
		land(jit, source, target, slot_pc, slot_pc - 2, cost);
		return;
	}
	add_constant(jit, LEFT, LEFT, -cost);
	constant(jit, W2, slot_pc);
	jump(jit, jit->routine_dynamic);
}

static void delayed(
	struct karashi_sh2_jit *jit, const struct source *source, uint32_t slot_pc, uint32_t target, bool dynamic
) {
	struct place place = {slot_pc, target, true, dynamic};

	put(jit, 0x71000000u | 2 << 10 | LEFT << 5 | LEFT);
	stub(jit, STUB_DELAY, jump_when(jit, LE, NULL), slot_pc, &place);
	delay_slot(jit, source, slot_pc, target, dynamic);
}

static bool flow(struct karashi_sh2_jit *jit, const struct source *source, uint32_t pc, uint32_t opcode, bool *ends) {
	unsigned n = opcode >> 8 & 15;
	uint32_t near = pc + 4 + (uint32_t) ((int8_t) opcode * 2);
	uint32_t far = pc + 4 + (uint32_t) (((int32_t) (opcode << 20) >> 20) * 2);
	uint32_t *skip;

	*ends = true;
	switch (opcode >> 12) {
		case 0:
			if ((opcode & 0xff) == 0x03 || (opcode & 0xff) == 0x23) {
				constant(jit, W0, pc + 4);
				if ((opcode & 0xff) == 0x03) store_word(jit, W0, CPU, OFFSET(pr));
				add(jit, AFTER, W0, guest(n));
			} else if (opcode == 0x000b) load_word(jit, AFTER, CPU, OFFSET(pr));
			else return false;
			delayed(jit, source, pc + 2, 0, true);
			return true;
		case 4:
			if ((opcode & 0xff) != 0x0b && (opcode & 0xff) != 0x2b) return false;
			move(jit, AFTER, guest(n));
			if ((opcode & 0xff) == 0x0b) {
				constant(jit, W0, pc + 4);
				store_word(jit, W0, CPU, OFFSET(pr));
			}
			delayed(jit, source, pc + 2, 0, true);
			return true;
		case 8:
			if (n != 0x9 && n != 0xb && n != 0xd && n != 0xf) return false;
			*ends = false;
			skip = jump_zero(jit, TRUTH, n == 0x9 || n == 0xd, false);
			if (n < 0xc) land(jit, source, near, pc, pc, 3);
			else delayed(jit, source, pc + 2, near, false);
			here(jit, skip);
			spend(jit, 1, pc + 2);
			return true;
		case 10:
			if (opcode == 0xaffe) return false;
			delayed(jit, source, pc + 2, far, false);
			return true;
		case 11:
			constant(jit, W0, pc + 4);
			store_word(jit, W0, CPU, OFFSET(pr));
			delayed(jit, source, pc + 2, far, false);
			return true;
		default: return false;
	}
}

static const uint32_t *known(const struct karashi_sh2_jit *jit, const struct source *source, uint32_t pc) {
	uint32_t entry;

	if ((pc & 0xff000000) != source->top || (pc & 1)) return NULL;
	entry = source->area->entries[pc >> 1 & (ENTRY_COUNT - 1)];
	return entry ? (const uint32_t *) ((const uint8_t *) jit->code + entry) : NULL;
}

static void emit_stubs(struct karashi_sh2_jit *jit, const struct source *source) {
	unsigned index;

	for (index = 0; index < jit->stub_count; index++) {
		const struct stub *item = &jit->stubs[index];
		uint32_t *resume = item->resume;
		if (item->kind == STUB_LINK) {
			const uint32_t *target = known(jit, source, item->pc);
			if (target) {
				patch(item->site, target);
				continue;
			}
			if ((item->pc & 0xff000000) != source->top) {
				here(jit, item->site);
				constant(jit, AFTER, item->pc);
				constant(jit, W2, 0);
				jump(jit, jit->routine_dynamic);
				continue;
			}
			here(jit, item->site);
			constant(jit, W1, item->pc);
			{
				int32_t distance = (int32_t) (item->site - jit->next);
				put(jit, 0x10000000u | ((uint32_t) distance & 0x7ffff) << 5 | W2);
			}
			jump(jit, jit->routine_miss);
			continue;
		}
		here(jit, item->site);
		if (item->kind == STUB_READ) {
			struct place place = {item->pc, item->after, item->slot, item->dynamic};
			unsigned size = item->size;
			unsigned to = item->to;
			if (size == 2) slow_at(jit, jump_bit(jit, W0, 0, true), &place);
			if (size == 4) {
				put(jit, 0x7200041fu | W0 << 5);
				slow_at(jit, jump_when(jit, NE, NULL), &place);
			}
			call(jit, jit->routine_read[size >> 1]);
			slow_at(jit, jump_zero(jit, W2, true, false), &place);
			move(jit, to, W0);
			jump(jit, resume);
			continue;
		}
		constant(jit, W1, item->pc);
		if ((item->kind == STUB_SLOW_DELAY || item->kind == STUB_DELAY) && !item->dynamic) {
			constant(jit, AFTER, item->after);
		}
		switch (item->kind) {
			case STUB_SLOW: jump(jit, jit->routine_slow); break;
			case STUB_SLOW_DELAY: jump(jit, jit->routine_slow_delay); break;
			case STUB_EXPIRED: call(jit, jit->routine_expire); jump(jit, resume); break;
			default: call(jit, jit->routine_expire_delay); jump(jit, resume); break;
		}
	}
	jit->stub_count = 0;
}

static unsigned map_of(const struct karashi_sh2_jit *jit, const uint32_t *entries) {
	unsigned index;

	for (index = 0; index + 1 < MAP_COUNT; index++) {
		if (jit->entries[index] == entries) break;
	}
	return index;
}

static void enter_at(struct karashi_sh2_jit *jit, const struct source *source, unsigned map, uint32_t pc) {
	uint32_t slot = pc >> 1 & (ENTRY_COUNT - 1);

	source->area->entries[slot] = (uint32_t) ((const uint8_t *) jit->next - (const uint8_t *) jit->code);
	jit->log[jit->logged++] = map << 24 | slot;
}

static bool room_left(const struct karashi_sh2_jit *jit) {
	return (size_t) (jit->next - jit->code) * 4 + CODE_MARGIN <= CODE_SIZE && jit->logged + BLOCK_LIMIT <= jit->log_size;
}

static const uint32_t *translate(struct karashi_sh2_jit *jit, const struct source *source, uint32_t pc) {
	const uint32_t *begin;
	unsigned map = map_of(jit, source->area->entries);
	unsigned count;

	begin = jit->next;
	for (count = 0; count < BLOCK_LIMIT; count++, pc += 2) {
		struct place place = {pc, 0, false, false};
		uint32_t opcode;
		bool ends;
		int cost;
		if (count && known(jit, source, pc)) break;
		if (!usable(source, pc) || !usable(source, pc + 2)) {
			if (!count) return NULL;
			break;
		}
		opcode = word_at(source, pc);
		note(source, pc + 2);
		enter_at(jit, source, map, pc);
		if (flow(jit, source, pc, opcode, &ends)) {
			if (!ends) continue;
			break;
		}
		cost = simple(jit, source, &place, opcode);
		if (!cost) {
			slow_at(jit, jump(jit, NULL), &place);
			ends = true;
			break;
		}
		ends = false;
		spend(jit, cost, pc + 2);
	}
	stub(jit, STUB_LINK, jump(jit, NULL), pc, NULL);
	emit_stubs(jit, source);
	__builtin___clear_cache((char *) (uintptr_t) begin, (char *) jit->next);
	return begin;
}

static bool holds(const struct overlay *overlay, unsigned granule, const uint8_t *memory) {
	uint32_t start = granule << KARASHI_SH2_GRANULE_SHIFT;
	return !overlay->marks[granule] || !memcmp(overlay->copy + start, memory + start, GRANULE_SIZE);
}

static void forget(struct karashi_sh2_jit *jit, struct overlay *overlay) {
	unsigned map = MAP_OVERLAY + (unsigned) (overlay - jit->overlays);
	size_t index;

	for (index = 0; index < jit->logged; index++) {
		if (jit->log[index] >> 24 == map) jit->entries[map][jit->log[index] & (ENTRY_COUNT - 1)] = 0;
	}
	for (index = 0; index < SLOT_COUNT; index++) {
		if (jit->slots[index].entries == jit->entries[map]) jit->slots[index].code = NULL;
	}
}

static void choose_overlay(struct karashi_sh2_jit *jit, unsigned side) {
	const uint8_t *memory = jit->cpus[side]->cache_ram;
	struct overlay *overlay = jit->overlays + side * OVERLAYS;
	struct overlay *oldest = overlay;
	unsigned granule;
	unsigned index;

	for (index = 0; index < OVERLAYS; index++, overlay++) {
		if (!overlay->live) {
			if (oldest->live) oldest = overlay;
			continue;
		}
		for (granule = 0; granule < CACHE_GRANULES && holds(overlay, granule, memory); granule++);
		if (granule == CACHE_GRANULES) break;
		if (oldest->live && jit->clock - overlay->used > jit->clock - oldest->used) oldest = overlay;
	}
	if (index == OVERLAYS) {
		overlay = jit->last[side];
		for (granule = 0; overlay && granule < CACHE_GRANULES; granule++) {
			uint8_t *heat = &jit->cache_heat[side][granule];
			if (*heat < OVERLAY_LIMIT && !holds(overlay, granule, memory)) ++*heat;
		}
		overlay = oldest;
		if (overlay->live) forget(jit, overlay);
		memset(overlay->marks, 0, sizeof(overlay->marks));
		overlay->live = true;
	}
	overlay->used = ++jit->clock;
	bind_overlay(jit, side, overlay);
}

static bool describe(struct karashi_sh2_jit *jit, const struct karashi_sh2 *cpu, uint32_t pc, struct source *source) {
	unsigned side = cpu == jit->cpus[1];

	source->area = cpu->area + (pc >> 24);
	if (!(pc & 0xdf000000) && !source->area->base && cpu->bus.boot && (pc & 0xffffff) < BOOT_SIZE) {
		const struct karashi_sh2_area boot = {
			(uint8_t *) (uintptr_t) cpu->bus.boot, cpu->bus.boot_mask, 0, source->area->entries, NULL
		};
		jit->boot[side] = boot;
		source->area = &jit->boot[side];
	}
	if ((pc & 1) || !source->area->base || !source->area->entries) return false;
	if (!room_left(jit)) discard(jit);
	if (source->area->entries == jit->entries[MAP_NONE]) choose_overlay(jit, side);
	source->top = pc & 0xff000000;
	source->marks = source->area->marks;
	source->overlay = source->marks && source->marks != jit->marks ? jit->last[side] : NULL;
	source->heat = source->overlay ? jit->cache_heat[side] : jit->heat;
	source->limit = source->overlay ? OVERLAY_LIMIT : GRANULE_LIMIT;
	return true;
}

const void *karashi_sh2_jit_find_slot(struct karashi_sh2_jit *jit, const struct karashi_sh2 *cpu) {
	uint32_t pc = cpu->pc;
	uint32_t target = pc - cpu->delay_target - 1 < 48 ? cpu->delay_target : 1;
	struct slot *slot = &jit->slots[(pc >> 1 ^ target << 3) & (SLOT_COUNT - 1)];
	struct source source;

	if (slot->code && slot->pc == pc && slot->target == target && slot->entries == cpu->area[pc >> 24].entries) {
		return slot->code;
	}
	if (!describe(jit, cpu, pc, &source) || !usable(&source, pc)) return NULL;
	slot->code = jit->next;
	slot->pc = pc;
	slot->target = target;
	slot->entries = source.area->entries;
	delay_slot(jit, &source, pc, target, (target & 1) != 0);
	emit_stubs(jit, &source);
	__builtin___clear_cache((char *) (uintptr_t) slot->code, (char *) jit->next);
	return slot->code;
}

const void *karashi_sh2_jit_find(
	struct karashi_sh2_jit *jit, const struct karashi_sh2 *cpu, uint32_t pc, uint32_t *site
) {
	struct source source;
	const uint32_t *code;
	unsigned generation = jit->generation;

	source.area = cpu->area + (pc >> 24);
	source.top = pc & 0xff000000;
	if (!site && source.area->entries) {
		code = known(jit, &source, pc);
		if (code) return code;
	}
	if (!describe(jit, cpu, pc, &source)) return NULL;
	code = known(jit, &source, pc);
	if (!code) code = translate(jit, &source, pc);
	if (code && site && generation == jit->generation) {
		patch(site, code);
		__builtin___clear_cache((char *) site, (char *) (site + 1));
	}
	return code;
}

#else

struct karashi_sh2_jit *karashi_sh2_jit_open(karashi_sh2_jit_access_t read, karashi_sh2_jit_access_t write) {
	(void) read;
	(void) write;
	return NULL;
}

void karashi_sh2_jit_close(struct karashi_sh2_jit *jit) {
	(void) jit;
}

unsigned karashi_sh2_jit_generation(const struct karashi_sh2_jit *jit) {
	(void) jit;
	return 0;
}

void karashi_sh2_jit_flush(struct karashi_sh2_jit *jit) {
	(void) jit;
}

void karashi_sh2_jit_attach(struct karashi_sh2_jit *jit, struct karashi_sh2 *cpu, unsigned index) {
	(void) jit;
	(void) index;
	cpu->jit = NULL;
}

void karashi_sh2_jit_age(struct karashi_sh2_jit *jit) {
	(void) jit;
}

void karashi_sh2_jit_written(struct karashi_sh2_jit *jit, const uint8_t *marks, uint32_t offset) {
	(void) jit;
	(void) marks;
	(void) offset;
}

const void *karashi_sh2_jit_find_slot(struct karashi_sh2_jit *jit, const struct karashi_sh2 *cpu) {
	(void) jit;
	(void) cpu;
	return NULL;
}

const void *karashi_sh2_jit_find(
	struct karashi_sh2_jit *jit, const struct karashi_sh2 *cpu, uint32_t pc, uint32_t *site
) {
	(void) jit;
	(void) cpu;
	(void) pc;
	(void) site;
	return NULL;
}

void karashi_sh2_jit_enter(
	const struct karashi_sh2_jit *jit, struct karashi_sh2 *cpu, const void *code, struct karashi_sh2_jit_frame *frame
) {
	(void) jit;
	(void) cpu;
	(void) code;
	(void) frame;
}

#endif

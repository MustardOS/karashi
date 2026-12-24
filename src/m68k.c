#include "m68k.h"

#include <stddef.h>
#include <string.h>

enum {
	FLAG_C = 0x0001,
	FLAG_V = 0x0002,
	FLAG_Z = 0x0004,
	FLAG_N = 0x0008,
	FLAG_X = 0x0010,
	SR_SUPERVISOR = 0x2000,
	SR_TRACE = 0x8000,
	SR_IMPLEMENTED = 0xa71f,
	ADDRESS_MASK = 0x00ffffff
};

enum {
	VALID_ALL = 0xfff,
	VALID_DATA = 0xffd,
	VALID_DATA_ALTERABLE = 0x1fd,
	VALID_MEMORY_ALTERABLE = 0x1fc,
	VALID_ALTERABLE = 0x1ff,
	VALID_CONTROL = 0x7e4,
	VALID_MOVEM_STORE = 0x1f4,
	VALID_MOVEM_LOAD = 0x7ec
};

enum ea_kind {
	EA_DATA,
	EA_ADDRESS,
	EA_MEMORY,
	EA_IMMEDIATE
};

#define INLINE static inline __attribute__((always_inline))
#define NOINLINE __attribute__((noinline)) static
#define LIKELY(test) __builtin_expect(!!(test), 1)
#define UNLIKELY(test) __builtin_expect(!!(test), 0)

struct effective_address {
	enum ea_kind kind;
	unsigned reg;
	unsigned index;
	uint32_t address;
	uint32_t read_pc;
	uint32_t write_pc;
};

static const uint8_t ea_time_short[12] = {0, 0, 4, 4, 6, 8, 10, 8, 12, 8, 10, 4};
static const uint8_t ea_time_long[12] = {0, 0, 8, 8, 10, 12, 14, 12, 16, 12, 14, 8};

__attribute__((noinline, cold)) static void address_fault(struct karashi_m68k *cpu, uint32_t address, bool write, bool instruction) {
	if (cpu->address_error) return;
	cpu->address_error = true;
	cpu->error_address = address;
	cpu->error_pc = write ? cpu->pc + 2 : cpu->instruction_pc + 2;
	cpu->error_status = cpu->sr;
	cpu->error_opcode = cpu->opcode;
	cpu->error_write = write;
	cpu->error_instruction = instruction;
}

INLINE uint16_t load16(const uint8_t *page, uint32_t address) {
	const uint8_t *data = page + (address & 0xffff);
	return (uint16_t) ((uint16_t) data[0] << 8 | data[1]);
}

NOINLINE uint8_t read8_bus(struct karashi_m68k *cpu, uint32_t address) {
	cpu->bus_events++;
	return cpu->bus.read ? cpu->bus.read(cpu->bus.context, address) : 0xff;
}

INLINE uint8_t read8(struct karashi_m68k *cpu, uint32_t address) {
	const uint8_t *page;

	if (UNLIKELY(cpu->address_error)) return 0;
	address &= ADDRESS_MASK;
	page = cpu->bus.read_map[address >> 16];
	if (LIKELY(page)) return page[address & 0xffff];
	return read8_bus(cpu, address);
}

INLINE void write8(struct karashi_m68k *cpu, uint32_t address, uint8_t value) {
	uint8_t *page;

	if (UNLIKELY(cpu->address_error)) return;
	address &= ADDRESS_MASK;
	page = cpu->bus.write_map[address >> 16];
	cpu->bus_events++;
	if (LIKELY(page)) page[address & 0xffff] = value;
	else if (cpu->bus.write) cpu->bus.write(cpu->bus.context, address, value);
}

NOINLINE uint16_t read16_bus(struct karashi_m68k *cpu, uint32_t address) {
	cpu->bus_events++;
	if (cpu->bus.read16) return cpu->bus.read16(cpu->bus.context, address);
	return (uint16_t) ((uint16_t) read8(cpu, address) << 8 | read8(cpu, address + 1));
}

INLINE uint16_t read16_access(struct karashi_m68k *cpu, uint32_t address, bool instruction) {
	const uint8_t *page;

	if (UNLIKELY(cpu->address_error)) return 0;
	if (UNLIKELY(address & 1)) {
		address_fault(cpu, address, false, instruction);
		return 0;
	}
	address &= ADDRESS_MASK;
	page = cpu->bus.read_map[address >> 16];
	if (LIKELY(page)) return load16(page, address);
	return read16_bus(cpu, address);
}

INLINE uint16_t read16(struct karashi_m68k *cpu, uint32_t address) {
	return read16_access(cpu, address, false);
}

INLINE uint16_t read16_instruction_aligned(struct karashi_m68k *cpu, uint32_t address) {
	const uint8_t *page = cpu->bus.read_map[address >> 16];

	if (LIKELY(page)) return load16(page, address);
	return read16_bus(cpu, address);
}

INLINE uint32_t read32(struct karashi_m68k *cpu, uint32_t address) {
	uint32_t high = read16(cpu, address);
	return high << 16 | read16(cpu, address + 2);
}

NOINLINE void write16_bus(struct karashi_m68k *cpu, uint32_t address, uint16_t value) {
	if (cpu->bus.write16) {
		cpu->bus.write16(cpu->bus.context, address, value);
		return;
	}
	write8(cpu, address, (uint8_t) (value >> 8));
	write8(cpu, address + 1, (uint8_t) value);
}

INLINE void write16(struct karashi_m68k *cpu, uint32_t address, uint16_t value) {
	uint8_t *page;

	if (UNLIKELY(address & 1)) {
		address_fault(cpu, address, true, false);
		return;
	}
	if (UNLIKELY(cpu->address_error)) return;
	address &= ADDRESS_MASK;
	cpu->bus_events++;
	page = cpu->bus.write_map[address >> 16];
	if (UNLIKELY(!page)) {
		write16_bus(cpu, address, value);
		return;
	}
	page[address & 0xffff] = (uint8_t) (value >> 8);
	page[(address & 0xffff) + 1] = (uint8_t) value;
}

INLINE void write32(struct karashi_m68k *cpu, uint32_t address, uint32_t value) {
	write16(cpu, address, (uint16_t) (value >> 16));
	write16(cpu, address + 2, (uint16_t) value);
}

__attribute__((noinline, cold)) static void fill_prefetch(struct karashi_m68k *cpu) {
	if (cpu->fault != KARASHI_M68K_FAULT_NONE) return;
	if (cpu->prefetch_count && cpu->prefetch_address != cpu->pc) cpu->prefetch_count = 0;
	if (!cpu->prefetch_count) cpu->prefetch_address = cpu->pc;
	while (cpu->prefetch_count < 2 && !cpu->address_error) {
		uint32_t address = (cpu->prefetch_address + cpu->prefetch_count * 2) & ADDRESS_MASK;
		cpu->prefetch[cpu->prefetch_count++] = read16_access(cpu, address, true);
	}
}

INLINE void refill(struct karashi_m68k *cpu) {
	uint32_t pc = cpu->pc;
	const uint8_t *page = cpu->bus.read_map[pc >> 16];

	if (UNLIKELY(!page || (pc & 0xffff) > 0xfffc)) {
		fill_prefetch(cpu);
		return;
	}
	cpu->prefetch[0] = load16(page, pc);
	cpu->prefetch[1] = load16(page, pc + 2);
	cpu->prefetch_count = 2;
	cpu->prefetch_address = pc;
}

INLINE uint16_t fetch16(struct karashi_m68k *cpu) {
	uint16_t value = cpu->prefetch[0];
	uint32_t pc = (cpu->pc + 2) & ADDRESS_MASK;

	cpu->prefetch[0] = cpu->prefetch[1];
	cpu->pc = cpu->prefetch_address = pc;
	cpu->prefetch[1] = read16_instruction_aligned(cpu, (pc + 2) & ADDRESS_MASK);
	return value;
}

INLINE uint32_t fetch32(struct karashi_m68k *cpu) {
	uint32_t high = fetch16(cpu);
	return high << 16 | fetch16(cpu);
}

INLINE uint32_t size_mask(unsigned size) {
	if (size == 1) return 0xff;
	if (size == 2) return 0xffff;
	return UINT32_MAX;
}

INLINE uint32_t read_sized(struct karashi_m68k *cpu, uint32_t address, unsigned size) {
	if (size == 1) return read8(cpu, address);
	if (size == 2) return read16(cpu, address);
	return read32(cpu, address);
}

INLINE void write_sized(struct karashi_m68k *cpu, uint32_t address, unsigned size, uint32_t value) {
	if (size == 1) write8(cpu, address, (uint8_t) value);
	else if (size == 2) write16(cpu, address, (uint16_t) value);
	else write32(cpu, address, value);
}

INLINE uint32_t increment_for(unsigned reg, unsigned size) {
	return size == 1 && reg == 7 ? 2 : size;
}

INLINE uint32_t index_value(const struct karashi_m68k *cpu, uint16_t extension) {
	unsigned reg = (extension >> 12) & 7;
	uint32_t value = extension & 0x8000 ? cpu->a[reg] : cpu->d[reg];
	return extension & 0x0800 ? value : (uint32_t) (int32_t) (int16_t) value;
}

INLINE unsigned ea_index(unsigned mode, unsigned reg) {
	return mode < 7 ? mode : 7 + reg;
}

INLINE bool ea_valid(unsigned mode, unsigned reg, unsigned valid) {
	unsigned index = ea_index(mode, reg);
	return index < 12 && (valid >> index & 1);
}

INLINE uint32_t memory_address(struct karashi_m68k *cpu, unsigned index, unsigned reg, unsigned size) {
	uint32_t base;
	uint16_t extension;

	switch (index) {
		case 2: return cpu->a[reg];
		case 3:
			base = cpu->a[reg];
			cpu->a[reg] += increment_for(reg, size);
			return base;
		case 4:
			cpu->a[reg] -= increment_for(reg, size);
			return cpu->a[reg];
		case 5: return cpu->a[reg] + (uint32_t) (int32_t) (int16_t) fetch16(cpu);
		case 6:
			extension = fetch16(cpu);
			return cpu->a[reg] + index_value(cpu, extension) + (uint32_t) (int32_t) (int8_t) extension;
		case 7: return (uint32_t) (int32_t) (int16_t) fetch16(cpu);
		case 8: return fetch32(cpu);
		case 9:
			base = cpu->pc;
			return base + (uint32_t) (int32_t) (int16_t) fetch16(cpu);
		default:
			base = cpu->pc;
			extension = fetch16(cpu);
			return base + index_value(cpu, extension) + (uint32_t) (int32_t) (int8_t) extension;
	}
}

INLINE unsigned ea_time(unsigned index, unsigned size) {
	return size == 4 ? ea_time_long[index] : ea_time_short[index];
}

INLINE bool resolve(
	struct karashi_m68k *cpu, unsigned index, unsigned reg, unsigned size, unsigned valid,
	struct effective_address *ea
) {
	uint32_t stage_pc = cpu->pc;

	if (index > 11 || !(valid >> index & 1)) return false;
	ea->reg = reg;
	ea->index = index;
	ea->address = 0;
	ea->read_pc = stage_pc;
	ea->write_pc = stage_pc + 2;
	if (index == 0) ea->kind = EA_DATA;
	else if (index == 1) ea->kind = EA_ADDRESS;
	else if (index == 11) {
		ea->kind = EA_IMMEDIATE;
		ea->address = size == 4 ? fetch32(cpu) : fetch16(cpu) & size_mask(size);
	} else {
		ea->kind = EA_MEMORY;
		ea->address = memory_address(cpu, index, reg, size);
		if (index == 4 && size == 2) ea->read_pc = stage_pc + 2;
		else if (index == 7 || index == 8) ea->read_pc = cpu->pc;
	}
	return true;
}

INLINE uint32_t take(struct karashi_m68k *cpu, const struct effective_address *ea, unsigned size) {
	switch (ea->kind) {
		case EA_DATA: return cpu->d[ea->reg] & size_mask(size);
		case EA_ADDRESS: return cpu->a[ea->reg] & size_mask(size);
		case EA_MEMORY: {
			uint32_t value = read_sized(cpu, ea->address, size);
			if (UNLIKELY(cpu->address_error)) {
				cpu->error_pc = ea->read_pc;
				if (ea->index == 3 && size == 4) cpu->a[ea->reg] -= 4;
				if (ea->index == 9 || ea->index == 10) cpu->error_instruction = true;
			}
			return value;
		}
		default: return ea->address;
	}
}

INLINE void put(
	struct karashi_m68k *cpu, const struct effective_address *ea, unsigned size, uint32_t value
) {
	uint32_t mask = size_mask(size);

	if (ea->kind == EA_DATA) cpu->d[ea->reg] = (cpu->d[ea->reg] & ~mask) | (value & mask);
	else if (ea->kind == EA_ADDRESS) cpu->a[ea->reg] = size == 2 ? (uint32_t) (int32_t) (int16_t) value : value;
	else if (ea->kind == EA_MEMORY) {
		if (ea->index == 4 && size == 4) {
			write16(cpu, ea->address + 2, (uint16_t) value);
			if (!cpu->address_error) write16(cpu, ea->address, (uint16_t) (value >> 16));
		} else {
			write_sized(cpu, ea->address, size, value);
		}
		if (UNLIKELY(cpu->address_error)) {
			cpu->error_pc = ea->write_pc;
			if (ea->index == 3) cpu->a[ea->reg] -= increment_for(ea->reg, size);
			else if (ea->index == 4 && size == 4) cpu->a[ea->reg] += 4;
			if (ea->index == 4 && size == 2 && cpu->prefetch_count) cpu->error_opcode = cpu->prefetch[0];
		}
	}
}

NOINLINE bool resolve_ea(
	struct karashi_m68k *cpu, unsigned mode, unsigned reg, unsigned size, unsigned valid,
	struct effective_address *ea
) {
	unsigned index = ea_index(mode, reg);

	if (!resolve(cpu, index, reg, size, valid, ea)) return false;
	cpu->extra += ea_time(index, size);
	return true;
}

NOINLINE uint32_t ea_read(struct karashi_m68k *cpu, const struct effective_address *ea, unsigned size) {
	return take(cpu, ea, size);
}

NOINLINE void ea_write(
	struct karashi_m68k *cpu, const struct effective_address *ea, unsigned size, uint32_t value
) {
	put(cpu, ea, size, value);
}

INLINE unsigned size_shift(unsigned size) {
	return size * 8 - 1;
}

INLINE void set_logic_flags(struct karashi_m68k *cpu, uint32_t value, unsigned size) {
	uint32_t result = value & size_mask(size);
	unsigned flags = (result == 0) * FLAG_Z | (result >> size_shift(size)) * FLAG_N;

	cpu->sr = (uint16_t) ((cpu->sr & ~(FLAG_N | FLAG_Z | FLAG_V | FLAG_C)) | flags);
}

INLINE uint32_t add_value(
	struct karashi_m68k *cpu, uint32_t destination, uint32_t source, unsigned extend, unsigned size,
	bool sticky_zero
) {
	uint32_t mask = size_mask(size);
	unsigned top = size_shift(size);
	uint32_t result = (destination + source + extend) & mask;
	uint32_t carry = (destination & source) | ((destination | source) & ~result);
	uint32_t overflow = (destination ^ result) & (source ^ result);
	unsigned zero = sticky_zero ? !result && (cpu->sr & FLAG_Z) : !result;

	cpu->sr = (uint16_t) ((cpu->sr & ~0x1f) | (carry >> top & 1) * (FLAG_X | FLAG_C) | (overflow >> top & 1) * FLAG_V
	                      | zero * FLAG_Z | (result >> top) * FLAG_N);
	return result;
}

INLINE uint32_t subtract_value(
	struct karashi_m68k *cpu, uint32_t destination, uint32_t source, unsigned extend, unsigned size,
	bool sticky_zero, bool set_extend
) {
	uint32_t mask = size_mask(size);
	unsigned top = size_shift(size);
	uint32_t result = (destination - source - extend) & mask;
	uint32_t borrow = (~destination & source) | (~(destination ^ source) & result);
	uint32_t overflow = (destination ^ source) & (destination ^ result);
	unsigned zero = sticky_zero ? !result && (cpu->sr & FLAG_Z) : !result;

	cpu->sr = (uint16_t) ((cpu->sr & ~(set_extend ? 0x1f : 0x0f))
	                      | (borrow >> top & 1) * (set_extend ? FLAG_X | FLAG_C : FLAG_C)
	                      | (overflow >> top & 1) * FLAG_V | zero * FLAG_Z | (result >> top) * FLAG_N);
	return result;
}

static uint8_t bcd_add(struct karashi_m68k *cpu, unsigned destination, unsigned source) {
	unsigned extend = cpu->sr & FLAG_X ? 1 : 0;
	unsigned binary = (destination & 0xff) + (source & 0xff) + extend;
	unsigned result = (destination & 15) + (source & 15) + extend;
	bool carry;

	if (result > 9) result += 6;
	result += (destination & 0xf0) + (source & 0xf0);
	carry = result > 0x9f;
	if (carry) result -= 0xa0;
	cpu->sr &= (uint16_t) ~(FLAG_X | FLAG_C | FLAG_N | FLAG_V);
	if (carry) cpu->sr |= FLAG_X | FLAG_C;
	if (~binary & result & 0x80) cpu->sr |= FLAG_V;
	if (result & 0xff) cpu->sr &= (uint16_t) ~FLAG_Z;
	if (result & 0x80) cpu->sr |= FLAG_N;
	return (uint8_t) result;
}

static uint8_t bcd_subtract(struct karashi_m68k *cpu, unsigned destination, unsigned source) {
	int extend = cpu->sr & FLAG_X ? 1 : 0;
	int binary = (int) (destination & 0xff) - (int) (source & 0xff) - extend;
	int result = (int) (destination & 15) - (int) (source & 15) - extend;
	bool borrow;

	result = result < 0 ? binary - 6 : binary;
	borrow = result < 0;
	if (binary < 0) result -= 0x60;
	cpu->sr &= (uint16_t) ~(FLAG_X | FLAG_C | FLAG_N | FLAG_V);
	if (borrow) cpu->sr |= FLAG_X | FLAG_C;
	if (binary & ~result & 0x80) cpu->sr |= FLAG_V;
	if (result & 0xff) cpu->sr &= (uint16_t) ~FLAG_Z;
	if (result & 0x80) cpu->sr |= FLAG_N;
	return (uint8_t) result;
}

static void push32(struct karashi_m68k *cpu, uint32_t value) {
	cpu->a[7] -= 4;
	write32(cpu, cpu->a[7], value);
}

static void push16(struct karashi_m68k *cpu, uint16_t value) {
	cpu->a[7] -= 2;
	write16(cpu, cpu->a[7], value);
}

static uint32_t pop32(struct karashi_m68k *cpu) {
	uint32_t value = read32(cpu, cpu->a[7]);
	cpu->a[7] += 4;
	return value;
}

static uint16_t pop16(struct karashi_m68k *cpu) {
	uint16_t value = read16(cpu, cpu->a[7]);
	cpu->a[7] += 2;
	return value;
}

static void set_status(struct karashi_m68k *cpu, uint16_t value) {
	bool old_supervisor = (cpu->sr & SR_SUPERVISOR) != 0;
	bool new_supervisor = (value & SR_SUPERVISOR) != 0;

	if (old_supervisor && !new_supervisor) {
		cpu->ssp = cpu->a[7];
		cpu->a[7] = cpu->usp;
	} else if (!old_supervisor && new_supervisor) {
		cpu->usp = cpu->a[7];
		cpu->a[7] = cpu->ssp;
	}
	cpu->sr = value & SR_IMPLEMENTED;
}

static unsigned take_exception(struct karashi_m68k *cpu, unsigned vector, unsigned cycles) {
	uint16_t old_status = cpu->sr;

	set_status(cpu, (uint16_t) ((old_status | SR_SUPERVISOR) & ~SR_TRACE));
	push32(cpu, cpu->pc);
	push16(cpu, old_status);
	cpu->pc = read32(cpu, vector * 4) & ADDRESS_MASK;
	cpu->stopped = false;
	return cycles;
}

static unsigned take_interrupt(struct karashi_m68k *cpu, unsigned level) {
	uint16_t old_status = cpu->sr;

	set_status(cpu, (uint16_t) ((old_status | SR_SUPERVISOR) & ~SR_TRACE));
	cpu->sr = (uint16_t) ((cpu->sr & ~0x0700) | (level << 8));
	push32(cpu, cpu->pc);
	push16(cpu, old_status);
	if (cpu->bus.acknowledge) cpu->bus.acknowledge(cpu->bus.context, level);
	else cpu->irq_level = 0;
	cpu->pc = read32(cpu, (24 + level) * 4) & ADDRESS_MASK;
	cpu->stopped = false;
	return 44;
}

static unsigned take_address_error(struct karashi_m68k *cpu) {
	uint16_t old_status = cpu->error_status;
	uint32_t address = cpu->error_address;
	uint16_t function = (uint16_t) ((old_status & SR_SUPERVISOR ? 4 : 0) | (cpu->error_instruction ? 2 : 1));
	uint16_t access = (uint16_t) ((cpu->error_opcode & 0xffe0) | (cpu->error_write ? 0 : 0x10) | function);

	cpu->address_error = false;
	cpu->address_error_count++;
	set_status(cpu, (uint16_t) ((old_status | SR_SUPERVISOR) & ~SR_TRACE));
	push32(cpu, cpu->error_pc);
	push16(cpu, old_status);
	push16(cpu, cpu->error_opcode);
	push32(cpu, address);
	push16(cpu, access);
	cpu->pc = read32(cpu, 3 * 4) & ADDRESS_MASK;
	if (cpu->address_error || (cpu->pc & 1)) cpu->fault = KARASHI_M68K_FAULT_ADDRESS;
	cpu->address_error = false;
	cpu->prefetch_count = 0;
	cpu->stopped = false;
	return 50;
}

static unsigned illegal(struct karashi_m68k *cpu) {
	unsigned top = cpu->opcode >> 12;
	unsigned cycles = top == 15 && cpu->bus.service ? cpu->bus.service(cpu->bus.context, cpu->opcode) : 0;

	if (cycles) return cycles;
	if (!cpu->illegal_count) {
		cpu->first_illegal_pc = cpu->instruction_pc;
		cpu->first_illegal_opcode = cpu->opcode;
	}
	cpu->illegal_count++;
	cpu->pc = cpu->instruction_pc;
	return take_exception(cpu, top == 10 ? 10 : top == 15 ? 11 : 4, 34);
}

static unsigned illegal_line(struct karashi_m68k *cpu, uint16_t opcode) {
	(void) opcode;
	return illegal(cpu);
}

static unsigned privilege(struct karashi_m68k *cpu) {
	cpu->pc = cpu->instruction_pc;
	return take_exception(cpu, 8, 34);
}

INLINE bool condition(const struct karashi_m68k *cpu, unsigned code) {
	static const uint16_t met[16] = {
		0xffff, 0x0000, 0x0505, 0xfafa, 0x5555, 0xaaaa, 0x0f0f, 0xf0f0,
		0x3333, 0xcccc, 0x00ff, 0xff00, 0xcc33, 0x33cc, 0x0c03, 0xf3fc
	};

	return met[code & 15] >> (cpu->sr & 15) & 1;
}

static unsigned execute_bit(struct karashi_m68k *cpu, uint16_t opcode, uint32_t bit, bool immediate) {
	unsigned operation = (opcode >> 6) & 3;
	unsigned mode = (opcode >> 3) & 7;
	unsigned size = mode == 0 ? 4 : 1;
	unsigned valid = operation ? VALID_DATA_ALTERABLE : immediate ? 0x7fd : VALID_DATA;
	struct effective_address ea;
	uint32_t value;
	uint32_t mask;
	unsigned cycles;

	cpu->extra = 0;
	if (!resolve_ea(cpu, mode, opcode & 7, 1, valid, &ea)) return illegal(cpu);
	bit &= size == 4 ? 31 : 7;
	mask = UINT32_C(1) << bit;
	value = ea_read(cpu, &ea, size);
	if (cpu->address_error) return 0;
	if (value & mask) cpu->sr &= (uint16_t) ~FLAG_Z;
	else cpu->sr |= FLAG_Z;
	if (operation == 0) cycles = mode == 0 || ea.kind == EA_IMMEDIATE ? 6 + cpu->extra : 4 + cpu->extra;
	else {
		if (operation == 1) value ^= mask;
		else if (operation == 2) value &= ~mask;
		else value |= mask;
		ea_write(cpu, &ea, size, value);
		if (mode) cycles = 8 + cpu->extra;
		else cycles = (operation == 2 ? 8 : 6) + (bit > 15 ? 2 : 0);
	}
	return cycles + (immediate ? 4 : 0);
}

static unsigned execute_movep(struct karashi_m68k *cpu, uint16_t opcode) {
	unsigned data = (opcode >> 9) & 7;
	unsigned size = opcode & 0x0040 ? 4 : 2;
	uint32_t address = cpu->a[opcode & 7] + (uint32_t) (int32_t) (int16_t) fetch16(cpu);
	uint32_t value = 0;
	unsigned index;

	if (opcode & 0x0080) {
		for (index = 0; index < size; index++) {
			write8(cpu, address + index * 2, (uint8_t) (cpu->d[data] >> ((size - 1 - index) * 8)));
		}
	} else {
		for (index = 0; index < size; index++) value = value << 8 | read8(cpu, address + index * 2);
		if (size == 2) cpu->d[data] = (cpu->d[data] & 0xffff0000) | value;
		else cpu->d[data] = value;
	}
	return size == 2 ? 16 : 24;
}

INLINE unsigned immediate_value(struct karashi_m68k *cpu, uint16_t opcode, unsigned size, unsigned index) {
	unsigned mode = index < 7 ? index : 7;
	unsigned reg = opcode & 7;
	unsigned operation = (opcode >> 9) & 7;
	struct effective_address ea;
	uint32_t source;
	uint32_t value;
	unsigned extra = index < 12 ? ea_time(index, size) : 0;
	uint32_t result;

	if (index > 11 || !(VALID_DATA_ALTERABLE >> index & 1)) return illegal(cpu);
	source = size == 4 ? fetch32(cpu) : fetch16(cpu) & size_mask(size);
	if (!resolve(cpu, index, reg, size, VALID_DATA_ALTERABLE, &ea)) return 0;
	value = take(cpu, &ea, size);
	if (UNLIKELY(cpu->address_error)) return 0;
	switch (operation) {
		case 0: result = value | source; set_logic_flags(cpu, result, size); break;
		case 1: result = value & source; set_logic_flags(cpu, result, size); break;
		case 2: result = subtract_value(cpu, value, source, 0, size, false, true); break;
		case 3: result = add_value(cpu, value, source, 0, size, false); break;
		case 5: result = value ^ source; set_logic_flags(cpu, result, size); break;
		default:
			(void) subtract_value(cpu, value, source, 0, size, false, false);
			if (mode == 0) return size == 4 ? 14 : 8;
			return (size == 4 ? 12 : 8) + extra;
	}
	put(cpu, &ea, size, result);
	if (mode == 0) return size == 4 ? 16 : 8;
	return (size == 4 ? 20 : 12) + extra;
}

static unsigned execute_group0(struct karashi_m68k *cpu, uint16_t opcode) {
	unsigned mode = (opcode >> 3) & 7;
	unsigned reg = opcode & 7;
	unsigned operation = (opcode >> 9) & 7;
	unsigned size_code = (opcode >> 6) & 3;
	uint32_t value;
	uint32_t result;

	if (opcode & 0x0100) {
		if (mode == 1) return execute_movep(cpu, opcode);
		return execute_bit(cpu, opcode, cpu->d[operation], false);
	}
	if (operation == 4) return execute_bit(cpu, opcode, fetch16(cpu), true);
	if (operation == 7) return illegal(cpu);
	if ((opcode & 0x3f) == 0x3c && (operation == 0 || operation == 1 || operation == 5)) {
		uint16_t mask;
		if (size_code > 1) return illegal(cpu);
		if (size_code == 1 && !(cpu->sr & SR_SUPERVISOR)) return privilege(cpu);
		mask = size_code ? 0xffff : 0x001f;
		value = fetch16(cpu) & mask;
		if (operation == 0) result = cpu->sr | value;
		else if (operation == 1) result = cpu->sr & (value | (uint16_t) ~mask);
		else result = cpu->sr ^ value;
		set_status(cpu, (uint16_t) result);
		return 20;
	}
	if (size_code == 3) return illegal(cpu);
	return immediate_value(cpu, opcode, 1u << size_code, ea_index(mode, reg));
}

INLINE unsigned move_value(
	struct karashi_m68k *cpu, uint16_t opcode, unsigned size, unsigned source_index, unsigned destination_index
) {
	unsigned destination_mode = destination_index < 7 ? destination_index : 7;
	unsigned destination_reg = (opcode >> 9) & 7;
	unsigned valid = size == 1 ? VALID_DATA_ALTERABLE : VALID_ALTERABLE;
	struct effective_address source;
	struct effective_address destination;
	uint32_t value;
	unsigned extra;

	if (destination_index > 11 || !(valid >> destination_index & 1)
	    || !resolve(cpu, source_index, opcode & 7, size, size == 1 ? VALID_DATA : VALID_ALL, &source)) {
		return illegal(cpu);
	}
	extra = ea_time(source_index, size);
	value = take(cpu, &source, size);
	if (UNLIKELY(cpu->address_error)) return 4 + extra;
	if (!resolve(cpu, destination_index, destination_reg, size, VALID_ALTERABLE, &destination)) return 4 + extra;
	extra += ea_time(destination_index, size);
	if (destination_mode != 1
	    && (size != 4 || destination_mode == 0 || destination_mode == 4
	        || (destination_mode == 7 && !(source.kind == EA_MEMORY && source.index == 3 && destination.index == 8))
	        || (source.kind == EA_MEMORY && destination_mode != 2 && destination_mode != 3
	            && !(source.index == 3 && destination.index == 8)))) {
		set_logic_flags(cpu, value, size);
	} else if (size == 4 && source.kind == EA_MEMORY
	           && (destination_mode == 2 || destination_mode == 3 || (source.index == 3 && destination.index == 8))) {
		uint16_t low = (uint16_t) value;
		cpu->sr &= (uint16_t) ~(FLAG_N | FLAG_Z | FLAG_V | FLAG_C);
		if (!low) cpu->sr |= FLAG_Z;
		if (low & 0x8000) cpu->sr |= FLAG_N;
	} else if (size == 4 && source.kind != EA_MEMORY && (destination_mode == 5 || destination_mode == 6)) {
		cpu->sr &= (uint16_t) ~(FLAG_N | FLAG_Z);
		if (!value) cpu->sr |= FLAG_Z;
		if (value & 0x80000000) cpu->sr |= FLAG_N;
	}
	put(cpu, &destination, size, value);
	if (UNLIKELY(cpu->address_error)) {
		if (source.kind < EA_MEMORY && destination.index == 8) cpu->error_pc = cpu->pc;
	} else if (destination_mode != 1 && size == 4 && destination_mode != 0 && destination_mode != 4 && destination_mode != 7) {
		set_logic_flags(cpu, value, size);
	}
	return 4 + extra - (destination_mode == 4 ? 2 : 0);
}

static unsigned execute_move(struct karashi_m68k *cpu, uint16_t opcode) {
	unsigned top = opcode >> 12;

	return move_value(
		cpu, opcode, top == 1 ? 1 : top == 2 ? 4 : 2, ea_index((opcode >> 3) & 7, opcode & 7),
		ea_index((opcode >> 6) & 7, (opcode >> 9) & 7)
	);
}

static uint32_t control_address(struct karashi_m68k *cpu, unsigned mode, unsigned reg) {
	if (mode == 3 || mode == 4) return cpu->a[reg];
	return memory_address(cpu, ea_index(mode, reg), reg, 4);
}

static unsigned execute_movem(struct karashi_m68k *cpu, uint16_t opcode) {
	static const uint8_t load_time[11] = {0, 0, 12, 12, 0, 16, 18, 16, 20, 16, 18};
	static const uint8_t store_time[9] = {0, 0, 8, 0, 8, 12, 14, 12, 16};
	bool load = (opcode & 0x0400) != 0;
	unsigned size = opcode & 0x0040 ? 4 : 2;
	unsigned mode = (opcode >> 3) & 7;
	unsigned reg = opcode & 7;
	unsigned index = ea_index(mode, reg);
	uint16_t mask;
	uint32_t address;
	unsigned bit;
	unsigned count = 0;

	if (!ea_valid(mode, reg, load ? VALID_MOVEM_LOAD : VALID_MOVEM_STORE)) return illegal(cpu);
	mask = fetch16(cpu);
	address = control_address(cpu, mode, reg);
	if (!load && mode == 4) {
		for (bit = 0; bit < 16; bit++) {
			unsigned source = 15 - bit;
			if (!(mask >> bit & 1)) continue;
			address -= size;
			if (size == 4) {
				uint32_t value = source < 8 ? cpu->d[source] : cpu->a[source - 8];
				write16(cpu, address + 2, (uint16_t) value);
				if (!cpu->address_error) write16(cpu, address, (uint16_t) (value >> 16));
			} else {
				write16(cpu, address, (uint16_t) (source < 8 ? cpu->d[source] : cpu->a[source - 8]));
			}
			if (cpu->address_error) {
				cpu->error_pc = cpu->pc + 2;
				return 0;
			}
			count++;
		}
		cpu->a[reg] = address;
		return store_time[index] + count * size * 2;
	}
	for (bit = 0; bit < 16; bit++) {
		if (!(mask >> bit & 1)) continue;
		if (load) {
			uint32_t value = size == 2 ? (uint32_t) (int32_t) (int16_t) read16(cpu, address) : read32(cpu, address);
			if (cpu->address_error) {
				if (mode == 7 && (reg == 2 || reg == 3)) cpu->error_instruction = true;
				cpu->error_pc = cpu->pc + 2;
				return 0;
			}
			if (bit < 8) cpu->d[bit] = value;
			else cpu->a[bit - 8] = value;
		} else {
			write_sized(cpu, address, size, bit < 8 ? cpu->d[bit] : cpu->a[bit - 8]);
			if (cpu->address_error) {
				cpu->error_pc = cpu->pc + 2;
				return 0;
			}
		}
		address += size;
		count++;
	}
	if (load && mode == 3) cpu->a[reg] = address;
	return (load ? load_time[index] : store_time[index]) + count * size * 2;
}

static unsigned execute_system(struct karashi_m68k *cpu, uint16_t opcode) {
	unsigned reg = opcode & 7;
	uint16_t status;
	uint32_t value;

	if ((opcode & 0xfff0) == 0x4e40) return take_exception(cpu, 32 + (opcode & 15), 34);
	if ((opcode & 0xfff8) == 0x4e50) {
		int16_t displacement = (int16_t) fetch16(cpu);
		value = cpu->a[reg];
		cpu->a[7] -= 4;
		write32(cpu, cpu->a[7], value);
		cpu->a[reg] = cpu->a[7];
		cpu->a[7] += (uint32_t) (int32_t) displacement;
		return 16;
	}
	if ((opcode & 0xfff8) == 0x4e58) {
		uint32_t address = cpu->a[reg];
		value = read32(cpu, address);
		if (cpu->address_error) {
			cpu->error_pc = cpu->instruction_pc + 4;
			return 12;
		}
		cpu->a[7] = address + 4;
		cpu->a[reg] = value;
		return 12;
	}
	if ((opcode & 0xfff0) == 0x4e60) {
		if (!(cpu->sr & SR_SUPERVISOR)) return privilege(cpu);
		if (opcode & 8) cpu->a[reg] = cpu->usp;
		else cpu->usp = cpu->a[reg];
		return 4;
	}
	switch (opcode) {
		case 0x4e70:
			if (!(cpu->sr & SR_SUPERVISOR)) return privilege(cpu);
			return 132;
		case 0x4e71: return 4;
		case 0x4e72:
			if (!(cpu->sr & SR_SUPERVISOR)) return privilege(cpu);
			status = fetch16(cpu);
			set_status(cpu, status);
			cpu->prefetch[0] = opcode;
			cpu->prefetch[1] = status;
			cpu->prefetch_address = cpu->instruction_pc;
			cpu->prefetch_count = 2;
			cpu->stopped = true;
			return 4;
		case 0x4e73:
			if (!(cpu->sr & SR_SUPERVISOR)) return privilege(cpu);
			status = pop16(cpu);
			value = pop32(cpu);
			set_status(cpu, status);
			if (!cpu->address_error && (value & 1)) address_fault(cpu, value, false, true);
			cpu->pc = value & ADDRESS_MASK;
			return 20;
		case 0x4e75:
			value = pop32(cpu);
			if (!cpu->address_error && (value & 1)) address_fault(cpu, value, false, true);
			cpu->pc = value & ADDRESS_MASK;
			return 16;
		case 0x4e76:
			if (!(cpu->sr & FLAG_V)) return 4;
			return take_exception(cpu, 7, 34);
		case 0x4e77:
			status = pop16(cpu);
			cpu->sr = (uint16_t) ((cpu->sr & 0xff00) | (status & 0x1f));
			value = pop32(cpu);
			if (!cpu->address_error && (value & 1)) address_fault(cpu, value, false, true);
			cpu->pc = value & ADDRESS_MASK;
			return 20;
		default: return illegal(cpu);
	}
}

static unsigned execute_group4(struct karashi_m68k *cpu, uint16_t opcode) {
	static const uint8_t lea_time[11] = {0, 0, 4, 0, 0, 8, 12, 8, 12, 8, 12};
	static const uint8_t pea_time[11] = {0, 0, 12, 0, 0, 16, 20, 16, 20, 16, 20};
	static const uint8_t jmp_time[11] = {0, 0, 8, 0, 0, 10, 14, 10, 12, 10, 14};
	static const uint8_t jsr_time[11] = {0, 0, 16, 0, 0, 18, 22, 18, 20, 18, 22};
	unsigned mode = (opcode >> 3) & 7;
	unsigned reg = opcode & 7;
	unsigned index = ea_index(mode, reg);
	unsigned size_code = (opcode >> 6) & 3;
	unsigned size = 1u << size_code;
	struct effective_address ea = {0};
	uint32_t address;
	uint32_t value;

	cpu->extra = 0;
	if (opcode & 0x0100) {
		if ((opcode & 0x01c0) == 0x01c0) {
			if (!ea_valid(mode, reg, VALID_CONTROL)) return illegal(cpu);
			cpu->a[(opcode >> 9) & 7] = control_address(cpu, mode, reg);
			return lea_time[index];
		}
		if ((opcode & 0x01c0) == 0x0180) {
			int16_t bound;
			int16_t data;
			if (!resolve_ea(cpu, mode, reg, 2, VALID_DATA, &ea)) return illegal(cpu);
			bound = (int16_t) ea_read(cpu, &ea, 2);
			if (cpu->address_error) return 0;
			data = (int16_t) cpu->d[(opcode >> 9) & 7];
			cpu->sr &= (uint16_t) ~(FLAG_N | FLAG_Z | FLAG_V | FLAG_C);
			if (data < 0) {
				int16_t difference = (int16_t) ((uint16_t) data - (uint16_t) bound);

				cpu->sr |= FLAG_N;
				return take_exception(cpu, 6, (difference > 0 ? 38 : 40) + cpu->extra);
			}
			if (data > bound) return take_exception(cpu, 6, 38 + cpu->extra);
			return 10 + cpu->extra;
		}
		return illegal(cpu);
	}
	switch ((opcode >> 9) & 7) {
		case 0:
			if (size_code == 3) {
				if (!resolve_ea(cpu, mode, reg, 2, VALID_DATA_ALTERABLE, &ea)) return illegal(cpu);
				if (ea.kind == EA_MEMORY) (void) ea_read(cpu, &ea, 2);
				if (cpu->address_error) return 0;
				ea_write(cpu, &ea, 2, cpu->sr);
				return mode == 0 ? 6 : 8 + cpu->extra;
			}
			if (!resolve_ea(cpu, mode, reg, size, VALID_DATA_ALTERABLE, &ea)) return illegal(cpu);
			value = ea_read(cpu, &ea, size);
			if (cpu->address_error) return 0;
			value = subtract_value(cpu, 0, value, cpu->sr & FLAG_X ? 1 : 0, size, true, true);
			ea_write(cpu, &ea, size, value);
			break;
		case 1:
			if (size_code == 3 || !resolve_ea(cpu, mode, reg, size, VALID_DATA_ALTERABLE, &ea)) return illegal(cpu);
			if (ea.kind == EA_MEMORY) (void) ea_read(cpu, &ea, size);
			if (cpu->address_error) return 0;
			set_logic_flags(cpu, 0, size);
			ea_write(cpu, &ea, size, 0);
			break;
		case 2:
			if (size_code == 3) {
				if (!resolve_ea(cpu, mode, reg, 2, VALID_DATA, &ea)) return illegal(cpu);
				value = ea_read(cpu, &ea, 2);
				if (cpu->address_error) return 0;
				cpu->sr = (uint16_t) ((cpu->sr & 0xff00) | (value & 0x1f));
				return 12 + cpu->extra;
			}
			if (!resolve_ea(cpu, mode, reg, size, VALID_DATA_ALTERABLE, &ea)) return illegal(cpu);
			value = ea_read(cpu, &ea, size);
			if (cpu->address_error) return 0;
			value = subtract_value(cpu, 0, value, 0, size, false, true);
			ea_write(cpu, &ea, size, value);
			break;
		case 3:
			if (size_code == 3) {
				if (!ea_valid(mode, reg, VALID_DATA)) return illegal(cpu);
				if (!(cpu->sr & SR_SUPERVISOR)) return privilege(cpu);
				resolve_ea(cpu, mode, reg, 2, VALID_DATA, &ea);
				value = ea_read(cpu, &ea, 2);
				if (cpu->address_error) return 0;
				set_status(cpu, (uint16_t) value);
				return 12 + cpu->extra;
			}
			if (!resolve_ea(cpu, mode, reg, size, VALID_DATA_ALTERABLE, &ea)) return illegal(cpu);
			value = ea_read(cpu, &ea, size);
			if (cpu->address_error) return 0;
			value = ~value & size_mask(size);
			set_logic_flags(cpu, value, size);
			ea_write(cpu, &ea, size, value);
			break;
		case 4:
			if (size_code == 0) {
				if (!resolve_ea(cpu, mode, reg, 1, VALID_DATA_ALTERABLE, &ea)) return illegal(cpu);
				value = ea_read(cpu, &ea, 1);
				if (cpu->address_error) return 0;
				ea_write(cpu, &ea, 1, bcd_subtract(cpu, 0, value));
				return mode == 0 ? 6 : 8 + cpu->extra;
			}
			if (mode == 0) {
				if (size_code == 1) {
					cpu->d[reg] = cpu->d[reg] << 16 | cpu->d[reg] >> 16;
					set_logic_flags(cpu, cpu->d[reg], 4);
				} else if (size_code == 2) {
					cpu->d[reg] = (cpu->d[reg] & 0xffff0000) | (uint16_t) (int16_t) (int8_t) cpu->d[reg];
					set_logic_flags(cpu, cpu->d[reg], 2);
				} else {
					cpu->d[reg] = (uint32_t) (int32_t) (int16_t) cpu->d[reg];
					set_logic_flags(cpu, cpu->d[reg], 4);
				}
				return 4;
			}
			if (size_code == 1) {
				if (!ea_valid(mode, reg, VALID_CONTROL)) return illegal(cpu);
				address = control_address(cpu, mode, reg);
				push32(cpu, address);
				return pea_time[index];
			}
			return execute_movem(cpu, opcode);
		case 5:
			if (size_code == 3) {
				if (!resolve_ea(cpu, mode, reg, 1, VALID_DATA_ALTERABLE, &ea)) return illegal(cpu);
				value = ea_read(cpu, &ea, 1);
				if (cpu->address_error) return 0;
				set_logic_flags(cpu, value, 1);
				if (ea.kind == EA_DATA || !cpu->bus.tas_read_only) ea_write(cpu, &ea, 1, value | 0x80);
				return mode == 0 ? 4 : 10 + cpu->extra;
			}
			if (!resolve_ea(cpu, mode, reg, size, VALID_DATA_ALTERABLE, &ea)) return illegal(cpu);
			value = ea_read(cpu, &ea, size);
			if (cpu->address_error) return 0;
			set_logic_flags(cpu, value, size);
			return 4 + cpu->extra;
		case 6:
			if (size_code < 2) return illegal(cpu);
			return execute_movem(cpu, opcode);
		default:
			if (size_code == 0) return illegal(cpu);
			if (size_code == 1) return execute_system(cpu, opcode);
			if (!ea_valid(mode, reg, VALID_CONTROL)) return illegal(cpu);
			address = control_address(cpu, mode, reg);
			if (size_code == 2) {
				if (address & 1) {
					address_fault(cpu, address, false, true);
					cpu->error_pc = cpu->pc;
					return jsr_time[index];
				}
				push32(cpu, cpu->pc);
				cpu->pc = address & ADDRESS_MASK;
				return jsr_time[index];
			}
			if (address & 1) address_fault(cpu, address, false, true);
			cpu->pc = address & ADDRESS_MASK;
			return jmp_time[index];
	}
	if (mode == 0) return size == 4 ? 6 : 4;
	return (size == 4 ? 12 : 8) + cpu->extra;
}

INLINE unsigned quick_value(struct karashi_m68k *cpu, uint16_t opcode, unsigned size, unsigned index) {
	unsigned mode = index < 7 ? index : 7;
	unsigned reg = opcode & 7;
	unsigned quick = (((opcode >> 9) - 1) & 7) + 1;
	struct effective_address ea;
	uint32_t value;
	unsigned extra = index < 12 ? ea_time(index, size) : 0;

	if ((mode == 1 && size == 1) || !resolve(cpu, index, reg, size, VALID_ALTERABLE, &ea)) return illegal(cpu);
	if (mode == 1) {
		cpu->a[reg] = opcode & 0x0100 ? cpu->a[reg] - quick : cpu->a[reg] + quick;
		return 8;
	}
	value = take(cpu, &ea, size);
	if (UNLIKELY(cpu->address_error)) return 0;
	value = opcode & 0x0100 ? subtract_value(cpu, value, quick, 0, size, false, true)
	                        : add_value(cpu, value, quick, 0, size, false);
	put(cpu, &ea, size, value);
	if (mode == 0) return size == 4 ? 8 : 4;
	return (size == 4 ? 12 : 8) + extra;
}

static unsigned execute_group5(struct karashi_m68k *cpu, uint16_t opcode) {
	unsigned mode = (opcode >> 3) & 7;
	unsigned reg = opcode & 7;
	unsigned size_code = (opcode >> 6) & 3;
	struct effective_address ea;

	cpu->extra = 0;
	if (size_code == 3) {
		bool met = condition(cpu, (opcode >> 8) & 15);
		if (mode == 1) {
			uint32_t base = cpu->pc;
			int16_t displacement = (int16_t) fetch16(cpu);
			uint16_t counter;
			if (met) return 12;
			counter = (uint16_t) (cpu->d[reg] - 1);
			if (counter == 0xffff) {
				cpu->d[reg] = (cpu->d[reg] & 0xffff0000) | counter;
				return 14;
			}
			cpu->pc = (base + (uint32_t) (int32_t) displacement) & ADDRESS_MASK;
			if (cpu->pc & 1) {
				address_fault(cpu, cpu->pc, false, true);
				cpu->error_pc = cpu->instruction_pc + 4;
				return 10;
			}
			cpu->d[reg] = (cpu->d[reg] & 0xffff0000) | counter;
			return 10;
		}
		if (!resolve_ea(cpu, mode, reg, 1, VALID_DATA_ALTERABLE, &ea)) return illegal(cpu);
		if (ea.kind == EA_MEMORY) (void) read8(cpu, ea.address);
		ea_write(cpu, &ea, 1, met ? 0xff : 0);
		return mode == 0 ? (met ? 6 : 4) : 8 + cpu->extra;
	}
	return quick_value(cpu, opcode, 1u << size_code, ea_index(mode, reg));
}

static unsigned execute_branch(struct karashi_m68k *cpu, uint16_t opcode) {
	unsigned code = (opcode >> 8) & 15;
	uint32_t base = cpu->pc;
	bool word = (opcode & 0xff) == 0;
	int32_t displacement = word ? (int16_t) fetch16(cpu) : (int8_t) opcode;

	if (code == 1) {
		push32(cpu, cpu->pc);
		cpu->pc = (base + (uint32_t) displacement) & ADDRESS_MASK;
		if (!cpu->address_error && (cpu->pc & 1)) {
			address_fault(cpu, cpu->pc, false, true);
			cpu->error_pc = cpu->pc;
		}
		return 18;
	}
	if (!condition(cpu, code)) return word ? 12 : 8;
	cpu->pc = (base + (uint32_t) displacement) & ADDRESS_MASK;
	return 10;
}

INLINE unsigned source_time(unsigned index, unsigned size, unsigned extra) {
	if (size != 4) return 4 + extra;
	return (index < 2 || index == 11 ? 8 : 6) + extra;
}

INLINE unsigned arithmetic(
	struct karashi_m68k *cpu, uint16_t opcode, unsigned top, unsigned opmode, unsigned index
) {
	unsigned reg = (opcode >> 9) & 7;
	unsigned mode = index < 7 ? index : 7;
	unsigned source_reg = opcode & 7;
	unsigned size = opmode == 3 ? 2 : opmode == 7 ? 4 : 1u << (opmode & 3);
	bool subtract = top == 9 || top == 11;
	struct effective_address ea;
	uint32_t source;
	uint32_t value;
	unsigned extra = index < 12 ? ea_time(index, size) : 0;

	if ((opmode & 3) == 3) {
		if (!resolve(cpu, index, source_reg, size, VALID_ALL, &ea)) return illegal(cpu);
		source = take(cpu, &ea, size);
		if (UNLIKELY(cpu->address_error)) return 0;
		if (size == 2) source = (uint32_t) (int32_t) (int16_t) source;
		if (top == 11) {
			(void) subtract_value(cpu, cpu->a[reg], source, 0, 4, false, false);
			return 6 + extra;
		}
		cpu->a[reg] = subtract ? cpu->a[reg] - source : cpu->a[reg] + source;
		if (size == 2) return 8 + extra;
		return source_time(index, 4, extra);
	}
	if (opmode < 3) {
		if (!resolve(cpu, index, source_reg, size, size == 1 ? VALID_DATA : VALID_ALL, &ea)) return illegal(cpu);
		source = take(cpu, &ea, size);
		if (UNLIKELY(cpu->address_error)) return 0;
		if (top == 11) {
			(void) subtract_value(cpu, cpu->d[reg], source, 0, size, false, false);
			return (size == 4 ? 6 : 4) + extra;
		}
		value = subtract ? subtract_value(cpu, cpu->d[reg], source, 0, size, false, true)
		                 : add_value(cpu, cpu->d[reg], source, 0, size, false);
		cpu->d[reg] = (cpu->d[reg] & ~size_mask(size)) | value;
		return source_time(index, size, extra);
	}
	if (top == 11) {
		if (mode == 1) {
			if (size == 4) {
				source = (uint32_t) read16(cpu, cpu->a[source_reg]) << 16;
				cpu->a[source_reg] += 2;
				if (!cpu->address_error) {
					source |= read16(cpu, cpu->a[source_reg]);
					cpu->a[source_reg] += 2;
				}
			} else {
				source = read_sized(cpu, cpu->a[source_reg], size);
				cpu->a[source_reg] += increment_for(source_reg, size);
			}
			if (cpu->address_error) {
				cpu->error_pc = cpu->instruction_pc + 4;
				return 0;
			}
			if (size == 4) {
				value = (uint32_t) read16(cpu, cpu->a[reg]) << 16;
				if (!cpu->address_error) {
					cpu->a[reg] += 2;
					value |= read16(cpu, cpu->a[reg]);
					if (!cpu->address_error) cpu->a[reg] += 2;
				}
			} else {
				value = read_sized(cpu, cpu->a[reg], size);
				if (!cpu->address_error) cpu->a[reg] += increment_for(reg, size);
			}
			if (cpu->address_error) {
				cpu->error_pc = cpu->instruction_pc + 4;
				return 0;
			}
			(void) subtract_value(cpu, value, source, 0, size, false, false);
			return size == 4 ? 20 : 12;
		}
		if (!resolve(cpu, index, source_reg, size, VALID_DATA_ALTERABLE, &ea)) return illegal(cpu);
		value = take(cpu, &ea, size);
		if (UNLIKELY(cpu->address_error)) return 0;
		value ^= cpu->d[reg] & size_mask(size);
		set_logic_flags(cpu, value, size);
		put(cpu, &ea, size, value);
		if (mode == 0) return size == 4 ? 8 : 4;
		return (size == 4 ? 12 : 8) + extra;
	}
	if (mode < 2) {
		unsigned extend = cpu->sr & FLAG_X ? 1 : 0;
		if (mode == 0) {
			value = subtract ? subtract_value(cpu, cpu->d[reg], cpu->d[source_reg], extend, size, true, true)
			                 : add_value(cpu, cpu->d[reg], cpu->d[source_reg], extend, size, true);
			cpu->d[reg] = (cpu->d[reg] & ~size_mask(size)) | value;
			return size == 4 ? 8 : 4;
		}
		if (size == 4) {
			uint32_t address = cpu->a[source_reg];
			uint32_t low = read16(cpu, address - 2);
			if (cpu->address_error) {
				cpu->error_pc = cpu->instruction_pc + 4;
				return 0;
			}
			source = (uint32_t) read16(cpu, address - 4) << 16 | low;
			cpu->a[source_reg] = address - 4;
		} else {
			cpu->a[source_reg] -= increment_for(source_reg, size);
			source = read_sized(cpu, cpu->a[source_reg], size);
		}
		if (cpu->address_error) {
			cpu->error_pc = cpu->instruction_pc + 4;
			return 0;
		}
		if (size == 4) {
			uint32_t address = cpu->a[reg];
			uint32_t low = read16(cpu, address - 2);
			if (cpu->address_error) {
				cpu->error_pc = cpu->instruction_pc + 4;
				return 0;
			}
			value = (uint32_t) read16(cpu, address - 4) << 16 | low;
			cpu->a[reg] = address - 4;
		} else {
			cpu->a[reg] -= increment_for(reg, size);
			value = read_sized(cpu, cpu->a[reg], size);
		}
		if (cpu->address_error) {
			cpu->error_pc = cpu->instruction_pc + 4;
			return 0;
		}
		value = subtract ? subtract_value(cpu, value, source, extend, size, true, true)
		                 : add_value(cpu, value, source, extend, size, true);
		write_sized(cpu, cpu->a[reg], size, value);
		return size == 4 ? 30 : 18;
	}
	if (!resolve(cpu, index, source_reg, size, VALID_MEMORY_ALTERABLE, &ea)) return illegal(cpu);
	value = take(cpu, &ea, size);
	if (UNLIKELY(cpu->address_error)) return 0;
	value = subtract ? subtract_value(cpu, value, cpu->d[reg], 0, size, false, true)
	                 : add_value(cpu, value, cpu->d[reg], 0, size, false);
	put(cpu, &ea, size, value);
	return (size == 4 ? 12 : 8) + extra;
}

static unsigned execute_arithmetic(struct karashi_m68k *cpu, uint16_t opcode) {
	return arithmetic(cpu, opcode, opcode >> 12, (opcode >> 6) & 7, ea_index((opcode >> 3) & 7, opcode & 7));
}

static unsigned divide_unsigned_time(uint32_t dividend, uint32_t divisor) {
	uint32_t aligned = divisor << 16;
	unsigned cycles = 76;
	unsigned index;

	for (index = 0; index < 15; index++) {
		bool carry = (dividend & 0x80000000) != 0;
		dividend <<= 1;
		if (carry) dividend -= aligned;
		else if (dividend >= aligned) {
			dividend -= aligned;
			cycles += 2;
		} else cycles += 4;
	}
	return cycles;
}

static unsigned divide_signed_time(int32_t dividend, int16_t divisor) {
	uint32_t magnitude = dividend < 0 ? 0u - (uint32_t) dividend : (uint32_t) dividend;
	uint32_t divisor_magnitude = divisor < 0 ? (uint32_t) -(int32_t) divisor : (uint32_t) divisor;
	unsigned cycles = dividend < 0 ? 14 : 12;
	uint32_t quotient;
	unsigned bit;

	if ((magnitude >> 16) >= divisor_magnitude) return cycles + 4;
	cycles += 110;
	if (divisor >= 0) cycles += dividend >= 0 ? -2 : 2;
	quotient = magnitude / divisor_magnitude;
	for (bit = 1; bit < 16; bit++) {
		if (!(quotient >> bit & 1)) cycles += 2;
	}
	return cycles;
}

static unsigned execute_divide(struct karashi_m68k *cpu, uint16_t opcode) {
	unsigned reg = (opcode >> 9) & 7;
	bool is_signed = (opcode & 0x0100) != 0;
	struct effective_address ea;
	uint32_t divisor;
	unsigned cycles;

	cpu->extra = 0;
	if (!resolve_ea(cpu, (opcode >> 3) & 7, opcode & 7, 2, VALID_DATA, &ea)) return illegal(cpu);
	divisor = ea_read(cpu, &ea, 2);
	if (cpu->address_error) return 0;
	if (!divisor) {
		cpu->sr &= (uint16_t) ~(FLAG_N | FLAG_Z | FLAG_V | FLAG_C);
		return take_exception(cpu, 5, 38 + cpu->extra);
	}
	cpu->sr &= (uint16_t) ~(FLAG_N | FLAG_Z | FLAG_V | FLAG_C);
	if (is_signed) {
		int32_t dividend = (int32_t) cpu->d[reg];
		int32_t signed_divisor = (int16_t) divisor;
		int32_t quotient;
		int32_t remainder;
		cycles = divide_signed_time(dividend, (int16_t) divisor);
		if (dividend == INT32_MIN && signed_divisor == -1) {
			cpu->sr |= FLAG_V | FLAG_N;
			return cycles + cpu->extra;
		}
		quotient = dividend / signed_divisor;
		remainder = dividend % signed_divisor;
		if (quotient < INT16_MIN || quotient > INT16_MAX) {
			cpu->sr |= FLAG_V | FLAG_N;
			return cycles + cpu->extra;
		}
		cpu->d[reg] = (uint32_t) ((uint16_t) remainder) << 16 | (uint16_t) quotient;
		if (!quotient) cpu->sr |= FLAG_Z;
		if (quotient < 0) cpu->sr |= FLAG_N;
	} else {
		uint32_t quotient = cpu->d[reg] / divisor;
		uint32_t remainder = cpu->d[reg] % divisor;
		if (quotient > UINT16_MAX) {
			cpu->sr |= FLAG_V | FLAG_N;
			return 10 + cpu->extra;
		}
		cycles = divide_unsigned_time(cpu->d[reg], divisor);
		cpu->d[reg] = remainder << 16 | quotient;
		if (!quotient) cpu->sr |= FLAG_Z;
		if (quotient & 0x8000) cpu->sr |= FLAG_N;
	}
	return cycles + cpu->extra;
}

static unsigned execute_multiply(struct karashi_m68k *cpu, uint16_t opcode) {
	unsigned reg = (opcode >> 9) & 7;
	struct effective_address ea;
	uint32_t source;
	uint32_t pattern;
	unsigned cycles = 38;

	cpu->extra = 0;
	if (!resolve_ea(cpu, (opcode >> 3) & 7, opcode & 7, 2, VALID_DATA, &ea)) return illegal(cpu);
	source = ea_read(cpu, &ea, 2);
	if (cpu->address_error) return 0;
	if (opcode & 0x0100) {
		cpu->d[reg] = (uint32_t) ((int32_t) (int16_t) cpu->d[reg] * (int32_t) (int16_t) source);
		pattern = (source ^ (source << 1)) & 0xffff;
	} else {
		cpu->d[reg] = (cpu->d[reg] & 0xffff) * source;
		pattern = source;
	}
	for (; pattern; pattern &= pattern - 1) cycles += 2;
	set_logic_flags(cpu, cpu->d[reg], 4);
	return cycles + cpu->extra;
}

INLINE unsigned logic(
	struct karashi_m68k *cpu, uint16_t opcode, bool and_operation, unsigned opmode, unsigned index
) {
	unsigned reg = (opcode >> 9) & 7;
	unsigned mode = index < 7 ? index : 7;
	unsigned other = opcode & 7;
	unsigned size = 1u << (opmode & 3);
	struct effective_address ea;
	uint32_t value;
	unsigned extra = index < 12 ? ea_time(index, size) : 0;

	if ((opmode & 3) == 3) return and_operation ? execute_multiply(cpu, opcode) : execute_divide(cpu, opcode);
	if (opmode == 4 && mode < 2) {
		if (mode == 0) {
			value = and_operation ? bcd_add(cpu, cpu->d[reg], cpu->d[other])
			                      : bcd_subtract(cpu, cpu->d[reg], cpu->d[other]);
			cpu->d[reg] = (cpu->d[reg] & 0xffffff00) | value;
			return 6;
		}
		cpu->a[other] -= increment_for(other, 1);
		value = read8(cpu, cpu->a[other]);
		cpu->a[reg] -= increment_for(reg, 1);
		value = and_operation ? bcd_add(cpu, read8(cpu, cpu->a[reg]), value)
		                      : bcd_subtract(cpu, read8(cpu, cpu->a[reg]), value);
		write8(cpu, cpu->a[reg], (uint8_t) value);
		return 18;
	}
	if (and_operation && (opmode == 5 || opmode == 6) && mode < 2) {
		if (opmode == 5 && mode == 0) {
			value = cpu->d[reg];
			cpu->d[reg] = cpu->d[other];
			cpu->d[other] = value;
		} else if (opmode == 5) {
			value = cpu->a[reg];
			cpu->a[reg] = cpu->a[other];
			cpu->a[other] = value;
		} else if (mode == 1) {
			value = cpu->d[reg];
			cpu->d[reg] = cpu->a[other];
			cpu->a[other] = value;
		} else return illegal(cpu);
		return 6;
	}
	if (opmode < 3) {
		if (!resolve(cpu, index, other, size, VALID_DATA, &ea)) return illegal(cpu);
		value = take(cpu, &ea, size);
		if (UNLIKELY(cpu->address_error)) return 0;
		value = and_operation ? cpu->d[reg] & (value | ~size_mask(size)) : cpu->d[reg] | value;
		cpu->d[reg] = value;
		set_logic_flags(cpu, value, size);
		return source_time(index, size, extra);
	}
	if (!resolve(cpu, index, other, size, VALID_MEMORY_ALTERABLE, &ea)) return illegal(cpu);
	value = take(cpu, &ea, size);
	if (UNLIKELY(cpu->address_error)) return 0;
	value = and_operation ? value & cpu->d[reg] : value | cpu->d[reg];
	set_logic_flags(cpu, value, size);
	put(cpu, &ea, size, value);
	return (size == 4 ? 12 : 8) + extra;
}

static unsigned execute_logic(struct karashi_m68k *cpu, uint16_t opcode) {
	return logic(cpu, opcode, opcode >> 12 == 12, (opcode >> 6) & 7, ea_index((opcode >> 3) & 7, opcode & 7));
}

static uint32_t rotate_extended(
	struct karashi_m68k *cpu, bool left, unsigned size, uint32_t value, unsigned count
) {
	uint32_t mask = size_mask(size);
	unsigned top = size_shift(size);
	uint32_t extend = cpu->sr & FLAG_X ? 1 : 0;

	value &= mask;
	while (count--) {
		uint32_t out = left ? value >> top : value & 1;
		value = left ? (value << 1 & mask) | extend : value >> 1 | extend << top;
		extend = out;
	}
	set_logic_flags(cpu, value, size);
	cpu->sr = (uint16_t) ((cpu->sr & ~FLAG_X) | extend * (FLAG_X | FLAG_C));
	return value;
}

static uint32_t shift_value(
	struct karashi_m68k *cpu, unsigned type, bool left, unsigned size, uint32_t value, unsigned count
) {
	uint32_t mask = size_mask(size);
	unsigned bits = size * 8;
	unsigned top = bits - 1;
	uint32_t carry = 0;
	uint32_t overflow = 0;

	value &= mask;
	if (type == 2) return rotate_extended(cpu, left, size, value, count);
	if (type == 3) {
		unsigned turn = count & top;
		if (turn) {
			value = left ? value << turn | value >> (bits - turn) : value >> turn | value << (bits - turn);
			value &= mask;
		}
		if (count) carry = left ? value & 1 : value >> top;
	} else if (count && left) {
		if (type == 0) {
			uint32_t kept = count < bits ? mask << (top - count) & mask : mask;
			uint32_t lost = value & kept;
			overflow = count < bits ? lost && lost != kept : value != 0;
		}
		carry = count <= bits ? value >> (bits - count) & 1 : 0;
		value = count < bits ? value << count & mask : 0;
	} else if (count) {
		uint32_t fill = type == 0 && value >> top ? mask : 0;
		carry = count <= bits ? value >> (count - 1) & 1 : fill & 1;
		value = count < bits ? value >> count | (fill << (bits - count) & mask) : fill;
	}
	set_logic_flags(cpu, value, size);
	cpu->sr |= (uint16_t) (carry * FLAG_C | overflow * FLAG_V);
	if (count && type != 3) cpu->sr = (uint16_t) ((cpu->sr & ~FLAG_X) | carry * FLAG_X);
	return value;
}

static unsigned execute_shift(struct karashi_m68k *cpu, uint16_t opcode) {
	unsigned size_code = (opcode >> 6) & 3;
	unsigned size = 1u << size_code;
	bool left = (opcode & 0x0100) != 0;
	unsigned reg = opcode & 7;
	struct effective_address ea;
	unsigned count;
	uint32_t value;

	if (size_code == 3) {
		cpu->extra = 0;
		if ((opcode & 0x0800) || !resolve_ea(cpu, (opcode >> 3) & 7, reg, 2, VALID_MEMORY_ALTERABLE, &ea)) {
			return illegal(cpu);
		}
		value = ea_read(cpu, &ea, 2);
		if (cpu->address_error) return 0;
		value = shift_value(cpu, (opcode >> 9) & 3, left, 2, value, 1);
		ea_write(cpu, &ea, 2, value);
		return 8 + cpu->extra;
	}
	count = (opcode >> 9) & 7;
	if (opcode & 0x0020) count = cpu->d[count] & 63;
	else if (!count) count = 8;
	value = shift_value(cpu, (opcode >> 3) & 3, left, size, cpu->d[reg], count);
	cpu->d[reg] = (cpu->d[reg] & ~size_mask(size)) | value;
	return (size == 4 ? 8 : 6) + count * 2;
}

INLINE unsigned test_value(struct karashi_m68k *cpu, uint16_t opcode, unsigned size, unsigned index) {
	unsigned operation = (opcode >> 9) & 7;
	struct effective_address ea;
	uint32_t value;

	if ((operation != 5 && operation != 1) || !resolve(cpu, index, opcode & 7, size, VALID_DATA_ALTERABLE, &ea)) {
		return execute_group4(cpu, opcode);
	}
	value = index && operation == 1 ? take(cpu, &ea, size) : 0;
	if (operation == 5) value = take(cpu, &ea, size);
	if (UNLIKELY(cpu->address_error)) return 0;
	if (operation == 5) {
		set_logic_flags(cpu, value, size);
		return 4 + ea_time(index, size);
	}
	set_logic_flags(cpu, 0, size);
	put(cpu, &ea, size, 0);
	if (index == 0) return size == 4 ? 6 : 4;
	return (size == 4 ? 12 : 8) + ea_time(index, size);
}

INLINE unsigned load_address(struct karashi_m68k *cpu, uint16_t opcode, unsigned index, unsigned cycles) {
	uint32_t address = memory_address(cpu, index, opcode & 7, 4);

	cpu->a[(opcode >> 9) & 7] = address;
	return cycles;
}

INLINE unsigned call_address(struct karashi_m68k *cpu, uint16_t opcode, unsigned index, unsigned cycles) {
	uint32_t address = memory_address(cpu, index, opcode & 7, 4);

	if (UNLIKELY(address & 1)) {
		address_fault(cpu, address, false, true);
		cpu->error_pc = cpu->pc;
		return cycles;
	}
	push32(cpu, cpu->pc);
	cpu->pc = address & ADDRESS_MASK;
	return cycles;
}

static unsigned execute_quick_load(struct karashi_m68k *cpu, uint16_t opcode) {
	uint32_t value = (uint32_t) (int32_t) (int8_t) opcode;

	if (opcode & 0x0100) return illegal(cpu);
	cpu->d[(opcode >> 9) & 7] = value;
	set_logic_flags(cpu, value, 4);
	return 4;
}

typedef unsigned (*form_t)(struct karashi_m68k *cpu, uint16_t opcode);

#define FORM(name, expression) \
	static unsigned name(struct karashi_m68k *cpu, uint16_t opcode) { return expression; }
#define FORM_ABSOLUTE(name, short_form, long_form, other) \
	static unsigned name(struct karashi_m68k *cpu, uint16_t opcode) { \
		if ((opcode & 7) == 1) return long_form; \
		if ((opcode & 7) == 0) return short_form; \
		return other(cpu, opcode); \
	}
#define FORM_IMMEDIATE(name, short_form, long_form, immediate_form, other) \
	static unsigned name(struct karashi_m68k *cpu, uint16_t opcode) { \
		if ((opcode & 7) == 4) return immediate_form; \
		if ((opcode & 7) == 0) return short_form; \
		if ((opcode & 7) == 1) return long_form; \
		return other(cpu, opcode); \
	}

#define MOVE(size, source, destination) move_value(cpu, opcode, size, source, destination)
#define MOVE_FROM_ABSOLUTE(name, size, destination) \
	FORM_IMMEDIATE(name, MOVE(size, 7, destination), MOVE(size, 8, destination), MOVE(size, 11, destination), execute_move)
#define MOVE_TO_ABSOLUTE(name, size, source) \
	static unsigned name(struct karashi_m68k *cpu, uint16_t opcode) { \
		return opcode & 0x0c00 ? execute_move(cpu, opcode) \
		                       : opcode & 0x0200 ? MOVE(size, source, 8) : MOVE(size, source, 7); \
	}
#define MOVES(kind, size) \
	FORM(move_##kind##_00, MOVE(size, 0, 0)) \
	FORM(move_##kind##_02, MOVE(size, 2, 0)) \
	FORM(move_##kind##_03, MOVE(size, 3, 0)) \
	FORM(move_##kind##_05, MOVE(size, 5, 0)) \
	FORM(move_##kind##_06, MOVE(size, 6, 0)) \
	MOVE_FROM_ABSOLUTE(move_##kind##_07, size, 0) \
	FORM(move_##kind##_20, MOVE(size, 0, 2)) \
	FORM(move_##kind##_23, MOVE(size, 3, 2)) \
	FORM(move_##kind##_30, MOVE(size, 0, 3)) \
	FORM(move_##kind##_33, MOVE(size, 3, 3)) \
	FORM(move_##kind##_50, MOVE(size, 0, 5)) \
	MOVE_TO_ABSOLUTE(move_##kind##_70, size, 0) \
	MOVE_TO_ABSOLUTE(move_##kind##_73, size, 3)

MOVES(byte, 1)
MOVES(word, 2)
MOVES(long, 4)
FORM(move_byte_36, MOVE(1, 6, 3))
FORM(move_word_11, MOVE(2, 1, 1))
FORM(move_word_15, MOVE(2, 5, 1))
MOVE_FROM_ABSOLUTE(move_word_17, 2, 1)
FORM(move_word_75, opcode & 0x0c00 ? execute_move(cpu, opcode) : opcode & 0x0200 ? MOVE(2, 5, 8) : MOVE(2, 5, 7))
FORM(move_long_11, MOVE(4, 1, 1))
FORM(move_long_12, MOVE(4, 2, 1))
FORM(move_long_13, MOVE(4, 3, 1))
FORM(move_long_15, MOVE(4, 5, 1))
MOVE_FROM_ABSOLUTE(move_long_17, 4, 1)
FORM(move_long_41, MOVE(4, 1, 4))
MOVE_FROM_ABSOLUTE(move_long_47, 4, 4)
FORM(move_long_51, MOVE(4, 1, 5))
MOVE_TO_ABSOLUTE(move_long_71, 4, 1)

#define IMMEDIATE(name, size, index) \
	static unsigned name(struct karashi_m68k *cpu, uint16_t opcode) { \
		unsigned operation = (opcode >> 9) & 7; \
		if (operation == 4 || operation == 7) return execute_group0(cpu, opcode); \
		return immediate_value(cpu, opcode, size, index); \
	}
IMMEDIATE(immediate_byte_0, 1, 0)
IMMEDIATE(immediate_word_0, 2, 0)
IMMEDIATE(immediate_long_0, 4, 0)
IMMEDIATE(immediate_byte_2, 1, 2)
IMMEDIATE(immediate_byte_5, 1, 5)
IMMEDIATE(immediate_word_5, 2, 5)

#define TEST(size, index) test_value(cpu, opcode, size, index)
#define TESTS(kind, size) \
	FORM(test_##kind##_0, TEST(size, 0)) \
	FORM(test_##kind##_2, TEST(size, 2)) \
	FORM(test_##kind##_3, TEST(size, 3)) \
	FORM(test_##kind##_5, TEST(size, 5)) \
	FORM_ABSOLUTE(test_##kind##_7, TEST(size, 7), TEST(size, 8), execute_group4)
TESTS(byte, 1)
TESTS(word, 2)

static unsigned swap_0(struct karashi_m68k *cpu, uint16_t opcode) {
	uint32_t *value = &cpu->d[opcode & 7];

	if ((opcode & 0x0e00) != 0x0800) return test_word_0(cpu, opcode);
	*value = *value << 16 | *value >> 16;
	set_logic_flags(cpu, *value, 4);
	return 4;
}

static unsigned system_6(struct karashi_m68k *cpu, uint16_t opcode) {
	uint32_t value;

	if (opcode != 0x4e75) return execute_group4(cpu, opcode);
	value = pop32(cpu);
	if (UNLIKELY(value & 1) && !cpu->address_error) address_fault(cpu, value, false, true);
	cpu->pc = value & ADDRESS_MASK;
	return 16;
}

static unsigned call_2(struct karashi_m68k *cpu, uint16_t opcode) {
	return (opcode & 0x0e00) == 0x0e00 ? call_address(cpu, opcode, 2, 16) : TEST(4, 2);
}

static unsigned call_7(struct karashi_m68k *cpu, uint16_t opcode) {
	if ((opcode & 0x0e00) != 0x0e00) return execute_group4(cpu, opcode);
	switch (opcode & 7) {
		case 0: return call_address(cpu, opcode, 7, 18);
		case 1: return call_address(cpu, opcode, 8, 20);
		case 2: return call_address(cpu, opcode, 9, 18);
		default: return execute_group4(cpu, opcode);
	}
}

FORM(address_2, load_address(cpu, opcode, 2, 4))
FORM(address_5, load_address(cpu, opcode, 5, 8))
FORM(address_6, load_address(cpu, opcode, 6, 12))

static unsigned address_7(struct karashi_m68k *cpu, uint16_t opcode) {
	switch (opcode & 7) {
		case 0: return load_address(cpu, opcode, 7, 8);
		case 1: return load_address(cpu, opcode, 8, 12);
		case 2: return load_address(cpu, opcode, 9, 8);
		default: return execute_group4(cpu, opcode);
	}
}

#define QUICK(size, index) quick_value(cpu, opcode, size, index)
FORM(quick_byte_0, QUICK(1, 0))
FORM(quick_word_0, QUICK(2, 0))
FORM(quick_long_0, QUICK(4, 0))
FORM(quick_word_1, QUICK(2, 1))
FORM(quick_long_1, QUICK(4, 1))
FORM(quick_byte_5, QUICK(1, 5))
FORM(quick_word_5, QUICK(2, 5))
FORM_ABSOLUTE(quick_byte_7, QUICK(1, 7), QUICK(1, 8), execute_group5)
FORM_ABSOLUTE(quick_word_7, QUICK(2, 7), QUICK(2, 8), execute_group5)

static unsigned count_down(struct karashi_m68k *cpu, uint16_t opcode) {
	uint32_t *value = &cpu->d[opcode & 7];
	uint32_t base = cpu->pc;
	uint32_t target;
	uint16_t counter;

	if (UNLIKELY(cpu->prefetch[0] & 1)) return execute_group5(cpu, opcode);
	target = base + (uint32_t) (int32_t) (int16_t) fetch16(cpu);
	if (condition(cpu, (opcode >> 8) & 15)) return 12;
	counter = (uint16_t) (*value - 1);
	*value = (*value & 0xffff0000) | counter;
	if (counter == 0xffff) return 14;
	cpu->pc = target & ADDRESS_MASK;
	return 10;
}

static unsigned branch_near(struct karashi_m68k *cpu, uint16_t opcode) {
	unsigned code = (opcode >> 8) & 15;

	if (UNLIKELY(!(opcode & 0xff) || code == 1)) return execute_branch(cpu, opcode);
	if (!condition(cpu, code)) return 8;
	cpu->pc = (cpu->pc + (uint32_t) (int32_t) (int8_t) opcode) & ADDRESS_MASK;
	return 10;
}

#define ARITHMETIC(top, opmode, index) arithmetic(cpu, opcode, top, opmode, index)
#define ARITHMETICS(kind, top) \
	FORM(kind##_00, ARITHMETIC(top, 0, 0)) \
	FORM(kind##_10, ARITHMETIC(top, 1, 0)) \
	FORM(kind##_20, ARITHMETIC(top, 2, 0)) \
	FORM(kind##_13, ARITHMETIC(top, 1, 3)) \
	FORM(kind##_15, ARITHMETIC(top, 1, 5)) \
	FORM_IMMEDIATE(kind##_07, ARITHMETIC(top, 0, 7), ARITHMETIC(top, 0, 8), ARITHMETIC(top, 0, 11), execute_arithmetic) \
	FORM_IMMEDIATE(kind##_17, ARITHMETIC(top, 1, 7), ARITHMETIC(top, 1, 8), ARITHMETIC(top, 1, 11), execute_arithmetic) \
	FORM_IMMEDIATE(kind##_37, ARITHMETIC(top, 3, 7), ARITHMETIC(top, 3, 8), ARITHMETIC(top, 3, 11), execute_arithmetic) \
	FORM_IMMEDIATE(kind##_77, ARITHMETIC(top, 7, 7), ARITHMETIC(top, 7, 8), ARITHMETIC(top, 7, 11), execute_arithmetic)
ARITHMETICS(subtract, 9)
ARITHMETICS(compare, 11)
ARITHMETICS(add, 13)
FORM(compare_71, ARITHMETIC(11, 7, 1))
FORM(add_30, ARITHMETIC(13, 3, 0))

#define LOGIC(both, opmode, index) logic(cpu, opcode, both, opmode, index)
FORM(or_00, LOGIC(false, 0, 0))
FORM(or_10, LOGIC(false, 1, 0))
FORM(and_10, LOGIC(true, 1, 0))

#define KEY(top, high, low) ((top) << 6 | (high) << 3 | (low))
#define ROW(top, high, form) \
	[KEY(top, high, 0)] = form, [KEY(top, high, 1)] = form, [KEY(top, high, 2)] = form, [KEY(top, high, 3)] = form, \
	[KEY(top, high, 4)] = form, [KEY(top, high, 5)] = form, [KEY(top, high, 6)] = form, [KEY(top, high, 7)] = form
#define ROWS(top, form) \
	ROW(top, 0, form), ROW(top, 1, form), ROW(top, 2, form), ROW(top, 3, form), \
	ROW(top, 4, form), ROW(top, 5, form), ROW(top, 6, form), ROW(top, 7, form)
#define MOVE_ROWS(top, kind) \
	[KEY(top, 0, 0)] = move_##kind##_00, [KEY(top, 0, 2)] = move_##kind##_02, [KEY(top, 0, 3)] = move_##kind##_03, \
	[KEY(top, 0, 5)] = move_##kind##_05, [KEY(top, 0, 6)] = move_##kind##_06, [KEY(top, 0, 7)] = move_##kind##_07, \
	[KEY(top, 2, 0)] = move_##kind##_20, [KEY(top, 2, 3)] = move_##kind##_23, [KEY(top, 3, 0)] = move_##kind##_30, \
	[KEY(top, 3, 3)] = move_##kind##_33, [KEY(top, 5, 0)] = move_##kind##_50, [KEY(top, 7, 0)] = move_##kind##_70, \
	[KEY(top, 7, 3)] = move_##kind##_73
#define ARITHMETIC_ROWS(top, kind) \
	[KEY(top, 0, 0)] = kind##_00, [KEY(top, 1, 0)] = kind##_10, [KEY(top, 2, 0)] = kind##_20, \
	[KEY(top, 1, 3)] = kind##_13, [KEY(top, 1, 5)] = kind##_15, [KEY(top, 0, 7)] = kind##_07, \
	[KEY(top, 1, 7)] = kind##_17, [KEY(top, 3, 7)] = kind##_37, [KEY(top, 7, 7)] = kind##_77

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Woverride-init"
static const form_t forms[1024] = {
	ROWS(0, execute_group0), ROWS(1, execute_move), ROWS(2, execute_move), ROWS(3, execute_move),
	ROWS(4, execute_group4), ROWS(5, execute_group5), ROWS(6, branch_near), ROWS(7, execute_quick_load),
	ROWS(8, execute_logic), ROWS(9, execute_arithmetic), ROWS(10, illegal_line), ROWS(11, execute_arithmetic),
	ROWS(12, execute_logic), ROWS(13, execute_arithmetic), ROWS(14, execute_shift), ROWS(15, illegal_line),
	MOVE_ROWS(1, byte), MOVE_ROWS(2, long), MOVE_ROWS(3, word),
	[KEY(1, 3, 6)] = move_byte_36,
	[KEY(3, 1, 1)] = move_word_11, [KEY(3, 1, 5)] = move_word_15, [KEY(3, 1, 7)] = move_word_17, [KEY(3, 7, 5)] = move_word_75,
	[KEY(2, 1, 1)] = move_long_11, [KEY(2, 1, 2)] = move_long_12, [KEY(2, 1, 3)] = move_long_13, [KEY(2, 1, 5)] = move_long_15,
	[KEY(2, 1, 7)] = move_long_17, [KEY(2, 4, 1)] = move_long_41, [KEY(2, 4, 7)] = move_long_47, [KEY(2, 5, 1)] = move_long_51,
	[KEY(2, 7, 1)] = move_long_71,
	[KEY(0, 0, 0)] = immediate_byte_0, [KEY(0, 1, 0)] = immediate_word_0, [KEY(0, 2, 0)] = immediate_long_0,
	[KEY(0, 0, 2)] = immediate_byte_2, [KEY(0, 0, 5)] = immediate_byte_5, [KEY(0, 1, 5)] = immediate_word_5,
	[KEY(4, 0, 0)] = test_byte_0, [KEY(4, 0, 2)] = test_byte_2, [KEY(4, 0, 3)] = test_byte_3, [KEY(4, 0, 5)] = test_byte_5,
	[KEY(4, 0, 7)] = test_byte_7, [KEY(4, 1, 0)] = swap_0, [KEY(4, 1, 2)] = test_word_2, [KEY(4, 1, 3)] = test_word_3,
	[KEY(4, 1, 5)] = test_word_5, [KEY(4, 1, 6)] = system_6, [KEY(4, 1, 7)] = test_word_7, [KEY(4, 2, 2)] = call_2,
	[KEY(4, 2, 7)] = call_7, [KEY(4, 7, 2)] = address_2, [KEY(4, 7, 5)] = address_5, [KEY(4, 7, 6)] = address_6,
	[KEY(4, 7, 7)] = address_7,
	[KEY(5, 0, 0)] = quick_byte_0, [KEY(5, 1, 0)] = quick_word_0, [KEY(5, 2, 0)] = quick_long_0, [KEY(5, 4, 0)] = quick_byte_0,
	[KEY(5, 5, 0)] = quick_word_0, [KEY(5, 6, 0)] = quick_long_0, [KEY(5, 1, 1)] = quick_word_1, [KEY(5, 2, 1)] = quick_long_1,
	[KEY(5, 5, 1)] = quick_word_1, [KEY(5, 6, 1)] = quick_long_1, [KEY(5, 0, 5)] = quick_byte_5, [KEY(5, 1, 5)] = quick_word_5,
	[KEY(5, 4, 5)] = quick_byte_5, [KEY(5, 5, 5)] = quick_word_5, [KEY(5, 0, 7)] = quick_byte_7, [KEY(5, 1, 7)] = quick_word_7,
	[KEY(5, 4, 7)] = quick_byte_7, [KEY(5, 5, 7)] = quick_word_7, [KEY(5, 3, 1)] = count_down, [KEY(5, 7, 1)] = count_down,
	ARITHMETIC_ROWS(9, subtract), ARITHMETIC_ROWS(11, compare), ARITHMETIC_ROWS(13, add),
	[KEY(11, 7, 1)] = compare_71, [KEY(13, 3, 0)] = add_30,
	[KEY(8, 0, 0)] = or_00, [KEY(8, 1, 0)] = or_10, [KEY(12, 1, 0)] = and_10
};
#pragma GCC diagnostic pop

INLINE form_t form_for(uint16_t opcode) {
	return forms[(opcode >> 6 & 0x3c0) | (opcode >> 3 & 0x3f)];
}

void karashi_m68k_init(struct karashi_m68k *cpu, const struct karashi_m68k_bus *bus) {
	memset(cpu, 0, sizeof(*cpu));
	if (bus) cpu->bus = *bus;
	karashi_m68k_reset(cpu);
}

void karashi_m68k_reset(struct karashi_m68k *cpu) {
	struct karashi_m68k_bus bus = cpu->bus;

	memset(cpu, 0, sizeof(*cpu));
	cpu->bus = bus;
	cpu->sr = SR_SUPERVISOR | 0x0700;
	cpu->a[7] = read32(cpu, 0);
	cpu->ssp = cpu->a[7];
	cpu->pc = read32(cpu, 4) & ADDRESS_MASK;
	if (cpu->address_error || (cpu->pc & 1)) cpu->fault = KARASHI_M68K_FAULT_ADDRESS;
	cpu->address_error = false;
	cpu->prefetch_count = 0;
}

static bool interrupt_pending(const struct karashi_m68k *cpu) {
	return cpu->irq_level && (cpu->irq_level > ((cpu->sr >> 8) & 7) || cpu->irq_level == 7);
}

unsigned karashi_m68k_step(struct karashi_m68k *cpu) {
	uint16_t opcode;
	unsigned cycles;
	bool trace;

	if (cpu->fault != KARASHI_M68K_FAULT_NONE) return 0;
	if (interrupt_pending(cpu)) {
		cycles = take_interrupt(cpu, cpu->irq_level);
		if (cpu->address_error) cycles += take_address_error(cpu);
		fill_prefetch(cpu);
		cpu->cycles += cycles;
		return cycles;
	}
	if (cpu->trace_pending) {
		cpu->trace_pending = false;
		cycles = take_exception(cpu, 9, 34);
		fill_prefetch(cpu);
		cpu->cycles += cycles;
		return cycles;
	}
	if (cpu->stopped) {
		cpu->cycles += 4;
		return 4;
	}
	trace = (cpu->sr & SR_TRACE) != 0;
	cpu->instruction_pc = cpu->pc;
	if (cpu->prefetch_count < 2 || cpu->prefetch_address != cpu->pc) fill_prefetch(cpu);
	opcode = cpu->address_error ? 0 : fetch16(cpu);
	cpu->opcode = opcode;
	cycles = cpu->address_error ? 0 : form_for(opcode)(cpu, opcode);
	if (cpu->pc & 1) address_fault(cpu, cpu->pc, false, true);
	if (cpu->address_error) cycles = take_address_error(cpu);
	else cpu->trace_pending = trace;
	if (!cpu->stopped && (cpu->prefetch_count < 2 || cpu->prefetch_address != cpu->pc)) fill_prefetch(cpu);
	cpu->cycles += cycles;
	return cycles;
}

static void remember_loop(struct karashi_m68k *cpu, bool self) {
	cpu->loop_valid = true;
	cpu->loop_self = self;
	cpu->loop_pc = cpu->pc;
	cpu->loop_cycles = cpu->cycles;
	cpu->loop_events = cpu->bus_events;
	cpu->loop_steady = cpu->steady_events;
	cpu->loop_sr = cpu->sr;
	memcpy(cpu->loop_regs, cpu->d, sizeof(cpu->d));
	memcpy(cpu->loop_regs + 8, cpu->a, sizeof(cpu->a));
}

static bool same_registers(const uint32_t *saved, const uint32_t *live) {
	unsigned index;

	for (index = 0; index < 8; index++) {
		if (saved[index] != live[index]) return false;
	}
	return true;
}

static bool loop_repeats(const struct karashi_m68k *cpu) {
	return cpu->loop_valid && !cpu->loop_self && cpu->loop_pc == cpu->pc && cpu->loop_sr == cpu->sr
	       && cpu->bus_events - cpu->loop_events == cpu->steady_events - cpu->loop_steady
	       && !(cpu->sr & SR_TRACE) && same_registers(cpu->loop_regs, cpu->d)
	       && same_registers(cpu->loop_regs + 8, cpu->a);
}

static uint64_t next_refresh(const struct karashi_m68k *cpu) {
	unsigned period = cpu->bus.refresh_period;
	return period ? (cpu->cycles | (period - 1)) + 1 : UINT64_MAX;
}

static uint32_t pass_loops(struct karashi_m68k *cpu, uint32_t cost, uint32_t most, uint64_t limit) {
	uint32_t passed = 0;

	while (cost && passed < most && cpu->cycles + cost < limit) {
		uint64_t room = limit - 1 - cpu->cycles;
		uint64_t refresh = next_refresh(cpu) - cpu->cycles;
		uint32_t count = (room < UINT32_MAX ? (uint32_t) room : UINT32_MAX) / cost;
		uint32_t until = refresh < UINT32_MAX - cost ? ((uint32_t) refresh + cost - 1) / cost : UINT32_MAX;
		if (count > most - passed) count = most - passed;
		if (count >= until) {
			cpu->cycles += cpu->bus.refresh_wait;
			count = until;
		}
		cpu->cycles += (uint64_t) count * cost;
		passed += count;
		if (count != until) break;
	}
	return passed;
}

static void skip_loop(struct karashi_m68k *cpu, uint32_t start, uint64_t limit) {
	uint16_t opcode = cpu->opcode;
	uint32_t cost = (uint32_t) (cpu->cycles - cpu->loop_cycles);

	if (cpu->instruction_pc != start || cpu->pc >= start || start - cpu->pc > 256) {
		if ((opcode & 0xfff8) == 0x51c8 && cpu->pc == start && cpu->instruction_pc == start && !(cpu->sr & SR_TRACE)) {
			uint32_t *counter = &cpu->d[opcode & 7];
			if (cpu->loop_valid && cpu->loop_self && cpu->loop_pc == start && cpu->loop_events == cpu->bus_events) {
				uint32_t count = pass_loops(cpu, cost, *counter & 0xffff, limit);
				*counter = (*counter & 0xffff0000u) | ((*counter - count) & 0xffff);
			}
			remember_loop(cpu, true);
		}
		return;
	}
	if (loop_repeats(cpu)) {
		if (cpu->bus_events != cpu->loop_events) {
			uint64_t ahead = cpu->steady_cycles - cpu->loop_cycles + cpu->bus.refresh_wait;
			uint64_t change = cpu->bus.await(cpu->bus.context, limit);
			if (change + cost < limit + ahead) limit = change + cost > ahead ? change + cost - ahead : 0;
		}
		pass_loops(cpu, cost, UINT32_MAX, limit);
	}
	remember_loop(cpu, false);
}

INLINE bool plain_state(const struct karashi_m68k *cpu) {
	uint64_t flags;

	memcpy(&flags, &cpu->irq_level, sizeof(flags));
	if (UNLIKELY(cpu->sr & SR_TRACE)) return false;
	if (LIKELY(!flags)) return true;
	return !cpu->fault && !cpu->stopped && !cpu->address_error && !cpu->trace_pending && !interrupt_pending(cpu);
}

INLINE bool primed(const struct karashi_m68k *cpu) {
	return cpu->prefetch_count == 2 && cpu->prefetch_address == cpu->pc;
}

INLINE unsigned execute_plain(struct karashi_m68k *cpu) {
	uint16_t opcode;
	unsigned cycles;

	cpu->instruction_pc = cpu->pc;
	opcode = fetch16(cpu);
	cpu->opcode = opcode;
	cycles = form_for(opcode)(cpu, opcode);
	if (UNLIKELY(cpu->pc & 1)) address_fault(cpu, cpu->pc, false, true);
	if (UNLIKELY(cpu->address_error)) {
		cycles = take_address_error(cpu);
		fill_prefetch(cpu);
	} else if (cpu->prefetch_address != cpu->pc && !cpu->stopped) refill(cpu);
	cpu->cycles += cycles;
	return cycles;
}

INLINE bool backward(uint16_t opcode) {
	return (opcode & 0xf000) == 0x6000 || (opcode & 0xf0f8) == 0x50c8;
}

void karashi_m68k_run(struct karashi_m68k *cpu, uint64_t limit) {
	cpu->loop_valid = false;
	while (cpu->cycles < limit) {
		uint64_t refresh = next_refresh(cpu);
		uint64_t end = refresh < limit ? refresh : limit;

		if (cpu->stopped && !cpu->trace_pending && cpu->fault == KARASHI_M68K_FAULT_NONE && !interrupt_pending(cpu)) {
			uint64_t remaining = limit - cpu->cycles;
			cpu->cycles += remaining + ((-remaining) & 3);
			return;
		}
		for (;;) {
			uint32_t start = cpu->pc;
			uint8_t before[offsetof(struct karashi_m68k, bus_events)];
			unsigned cycles;

			if (UNLIKELY(cpu->guarded)) memcpy(before, cpu, sizeof(before));
			cycles = LIKELY(plain_state(cpu) && primed(cpu)) ? execute_plain(cpu) : karashi_m68k_step(cpu);
			if (UNLIKELY(!cycles)) {
				cpu->cycles = end;
				break;
			}
			if (UNLIKELY(cpu->refused)) {
				memcpy(cpu, before, sizeof(before));
				cpu->refused = cpu->loop_valid = false;
				if (cpu->cycles < limit) cpu->cycles = limit;
				return;
			}
			if (cpu->cycles >= end) {
				if (cpu->cycles >= refresh && !cpu->stopped && cpu->fault == KARASHI_M68K_FAULT_NONE) {
					cpu->cycles += cpu->bus.refresh_wait;
				}
				cpu->loop_valid = false;
				break;
			}
			if (backward(cpu->opcode)) {
				skip_loop(cpu, start, limit);
				if (cpu->cycles >= end) break;
			}
		}
	}
}

void karashi_m68k_irq(struct karashi_m68k *cpu, unsigned level) {
	if (level <= 7 && level > cpu->irq_level) cpu->irq_level = (uint8_t) level;
}

void karashi_m68k_set_irq(struct karashi_m68k *cpu, unsigned level) {
	cpu->irq_level = (uint8_t) (level & 7);
}

bool karashi_m68k_save(const struct karashi_m68k *cpu, struct karashi_state_writer *writer) {
	unsigned index;

	for (index = 0; index < 8; index++) karashi_state_write_u32(writer, cpu->d[index]);
	for (index = 0; index < 8; index++) karashi_state_write_u32(writer, cpu->a[index]);
	karashi_state_write_u32(writer, cpu->pc);
	karashi_state_write_u32(writer, cpu->instruction_pc);
	karashi_state_write_u32(writer, cpu->prefetch_address);
	karashi_state_write_u16(writer, cpu->prefetch[0]);
	karashi_state_write_u16(writer, cpu->prefetch[1]);
	karashi_state_write_u8(writer, cpu->prefetch_count);
	karashi_state_write_u32(writer, cpu->usp);
	karashi_state_write_u32(writer, cpu->ssp);
	karashi_state_write_u64(writer, cpu->cycles);
	karashi_state_write_u16(writer, cpu->sr);
	karashi_state_write_u8(writer, cpu->irq_level);
	karashi_state_write_u8(writer, (uint8_t) cpu->fault);
	return karashi_state_write_bool(writer, cpu->stopped);
}

bool karashi_m68k_load(struct karashi_m68k *cpu, struct karashi_state_reader *reader) {
	unsigned index;
	uint8_t fault;
	bool loaded = true;

	cpu->loop_valid = false;
	for (index = 0; index < 8; index++) loaded = karashi_state_read_u32(reader, &cpu->d[index]) && loaded;
	for (index = 0; index < 8; index++) loaded = karashi_state_read_u32(reader, &cpu->a[index]) && loaded;
	loaded = karashi_state_read_u32(reader, &cpu->pc) && loaded;
	loaded = karashi_state_read_u32(reader, &cpu->instruction_pc) && loaded;
	loaded = karashi_state_read_u32(reader, &cpu->prefetch_address) && loaded;
	loaded = karashi_state_read_u16(reader, &cpu->prefetch[0]) && loaded;
	loaded = karashi_state_read_u16(reader, &cpu->prefetch[1]) && loaded;
	loaded = karashi_state_read_u8(reader, &cpu->prefetch_count) && loaded;
	loaded = karashi_state_read_u32(reader, &cpu->usp) && loaded;
	loaded = karashi_state_read_u32(reader, &cpu->ssp) && loaded;
	loaded = karashi_state_read_u64(reader, &cpu->cycles) && loaded;
	loaded = karashi_state_read_u16(reader, &cpu->sr) && loaded;
	loaded = karashi_state_read_u8(reader, &cpu->irq_level) && loaded;
	loaded = karashi_state_read_u8(reader, &fault) && loaded;
	loaded = karashi_state_read_bool(reader, &cpu->stopped) && loaded;
	if (!loaded || fault > KARASHI_M68K_FAULT_ILLEGAL || cpu->irq_level > 7 || cpu->prefetch_count > 2) return false;
	cpu->pc &= ADDRESS_MASK;
	cpu->prefetch_address &= ADDRESS_MASK;
	cpu->sr &= SR_IMPLEMENTED;
	cpu->fault = (enum karashi_m68k_fault) fault;
	cpu->address_error = false;
	return true;
}

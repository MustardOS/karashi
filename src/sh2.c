#include "sh2.h"
#include "sh2jit.h"

#include <string.h>

/*
 * Written from the Renesas SH7604 hardware manual and the SH-1/SH-2 software manual.
 * The on-chip modules cover what the SEGA 32X uses: interrupt controller, division unit,
 * DMA controller, free-running timer, watchdog timer, cache control and the cache data array.
 */

enum {
	SH2_T = 0x00000001,
	SH2_S = 0x00000002,
	SH2_I = 0x000000f0,
	SH2_Q = 0x00000100,
	SH2_M = 0x00000200,
	SH2_SR_MASK = SH2_T | SH2_S | SH2_I | SH2_Q | SH2_M
};

enum {
	CHCR_DE = 0x0001,
	CHCR_TE = 0x0002,
	CHCR_IE = 0x0004,
	CHCR_AR = 0x0200,
	DMAOR_DME = 0x0001,
	DMAOR_NMIF = 0x0002,
	DMAOR_AE = 0x0004,
	DVCR_OVF = 0x0001,
	DVCR_OVFIE = 0x0002,
	FTCSR_CCLRA = 0x01,
	FTCSR_OVF = 0x02,
	FTCSR_OCFB = 0x04,
	FTCSR_OCFA = 0x08,
	WTCSR_TME = 0x20,
	WTCSR_INTERVAL = 0x40,
	WTCSR_OVF = 0x80,
	SCR_TIE = 0x80,
	SCR_RIE = 0x40,
	SCR_TE = 0x20,
	SCR_RE = 0x10,
	SCR_TEIE = 0x04,
	SSR_TDRE = 0x80,
	SSR_RDRF = 0x40,
	SSR_ORER = 0x20,
	SSR_ERRORS = 0x38,
	SSR_TEND = 0x04
};

static uint8_t io_byte(struct karashi_sh2 *cpu, unsigned offset);
static void flush_timers(struct karashi_sh2 *cpu);
static void io_write(struct karashi_sh2 *cpu, unsigned offset, unsigned size, uint32_t value);

static uint32_t serial_time(const struct karashi_sh2 *cpu) {
	unsigned scale = 1u << (2 * (cpu->serial[0] & 3));
	uint32_t time = (uint32_t) (cpu->serial[1] + 1u) * scale * (cpu->serial[0] & 0x80 ? 64u : 640u);
	return time < 16 ? 16 : time;
}

static void serial_start(struct karashi_sh2 *cpu) {
	if (cpu->serial_busy) return;
	cpu->serial_shift = cpu->serial[3];
	cpu->serial_busy = true;
	cpu->serial_countdown = serial_time(cpu);
	cpu->serial[4] = (uint8_t) ((cpu->serial[4] | SSR_TDRE) & ~SSR_TEND);
}

static void serial_advance(struct karashi_sh2 *cpu, unsigned cycles) {
	if (!cpu->serial_busy) return;
	if (cpu->serial_countdown > cycles) {
		cpu->serial_countdown -= cycles;
		return;
	}
	cpu->serial_busy = false;
	if (cpu->bus.serial) cpu->bus.serial(cpu->bus.context, cpu->serial_shift);
	if (!(cpu->serial[4] & SSR_TDRE) && (cpu->serial[2] & SCR_TE)) serial_start(cpu);
	else cpu->serial[4] |= SSR_TEND;
}

void karashi_sh2_serial_receive(struct karashi_sh2 *cpu, uint8_t value) {
	cpu->interrupt_check = true;
	if (!(cpu->serial[2] & SCR_RE)) return;
	if (cpu->serial[4] & SSR_RDRF) {
		cpu->serial[4] |= SSR_ORER;
		return;
	}
	cpu->serial[5] = value;
	cpu->serial[4] |= SSR_RDRF;
}
static uint32_t io_long(struct karashi_sh2 *cpu, unsigned offset);
static void io_write(struct karashi_sh2 *cpu, unsigned offset, unsigned size, uint32_t value);

static uint32_t external(uint32_t address) {
	return address & 0x1fffffff;
}

static bool on_chip(uint32_t address) {
	return address >= 0xfffffe00;
}

static bool cache_data(uint32_t address) {
	return (address >> 29) == 6;
}

static bool cache_control_area(uint32_t address) {
	return (address >> 29) == 2 || (address >> 29) == 3;
}

static uint8_t *direct(const struct karashi_sh2 *cpu, uint32_t address) {
	unsigned region = (address >> 24) & 0x1f;
	uint8_t *base = cpu->bus.direct[region];

	if (!(address >> 30) && base) return base + (address & cpu->bus.direct_mask[region]);
	if (!(address >> 30) && (address & 0x1fffffff) < 0x4000 && cpu->bus.boot) {
		return (uint8_t *) (uintptr_t) (cpu->bus.boot + (address & cpu->bus.boot_mask));
	}
	return NULL;
}

static uint8_t *direct_store(const struct karashi_sh2 *cpu, uint32_t address) {
	return cpu->bus.direct_write[(address >> 24) & 0x1f] == KARASHI_SH2_STORE_PLAIN ? direct(cpu, address) : NULL;
}

static uint8_t read8(struct karashi_sh2 *cpu, uint32_t address) {
	const uint8_t *data = direct(cpu, address);

	if (data) return *data;
	if (on_chip(address)) return io_byte(cpu, address & 0x1ff);
	if (cache_data(address)) return cpu->cache_ram[address & (KARASHI_SH2_CACHE_RAM - 1)];
	if (cache_control_area(address) || (address >> 29) == 7) return 0;
	return cpu->bus.read ? cpu->bus.read(cpu->bus.context, external(address)) : 0xff;
}

static void address_error(struct karashi_sh2 *cpu) {
	cpu->address_error = true;
}

static uint16_t read16(struct karashi_sh2 *cpu, uint32_t address) {
	const uint8_t *data;

	if (address & 1) {
		address_error(cpu);
		return 0;
	}
	data = direct(cpu, address);
	if (data) return (uint16_t) ((uint16_t) data[0] << 8 | data[1]);
	if (on_chip(address)) {
		if (address >= 0xffffff00) return (uint16_t) (io_long(cpu, address & 0x1fc) >> (address & 2 ? 0 : 16));
		return (uint16_t) ((uint16_t) io_byte(cpu, address & 0x1ff) << 8 | io_byte(cpu, (address + 1) & 0x1ff));
	}
	if (!cache_data(address) && !cache_control_area(address) && (address >> 29) != 7 && cpu->bus.read16) {
		return cpu->bus.read16(cpu->bus.context, external(address));
	}
	return (uint16_t) ((uint16_t) read8(cpu, address) << 8 | read8(cpu, address + 1));
}

static uint32_t read32(struct karashi_sh2 *cpu, uint32_t address) {
	const uint8_t *data;

	if (address & 3) {
		address_error(cpu);
		return 0;
	}
	data = direct(cpu, address);
	if (data) return (uint32_t) data[0] << 24 | (uint32_t) data[1] << 16 | (uint32_t) data[2] << 8 | data[3];
	if (on_chip(address) && address >= 0xffffff00) return io_long(cpu, address & 0x1fc);
	if (!on_chip(address) && !cache_data(address) && !cache_control_area(address) && (address >> 29) != 7
	    && cpu->bus.read32) {
		return cpu->bus.read32(cpu->bus.context, external(address));
	}
	return (uint32_t) read16(cpu, address) << 16 | read16(cpu, address + 2);
}

static void changed(struct karashi_sh2 *cpu, uint32_t address) {
	const struct karashi_sh2_area *area = cpu->area + (address >> 24);

	if (area->marks) karashi_sh2_jit_written(cpu->jit, area->marks, address & area->mask);
}

static void write8(struct karashi_sh2 *cpu, uint32_t address, uint8_t value) {
	uint8_t *data = direct_store(cpu, address);

	changed(cpu, address);
	cpu->stores++;
	if (data) *data = value;
	else if (on_chip(address)) io_write(cpu, address & 0x1ff, 1, value);
	else if (cache_data(address)) cpu->cache_ram[address & (KARASHI_SH2_CACHE_RAM - 1)] = value;
	else if (cache_control_area(address) || (address >> 29) == 7) return;
	else if (cpu->bus.write) cpu->bus.write(cpu->bus.context, external(address), value);
}

static void write16(struct karashi_sh2 *cpu, uint32_t address, uint16_t value) {
	uint8_t *data;

	cpu->stores++;
	if (address & 1) {
		address_error(cpu);
		return;
	}
	changed(cpu, address);
	data = direct_store(cpu, address);
	if (data) {
		data[0] = (uint8_t) (value >> 8);
		data[1] = (uint8_t) value;
	} else if (on_chip(address)) io_write(cpu, address & 0x1ff, 2, value);
	else if (!cache_data(address) && !cache_control_area(address) && (address >> 29) != 7 && cpu->bus.write16) {
		cpu->bus.write16(cpu->bus.context, external(address), value);
	} else {
		write8(cpu, address, (uint8_t) (value >> 8));
		write8(cpu, address + 1, (uint8_t) value);
	}
}

static void write32(struct karashi_sh2 *cpu, uint32_t address, uint32_t value) {
	uint8_t *data;

	cpu->stores++;
	if (address & 3) {
		address_error(cpu);
		return;
	}
	changed(cpu, address);
	data = direct_store(cpu, address);
	if (data) {
		data[0] = (uint8_t) (value >> 24);
		data[1] = (uint8_t) (value >> 16);
		data[2] = (uint8_t) (value >> 8);
		data[3] = (uint8_t) value;
	} else if (on_chip(address)) io_write(cpu, address & 0x1ff, 4, value);
	else if (!cache_data(address) && !cache_control_area(address) && (address >> 29) != 7 && cpu->bus.write32) {
		cpu->bus.write32(cpu->bus.context, external(address), value);
	} else {
		write16(cpu, address, (uint16_t) (value >> 16));
		write16(cpu, address + 2, (uint16_t) value);
	}
}

static uint32_t transfer_read(struct karashi_sh2 *cpu, uint32_t address, unsigned size) {
	if (size == 1) return read8(cpu, address);
	if (size == 2) return read16(cpu, address);
	return read32(cpu, address);
}

static void transfer_write(struct karashi_sh2 *cpu, uint32_t address, unsigned size, uint32_t value) {
	if (size == 1) write8(cpu, address, (uint8_t) value);
	else if (size == 2) write16(cpu, address, (uint16_t) value);
	else write32(cpu, address, value);
}

static bool dma_ready(const struct karashi_sh2 *cpu, unsigned channel) {
	const struct karashi_sh2_dmac *dma = &cpu->dma[channel];

	return (cpu->dma_operation & (DMAOR_DME | DMAOR_NMIF | DMAOR_AE)) == DMAOR_DME
	       && (dma->control & (CHCR_DE | CHCR_TE)) == CHCR_DE;
}

static uint32_t step_address(uint32_t address, unsigned mode, unsigned size) {
	if (mode == 1) return address + size;
	if (mode == 2) return address - size;
	return address;
}

static void dma_unit(struct karashi_sh2 *cpu, unsigned channel) {
	struct karashi_sh2_dmac *dma = &cpu->dma[channel];
	unsigned size_code = (dma->control >> 10) & 3;
	unsigned size = size_code == 3 ? 16 : 1u << size_code;
	unsigned source_mode = (dma->control >> 12) & 3;
	unsigned destination_mode = (dma->control >> 14) & 3;
	unsigned part;

	if (size == 16) {
		for (part = 0; part < 4; part++) {
			transfer_write(cpu, dma->destination + (destination_mode ? part * 4 : 0), 4,
			               transfer_read(cpu, dma->source + part * 4, 4));
		}
		dma->source += 16;
		dma->destination = step_address(dma->destination, destination_mode, 16);
		dma->count = (dma->count - 4) & 0xffffff;
	} else {
		transfer_write(cpu, dma->destination, size, transfer_read(cpu, dma->source, size));
		dma->source = step_address(dma->source, source_mode, size);
		dma->destination = step_address(dma->destination, destination_mode, size);
		dma->count = (dma->count - 1) & 0xffffff;
	}
	if (cpu->address_error) {
		cpu->address_error = false;
		cpu->dma_operation |= DMAOR_AE;
		return;
	}
	if (!dma->count) dma->control |= CHCR_TE;
}

static void dma_auto(struct karashi_sh2 *cpu, unsigned channel) {
	unsigned limit = 0x1000000;

	while (dma_ready(cpu, channel) && (cpu->dma[channel].control & CHCR_AR) && limit--) dma_unit(cpu, channel);
}

bool karashi_sh2_dreq(struct karashi_sh2 *cpu, unsigned channel) {
	if (channel > 1 || !dma_ready(cpu, channel) || (cpu->dma[channel].control & CHCR_AR)) return false;
	dma_unit(cpu, channel);
	cpu->interrupt_check = true;
	return true;
}

static void divide(struct karashi_sh2 *cpu) {
	int64_t dividend = (int64_t) ((uint64_t) cpu->dividend_high << 32 | cpu->dividend_low);
	int32_t divisor = (int32_t) cpu->divisor;
	int64_t quotient;

	if (divisor == 0) {
		cpu->divide_control |= DVCR_OVF;
		cpu->dividend_low = dividend < 0 ? 0x80000000 : 0x7fffffff;
		return;
	}
	if (dividend == INT64_MIN && divisor == -1) quotient = INT64_MAX;
	else quotient = dividend / divisor;
	if (quotient > INT32_MAX || quotient < INT32_MIN) {
		cpu->divide_control |= DVCR_OVF;
		cpu->dividend_low = quotient < 0 ? 0x80000000 : 0x7fffffff;
		return;
	}
	cpu->dividend_high = (uint32_t) (int32_t) (dividend - quotient * divisor);
	cpu->dividend_low = (uint32_t) (int32_t) quotient;
}

static const uint32_t break_masks[16] = {
	0xffffffff, 0xffffffff, 0x00ff0000, 0, 0, 0, 0, 0,
	0xffffffff, 0xffffffff, 0x00ff0000, 0, 0xffffffff, 0xffffffff, 0xf4dc0000, 0
};

static bool break_register(unsigned offset) {
	return offset >= 0x140 && offset < 0x180;
}

static uint32_t io_register(const struct karashi_sh2 *cpu, unsigned offset) {
	switch (offset & 0x1fc) {
		case 0x100:
		case 0x120: return cpu->divisor;
		case 0x104:
		case 0x124:
		case 0x114:
		case 0x134:
		case 0x11c:
		case 0x13c: return cpu->dividend_low;
		case 0x108:
		case 0x128: return cpu->divide_control;
		case 0x10c:
		case 0x12c: return cpu->divide_vector;
		case 0x110:
		case 0x130:
		case 0x118:
		case 0x138: return cpu->dividend_high;
		case 0x180: return cpu->dma[0].source;
		case 0x184: return cpu->dma[0].destination;
		case 0x188: return cpu->dma[0].count;
		case 0x18c: return cpu->dma[0].control;
		case 0x190: return cpu->dma[1].source;
		case 0x194: return cpu->dma[1].destination;
		case 0x198: return cpu->dma[1].count;
		case 0x19c: return cpu->dma[1].control;
		case 0x1a0: return cpu->dma[0].vector;
		case 0x1a8: return cpu->dma[1].vector;
		case 0x1b0: return cpu->dma_operation;
		default:
			if (offset >= 0x1e0) return cpu->bus_control[(offset - 0x1e0) >> 2];
			if (break_register(offset)) return cpu->break_control[(offset - 0x140) >> 2];
			return 0;
	}
}

static uint32_t io_long(struct karashi_sh2 *cpu, unsigned offset) {
	if (offset < 0x100) flush_timers(cpu);
	return io_register(cpu, offset);
}

static uint16_t io_word(struct karashi_sh2 *cpu, unsigned offset) {
	switch (offset & 0xfe) {
		case 0x60: return cpu->priority_b;
		case 0x62: return cpu->vector_a;
		case 0x64: return cpu->vector_b;
		case 0x66: return cpu->vector_c;
		case 0x68: return cpu->vector_d;
		case 0xe0: return cpu->interrupt_control;
		case 0xe2: return cpu->priority_a;
		case 0xe4: return cpu->vector_wdt;
		default: return 0;
	}
}

static uint8_t io_byte(struct karashi_sh2 *cpu, unsigned offset) {
	uint16_t value;

	flush_timers(cpu);
	if (offset >= 0x100) return (uint8_t) (io_long(cpu, offset & 0x1fc) >> ((3 - (offset & 3)) * 8));
	switch (offset) {
		case 0x00:
		case 0x01:
		case 0x02:
		case 0x03:
		case 0x05: return cpu->serial[offset];
		case 0x04: return cpu->serial[4];
		case 0x10: return cpu->frt_enable;
		case 0x11: return cpu->frt_status;
		case 0x12:
			cpu->frt_temp = (uint8_t) cpu->frt_counter;
			return (uint8_t) (cpu->frt_counter >> 8);
		case 0x13: return cpu->frt_temp;
		case 0x14: return (uint8_t) (cpu->frt_compare[(cpu->frt_output >> 4) & 1] >> 8);
		case 0x15: return (uint8_t) cpu->frt_compare[(cpu->frt_output >> 4) & 1];
		case 0x16: return cpu->frt_control;
		case 0x17: return cpu->frt_output;
		case 0x71: return cpu->dma[0].request;
		case 0x72: return cpu->dma[1].request;
		case 0x80: return (uint8_t) (cpu->wdt_control | 0x18);
		case 0x81: return cpu->wdt_counter;
		case 0x83: return (uint8_t) (cpu->wdt_reset | 0x1f);
		case 0x92: return cpu->cache_control;
		default:
			value = io_word(cpu, offset);
			return (uint8_t) (offset & 1 ? value : value >> 8);
	}
}

static void io_write_long(struct karashi_sh2 *cpu, unsigned offset, uint32_t value) {
	switch (offset & 0x1fc) {
		case 0x100:
		case 0x120: cpu->divisor = value; break;
		case 0x104:
		case 0x124:
			cpu->dividend_low = value;
			cpu->dividend_high = value & 0x80000000 ? 0xffffffff : 0;
			divide(cpu);
			break;
		case 0x108:
		case 0x128: cpu->divide_control = (uint16_t) (value & 3); break;
		case 0x10c:
		case 0x12c: cpu->divide_vector = value & 0x7f; break;
		case 0x110:
		case 0x130:
		case 0x118:
		case 0x138: cpu->dividend_high = value; break;
		case 0x114:
		case 0x134:
		case 0x11c:
		case 0x13c:
			cpu->dividend_low = value;
			divide(cpu);
			break;
		case 0x180: cpu->dma[0].source = value; break;
		case 0x184: cpu->dma[0].destination = value; break;
		case 0x188: cpu->dma[0].count = value & 0xffffff; break;
		case 0x18c:
			cpu->dma[0].control = (value & 0xfffd) | (cpu->dma[0].control & value & CHCR_TE);
			dma_auto(cpu, 0);
			break;
		case 0x190: cpu->dma[1].source = value; break;
		case 0x194: cpu->dma[1].destination = value; break;
		case 0x198: cpu->dma[1].count = value & 0xffffff; break;
		case 0x19c:
			cpu->dma[1].control = (value & 0xfffd) | (cpu->dma[1].control & value & CHCR_TE);
			dma_auto(cpu, 1);
			break;
		case 0x1a0: cpu->dma[0].vector = value & 0x7f; break;
		case 0x1a8: cpu->dma[1].vector = value & 0x7f; break;
		case 0x1b0:
			cpu->dma_operation = (uint16_t) ((value & 0x9) | (cpu->dma_operation & value & 6));
			dma_auto(cpu, 0);
			dma_auto(cpu, 1);
			break;
		default:
			if (offset >= 0x1e0) cpu->bus_control[(offset - 0x1e0) >> 2] = (uint16_t) value;
			else if (break_register(offset)) cpu->break_control[(offset - 0x140) >> 2] = value & break_masks[(offset - 0x140) >> 2];
			break;
	}
}

static void io_write_byte(struct karashi_sh2 *cpu, unsigned offset, uint8_t value) {
	switch (offset) {
		case 0x00:
		case 0x01:
		case 0x02:
		case 0x03:
		case 0x05: cpu->serial[offset] = value; break;
		case 0x04: {
			bool start = (cpu->serial[4] & SSR_TDRE) && !(value & SSR_TDRE);
			cpu->serial[4] = (uint8_t) ((cpu->serial[4] & (value | 0x07) & 0xfe) | (value & 1));
			if (start && (cpu->serial[2] & SCR_TE)) serial_start(cpu);
			break;
		}
		case 0x10: cpu->frt_enable = (uint8_t) (value | 1); break;
		case 0x11: cpu->frt_status = (uint8_t) ((cpu->frt_status & value & 0x8e) | (value & FTCSR_CCLRA)); break;
		case 0x12: cpu->frt_temp = value; break;
		case 0x13: cpu->frt_counter = (uint16_t) (cpu->frt_temp << 8 | value); break;
		case 0x14: cpu->frt_temp = value; break;
		case 0x15: cpu->frt_compare[(cpu->frt_output >> 4) & 1] = (uint16_t) (cpu->frt_temp << 8 | value); break;
		case 0x16: cpu->frt_control = value; break;
		case 0x17: cpu->frt_output = (uint8_t) (value | 0xe0); break;
		case 0x71: cpu->dma[0].request = value & 3; break;
		case 0x72: cpu->dma[1].request = value & 3; break;
		case 0x92: cpu->cache_control = (uint8_t) (value & ~0x10); break;
		default: break;
	}
}

static void io_write_word(struct karashi_sh2 *cpu, unsigned offset, uint16_t value) {
	switch (offset & 0xfe) {
		case 0x60: cpu->priority_b = value & 0xff00; break;
		case 0x62: cpu->vector_a = value & 0x7f7f; break;
		case 0x64: cpu->vector_b = value & 0x7f7f; break;
		case 0x66: cpu->vector_c = value & 0x7f7f; break;
		case 0x68: cpu->vector_d = value & 0x7f00; break;
		case 0x80:
			if ((value >> 8) == 0xa5) {
				cpu->wdt_control = (uint8_t) ((cpu->wdt_control & value & WTCSR_OVF) | (value & 0x67));
			} else if ((value >> 8) == 0x5a) cpu->wdt_counter = (uint8_t) value;
			break;
		case 0x82:
			if ((value >> 8) == 0xa5) cpu->wdt_reset &= (uint8_t) (value | 0x7f);
			else if ((value >> 8) == 0x5a) cpu->wdt_reset = (uint8_t) ((cpu->wdt_reset & 0x80) | (value & 0x60));
			break;
		case 0xe0: cpu->interrupt_control = (uint16_t) ((cpu->interrupt_control & 0x8000) | (value & 0x0101)); break;
		case 0xe2: cpu->priority_a = value & 0xfff0; break;
		case 0xe4: cpu->vector_wdt = value & 0x7f7f; break;
		default:
			io_write_byte(cpu, offset & 0xfe, (uint8_t) (value >> 8));
			io_write_byte(cpu, (offset & 0xfe) + 1, (uint8_t) value);
			break;
	}
}

static void io_store(struct karashi_sh2 *cpu, unsigned offset, unsigned size, uint32_t value) {
	if (offset >= 0x100) {
		uint32_t current;
		unsigned shift;
		if (size == 4) {
			io_write_long(cpu, offset, value);
			return;
		}
		current = io_long(cpu, offset & 0x1fc);
		shift = (unsigned) (size == 2 ? (2 - (offset & 2)) * 8 : (3 - (offset & 3)) * 8);
		current &= ~((size == 2 ? 0xffffu : 0xffu) << shift);
		current |= (value & (size == 2 ? 0xffffu : 0xffu)) << shift;
		if ((offset & 0x1fc) == 0x104 || (offset & 0x1fc) == 0x124) {
			if (size == 2 && !(offset & 2)) {
				cpu->dividend_low = current;
				return;
			}
		}
		io_write_long(cpu, offset & 0x1fc, current);
		return;
	}
	if (size == 1) {
		if (offset >= 0x60 && offset < 0x6a) {
			uint16_t word = io_word(cpu, offset);
			word = (uint16_t) (offset & 1 ? (word & 0xff00) | value : (word & 0x00ff) | (value << 8));
			io_write_word(cpu, offset, word);
		} else if (offset >= 0xe0 && offset < 0xe6) {
			uint16_t word = io_word(cpu, offset);
			word = (uint16_t) (offset & 1 ? (word & 0xff00) | value : (word & 0x00ff) | (value << 8));
			io_write_word(cpu, offset, word);
		} else io_write_byte(cpu, offset, (uint8_t) value);
	} else if (size == 2) io_write_word(cpu, offset, (uint16_t) value);
	else {
		io_write_word(cpu, offset, (uint16_t) (value >> 16));
		io_write_word(cpu, offset + 2, (uint16_t) value);
	}
}

static uint32_t frt_distance(uint16_t from, uint16_t to) {
	uint32_t distance = (uint16_t) (to - from);
	return distance ? distance : 0x10000;
}

static void frt_count(struct karashi_sh2 *cpu, uint32_t ticks) {
	while (ticks) {
		uint32_t to_a = frt_distance(cpu->frt_counter, cpu->frt_compare[0]);
		uint32_t to_b = frt_distance(cpu->frt_counter, cpu->frt_compare[1]);
		uint32_t to_overflow = 0x10000u - cpu->frt_counter;
		uint32_t step = ticks;
		if (to_a < step) step = to_a;
		if (to_b < step) step = to_b;
		if (to_overflow < step) step = to_overflow;
		cpu->frt_counter = (uint16_t) (cpu->frt_counter + step);
		ticks -= step;
		if (step == to_overflow) cpu->frt_status |= FTCSR_OVF;
		if (step == to_b) cpu->frt_status |= FTCSR_OCFB;
		if (step == to_a) {
			cpu->frt_status |= FTCSR_OCFA;
			if (cpu->frt_status & FTCSR_CCLRA) {
				uint32_t period = cpu->frt_compare[0];
				cpu->frt_counter = 0;
				if (period && ticks > period) {
					if (cpu->frt_compare[1] && cpu->frt_compare[1] <= period) cpu->frt_status |= FTCSR_OCFB;
					ticks = (ticks - 1) % period + 1;
				}
			}
		}
	}
}

static void advance_timers(struct karashi_sh2 *cpu, unsigned cycles) {
	static const uint16_t wdt_divider[8] = {2, 64, 128, 256, 512, 1024, 4096, 8192};
	unsigned select = cpu->frt_control & 3;

	serial_advance(cpu, cycles);
	if (select != 3) {
		unsigned divider = 8u << (select * 2);
		uint32_t ticks;
		cpu->frt_clock += cycles;
		if (cpu->frt_clock >= divider) {
			ticks = cpu->frt_clock / divider;
			cpu->frt_clock %= divider;
			frt_count(cpu, ticks);
		}
	}
	if (cpu->wdt_control & WTCSR_TME) {
		unsigned divider = wdt_divider[cpu->wdt_control & 7];
		uint32_t count;
		cpu->wdt_clock += cycles;
		count = cpu->wdt_counter + cpu->wdt_clock / divider;
		cpu->wdt_clock %= divider;
		cpu->wdt_counter = (uint8_t) count;
		if (count > 0xff) {
			if (cpu->wdt_control & WTCSR_INTERVAL) cpu->wdt_reset |= 0x80;
			else cpu->wdt_control |= WTCSR_OVF;
		}
	}
}

static uint32_t timer_limit(const struct karashi_sh2 *cpu) {
	static const uint16_t wdt_divider[8] = {2, 64, 128, 256, 512, 1024, 4096, 8192};
	uint64_t limit = 1u << 20;
	unsigned select = cpu->frt_control & 3;

	if (select != 3 && (cpu->frt_enable & 0x0e)) {
		uint64_t divider = 8u << (select * 2);
		uint64_t ticks = frt_distance(cpu->frt_counter, cpu->frt_compare[0]);
		uint64_t other = frt_distance(cpu->frt_counter, cpu->frt_compare[1]);
		uint64_t overflow = 0x10000u - cpu->frt_counter;
		uint64_t cycles;
		if (other < ticks) ticks = other;
		if (overflow < ticks) ticks = overflow;
		cycles = ticks * divider - cpu->frt_clock;
		if (cycles < limit) limit = cycles;
	}
	if (cpu->wdt_control & WTCSR_TME) {
		uint64_t cycles = (uint64_t) (256u - cpu->wdt_counter) * wdt_divider[cpu->wdt_control & 7] - cpu->wdt_clock;
		if (cycles < limit) limit = cycles;
	}
	if (cpu->serial_busy && cpu->serial_countdown < limit) limit = cpu->serial_countdown;
	return limit ? (uint32_t) limit : 1;
}

static void flush_timers(struct karashi_sh2 *cpu) {
	uint32_t debt = cpu->timer_debt;

	if (debt) {
		cpu->timer_debt = 0;
		advance_timers(cpu, debt);
		cpu->interrupt_check = true;
	}
	cpu->timer_limit = timer_limit(cpu);
}

static void io_write(struct karashi_sh2 *cpu, unsigned offset, unsigned size, uint32_t value) {
	flush_timers(cpu);
	cpu->interrupt_check = true;
	io_store(cpu, offset, size, value);
	cpu->timer_limit = timer_limit(cpu);
}

static unsigned pending_interrupt(const struct karashi_sh2 *cpu, unsigned *vector) {
	unsigned level = cpu->irl;
	unsigned priority;
	unsigned channel;

	*vector = 64 + cpu->irl / 2;
	priority = cpu->priority_a >> 12;
	if ((cpu->divide_control & (DVCR_OVF | DVCR_OVFIE)) == (DVCR_OVF | DVCR_OVFIE) && priority > level) {
		level = priority;
		*vector = cpu->divide_vector & 0x7f;
	}
	priority = (cpu->priority_a >> 8) & 15;
	for (channel = 0; channel < 2; channel++) {
		if ((cpu->dma[channel].control & (CHCR_TE | CHCR_IE)) == (CHCR_TE | CHCR_IE) && priority > level) {
			level = priority;
			*vector = cpu->dma[channel].vector & 0x7f;
		}
	}
	priority = (cpu->priority_a >> 4) & 15;
	if ((cpu->wdt_control & (WTCSR_OVF | WTCSR_INTERVAL)) == WTCSR_OVF && priority > level) {
		level = priority;
		*vector = (cpu->vector_wdt >> 8) & 0x7f;
	}
	priority = cpu->priority_b >> 12;
	if (priority > level) {
		uint8_t status = cpu->serial[4];
		uint8_t control = cpu->serial[2];
		if ((status & SSR_ERRORS) && (control & SCR_RIE)) {
			level = priority;
			*vector = (cpu->vector_a >> 8) & 0x7f;
		} else if ((status & SSR_RDRF) && (control & SCR_RIE)) {
			level = priority;
			*vector = cpu->vector_a & 0x7f;
		} else if ((status & SSR_TDRE) && (control & SCR_TIE)) {
			level = priority;
			*vector = (cpu->vector_b >> 8) & 0x7f;
		} else if ((status & SSR_TEND) && (control & SCR_TEIE)) {
			level = priority;
			*vector = cpu->vector_b & 0x7f;
		}
	}
	priority = (cpu->priority_b >> 8) & 15;
	if (priority > level) {
		if ((cpu->frt_status & FTCSR_OCFA) && (cpu->frt_enable & 0x08)) {
			level = priority;
			*vector = cpu->vector_c & 0x7f;
		} else if ((cpu->frt_status & FTCSR_OCFB) && (cpu->frt_enable & 0x04)) {
			level = priority;
			*vector = cpu->vector_c & 0x7f;
		} else if ((cpu->frt_status & FTCSR_OVF) && (cpu->frt_enable & 0x02)) {
			level = priority;
			*vector = (cpu->vector_d >> 8) & 0x7f;
		}
	}
	return level;
}

static int32_t sign8(uint32_t value) {
	return (int8_t) value;
}

static int32_t sign12(uint32_t value) {
	value &= 0xfff;
	return value & 0x800 ? (int32_t) (value | 0xfffff000) : (int32_t) value;
}

static void set_t(struct karashi_sh2 *cpu, bool value) {
	if (value) cpu->sr |= SH2_T;
	else cpu->sr &= ~SH2_T;
}

static void delay(struct karashi_sh2 *cpu, uint32_t target) {
	cpu->delay_target = target;
	cpu->delay_pending = true;
}

static unsigned take_exception(struct karashi_sh2 *cpu, unsigned vector, uint32_t saved_pc, unsigned cycles) {
	uint32_t saved_sr = cpu->sr;

	cpu->address_error = false;
	cpu->r[15] -= 4;
	write32(cpu, cpu->r[15], saved_sr);
	cpu->r[15] -= 4;
	write32(cpu, cpu->r[15], saved_pc);
	cpu->pc = read32(cpu, cpu->vbr + vector * 4);
	if (cpu->address_error) cpu->fault = KARASHI_SH2_FAULT_ADDRESS;
	cpu->address_error = false;
	cpu->delay_pending = false;
	cpu->stopped = false;
	cpu->interrupt_check = true;
	return cycles;
}

static uint32_t add_carry(struct karashi_sh2 *cpu, uint32_t destination, uint32_t source) {
	uint64_t result = (uint64_t) destination + source + ((cpu->sr & SH2_T) != 0);

	set_t(cpu, result > UINT32_MAX);
	return (uint32_t) result;
}

static uint32_t subtract_borrow(struct karashi_sh2 *cpu, uint32_t destination, uint32_t source) {
	unsigned borrow = (cpu->sr & SH2_T) != 0;
	uint32_t result = destination - source - borrow;

	set_t(cpu, (uint64_t) source + borrow > destination);
	return result;
}

static void shift_one(struct karashi_sh2 *cpu, unsigned reg, bool left, bool arithmetic, bool rotate, bool carry) {
	uint32_t value = cpu->r[reg];
	bool old_t = (cpu->sr & SH2_T) != 0;
	bool bit = left ? (value & 0x80000000) != 0 : (value & 1) != 0;

	if (left) value <<= 1;
	else value = arithmetic ? (uint32_t) ((int32_t) value >> 1) : value >> 1;
	if (rotate) {
		if (left) value |= carry ? old_t : bit;
		else if (carry ? old_t : bit) value |= 0x80000000;
	}
	cpu->r[reg] = value;
	set_t(cpu, bit);
}

static unsigned illegal(struct karashi_sh2 *cpu) {
	if (cpu->fault == KARASHI_SH2_FAULT_NONE) cpu->fault = KARASHI_SH2_FAULT_ILLEGAL;
	return 1;
}

static bool changes_pc_in_delay_slot(uint16_t opcode) {
	if (opcode == 0x000b || opcode == 0x002b) return true;
	if ((opcode & 0xf0ff) == 0x0003 || (opcode & 0xf0ff) == 0x0023) return true;
	if ((opcode & 0xf0ff) == 0x400b || (opcode & 0xf0ff) == 0x402b) return true;
	if ((opcode >> 12) == 10 || (opcode >> 12) == 11 || (opcode >> 8) == 0xc3) return true;
	return (opcode >> 8) == 0x89 || (opcode >> 8) == 0x8b
	       || (opcode >> 8) == 0x8d || (opcode >> 8) == 0x8f;
}

static void divide_step(struct karashi_sh2 *cpu, unsigned n, unsigned m) {
	bool old_q = (cpu->sr & SH2_Q) != 0;
	bool q = (cpu->r[n] & 0x80000000) != 0;
	bool divisor_negative = (cpu->sr & SH2_M) != 0;
	uint32_t previous;
	bool carry_or_borrow;

	cpu->r[n] = cpu->r[n] << 1 | ((cpu->sr & SH2_T) != 0);
	previous = cpu->r[n];
	if (!old_q && !divisor_negative) {
		cpu->r[n] -= cpu->r[m];
		carry_or_borrow = cpu->r[n] > previous;
		q = q ? !carry_or_borrow : carry_or_borrow;
	} else if (!old_q && divisor_negative) {
		cpu->r[n] += cpu->r[m];
		carry_or_borrow = cpu->r[n] < previous;
		q = q ? carry_or_borrow : !carry_or_borrow;
	} else if (!divisor_negative) {
		cpu->r[n] += cpu->r[m];
		carry_or_borrow = cpu->r[n] < previous;
		q = q ? !carry_or_borrow : carry_or_borrow;
	} else {
		cpu->r[n] -= cpu->r[m];
		carry_or_borrow = cpu->r[n] > previous;
		q = q ? carry_or_borrow : !carry_or_borrow;
	}
	if (q) cpu->sr |= SH2_Q;
	else cpu->sr &= ~SH2_Q;
	set_t(cpu, q == divisor_negative);
}

static unsigned accumulate_long(struct karashi_sh2 *cpu, unsigned n, unsigned m) {
	int64_t left = (int32_t) read32(cpu, cpu->r[n]);
	int64_t right;
	int64_t result;
	uint64_t stored;

	cpu->r[n] += 4;
	right = (int32_t) read32(cpu, cpu->r[m]);
	cpu->r[m] += 4;
	if (cpu->sr & SH2_S) {
		uint64_t raw = (uint64_t) (cpu->mach & 0xffff) << 32 | cpu->macl;
		int64_t accumulator = (int64_t) (raw & ((UINT64_C(1) << 47) - 1));

		if (raw & (UINT64_C(1) << 47)) accumulator -= INT64_C(1) << 47;

		result = accumulator + left * right;
		if (result > INT64_C(140737488355327)) result = INT64_C(140737488355327);
		if (result < -INT64_C(140737488355328)) result = -INT64_C(140737488355328);
		stored = (uint64_t) result;
	} else {
		stored = ((uint64_t) cpu->mach << 32 | cpu->macl) + (uint64_t) (left * right);
	}
	cpu->mach = (uint32_t) (stored >> 32);
	cpu->macl = (uint32_t) stored;
	return 3;
}

static unsigned accumulate_word(struct karashi_sh2 *cpu, unsigned n, unsigned m) {
	int64_t left = (int16_t) read16(cpu, cpu->r[n]);
	int64_t right;
	int64_t product;

	cpu->r[n] += 2;
	right = (int16_t) read16(cpu, cpu->r[m]);
	cpu->r[m] += 2;
	product = left * right;
	if (cpu->sr & SH2_S) {
		int64_t result = (int32_t) cpu->macl + product;

		if (result > INT32_MAX) {
			cpu->macl = INT32_MAX;
			cpu->mach |= 1;
		} else if (result < INT32_MIN) {
			cpu->macl = (uint32_t) INT32_MIN;
			cpu->mach |= 1;
		} else cpu->macl = (uint32_t) result;
	} else {
		uint64_t result = ((uint64_t) cpu->mach << 32 | cpu->macl) + (uint64_t) product;

		cpu->mach = (uint32_t) (result >> 32);
		cpu->macl = (uint32_t) result;
	}
	return 3;
}

static unsigned group0(struct karashi_sh2 *cpu, uint16_t opcode, unsigned n) {
	unsigned m = opcode >> 4 & 15;

	if (opcode == 0x0008) { cpu->sr &= ~SH2_T; return 1; }
	if (opcode == 0x0009) return 1;
	if (opcode == 0x000b) {
		delay(cpu, cpu->pr);
		return 2;
	}
	if (opcode == 0x002b) {
		uint32_t target = read32(cpu, cpu->r[15]);
		cpu->r[15] += 4;
		cpu->sr = read32(cpu, cpu->r[15]) & SH2_SR_MASK;
		cpu->interrupt_check = true;
		cpu->r[15] += 4;
		delay(cpu, target);
		return 4;
	}
	if (opcode == 0x0018) { cpu->sr |= SH2_T; return 1; }
	if (opcode == 0x0019) { cpu->sr &= ~(SH2_M | SH2_Q | SH2_T); return 1; }
	if (opcode == 0x001b) {
		cpu->stopped = true;
		return 3;
	}
	if (opcode == 0x0028) { cpu->mach = cpu->macl = 0; return 1; }
	if ((opcode & 0xf0ff) == 0x0003) {
		cpu->pr = cpu->pc + 2;
		delay(cpu, cpu->pc + 2 + cpu->r[n]);
		return 2;
	}
	if ((opcode & 0xf0ff) == 0x0023) {
		delay(cpu, cpu->pc + 2 + cpu->r[n]);
		return 2;
	}
	switch (opcode & 0xf00f) {
		case 0x0004: write8(cpu, cpu->r[0] + cpu->r[n], (uint8_t) cpu->r[m]); return 1;
		case 0x0005: write16(cpu, cpu->r[0] + cpu->r[n], (uint16_t) cpu->r[m]); return 1;
		case 0x0006: write32(cpu, cpu->r[0] + cpu->r[n], cpu->r[m]); return 1;
		case 0x0007: cpu->macl = cpu->r[n] * cpu->r[m]; return 2;
		case 0x000c: cpu->r[n] = (uint32_t) (int32_t) (int8_t) read8(cpu, cpu->r[0] + cpu->r[m]); return 1;
		case 0x000d: cpu->r[n] = (uint32_t) (int32_t) (int16_t) read16(cpu, cpu->r[0] + cpu->r[m]); return 1;
		case 0x000e: cpu->r[n] = read32(cpu, cpu->r[0] + cpu->r[m]); return 1;
		case 0x000f: return accumulate_long(cpu, n, m);
		default: break;
	}
	switch (opcode & 0x00ff) {
		case 0x02: cpu->r[n] = cpu->sr; return 1;
		case 0x0a: cpu->r[n] = cpu->mach; return 1;
		case 0x12: cpu->r[n] = cpu->gbr; return 1;
		case 0x1a: cpu->r[n] = cpu->macl; return 1;
		case 0x22: cpu->r[n] = cpu->vbr; return 1;
		case 0x29: cpu->r[n] = cpu->sr & SH2_T ? 1 : 0; return 1;
		case 0x2a: cpu->r[n] = cpu->pr; return 1;
		default: return illegal(cpu);
	}
}

static unsigned group2(struct karashi_sh2 *cpu, uint16_t opcode, unsigned n, unsigned m) {
	uint32_t value;

	switch (opcode & 15) {
		case 0: write8(cpu, cpu->r[n], (uint8_t) cpu->r[m]); return 1;
		case 1: write16(cpu, cpu->r[n], (uint16_t) cpu->r[m]); return 1;
		case 2: write32(cpu, cpu->r[n], cpu->r[m]); return 1;
		case 4: value = cpu->r[m]; cpu->r[n] -= 1; write8(cpu, cpu->r[n], (uint8_t) value); return 1;
		case 5: value = cpu->r[m]; cpu->r[n] -= 2; write16(cpu, cpu->r[n], (uint16_t) value); return 1;
		case 6: value = cpu->r[m]; cpu->r[n] -= 4; write32(cpu, cpu->r[n], value); return 1;
		case 7:
			if (cpu->r[n] & 0x80000000) cpu->sr |= SH2_Q;
			else cpu->sr &= ~SH2_Q;
			if (cpu->r[m] & 0x80000000) cpu->sr |= SH2_M;
			else cpu->sr &= ~SH2_M;
			set_t(cpu, ((cpu->sr & SH2_Q) != 0) != ((cpu->sr & SH2_M) != 0));
			return 1;
		case 8: set_t(cpu, !(cpu->r[n] & cpu->r[m])); return 1;
		case 9: cpu->r[n] &= cpu->r[m]; return 1;
		case 10: cpu->r[n] ^= cpu->r[m]; return 1;
		case 11: cpu->r[n] |= cpu->r[m]; return 1;
		case 12:
			value = cpu->r[n] ^ cpu->r[m];
			set_t(cpu, !(value & 0xff) || !(value & 0xff00) || !(value & 0xff0000) || !(value & 0xff000000));
			return 1;
		case 13: cpu->r[n] = cpu->r[n] >> 16 | cpu->r[m] << 16; return 1;
		case 14: cpu->macl = (cpu->r[n] & 0xffff) * (cpu->r[m] & 0xffff); return 2;
		case 15: cpu->macl = (uint32_t) ((int32_t) (int16_t) cpu->r[n] * (int32_t) (int16_t) cpu->r[m]); return 2;
		default: return illegal(cpu);
	}
}

static unsigned group3(struct karashi_sh2 *cpu, uint16_t opcode, unsigned n, unsigned m) {
	uint32_t destination = cpu->r[n];
	uint32_t source = cpu->r[m];
	uint32_t result;
	uint64_t product;
	int64_t signed_product;

	switch (opcode & 15) {
		case 0: set_t(cpu, destination == source); return 1;
		case 2: set_t(cpu, destination >= source); return 1;
		case 3: set_t(cpu, (int32_t) destination >= (int32_t) source); return 1;
		case 4: divide_step(cpu, n, m); return 1;
		case 5:
			product = (uint64_t) destination * source;
			cpu->mach = (uint32_t) (product >> 32);
			cpu->macl = (uint32_t) product;
			return 2;
		case 6: set_t(cpu, destination > source); return 1;
		case 7: set_t(cpu, (int32_t) destination > (int32_t) source); return 1;
		case 8: cpu->r[n] = destination - source; return 1;
		case 10: cpu->r[n] = subtract_borrow(cpu, destination, source); return 1;
		case 11:
			result = destination - source;
			cpu->r[n] = result;
			set_t(cpu, ((destination ^ source) & (destination ^ result) & 0x80000000) != 0);
			return 1;
		case 12: cpu->r[n] = destination + source; return 1;
		case 13:
			signed_product = (int64_t) (int32_t) destination * (int32_t) source;
			cpu->mach = (uint32_t) ((uint64_t) signed_product >> 32);
			cpu->macl = (uint32_t) signed_product;
			return 2;
		case 14: cpu->r[n] = add_carry(cpu, destination, source); return 1;
		case 15:
			result = destination + source;
			cpu->r[n] = result;
			set_t(cpu, (~(destination ^ source) & (destination ^ result) & 0x80000000) != 0);
			return 1;
		default: return illegal(cpu);
	}
}

static unsigned group4(struct karashi_sh2 *cpu, uint16_t opcode, unsigned n) {
	if ((opcode & 0xf00f) == 0x400f) return accumulate_word(cpu, n, opcode >> 4 & 15);
	switch (opcode & 0x00ff) {
		case 0x00: shift_one(cpu, n, true, false, false, false); return 1;
		case 0x01: shift_one(cpu, n, false, false, false, false); return 1;
		case 0x02: cpu->r[n] -= 4; write32(cpu, cpu->r[n], cpu->mach); return 1;
		case 0x03: cpu->r[n] -= 4; write32(cpu, cpu->r[n], cpu->sr); return 2;
		case 0x04: shift_one(cpu, n, true, false, true, false); return 1;
		case 0x05: shift_one(cpu, n, false, false, true, false); return 1;
		case 0x06: cpu->mach = read32(cpu, cpu->r[n]); cpu->r[n] += 4; return 1;
		case 0x07: cpu->sr = read32(cpu, cpu->r[n]) & SH2_SR_MASK; cpu->r[n] += 4; cpu->interrupt_check = true; return 3;
		case 0x08: cpu->r[n] <<= 2; return 1;
		case 0x09: cpu->r[n] >>= 2; return 1;
		case 0x0a: cpu->mach = cpu->r[n]; return 1;
		case 0x0b: cpu->pr = cpu->pc + 2; delay(cpu, cpu->r[n]); return 2;
		case 0x10: cpu->r[n]--; set_t(cpu, cpu->r[n] == 0); return 1;
		case 0x11: set_t(cpu, (int32_t) cpu->r[n] >= 0); return 1;
		case 0x12: cpu->r[n] -= 4; write32(cpu, cpu->r[n], cpu->macl); return 1;
		case 0x13: cpu->r[n] -= 4; write32(cpu, cpu->r[n], cpu->gbr); return 2;
		case 0x16: cpu->macl = read32(cpu, cpu->r[n]); cpu->r[n] += 4; return 1;
		case 0x17: cpu->gbr = read32(cpu, cpu->r[n]); cpu->r[n] += 4; return 3;
		case 0x15: set_t(cpu, (int32_t) cpu->r[n] > 0); return 1;
		case 0x18: cpu->r[n] <<= 8; return 1;
		case 0x19: cpu->r[n] >>= 8; return 1;
		case 0x1b:
			{
				uint8_t value = read8(cpu, cpu->r[n]);
				set_t(cpu, value == 0);
				write8(cpu, cpu->r[n], value | 0x80);
				return 4;
			}
		case 0x1a: cpu->macl = cpu->r[n]; return 1;
		case 0x1e: cpu->gbr = cpu->r[n]; return 1;
		case 0x20: shift_one(cpu, n, true, false, false, false); return 1;
		case 0x21: shift_one(cpu, n, false, true, false, false); return 1;
		case 0x22: cpu->r[n] -= 4; write32(cpu, cpu->r[n], cpu->pr); return 1;
		case 0x23: cpu->r[n] -= 4; write32(cpu, cpu->r[n], cpu->vbr); return 2;
		case 0x24: shift_one(cpu, n, true, false, true, true); return 1;
		case 0x25: shift_one(cpu, n, false, false, true, true); return 1;
		case 0x26: cpu->pr = read32(cpu, cpu->r[n]); cpu->r[n] += 4; return 1;
		case 0x27: cpu->vbr = read32(cpu, cpu->r[n]); cpu->r[n] += 4; return 3;
		case 0x28: cpu->r[n] <<= 16; return 1;
		case 0x29: cpu->r[n] >>= 16; return 1;
		case 0x2a: cpu->pr = cpu->r[n]; return 1;
		case 0x2b: delay(cpu, cpu->r[n]); return 2;
		case 0x0e: cpu->sr = cpu->r[n] & SH2_SR_MASK; cpu->interrupt_check = true; return 1;
		case 0x2e: cpu->vbr = cpu->r[n]; return 1;
		default: return illegal(cpu);
	}
}

static unsigned group6(struct karashi_sh2 *cpu, uint16_t opcode, unsigned n, unsigned m) {
	uint32_t value;

	switch (opcode & 15) {
		case 0: cpu->r[n] = (uint32_t) (int32_t) (int8_t) read8(cpu, cpu->r[m]); return 1;
		case 1: cpu->r[n] = (uint32_t) (int32_t) (int16_t) read16(cpu, cpu->r[m]); return 1;
		case 2: cpu->r[n] = read32(cpu, cpu->r[m]); return 1;
		case 3: cpu->r[n] = cpu->r[m]; return 1;
		case 4:
			value = (uint32_t) (int32_t) (int8_t) read8(cpu, cpu->r[m]);
			if (n != m) cpu->r[m]++;
			cpu->r[n] = value;
			return 1;
		case 5:
			value = (uint32_t) (int32_t) (int16_t) read16(cpu, cpu->r[m]);
			if (n != m) cpu->r[m] += 2;
			cpu->r[n] = value;
			return 1;
		case 6:
			value = read32(cpu, cpu->r[m]);
			if (n != m) cpu->r[m] += 4;
			cpu->r[n] = value;
			return 1;
		case 7: cpu->r[n] = ~cpu->r[m]; return 1;
		case 8: cpu->r[n] = (cpu->r[m] & 0xffff0000) | (cpu->r[m] & 0xff) << 8 | (cpu->r[m] >> 8 & 0xff); return 1;
		case 9: cpu->r[n] = cpu->r[m] << 16 | cpu->r[m] >> 16; return 1;
		case 10: cpu->r[n] = subtract_borrow(cpu, 0, cpu->r[m]); return 1;
		case 11: cpu->r[n] = 0u - cpu->r[m]; return 1;
		case 12: cpu->r[n] = cpu->r[m] & 0xff; return 1;
		case 13: cpu->r[n] = cpu->r[m] & 0xffff; return 1;
		case 14: cpu->r[n] = (uint32_t) (int32_t) (int8_t) cpu->r[m]; return 1;
		case 15: cpu->r[n] = (uint32_t) (int32_t) (int16_t) cpu->r[m]; return 1;
		default: return illegal(cpu);
	}
}

static unsigned group8(struct karashi_sh2 *cpu, uint16_t opcode, unsigned n) {
	int32_t displacement = sign8(opcode) * 2;

	switch (opcode >> 8) {
		case 0x88: set_t(cpu, cpu->r[0] == (uint32_t) sign8(opcode)); return 1;
		case 0x89: if (cpu->sr & SH2_T) cpu->pc += 2 + displacement; return cpu->sr & SH2_T ? 3 : 1;
		case 0x8b: if (!(cpu->sr & SH2_T)) cpu->pc += 2 + displacement; return cpu->sr & SH2_T ? 1 : 3;
		case 0x8d: if (cpu->sr & SH2_T) delay(cpu, cpu->pc + 2 + displacement); return cpu->sr & SH2_T ? 2 : 1;
		case 0x8f: if (!(cpu->sr & SH2_T)) delay(cpu, cpu->pc + 2 + displacement); return cpu->sr & SH2_T ? 1 : 2;
		default:
			n = (opcode >> 4) & 15;
			switch (opcode >> 8) {
				case 0x80: write8(cpu, cpu->r[n] + (opcode & 15), (uint8_t) cpu->r[0]); return 1;
				case 0x81: write16(cpu, cpu->r[n] + (opcode & 15) * 2, (uint16_t) cpu->r[0]); return 1;
				case 0x84: cpu->r[0] = (uint32_t) (int32_t) (int8_t) read8(cpu, cpu->r[n] + (opcode & 15)); return 1;
				case 0x85: cpu->r[0] = (uint32_t) (int32_t) (int16_t) read16(cpu, cpu->r[n] + (opcode & 15) * 2); return 1;
				default: break;
			}
			return illegal(cpu);
	}
}

static unsigned group12(struct karashi_sh2 *cpu, uint16_t opcode, uint32_t code_base) {
	uint32_t displacement = opcode & 0xff;
	uint32_t address;
	uint8_t value;

	switch (opcode >> 8) {
		case 0xc0: write8(cpu, cpu->gbr + displacement, (uint8_t) cpu->r[0]); return 1;
		case 0xc1: write16(cpu, cpu->gbr + displacement * 2, (uint16_t) cpu->r[0]); return 1;
		case 0xc2: write32(cpu, cpu->gbr + displacement * 4, cpu->r[0]); return 1;
		case 0xc3: return take_exception(cpu, displacement, cpu->pc, 6);
		case 0xc4: cpu->r[0] = (uint32_t) (int32_t) (int8_t) read8(cpu, cpu->gbr + displacement); return 1;
		case 0xc5: cpu->r[0] = (uint32_t) (int32_t) (int16_t) read16(cpu, cpu->gbr + displacement * 2); return 1;
		case 0xc6: cpu->r[0] = read32(cpu, cpu->gbr + displacement * 4); return 1;
		case 0xc7: cpu->r[0] = (code_base & ~3u) + displacement * 4; return 1;
		case 0xc8: set_t(cpu, !(cpu->r[0] & displacement)); return 1;
		case 0xc9: cpu->r[0] &= displacement; return 1;
		case 0xca: cpu->r[0] ^= displacement; return 1;
		case 0xcb: cpu->r[0] |= displacement; return 1;
		case 0xcc: set_t(cpu, !(read8(cpu, cpu->gbr + cpu->r[0]) & displacement)); return 3;
		case 0xcd:
		case 0xce:
		case 0xcf:
			address = cpu->gbr + cpu->r[0];
			value = read8(cpu, address);
			if ((opcode >> 8) == 0xcd) value &= (uint8_t) displacement;
			else if ((opcode >> 8) == 0xce) value ^= (uint8_t) displacement;
			else value |= (uint8_t) displacement;
			write8(cpu, address, value);
			return 3;
		default: return illegal(cpu);
	}
}

void karashi_sh2_bind_region(struct karashi_sh2 *cpu, unsigned region) {
	struct karashi_sh2_area area = {
		cpu->bus.direct[region & 31], cpu->bus.direct_mask[region & 31], cpu->bus.direct_write[region & 31],
		cpu->bus.entries[0][region & 31], cpu->bus.marks[region & 31]
	};

	cpu->area[region & 31] = area;
	area.entries = cpu->bus.entries[1][region & 31];
	cpu->area[(region & 31) | 0x20] = area;
}

void karashi_sh2_bind(struct karashi_sh2 *cpu) {
	const struct karashi_sh2_area cache = {
		cpu->cache_ram, KARASHI_SH2_CACHE_RAM - 1, KARASHI_SH2_STORE_PLAIN, cpu->bus.cache_entries, cpu->bus.cache_marks
	};
	unsigned region;

	for (region = 0; region < 32; region++) {
		karashi_sh2_bind_region(cpu, region);
		cpu->area[region | 0xc0] = cache;
	}
}

void karashi_sh2_init(struct karashi_sh2 *cpu, const struct karashi_sh2_bus *bus) {
	memset(cpu, 0, sizeof(*cpu));
	if (bus) cpu->bus = *bus;
	karashi_sh2_reset(cpu);
}

void karashi_sh2_reset(struct karashi_sh2 *cpu) {
	struct karashi_sh2_bus bus = cpu->bus;
	struct karashi_sh2_jit *jit = cpu->jit;

	karashi_sh2_jit_flush(jit);
	memset(cpu, 0, sizeof(*cpu));
	cpu->bus = bus;
	cpu->jit = jit;
	karashi_sh2_bind(cpu);
	cpu->sr = SH2_I;
	cpu->frt_enable = 0x01;
	cpu->frt_compare[0] = cpu->frt_compare[1] = 0xffff;
	cpu->frt_output = 0xe0;
	cpu->wdt_reset = 0x1f;
	cpu->serial[1] = 0xff;
	cpu->serial[3] = 0xff;
	cpu->serial[4] = 0x84;
	cpu->interrupt_check = true;
	karashi_sh2_forget_loops(cpu);
	cpu->pc = read32(cpu, 0);
	cpu->r[15] = read32(cpu, 4);
	if (cpu->address_error) cpu->fault = KARASHI_SH2_FAULT_ADDRESS;
	cpu->address_error = false;
}

void karashi_sh2_start(struct karashi_sh2 *cpu, uint32_t entry, uint32_t stack, uint32_t vectors, uint32_t base) {
	cpu->pc = entry;
	cpu->r[15] = stack;
	cpu->vbr = vectors;
	cpu->gbr = base;
	cpu->fault = KARASHI_SH2_FAULT_NONE;
	cpu->cache_control = 1;
}

bool karashi_sh2_interrupt_ready(const struct karashi_sh2 *cpu) {
	unsigned vector;
	return pending_interrupt(cpu, &vector) > ((cpu->sr & SH2_I) >> 4);
}

static void let_pass(struct karashi_sh2 *cpu, uint64_t target) {
	uint64_t passed = target - cpu->cycles;

	cpu->cycles = target;
	if (passed < cpu->timer_limit - cpu->timer_debt) {
		cpu->timer_debt += (uint32_t) passed;
		return;
	}
	flush_timers(cpu);
	advance_timers(cpu, (unsigned) passed);
	cpu->timer_limit = timer_limit(cpu);
	cpu->interrupt_check = true;
}

uint64_t karashi_sh2_next_event(const struct karashi_sh2 *cpu) {
	return cpu->cycles + (cpu->timer_limit > cpu->timer_debt ? cpu->timer_limit - cpu->timer_debt : 0);
}

void karashi_sh2_wait(struct karashi_sh2 *cpu, uint64_t target) {
	if (target > cpu->cycles) let_pass(cpu, target);
}

void karashi_sh2_forget_loops(struct karashi_sh2 *cpu) {
	cpu->polling = false;
	cpu->poll_pc = 1;
	cpu->storing = KARASHI_SH2_STORING_ROUNDS;
	cpu->delay_loop_pc = 1;
	cpu->timer_limit = timer_limit(cpu);
}

#define BUSY_ROUNDS 64

static bool delay_loop(struct karashi_sh2 *cpu, uint32_t target, uint32_t branch_pc) {
	uint16_t branch = read16(cpu, branch_pc);
	unsigned reg = 16;
	unsigned cost = 0;
	uint32_t address;

	if ((branch >> 8) == 0x8b) cost = 3;
	else if ((branch >> 8) == 0x8f && read16(cpu, branch_pc + 2) == 0x0009) cost = 3;
	else return false;
	for (address = target; address < branch_pc; address += 2) {
		uint16_t opcode = read16(cpu, address);
		if (opcode == 0x0009) cost++;
		else if ((opcode & 0xf0ff) == 0x4010 && reg == 16) {
			reg = (opcode >> 8) & 15;
			cost++;
		} else return false;
	}
	if (reg == 16 || cpu->address_error) {
		cpu->address_error = false;
		return false;
	}
	cpu->delay_loop_pc = target;
	cpu->delay_loop_reg = (uint8_t) reg;
	cpu->delay_loop_cost = (uint8_t) cost;
	return true;
}

static void remember_loop(struct karashi_sh2 *cpu, uint32_t target, uint32_t status, uint32_t rounds) {
	cpu->poll_pc = target;
	cpu->poll_sr = status;
	cpu->poll_stores = cpu->stores;
	cpu->storing = rounds;
	memcpy(cpu->poll_regs, cpu->r, sizeof(cpu->poll_regs));
}

static void rest_storing(struct karashi_sh2 *cpu) {
	struct karashi_sh2_watch watch;

	cpu->polling = karashi_sh2_watch_loop(cpu, &watch);
	if (cpu->polling) cpu->storing = 1;
	else remember_loop(cpu, cpu->pc, cpu->sr, BUSY_ROUNDS);
}

static void back_edge(struct karashi_sh2 *cpu, uint32_t target, uint32_t branch_pc) {
	if (cpu->poll_pc == target) {
		bool same = cpu->sr == cpu->poll_sr && !memcmp(cpu->r, cpu->poll_regs, sizeof(cpu->r));
		if (same && cpu->stores == cpu->poll_stores) {
			cpu->polling = true;
		} else if (cpu->delay_loop_pc == target || delay_loop(cpu, target, branch_pc)) {
			uint32_t remaining = cpu->r[cpu->delay_loop_reg];
			uint64_t room = cpu->budget > cpu->cycles ? (cpu->budget - cpu->cycles) / cpu->delay_loop_cost : 0;
			uint64_t skip = remaining > 1 ? remaining - 1 : 0;
			if (skip > room) skip = room;
			if (skip && !karashi_sh2_interrupt_ready(cpu)) {
				cpu->r[cpu->delay_loop_reg] -= (uint32_t) skip;
				karashi_sh2_wait(cpu, cpu->cycles + skip * cpu->delay_loop_cost);
			}
		} else if (cpu->stores != cpu->poll_stores) {
			if (--cpu->storing) {
				remember_loop(cpu, target, cpu->sr, cpu->storing);
				return;
			}
			if (same) {
				rest_storing(cpu);
				return;
			}
		}
	}
	remember_loop(cpu, target, cpu->sr, KARASHI_SH2_STORING_ROUNDS);
}

void karashi_sh2_skip_idle(struct karashi_sh2 *cpu, uint64_t target) {
	if (!cpu->idle) return;
	cpu->idle = false;
	if (cpu->interrupt_check) cpu->interrupt_check = karashi_sh2_interrupt_ready(cpu);
	if (target > cpu->cycles && !cpu->interrupt_check) let_pass(cpu, target);
}

void karashi_sh2_set_irl(struct karashi_sh2 *cpu, unsigned level) {
	if (cpu->irl != (level & 15)) cpu->interrupt_check = true;
	cpu->irl = (uint8_t) (level & 15);
}

#if defined(__GNUC__)
#define FAST_PATH inline __attribute__((always_inline))
#else
#define FAST_PATH inline
#endif

static FAST_PATH unsigned execute(struct karashi_sh2 *cpu) {
	uint16_t opcode;
	uint32_t instruction_pc;
	uint32_t code_base;
	uint32_t delayed_target = cpu->delay_target;
	bool finish_delay = cpu->delay_pending;
	unsigned n;
	unsigned m;
	unsigned cycles;
	unsigned vector;
	unsigned level;

	if (cpu->fault != KARASHI_SH2_FAULT_NONE) return 0;
	if (!finish_delay && cpu->interrupt_check) {
		level = pending_interrupt(cpu, &vector);
		cpu->interrupt_check = level > ((cpu->sr & SH2_I) >> 4);
		if (cpu->interrupt_check) {
			cycles = take_exception(cpu, vector, cpu->pc, 13);
			cpu->sr = (cpu->sr & ~SH2_I) | (level << 4);
			cpu->cycles += cycles;
			return cycles;
		}
	}
	if (cpu->stopped) {
		cpu->cycles += 4;
		cpu->timer_debt += 4;
		if (cpu->timer_debt >= cpu->timer_limit) flush_timers(cpu);
		return 4;
	}
	cpu->delay_pending = false;
	instruction_pc = cpu->pc;
	{
		const uint8_t *code = cpu->pc & 1 ? NULL : direct(cpu, cpu->pc);
		opcode = code ? (uint16_t) ((uint16_t) code[0] << 8 | code[1]) : read16(cpu, cpu->pc);
	}
	cpu->opcode = opcode;
	cpu->pc += 2;
	if (cpu->address_error) {
		cycles = take_exception(cpu, 9, cpu->pc, 5);
		cpu->cycles += cycles;
		return cycles;
	}
	if (finish_delay && changes_pc_in_delay_slot(opcode)) {
		cycles = take_exception(cpu, 6, delayed_target, 5);
		cpu->cycles += cycles;
		return cycles;
	}
	n = opcode >> 8 & 15;
	m = opcode >> 4 & 15;
	code_base = finish_delay ? delayed_target + 2 : instruction_pc + 4;
	switch (opcode >> 12) {
		case 0: cycles = group0(cpu, opcode, n); break;
		case 1: write32(cpu, cpu->r[n] + (opcode & 15) * 4, cpu->r[m]); cycles = 1; break;
		case 2: cycles = group2(cpu, opcode, n, m); break;
		case 3: cycles = group3(cpu, opcode, n, m); break;
		case 4: cycles = group4(cpu, opcode, n); break;
		case 5: cpu->r[n] = read32(cpu, cpu->r[m] + (opcode & 15) * 4); cycles = 1; break;
		case 6: cycles = group6(cpu, opcode, n, m); break;
		case 7: cpu->r[n] += (uint32_t) sign8(opcode); cycles = 1; break;
		case 8: cycles = group8(cpu, opcode, n); break;
		case 9: cpu->r[n] = (uint32_t) (int32_t) (int16_t) read16(cpu, code_base + (opcode & 0xff) * 2); cycles = 1; break;
		case 10:
			delay(cpu, instruction_pc + 4 + (uint32_t) (sign12(opcode) * 2));
			cpu->idle = opcode == 0xaffe && read16(cpu, cpu->pc) == 0x0009;
			cycles = 2;
			break;
		case 11: cpu->pr = instruction_pc + 4; delay(cpu, cpu->pr + (uint32_t) (sign12(opcode) * 2)); cycles = 2; break;
		case 12: cycles = group12(cpu, opcode, code_base); break;
		case 13: cpu->r[n] = read32(cpu, (code_base & ~3u) + (opcode & 0xff) * 4); cycles = 1; break;
		case 14: cpu->r[n] = (uint32_t) sign8(opcode); cycles = 1; break;
		default: cycles = illegal(cpu); break;
	}
	if (cpu->fault == KARASHI_SH2_FAULT_ILLEGAL) {
		cpu->fault = KARASHI_SH2_FAULT_NONE;
		cycles = take_exception(cpu, finish_delay ? 6 : 4, finish_delay ? delayed_target : instruction_pc, 5);
		finish_delay = false;
	} else if (cpu->address_error) {
		cycles = take_exception(cpu, 9, finish_delay ? delayed_target : cpu->pc, 5);
		finish_delay = false;
	}
	if (finish_delay) cpu->pc = delayed_target;
	cpu->cycles += cycles;
	cpu->timer_debt += cycles;
	if (cpu->timer_debt >= cpu->timer_limit) flush_timers(cpu);
	if (cpu->pc < instruction_pc && instruction_pc - cpu->pc <= 48 && cpu->fault == KARASHI_SH2_FAULT_NONE) {
		back_edge(cpu, cpu->pc, finish_delay ? instruction_pc - 2 : instruction_pc);
	}
	return cycles;
}

bool karashi_sh2_save(const struct karashi_sh2 *cpu, struct karashi_state_writer *writer) {
	unsigned index;

	for (index = 0; index < 16; index++) karashi_state_write_u32(writer, cpu->r[index]);
	karashi_state_write_u32(writer, cpu->pc);
	karashi_state_write_u32(writer, cpu->pr);
	karashi_state_write_u32(writer, cpu->gbr);
	karashi_state_write_u32(writer, cpu->vbr);
	karashi_state_write_u32(writer, cpu->mach);
	karashi_state_write_u32(writer, cpu->macl);
	karashi_state_write_u32(writer, cpu->sr);
	karashi_state_write_u32(writer, cpu->delay_target);
	karashi_state_write_u64(writer, cpu->cycles);
	karashi_state_write_u8(writer, (uint8_t) cpu->fault);
	karashi_state_write_bool(writer, cpu->delay_pending);
	karashi_state_write_bool(writer, cpu->stopped);
	karashi_state_write_u8(writer, cpu->irl);
	karashi_state_write_u32(writer, cpu->divisor);
	karashi_state_write_u32(writer, cpu->dividend_high);
	karashi_state_write_u32(writer, cpu->dividend_low);
	karashi_state_write_u32(writer, cpu->divide_vector);
	karashi_state_write_u16(writer, cpu->divide_control);
	for (index = 0; index < 2; index++) {
		karashi_state_write_u32(writer, cpu->dma[index].source);
		karashi_state_write_u32(writer, cpu->dma[index].destination);
		karashi_state_write_u32(writer, cpu->dma[index].count);
		karashi_state_write_u32(writer, cpu->dma[index].control);
		karashi_state_write_u32(writer, cpu->dma[index].vector);
		karashi_state_write_u8(writer, cpu->dma[index].request);
	}
	karashi_state_write_u16(writer, cpu->dma_operation);
	karashi_state_write_u16(writer, cpu->frt_counter);
	karashi_state_write_u16(writer, cpu->frt_compare[0]);
	karashi_state_write_u16(writer, cpu->frt_compare[1]);
	karashi_state_write_u8(writer, cpu->frt_enable);
	karashi_state_write_u8(writer, cpu->frt_status);
	karashi_state_write_u8(writer, cpu->frt_control);
	karashi_state_write_u8(writer, cpu->frt_output);
	karashi_state_write_u8(writer, cpu->frt_temp);
	karashi_state_write_u32(writer, cpu->frt_clock);
	karashi_state_write_u8(writer, cpu->wdt_control);
	karashi_state_write_u8(writer, cpu->wdt_counter);
	karashi_state_write_u8(writer, cpu->wdt_reset);
	karashi_state_write_u32(writer, cpu->wdt_clock);
	karashi_state_write_u16(writer, cpu->interrupt_control);
	karashi_state_write_u16(writer, cpu->priority_a);
	karashi_state_write_u16(writer, cpu->priority_b);
	karashi_state_write_u16(writer, cpu->vector_a);
	karashi_state_write_u16(writer, cpu->vector_b);
	karashi_state_write_u16(writer, cpu->vector_c);
	karashi_state_write_u16(writer, cpu->vector_d);
	karashi_state_write_u16(writer, cpu->vector_wdt);
	karashi_state_write_u8(writer, cpu->cache_control);
	karashi_state_write_bytes(writer, cpu->serial, sizeof(cpu->serial));
	karashi_state_write_u8(writer, cpu->serial_shift);
	karashi_state_write_bool(writer, cpu->serial_busy);
	karashi_state_write_u32(writer, cpu->serial_countdown);
	karashi_state_write_u32(writer, cpu->timer_debt);
	for (index = 0; index < 8; index++) karashi_state_write_u16(writer, cpu->bus_control[index]);
	for (index = 0; index < 16; index++) karashi_state_write_u32(writer, cpu->break_control[index]);
	return karashi_state_write_bytes(writer, cpu->cache_ram, sizeof(cpu->cache_ram));
}

bool karashi_sh2_load(struct karashi_sh2 *cpu, struct karashi_state_reader *reader) {
	unsigned index;
	uint8_t fault;
	bool loaded = true;

	for (index = 0; index < 16; index++) loaded = karashi_state_read_u32(reader, &cpu->r[index]) && loaded;
	loaded = karashi_state_read_u32(reader, &cpu->pc) && loaded;
	loaded = karashi_state_read_u32(reader, &cpu->pr) && loaded;
	loaded = karashi_state_read_u32(reader, &cpu->gbr) && loaded;
	loaded = karashi_state_read_u32(reader, &cpu->vbr) && loaded;
	loaded = karashi_state_read_u32(reader, &cpu->mach) && loaded;
	loaded = karashi_state_read_u32(reader, &cpu->macl) && loaded;
	loaded = karashi_state_read_u32(reader, &cpu->sr) && loaded;
	loaded = karashi_state_read_u32(reader, &cpu->delay_target) && loaded;
	loaded = karashi_state_read_u64(reader, &cpu->cycles) && loaded;
	loaded = karashi_state_read_u8(reader, &fault) && loaded;
	loaded = karashi_state_read_bool(reader, &cpu->delay_pending) && loaded;
	loaded = karashi_state_read_bool(reader, &cpu->stopped) && loaded;
	loaded = karashi_state_read_u8(reader, &cpu->irl) && loaded;
	loaded = karashi_state_read_u32(reader, &cpu->divisor) && loaded;
	loaded = karashi_state_read_u32(reader, &cpu->dividend_high) && loaded;
	loaded = karashi_state_read_u32(reader, &cpu->dividend_low) && loaded;
	loaded = karashi_state_read_u32(reader, &cpu->divide_vector) && loaded;
	loaded = karashi_state_read_u16(reader, &cpu->divide_control) && loaded;
	for (index = 0; index < 2; index++) {
		loaded = karashi_state_read_u32(reader, &cpu->dma[index].source) && loaded;
		loaded = karashi_state_read_u32(reader, &cpu->dma[index].destination) && loaded;
		loaded = karashi_state_read_u32(reader, &cpu->dma[index].count) && loaded;
		loaded = karashi_state_read_u32(reader, &cpu->dma[index].control) && loaded;
		loaded = karashi_state_read_u32(reader, &cpu->dma[index].vector) && loaded;
		loaded = karashi_state_read_u8(reader, &cpu->dma[index].request) && loaded;
	}
	loaded = karashi_state_read_u16(reader, &cpu->dma_operation) && loaded;
	loaded = karashi_state_read_u16(reader, &cpu->frt_counter) && loaded;
	loaded = karashi_state_read_u16(reader, &cpu->frt_compare[0]) && loaded;
	loaded = karashi_state_read_u16(reader, &cpu->frt_compare[1]) && loaded;
	loaded = karashi_state_read_u8(reader, &cpu->frt_enable) && loaded;
	loaded = karashi_state_read_u8(reader, &cpu->frt_status) && loaded;
	loaded = karashi_state_read_u8(reader, &cpu->frt_control) && loaded;
	loaded = karashi_state_read_u8(reader, &cpu->frt_output) && loaded;
	loaded = karashi_state_read_u8(reader, &cpu->frt_temp) && loaded;
	loaded = karashi_state_read_u32(reader, &cpu->frt_clock) && loaded;
	loaded = karashi_state_read_u8(reader, &cpu->wdt_control) && loaded;
	loaded = karashi_state_read_u8(reader, &cpu->wdt_counter) && loaded;
	loaded = karashi_state_read_u8(reader, &cpu->wdt_reset) && loaded;
	loaded = karashi_state_read_u32(reader, &cpu->wdt_clock) && loaded;
	loaded = karashi_state_read_u16(reader, &cpu->interrupt_control) && loaded;
	loaded = karashi_state_read_u16(reader, &cpu->priority_a) && loaded;
	loaded = karashi_state_read_u16(reader, &cpu->priority_b) && loaded;
	loaded = karashi_state_read_u16(reader, &cpu->vector_a) && loaded;
	loaded = karashi_state_read_u16(reader, &cpu->vector_b) && loaded;
	loaded = karashi_state_read_u16(reader, &cpu->vector_c) && loaded;
	loaded = karashi_state_read_u16(reader, &cpu->vector_d) && loaded;
	loaded = karashi_state_read_u16(reader, &cpu->vector_wdt) && loaded;
	loaded = karashi_state_read_u8(reader, &cpu->cache_control) && loaded;
	loaded = karashi_state_read_bytes(reader, cpu->serial, sizeof(cpu->serial)) && loaded;
	loaded = karashi_state_read_u8(reader, &cpu->serial_shift) && loaded;
	loaded = karashi_state_read_bool(reader, &cpu->serial_busy) && loaded;
	loaded = karashi_state_read_u32(reader, &cpu->serial_countdown) && loaded;
	loaded = karashi_state_read_u32(reader, &cpu->timer_debt) && loaded;
	for (index = 0; index < 8; index++) loaded = karashi_state_read_u16(reader, &cpu->bus_control[index]) && loaded;
	for (index = 0; index < 16; index++) loaded = karashi_state_read_u32(reader, &cpu->break_control[index]) && loaded;
	loaded = karashi_state_read_bytes(reader, cpu->cache_ram, sizeof(cpu->cache_ram)) && loaded;
	if (!loaded || fault > KARASHI_SH2_FAULT_ILLEGAL) return false;
	cpu->sr &= SH2_SR_MASK;
	cpu->irl &= 15;
	cpu->frt_control &= 0x83;
	cpu->wdt_control &= 0xe7;
	cpu->fault = (enum karashi_sh2_fault) fault;
	cpu->address_error = false;
	karashi_sh2_forget_loops(cpu);
	cpu->interrupt_check = true;
	for (index = 0; index < 2; index++) cpu->dma[index].count &= 0xffffff;
	return true;
}

unsigned karashi_sh2_step(struct karashi_sh2 *cpu) {
	return execute(cpu);
}

struct karashi_sh2_calm {
	uint64_t stores;
	const struct karashi_sh2 *sleeper;
	const struct karashi_sh2_watch *watch;
};

static bool disturbed(struct karashi_sh2_calm *calm, const struct karashi_sh2 *cpu);

#if defined(__GNUC__) && defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define UNLIKELY(condition) __builtin_expect(!!(condition), 0)

static FAST_PATH uint32_t load16(const uint8_t *data) {
	uint16_t value;
	memcpy(&value, data, sizeof(value));
	return __builtin_bswap16(value);
}

static FAST_PATH uint32_t load32(const uint8_t *data) {
	uint32_t value;
	memcpy(&value, data, sizeof(value));
	return __builtin_bswap32(value);
}

static FAST_PATH void store16(uint8_t *data, uint32_t value) {
	uint16_t swapped = __builtin_bswap16((uint16_t) value);
	memcpy(data, &swapped, sizeof(swapped));
}

static FAST_PATH void store32(uint8_t *data, uint32_t value) {
	uint32_t swapped = __builtin_bswap32(value);
	memcpy(data, &swapped, sizeof(swapped));
}

static FAST_PATH void overlay(uint8_t *data, uint32_t value, unsigned size) {
	while (size--) {
		uint8_t part = (uint8_t) (value >> (size * 8));
		if (part) *data = part;
		data++;
	}
}

static FAST_PATH bool same_registers(const uint32_t *left, const uint32_t *right) {
	uint64_t a[2];
	uint64_t b[2];
	unsigned index;

	for (index = 0; index < 16; index += 4) {
		memcpy(a, left + index, sizeof(a));
		memcpy(b, right + index, sizeof(b));
		if ((a[0] ^ b[0]) | (a[1] ^ b[1])) return false;
	}
	return true;
}

#define PASTE_(left, right) left##right
#define PASTE(left, right) PASTE_(left, right)
#define ROW(prefix, a, b, c, d, e, f, g, h, i, j, k, l, m, n, o, p) \
	&&prefix##a, &&prefix##b, &&prefix##c, &&prefix##d, &&prefix##e, &&prefix##f, &&prefix##g, &&prefix##h, \
	&&prefix##i, &&prefix##j, &&prefix##k, &&prefix##l, &&prefix##m, &&prefix##n, &&prefix##o, &&prefix##p
#define SAME(prefix, a) ROW(prefix, a, a, a, a, a, a, a, a, a, a, a, a, a, a, a, a)
#define TABLE(prefix, branch, call) { \
	ROW(prefix, 00, 00, 02, branch, 04, 05, 06, 07, 08, 09, 0a, call, 0c, 0d, 0e, 0f), \
	SAME(prefix, 10), \
	ROW(prefix, 20, 21, 22, 00, 24, 25, 26, 27, 28, 29, 2a, 2b, 2c, 2d, 2e, 2f), \
	ROW(prefix, 30, 00, 32, 33, 34, 35, 36, 37, 38, 00, 3a, 3b, 3c, 3d, 3e, 3f), \
	ROW(prefix, 40, 40, 40, 40, 40, 40, 40, 40, 40, 40, 40, 40, 40, 40, 40, 4f), \
	SAME(prefix, 50), \
	ROW(prefix, 60, 61, 62, 63, 64, 65, 66, 67, 68, 69, 6a, 6b, 6c, 6d, 6e, 6f), \
	SAME(prefix, 70), SAME(prefix, 80), SAME(prefix, 90), SAME(prefix, a0), SAME(prefix, b0), \
	SAME(prefix, c0), SAME(prefix, d0), SAME(prefix, e0), SAME(prefix, 00) \
}

#define DECODE() do { \
	n = opcode >> 8 & 15; \
	m = opcode >> 4 & 15; \
	ahead = load16(code + ((pc + 2) & code_mask)); \
} while (0)
#define FETCH() do { \
	opcode = load16(code + (pc & code_mask)); \
	DECODE(); \
} while (0)
#define FOLLOW() do { \
	opcode = ahead; \
	DECODE(); \
} while (0)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#define DISPATCH(table) goto *table[(opcode >> 8 & 0xf0) | (opcode & 15)]

#define AREA(address) const struct karashi_sh2_area *area = cpu->area + ((address) >> 24)
#define READ8(result, where) do { \
	uint32_t address_ = (where); \
	AREA(address_); \
	if (UNLIKELY(!area->base)) goto SLOW; \
	result = area->base[address_ & area->mask]; \
} while (0)
#define READ16(result, where) do { \
	uint32_t address_ = (where); \
	AREA(address_); \
	if (UNLIKELY(!area->base || (address_ & 1))) goto SLOW; \
	result = load16(area->base + (address_ & area->mask)); \
} while (0)
#define READ32(result, where) do { \
	uint32_t address_ = (where); \
	AREA(address_); \
	if (UNLIKELY(!area->base || (address_ & 3))) goto SLOW; \
	result = load32(area->base + (address_ & area->mask)); \
} while (0)
#define READ_CODE16(result, where) result = load16(code + ((where) & code_mask))
#define READ_CODE32(result, where) result = load32(code + ((where) & code_mask))
#define WRITE(where, value_, align, plain, size) do { \
	uint32_t address_ = (where); \
	uint32_t stored_ = (value_); \
	AREA(address_); \
	uint8_t *data_ = area->base + (address_ & area->mask); \
	if (UNLIKELY(address_ & (align))) goto SLOW; \
	if (UNLIKELY(area->marks != NULL) && area->marks[(address_ & area->mask) >> KARASHI_SH2_GRANULE_SHIFT]) goto SLOW; \
	if (area->store == KARASHI_SH2_STORE_PLAIN) plain; \
	else if (area->store == KARASHI_SH2_STORE_OVERLAY) { \
		if ((size) == 1 || (address_ & 0x20000)) overlay(data_, stored_, size); \
		else plain; \
	} else goto SLOW; \
	cpu->stores++; \
} while (0)
#define WRITE8(where, value_) WRITE(where, value_, 0, *data_ = (uint8_t) stored_, 1)
#define WRITE16(where, value_) WRITE(where, value_, 1, store16(data_, stored_), 2)
#define WRITE32(where, value_) WRITE(where, value_, 3, store32(data_, stored_), 4)

static bool enter_code(const struct karashi_sh2 *cpu, uint32_t pc, const uint8_t **code, uint32_t *mask) {
	const struct karashi_sh2_area *area = cpu->area + (pc >> 24);

	if (pc & 1) return false;
	*code = area->base;
	*mask = area->mask;
	if (!*code && (pc & 0xdfffffff) < 0x4000 && cpu->bus.boot) {
		*code = cpu->bus.boot;
		*mask = cpu->bus.boot_mask;
	}
	return *code != NULL && *mask >= 3;
}

#define PROLONG() do { \
	spare -= KARASHI_SH2_QUANTUM; \
	left += KARASHI_SH2_QUANTUM; \
	start += KARASHI_SH2_QUANTUM; \
	*end += KARASHI_SH2_QUANTUM; \
} while (0)

static bool run_mapped(struct karashi_sh2 *cpu, uint64_t *end, struct karashi_sh2_calm *calm, uint64_t horizon) {
	static const void *const normal[256] = TABLE(plain_, 03, 0b);
	static const void *const slot[256] = TABLE(slot_, 00, 00);
	uint32_t *const r = cpu->r;
	uint32_t pc = cpu->pc;
	uint32_t t;
	uint32_t after = 0;
	uint32_t value;
	uint32_t code_mask;
	const uint8_t *code;
	uint32_t opcode;
	uint32_t ahead;
	unsigned n;
	unsigned m;
	int32_t left;
	int32_t start;
	uint32_t timer = cpu->timer_limit - cpu->timer_debt;
	uint64_t room = *end - cpu->cycles;
	uint64_t spare = horizon > *end && !cpu->yield ? horizon - *end : 0;

	if (cpu->timer_debt >= cpu->timer_limit || !enter_code(cpu, pc, &code, &code_mask)) return false;
	if (room >= timer) {
		room = timer;
		spare = 0;
	} else if (spare > timer - room) spare = timer - room;
	left = start = (int32_t) (room < 0x100000 ? room : 0x100000);
	t = cpu->sr & SH2_T;
	cpu->sr &= ~(uint32_t) SH2_T;
	FETCH();
	if (cpu->delay_pending) {
		cpu->delay_pending = false;
		after = cpu->delay_target;
		DISPATCH(slot);
	}
	DISPATCH(normal);

#define OP(name) PASTE(plain_, name)
#define SLOW plain_slow
#define CODE_BASE (pc + 4)
#define NEAR_CODE() do { } while (0)
#define NEXT(cost) do { \
	left -= (cost); \
	pc += 2; \
	if (UNLIKELY(left <= 0)) goto expired; \
	FOLLOW(); \
	DISPATCH(normal); \
} while (0)
#define JUMP(where) do { \
	value = (where); \
	left -= 3; \
	opcode = pc; \
	pc = value; \
	goto jumped; \
} while (0)
#define NOT_TAKEN do { } while (0)
#define BRANCH(where) do { \
	after = (where); \
	goto delayed; \
} while (0)
#define BRANCH_CALL(where) do { \
	after = (where); \
	cpu->pr = pc + 4; \
	goto delayed; \
} while (0)
#include "sh2_ops.inc"
plain_03:
	if (m == 0) BRANCH_CALL(pc + 4 + r[n]);
	if (m == 2) BRANCH(pc + 4 + r[n]);
	goto plain_slow;
plain_0b:
	if (opcode == 0x000b) BRANCH(cpu->pr);
	goto plain_slow;
plain_a0:
	if (opcode == 0xaffe) goto plain_slow;
	BRANCH(pc + 4 + (uint32_t) (sign12(opcode) * 2));
plain_b0:
	BRANCH_CALL(pc + 4 + (uint32_t) (sign12(opcode) * 2));
#undef OP
#undef SLOW
#undef CODE_BASE
#undef NEAR_CODE
#undef NEXT
#undef JUMP
#undef NOT_TAKEN
#undef BRANCH
#undef BRANCH_CALL

delayed:
	left -= 2;
	pc += 2;
	while (UNLIKELY(left <= 0)) {
		if (spare < KARASHI_SH2_QUANTUM || disturbed(calm, cpu)) {
			cpu->delay_pending = true;
			cpu->delay_target = after;
			goto leave;
		}
		PROLONG();
	}
	FOLLOW();
	DISPATCH(slot);

#define OP(name) PASTE(slot_, name)
#define SLOW slot_slow
#define CODE_BASE (after + 2)
#define NEAR_CODE() do { if ((after ^ pc) >> 24) goto slot_slow; } while (0)
#define NEXT(cost) do { \
	left -= (cost); \
	goto landed; \
} while (0)
#define JUMP(where) goto slot_slow
#define NOT_TAKEN goto slot_slow
#define BRANCH(where) goto slot_slow
#define BRANCH_CALL(where) goto slot_slow
#include "sh2_ops.inc"
slot_a0:
slot_b0:
	goto slot_slow;

landed:
	opcode = pc;
	pc = after;
	if (opcode - pc - 1 < 48) {
		opcode -= 2;
		goto back;
	}
	if (UNLIKELY((opcode ^ pc) >> 24) && !enter_code(cpu, pc, &code, &code_mask)) goto leave;
	if (UNLIKELY(left <= 0)) goto expired;
	FETCH();
	DISPATCH(normal);

jumped:
	if (opcode - pc - 1 < 48) goto back;
	if (UNLIKELY((opcode ^ pc) >> 24) && !enter_code(cpu, pc, &code, &code_mask)) goto leave;
	if (UNLIKELY(left <= 0)) goto expired;
	FETCH();
	DISPATCH(normal);

back:
	value = cpu->sr | t;
	if (cpu->poll_pc == pc) {
		uint32_t first;
		if (cpu->stores == cpu->poll_stores && value == cpu->poll_sr && same_registers(r, cpu->poll_regs)) {
			cpu->polling = true;
			goto leave;
		}
		first = load16(code + (pc & code_mask));
		if (cpu->delay_loop_pc == pc || first == 0x0009 || (first & 0xf0ff) == 0x4010) {
			cpu->pc = pc;
			cpu->sr |= t;
			cpu->cycles += (uint32_t) (start - left);
			cpu->timer_debt += (uint32_t) (start - left);
			if (cpu->timer_debt >= cpu->timer_limit) flush_timers(cpu);
			back_edge(cpu, pc, opcode);
			return true;
		}
		if (cpu->stores != cpu->poll_stores) {
			if (--cpu->storing) {
				remember_loop(cpu, pc, value, cpu->storing);
				goto again;
			}
			if (value == cpu->poll_sr && same_registers(r, cpu->poll_regs)) {
				cpu->pc = pc;
				cpu->sr = value;
				rest_storing(cpu);
				cpu->sr &= ~SH2_T;
				if (cpu->polling) goto leave;
				goto again;
			}
		}
	}
	remember_loop(cpu, pc, value, KARASHI_SH2_STORING_ROUNDS);

again:
	if (UNLIKELY(left <= 0)) goto expired;
	FETCH();
	DISPATCH(normal);

expired:
	while (left <= 0) {
		if (spare < KARASHI_SH2_QUANTUM || disturbed(calm, cpu)) goto leave;
		PROLONG();
	}
	FETCH();
	DISPATCH(normal);

slot_slow:
	cpu->delay_pending = true;
	cpu->delay_target = after;
plain_slow:
	cpu->pc = pc;
	cpu->sr |= t;
	cpu->cycles += (uint32_t) (start - left);
	cpu->timer_debt += (uint32_t) (start - left);
	return false;

leave:
	cpu->pc = pc;
	cpu->sr |= t;
	cpu->cycles += (uint32_t) (start - left);
	cpu->timer_debt += (uint32_t) (start - left);
	if (cpu->timer_debt >= cpu->timer_limit) flush_timers(cpu);
	return true;
}

#undef OP
#undef SLOW
#undef CODE_BASE
#undef NEAR_CODE
#undef NEXT
#undef JUMP
#undef NOT_TAKEN
#undef BRANCH
#undef BRANCH_CALL
#pragma GCC diagnostic pop

static FAST_PATH bool settled(struct karashi_sh2 *cpu) {
	if (cpu->fault != KARASHI_SH2_FAULT_NONE || cpu->stopped) return false;
	if (cpu->interrupt_check) cpu->interrupt_check = karashi_sh2_interrupt_ready(cpu);
	return !cpu->interrupt_check;
}
#else
static bool run_mapped(struct karashi_sh2 *cpu, uint64_t *end, struct karashi_sh2_calm *calm, uint64_t horizon) {
	(void) cpu;
	(void) end;
	(void) calm;
	(void) horizon;
	return false;
}

static bool settled(const struct karashi_sh2 *cpu) {
	(void) cpu;
	return false;
}
#endif

static bool timeless(uint32_t address, uint32_t size) {
	return address >= 0xffffff00 && size > 1;
}

static bool divider(uint32_t address, uint32_t size) {
	return on_chip(address) && size == 4 && (address & 0x1c0) == 0x100;
}

static bool outside(uint32_t address) {
	return !on_chip(address) && !cache_data(address) && !cache_control_area(address) && (address >> 29) != 7;
}

static uint64_t enter_bus(
	struct karashi_sh2 *cpu, const struct karashi_sh2_jit_frame *frame, int32_t left
) {
	uint64_t before = cpu->cycles;

	left += (int32_t) frame->kick;
	if (frame->paired) cpu->cycles = frame->base + (uint64_t) (int64_t) (frame->quantum - left);
	else cpu->cycles += (uint32_t) (frame->start - left);
	return before;
}

static uint64_t leave_bus(
	struct karashi_sh2 *cpu, struct karashi_sh2_jit_frame *frame, uint32_t value, bool attention
) {
	uint64_t flags = 1;

	if (frame->sleeper && frame->sleeper->interrupt_check) attention = true;
	if (frame->paired && frame->lane[frame->turn ^ 1].cpu->interrupt_check) attention = true;
	if (cpu->yield || cpu->interrupt_check || cpu->address_error || frame->generation != karashi_sh2_jit_generation(cpu->jit)) attention = true;
	if (attention && !frame->kick) {
		frame->kick = KARASHI_SH2_JIT_KICK;
		flags |= KARASHI_SH2_JIT_KICK;
	}
	return flags << 32 | value;
}

static uint64_t translated_read(
	struct karashi_sh2 *cpu, uint32_t address, uint32_t unused, uint32_t size, struct karashi_sh2_jit_frame *frame, int32_t left
) {
	uint64_t before;
	uint32_t value;

	(void) unused;
	if (timeless(address, size)) {
		value = io_register(cpu, address & 0x1fc);
		if (size == 2) value = (uint32_t) (int32_t) (int16_t) (value >> (address & 2 ? 0 : 16));
		return leave_bus(cpu, frame, value, false);
	}
	if (!outside(address)) return 0;
	before = enter_bus(cpu, frame, left);
	if (size == 1) value = (uint32_t) (int32_t) (int8_t) read8(cpu, address);
	else if (size == 2) value = (uint32_t) (int32_t) (int16_t) read16(cpu, address);
	else value = read32(cpu, address);
	cpu->cycles = before;
	return leave_bus(cpu, frame, value, false);
}

static uint64_t translated_write(
	struct karashi_sh2 *cpu, uint32_t address, uint32_t value, uint32_t size, struct karashi_sh2_jit_frame *frame, int32_t left
) {
	uint64_t before;

	if (divider(address, size)) {
		cpu->stores++;
		io_write_long(cpu, address & 0x1ff, value);
		if ((cpu->divide_control & (DVCR_OVF | DVCR_OVFIE)) == (DVCR_OVF | DVCR_OVFIE)) cpu->interrupt_check = true;
		return leave_bus(cpu, frame, 0, false);
	}
	if (address >= 0xffffff40 && address < 0xffffff80) {
		cpu->stores++;
		io_store(cpu, address & 0x1ff, size, value);
		return leave_bus(cpu, frame, 0, false);
	}
	if (!outside(address)) return 0;
	before = enter_bus(cpu, frame, left);
	if (size == 1) write8(cpu, address, (uint8_t) value);
	else if (size == 2) write16(cpu, address, (uint16_t) value);
	else write32(cpu, address, value);
	cpu->cycles = before;
	return leave_bus(cpu, frame, 0, (address & 0x3f0) != 0x20 && (address & 0x3ff) < 0x100);
}

struct karashi_sh2_jit *karashi_sh2_recompiler(void) {
	return karashi_sh2_jit_open(translated_read, translated_write);
}

static const uint32_t steady_zero;

bool karashi_sh2_watch_changed(const struct karashi_sh2_watch *watch) {
	return *watch->word[0] != watch->seen[0] || *watch->word[1] != watch->seen[1] || *watch->word[2] != watch->seen[2]
	       || *watch->word[3] != watch->seen[3];
}

#define TRACE_ROUNDS 8

struct trace {
	struct karashi_sh2_watch *watch;
	uint32_t r[16];
	uint32_t loose[16];
	uint32_t t;
	uint32_t pr;
	bool unsure;
	unsigned count;
};

static uint32_t swap_bytes(uint32_t value) {
	return (value & 0xffff0000) | (value << 8 & 0xff00) | (value >> 8 & 0xff);
}

static bool trace_value(
	const struct karashi_sh2 *cpu, struct trace *trace, uint32_t address, unsigned size, uint32_t *value, uint32_t *loose
) {
	const struct karashi_sh2_area *area = cpu->area + (address >> 24);
	const uint8_t *data;
	const uint32_t *word;
	uint16_t unsteady = 0;
	unsigned index;

	if (address & (size - 1)) return false;
	if (area->base) {
		data = area->base + (address & area->mask);
		if (size == 1) *value = (uint32_t) (int32_t) (int8_t) *data;
		else if (size == 2) *value = (uint32_t) (int32_t) (int16_t) (data[0] << 8 | data[1]);
		else *value = (uint32_t) data[0] << 24 | (uint32_t) data[1] << 16 | (uint32_t) data[2] << 8 | data[3];
	} else if (address >= 0xffffff40 && address < 0xffffff80 && size > 1) {
		uint32_t private = cpu->break_control[address >> 2 & 15];
		data = (const uint8_t *) &cpu->break_control[address >> 2 & 15];
		*value = size == 4 ? private : (uint32_t) (int32_t) (int16_t) (private >> (address & 2 ? 0 : 16));
	} else {
		uint16_t part[2] = {0, 0};
		if (address >> 29 > 1 || !cpu->bus.steady) return false;
		data = cpu->bus.steady(cpu->bus.context, external(address) & ~1u, &unsteady);
		if (!data || (size == 4 && unsteady)) return false;
		memcpy(part, data, size == 4 ? 4 : 2);
		if (size == 1) {
			*value = (uint32_t) (int32_t) (int8_t) (address & 1 ? part[0] : part[0] >> 8);
			unsteady = address & 1 ? unsteady & 0xff : unsteady >> 8;
		} else if (size == 2) *value = (uint32_t) (int32_t) (int16_t) part[0];
		else *value = (uint32_t) part[0] << 16 | part[1];
	}
	*value &= ~(uint32_t) unsteady;
	*loose = unsteady;
	if (area->base && area->store == KARASHI_SH2_STORE_NONE) return true;
	word = (const uint32_t *) ((uintptr_t) data & ~(uintptr_t) 3);
	for (index = 0; index < trace->count; index++) {
		if (trace->watch->word[index] == word) return true;
	}
	if (trace->count == KARASHI_SH2_WATCHES) return false;
	trace->watch->word[trace->count] = word;
	trace->watch->seen[trace->count++] = *word;
	return true;
}

static bool trace_read(const struct karashi_sh2 *cpu, struct trace *trace, uint32_t address, unsigned size, unsigned to) {
	return trace_value(cpu, trace, address, size, &trace->r[to], &trace->loose[to]);
}

static bool trace_write(const struct karashi_sh2 *cpu, struct trace *trace, uint32_t address, unsigned size, uint32_t value) {
	const struct karashi_sh2_area *area = cpu->area + (address >> 24);
	uint32_t present;
	uint32_t loose;

	return area->base && area->store == KARASHI_SH2_STORE_PLAIN && trace_value(cpu, trace, address, size, &present, &loose)
	       && !((present ^ value) & (0xffffffffu >> (32 - size * 8)));
}

static void trace_bits(struct trace *trace, uint32_t set, uint32_t loose) {
	trace->t = !set;
	trace->unsure = !set && loose;
}

static void trace_equal(struct trace *trace, uint32_t difference, uint32_t loose) {
	trace->t = !(difference & ~loose);
	trace->unsure = trace->t && loose;
}

static unsigned shift_size(uint32_t opcode) {
	switch (opcode & 0xfe) {
		case 0x00: return 1;
		case 0x08: return 2;
		case 0x18: return 8;
		case 0x28: return 16;
		default: return 0;
	}
}

static bool trace_loop(const struct karashi_sh2 *cpu, struct trace *trace) {
	const uint32_t head = cpu->pc;
	uint32_t *const r = trace->r;
	uint32_t *const loose = trace->loose;
	uint32_t pc = head;
	uint32_t resume = 0;
	unsigned steps;
	bool slot = false;

	trace->watch->loop = 0;
	for (steps = 0; steps < KARASHI_SH2_QUANTUM; steps++) {
		const struct karashi_sh2_area *area = cpu->area + (pc >> 24);
		if (!area->base || pc & 1) return false;
		const uint8_t *code = area->base + (pc & area->mask);
		uint32_t opcode = (uint32_t) (code[0] << 8 | code[1]);
		unsigned n = opcode >> 8 & 15;
		unsigned m = opcode >> 4 & 15;
		unsigned d = opcode & 15;
		uint32_t near = pc + 4 + (uint32_t) (sign8(opcode) * 2);
		uint32_t code_base = slot ? resume + 2 : pc + 4;
		uint32_t both = loose[n] | loose[m];
		uint32_t shared = (r[n] & loose[m]) | (r[m] & loose[n]) | (loose[n] & loose[m]);
		bool jumps = false;
		trace->watch->loop++;
		switch (opcode >> 12) {
			case 0:
				if (opcode == 0x0009) break;
				if ((opcode & 0xff) == 0x12) {
					r[n] = cpu->gbr;
					loose[n] = 0;
					break;
				}
				if (slot) return false;
				if (opcode == 0x000b) resume = trace->pr;
				else if ((opcode & 0xdf) == 0x03 && !loose[n]) {
					resume = pc + 4 + r[n];
					if ((opcode & 0xff) == 0x03) trace->pr = pc + 4;
				} else return false;
				trace->watch->loop++;
				jumps = true;
				break;
			case 2:
				if (d == 8) trace_bits(trace, r[n] & r[m], shared);
				else if (d == 9) {
					r[n] &= r[m];
					loose[n] = shared;
				} else if (d == 10) {
					r[n] = (r[n] ^ r[m]) & ~both;
					loose[n] = both;
				} else if (d == 11) {
					r[n] |= r[m];
					loose[n] = both & ~r[n];
				} else if (d >= 4 && d <= 6) {
					uint32_t address = r[n] - (1u << (d & 3));
					if (both || !trace_write(cpu, trace, address, 1u << (d & 3), r[m])) return false;
					r[n] = address;
				} else return false;
				break;
			case 3:
				if (d == 0) trace_equal(trace, r[n] ^ r[m], both);
				else {
					if (both) return false;
					if (d == 8 || d == 12) {
						r[n] = d == 8 ? r[n] - r[m] : r[n] + r[m];
						break;
					}
					if (d == 2) trace->t = r[n] >= r[m];
					else if (d == 3) trace->t = (int32_t) r[n] >= (int32_t) r[m];
					else if (d == 6) trace->t = r[n] > r[m];
					else if (d == 7) trace->t = (int32_t) r[n] > (int32_t) r[m];
					else return false;
					trace->unsure = false;
				}
				break;
			case 4:
				if ((opcode & 0xdf) == 0x0b) {
					if (slot || loose[n]) return false;
					if ((opcode & 0xff) == 0x0b) trace->pr = pc + 4;
					resume = r[n];
					trace->watch->loop++;
					jumps = true;
					break;
				}
				if ((opcode & 0xff) == 0x22) {
					if (loose[n] || !trace_write(cpu, trace, r[n] - 4, 4, trace->pr)) return false;
					r[n] -= 4;
					break;
				}
				if ((opcode & 0xff) == 0x26) {
					uint32_t unsteady;
					if (loose[n] || !trace_value(cpu, trace, r[n], 4, &trace->pr, &unsteady)) return false;
					r[n] += 4;
					break;
				}
				if (shift_size(opcode)) {
					unsigned shift = shift_size(opcode);
					if (shift == 1) {
						uint32_t out = opcode & 1 ? 1u : 0x80000000u;
						trace->t = (r[n] & out) != 0;
						trace->unsure = (loose[n] & out) != 0;
					}
					r[n] = opcode & 1 ? r[n] >> shift : r[n] << shift;
					loose[n] = opcode & 1 ? loose[n] >> shift : loose[n] << shift;
					break;
				}
				if ((opcode & 0xff) == 0x11) trace->t = (int32_t) r[n] >= 0;
				else if ((opcode & 0xff) == 0x15 && !loose[n]) trace->t = (int32_t) r[n] > 0;
				else return false;
				trace->unsure = loose[n] >> 31;
				break;
			case 5:
				if (loose[m] || !trace_read(cpu, trace, r[m] + d * 4, 4, n)) return false;
				break;
			case 6:
				if (d <= 2) {
					if (loose[m] || !trace_read(cpu, trace, r[m], 1u << d, n)) return false;
				} else if (d >= 4 && d <= 6) {
					uint32_t address = r[m];
					if (loose[m]) return false;
					r[m] += 1u << (d & 3);
					if (!trace_read(cpu, trace, address, 1u << (d & 3), n)) return false;
				} else if (d == 3) {
					r[n] = r[m];
					loose[n] = loose[m];
				} else if (d == 8) {
					r[n] = swap_bytes(r[m]);
					loose[n] = swap_bytes(loose[m]);
				} else if (d == 12) {
					r[n] = r[m] & 0xff;
					loose[n] = loose[m] & 0xff;
				} else if (d == 13) {
					r[n] = r[m] & 0xffff;
					loose[n] = loose[m] & 0xffff;
				} else if (d == 14) {
					r[n] = (uint32_t) (int32_t) (int8_t) r[m];
					loose[n] = (uint32_t) (int32_t) (int8_t) loose[m];
				} else if (d == 15) {
					r[n] = (uint32_t) (int32_t) (int16_t) r[m];
					loose[n] = (uint32_t) (int32_t) (int16_t) loose[m];
				} else return false;
				break;
			case 7:
				if (loose[n]) return false;
				r[n] += (uint32_t) sign8(opcode);
				break;
			case 8:
				if (n == 4 || n == 5) {
					if (loose[m] || !trace_read(cpu, trace, r[m] + (d << (n - 4)), 1u << (n - 4), 0)) return false;
				} else if (n == 8) trace_equal(trace, r[0] ^ (uint32_t) sign8(opcode), loose[0]);
				else if (slot || trace->unsure) return false;
				else if (n == 9 || n == 11) {
					if (trace->t == (n == 9)) {
						trace->watch->loop += 2;
						pc = near - 2;
					}
				} else if (n == 13 || n == 15) {
					if (trace->t == (n == 13)) {
						trace->watch->loop++;
						resume = near;
						jumps = true;
					}
				} else return false;
				break;
			case 9:
				if (!trace_read(cpu, trace, code_base + (opcode & 0xff) * 2, 2, n)) return false;
				break;
			case 10:
			case 11:
				if (slot) return false;
				if (opcode >> 12 == 11) trace->pr = pc + 4;
				trace->watch->loop++;
				resume = pc + 4 + (uint32_t) (sign12(opcode) * 2);
				jumps = true;
				break;
			case 12:
				if (n >= 4 && n <= 6) {
					if (!trace_read(cpu, trace, cpu->gbr + ((opcode & 0xff) << (n - 4)), 1u << (n - 4), 0)) return false;
				} else if (n == 8) trace_bits(trace, r[0] & (opcode & 0xff), loose[0] & (opcode & 0xff));
				else if (n == 9) {
					r[0] &= opcode & 0xff;
					loose[0] &= opcode & 0xff;
				} else if (n == 10) r[0] ^= opcode & 0xff & ~loose[0];
				else if (n == 11) {
					r[0] |= opcode & 0xff;
					loose[0] &= ~(opcode & 0xff);
				} else return false;
				break;
			case 13:
				if (!trace_read(cpu, trace, (code_base & ~3u) + (opcode & 0xff) * 4, 4, n)) return false;
				break;
			case 14:
				r[n] = (uint32_t) sign8(opcode);
				loose[n] = 0;
				break;
			default: return false;
		}
		pc = slot ? resume : pc + 2;
		slot = jumps;
		if (!slot && pc == head) return true;
	}
	return false;
}

static bool same_trace(const struct trace *left, const struct trace *right) {
	return !left->t == !right->t && left->pr == right->pr && left->unsure == right->unsure
	       && !memcmp(left->r, right->r, sizeof(left->r))
	       && !memcmp(left->loose, right->loose, sizeof(left->loose));
}

bool karashi_sh2_watch_loop(const struct karashi_sh2 *cpu, struct karashi_sh2_watch *watch) {
	struct trace trace;
	struct trace before;
	unsigned rounds = 0;

	if (!cpu->area[cpu->pc >> 24].base || (cpu->pc & 1) || cpu->delay_pending) return false;
	memset(&trace, 0, sizeof(trace));
	trace.watch = watch;
	trace.t = cpu->sr & SH2_T;
	trace.pr = cpu->pr;
	memcpy(trace.r, cpu->r, sizeof(trace.r));
	do {
		before = trace;
		if (rounds++ == TRACE_ROUNDS || !trace_loop(cpu, &trace)) return false;
	} while (!same_trace(&before, &trace));
	while (trace.count < KARASHI_SH2_WATCHES) {
		watch->word[trace.count] = &steady_zero;
		watch->seen[trace.count++] = 0;
	}
	return watch->loop <= KARASHI_SH2_QUANTUM;
}

static bool disturbed(struct karashi_sh2_calm *calm, const struct karashi_sh2 *cpu) {
	if (cpu->yield) return true;
	if (cpu->stores == calm->stores) return false;
	if (!calm->watch || calm->sleeper->interrupt_check || karashi_sh2_watch_changed(calm->watch)) return true;
	calm->stores = cpu->stores;
	return false;
}

static const void *translated(struct karashi_sh2 *cpu) {
	return cpu->delay_pending ? karashi_sh2_jit_find_slot(cpu->jit, cpu) : karashi_sh2_jit_find(cpu->jit, cpu, cpu->pc, NULL);
}

static bool returned(struct karashi_sh2 *cpu, const struct karashi_sh2_jit_frame *frame) {
	switch (frame->reason) {
		case KARASHI_SH2_JIT_SLOW: return false;
		case KARASHI_SH2_JIT_SLOW_DELAY:
		case KARASHI_SH2_JIT_LEAVE_DELAY:
			cpu->delay_pending = true;
			cpu->delay_target = frame->after;
			if (frame->reason == KARASHI_SH2_JIT_SLOW_DELAY) return false;
			break;
		case KARASHI_SH2_JIT_POLL: cpu->polling = true; break;
		case KARASHI_SH2_JIT_STORING: rest_storing(cpu); break;
		default: break;
	}
	if (cpu->timer_debt >= cpu->timer_limit) flush_timers(cpu);
	if (frame->reason == KARASHI_SH2_JIT_EDGE) back_edge(cpu, frame->pc, frame->branch);
	return true;
}

static void spent(struct karashi_sh2 *cpu, uint32_t cycles) {
	cpu->cycles += cycles;
	cpu->timer_debt += cycles;
}

static bool run_translated(struct karashi_sh2 *cpu, uint64_t *end, struct karashi_sh2_calm *calm, uint64_t horizon) {
	struct karashi_sh2_jit_frame frame;
	const void *code;
	uint32_t timer = cpu->timer_limit - cpu->timer_debt;
	uint64_t room = *end - cpu->cycles;
	uint64_t spare = horizon > *end && !cpu->yield ? horizon - *end : 0;

	if (cpu->timer_debt >= cpu->timer_limit) return false;
	code = translated(cpu);
	if (!code) return run_mapped(cpu, end, calm, horizon);
	cpu->delay_pending = false;
	if (room >= timer) {
		room = timer;
		spare = 0;
	} else if (spare > timer - room) spare = timer - room;
	if (calm->watch && calm->sleeper->interrupt_check) spare = 0;
	frame.paired = 0;
	frame.kick = 0;
	frame.after = cpu->delay_target;
	frame.stores = calm->stores;
	frame.sleeper = calm->watch ? calm->sleeper : NULL;
	if (calm->watch) {
		memcpy(frame.watch, calm->watch->word, sizeof(frame.watch));
		memcpy(frame.seen, calm->watch->seen, sizeof(frame.seen));
	}
	frame.end = *end;
	frame.left = frame.start = (int32_t) (room < 0x100000 ? room : 0x100000);
	frame.spare = (int32_t) (spare < 0x100000 ? spare : 0x100000);
	for (;;) {
		frame.site = NULL;
		frame.generation = karashi_sh2_jit_generation(cpu->jit);
		karashi_sh2_jit_enter(cpu->jit, cpu, code, &frame);
		spent(cpu, (uint32_t) (frame.start - frame.left));
		cpu->pc = frame.pc;
		calm->stores = frame.stores;
		*end = frame.end;
		if (frame.reason != KARASHI_SH2_JIT_MISS) return returned(cpu, &frame);
		code = karashi_sh2_jit_find(cpu->jit, cpu, frame.pc, frame.site);
		if (!code || frame.kick) return true;
		frame.start = frame.left;
	}
}

bool karashi_sh2_run_pair(struct karashi_sh2 *cpus, unsigned *turn, uint64_t *quantum, uint64_t limit) {
	struct karashi_sh2_jit_frame frame;
	const uint64_t base = *quantum;
	unsigned generation;
	unsigned index;

	if (!cpus[0].jit) return false;
	for (index = 0; index < 2; index++) {
		struct karashi_sh2 *cpu = &cpus[index];
		uint64_t event = karashi_sh2_next_event(cpu);
		if (event < limit + 16) limit = event > 16 ? event - 16 : 0;
		if (base >= limit || !settled(cpu)) return false;
	}
	do {
		generation = karashi_sh2_jit_generation(cpus[0].jit);
		for (index = 0; index < 2; index++) {
			frame.lane[index].resume = translated(&cpus[index]);
			if (!frame.lane[index].resume) return false;
		}
	} while (generation != karashi_sh2_jit_generation(cpus[0].jit));
	for (index = 0; index < 2; index++) {
		struct karashi_sh2 *cpu = &cpus[index];
		struct karashi_sh2_jit_lane *lane = &frame.lane[index];
		lane->cpu = cpu;
		lane->pc = cpu->pc;
		lane->after = cpu->delay_target;
		lane->delay = cpu->delay_pending;
		lane->truth = cpu->sr & SH2_T;
		lane->cycles = (int32_t) (cpu->cycles - base);
	}
	cpus[*turn ^ 1].sr &= ~(uint32_t) SH2_T;
	frame.paired = 1;
	frame.sleeper = NULL;
	frame.kick = 0;
	frame.base = base;
	frame.generation = generation;
	frame.turn = *turn;
	frame.quantum = 0;
	frame.limit = (int32_t) (limit - base < 0x100000 ? limit - base : 0x100000);
	frame.after = cpus[*turn].delay_target;
	frame.site = NULL;
	frame.spare = 0;
	frame.left = -frame.lane[*turn].cycles;
	cpus[*turn].delay_pending = false;
	karashi_sh2_jit_enter(cpus[*turn].jit, &cpus[*turn], frame.lane[*turn].resume, &frame);
	*turn = frame.turn;
	*quantum = base + (uint32_t) frame.quantum;
	index = frame.turn ^ 1;
	spent(&cpus[index], (uint32_t) (frame.lane[index].cycles - (int32_t) (cpus[index].cycles - base)));
	cpus[index].pc = frame.lane[index].pc;
	cpus[index].sr |= frame.lane[index].truth;
	cpus[index].delay_pending = frame.lane[index].delay != 0;
	cpus[index].delay_target = frame.lane[index].after;
	index ^= 1;
	spent(&cpus[index], (uint32_t) (frame.quantum - frame.left - (int32_t) (cpus[index].cycles - base)));
	cpus[index].pc = frame.pc;
	cpus[index].delay_pending = false;
	if (frame.reason == KARASHI_SH2_JIT_MISS) karashi_sh2_jit_find(cpus[index].jit, &cpus[index], frame.pc, frame.site);
	else if (!returned(&cpus[index], &frame)) execute(&cpus[index]);
	return true;
}

uint64_t karashi_sh2_run_until(
	struct karashi_sh2 *cpu, uint64_t end, uint64_t horizon, const struct karashi_sh2 *sleeper, const struct karashi_sh2_watch *watch
) {
	struct karashi_sh2_calm calm = {cpu->stores, sleeper, watch};

	for (;;) {
		while (cpu->cycles < end) {
			if (settled(cpu)
			    && (cpu->jit ? run_translated(cpu, &end, &calm, horizon) : run_mapped(cpu, &end, &calm, horizon))) {
				if (cpu->idle || cpu->polling) return end;
				continue;
			}
			if (!execute(cpu) || cpu->idle || cpu->polling) return end;
		}
		if (end + KARASHI_SH2_QUANTUM > horizon || disturbed(&calm, cpu)) return end;
		end += KARASHI_SH2_QUANTUM;
	}
}

void karashi_sh2_run(struct karashi_sh2 *cpu, uint64_t target) {
	karashi_sh2_run_until(cpu, target, target, NULL, NULL);
}

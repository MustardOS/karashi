#include "scdmain.h"

#include "md.h"
#include "scdfont.h"
#include "scdsave.h"

#include <string.h>

enum {
	SERVICE = 0xfe00,
	SERVICE_BOOT = 0x80,
	SERVICE_FRAME = 0x81,
	SERVICE_FRAME_END = 0x82,
	SERVICE_SIGNAL = 0x83,
	SERVICE_CART = 0x84,
	OP_RETURN = 0x4e75,
	OP_EXCEPTION_RETURN = 0x4e73,
	OP_CALL = 0x4eb8,
	OP_JUMP = 0x4ef9,
	LIBRARY = 0x280,
	LIBRARY_CALLS = 73,
	LIBRARY_FRAME = 4,
	IMAGE_START = 0x200,
	IMAGE_IGNORE = 0x204,
	IMAGE_NOTHING = 0x206,
	IMAGE_FRAME = 0x210,
	IMAGE_SIGNAL = 0x230,
	IMAGE_CART = 0x240,
	JUMP_USER = 0xfffda8,
	STACK = 0xfffd00,
	WORK = 0xff0000,
	SPRITE_CACHE = 0xfff900,
	PALETTE_CACHE = 0xfffb80,
	JUMPS = 0xfffd00,
	REGISTER_CACHE = 0xfffdb4,
	FLAG_CACHE = 0xfffdde,
	COMMAND_CACHE = 0xfffde0,
	ANSWER_CACHE = 0xfffdf0,
	PAD_STATE = 0xfffe20,
	PAD_DELAY = 0xfffe24,
	FRAME_FLAGS = 0xfffe26,
	FRAME_COUNT = 0xfffe27,
	FRAME_FAST = 0xfffe28,
	UPDATE_FLAGS = 0xfffe29,
	RANDOM = 0xfffe2a,
	FONT_BASE = 0xfffe2c,
	PLANE_WIDTH = 0xfffe2e,
	FADE_PLACE = 0xfffe46,
	FADE_LENGTH = 0xfffe47,
	FADE_STEP = 0xfffe48,
	FADE_TARGET = 0xfffe4a,
	VDP_DATA = 0xc00000,
	VDP_CONTROL = 0xc00004,
	GATE_SIGNAL = 0xa12000,
	GATE_CONTROL = 0xa12001,
	GATE_PROTECT = 0xa12002,
	GATE_HINT = 0xa12006,
	GATE_FLAGS = 0xa1200e,
	GATE_COMMAND = 0xa12010,
	GATE_ANSWER = 0xa12020,
	PAD_DATA = 0xa10003,
	PAD_CONTROL = 0xa10009,
	SOUND_RAM = 0xa00000,
	SOUND_BUS = 0xa11100,
	SOUND_RESET = 0xa11200,
	CART_START = 0x600000,
	PROGRAM = 0x6000,
	SECTOR = 2048,
	BOOT_SECTORS = 16,
	LOGO_FRAMES = 40,
	FLAG_CARRY = 1,
	FLAG_ZERO = 4,
	FLAG_TURN = 1,
	FLAG_SHARED = 2,
	SHARE_ACTIVE = 1,
	SHARE_TURN = 2,
	SHARE_LOAD = 4
};

static const uint32_t ENTRY = 0xffff0000;
static const uint32_t ENTRY_STACK = 0xfffffcfc;

static uint8_t peek8(struct karashi_md *md, uint32_t address) {
	return md->cpu.bus.read(md->cpu.bus.context, address & 0xffffff);
}

static uint16_t peek16(struct karashi_md *md, uint32_t address) {
	return md->cpu.bus.read16(md->cpu.bus.context, address & 0xffffff);
}

static uint32_t peek32(struct karashi_md *md, uint32_t address) {
	return (uint32_t) peek16(md, address) << 16 | peek16(md, address + 2);
}

static void poke8(struct karashi_md *md, uint32_t address, unsigned value) {
	md->cpu.bus.write(md->cpu.bus.context, address & 0xffffff, (uint8_t) value);
}

static void poke16(struct karashi_md *md, uint32_t address, unsigned value) {
	md->cpu.bus.write16(md->cpu.bus.context, address & 0xffffff, (uint16_t) value);
}

static void poke32(struct karashi_md *md, uint32_t address, uint32_t value) {
	poke16(md, address, value >> 16);
	poke16(md, address + 2, value & 0xffff);
}

static void put16(uint8_t *place, unsigned value) {
	place[0] = (uint8_t) (value >> 8);
	place[1] = (uint8_t) value;
}

static void put32(uint8_t *place, uint32_t value) {
	put16(place, value >> 16);
	put16(place + 2, value & 0xffff);
}

static uint32_t get32(const uint8_t *place) {
	return (uint32_t) place[0] << 24 | (uint32_t) place[1] << 16 | (uint32_t) place[2] << 8 | place[3];
}

static void set_flag(struct karashi_md *md, unsigned flag, bool on) {
	md->cpu.sr = (uint16_t) ((md->cpu.sr & ~flag) | (on ? flag : 0));
}

void karashi_scdmain_image(uint8_t *boot) {
	static const uint16_t frame[] = {
		0x48e7, 0xfffe, SERVICE | SERVICE_FRAME, OP_CALL, JUMP_USER & 0xffff, SERVICE | SERVICE_FRAME_END, 0x4cdf, 0x7fff, OP_EXCEPTION_RETURN
	};
	static const char title[] = "KARASHI MEGA-CD BOOT";
	unsigned index;

	memset(boot, 0xff, KARASHI_SCD_BIOS_SIZE);
	for (index = 2; index < 64; index++) put32(boot + index * 4, IMAGE_IGNORE);
	put32(boot, STACK);
	put32(boot + 4, IMAGE_START);
	put32(boot + 0x08, 0xfffffd7e);
	put32(boot + 0x0c, 0xfffffd7e);
	for (index = 0; index < 6; index++) put32(boot + 0x10 + index * 4, 0xfffffd84 + index * 6);
	put32(boot + 0x68, 0xfffffd12);
	put32(boot + 0x70, 0xfffffd0c);
	put32(boot + 0x78, 0xfffffd06);
	for (index = 0; index < 16; index++) put32(boot + 0x80 + index * 4, 0xfffffd18 + index * 6);
	memset(boot + 0x100, ' ', 0x100);
	memcpy(boot + 0x100, "SEGA MEGA DRIVE ", 16);
	memcpy(boot + 0x120, title, sizeof(title) - 1);
	put16(boot + IMAGE_START, SERVICE | SERVICE_BOOT);
	put16(boot + IMAGE_START + 2, 0x60fe);
	put16(boot + IMAGE_NOTHING, OP_RETURN);
	put16(boot + IMAGE_IGNORE, OP_EXCEPTION_RETURN);
	for (index = 0; index < sizeof(frame) / sizeof(frame[0]); index++) put16(boot + IMAGE_FRAME + index * 2, frame[index]);
	put16(boot + IMAGE_SIGNAL, SERVICE | SERVICE_SIGNAL);
	put16(boot + IMAGE_SIGNAL + 2, OP_EXCEPTION_RETURN);
	put16(boot + IMAGE_CART, SERVICE | SERVICE_CART);
	put16(boot + IMAGE_CART + 2, OP_RETURN);
	for (index = 0; index < LIBRARY_CALLS; index++) {
		put16(boot + LIBRARY + index * 4, SERVICE | index);
		put16(boot + LIBRARY + index * 4 + 2, OP_RETURN);
	}
	put16(boot + LIBRARY + LIBRARY_FRAME * 4, 0x6000);
	put16(boot + LIBRARY + LIBRARY_FRAME * 4 + 2, (IMAGE_FRAME - (LIBRARY + LIBRARY_FRAME * 4 + 2)) & 0xffff);
}

static void control(struct karashi_md *md, unsigned value) {
	poke16(md, VDP_CONTROL, value);
}

static void aim(struct karashi_md *md, uint32_t command) {
	control(md, command >> 16);
	control(md, command & 0xffff);
}

static void data(struct karashi_md *md, unsigned value) {
	poke16(md, VDP_DATA, value);
}

static uint32_t next_row(struct karashi_md *md, uint32_t command) {
	return command + ((uint32_t) peek16(md, PLANE_WIDTH) << 16);
}

static unsigned cached(struct karashi_md *md, unsigned number) {
	return peek16(md, REGISTER_CACHE + number * 2);
}

static void set_register(struct karashi_md *md, unsigned number, unsigned value) {
	unsigned word = 0x8000 | number << 8 | (value & 0xff);

	if (number < 19) poke16(md, REGISTER_CACHE + number * 2, word);
	control(md, word);
}

static void load_registers(struct karashi_md *md, const uint16_t *list, unsigned count) {
	while (count--) {
		set_register(md, *list >> 8 & 31, *list & 0xff);
		list++;
	}
}

static void load_default_registers(struct karashi_md *md) {
	static const uint16_t list[] = {
		0x8004, 0x8124, 0x9011, 0x8b00, 0x8c81, 0x8334, 0x8230, 0x8407, 0x855c, 0x8d2f, 0x8700, 0x8a00, 0x8f02, 0x9100, 0x9200
	};

	load_registers(md, list, sizeof(list) / sizeof(list[0]));
	poke16(md, PLANE_WIDTH, 128);
}

static void begin_transfer(struct karashi_md *md, unsigned length) {
	control(md, cached(md, 1) | 0x10);
	control(md, 0x9300 | (length & 0xff));
	control(md, 0x9400 | (length >> 8 & 0xff));
}

static void end_transfer(struct karashi_md *md) {
	control(md, cached(md, 1));
	control(md, 0x8f02);
}

static void transfer(struct karashi_md *md, uint32_t command, uint32_t source, unsigned length, bool repair) {
	uint32_t from = source;

	if (repair) source += 2;
	begin_transfer(md, length);
	control(md, 0x8f02);
	control(md, 0x9500 | (source >> 1 & 0xff));
	control(md, 0x9600 | (source >> 9 & 0xff));
	control(md, 0x9700 | (source >> 17 & 0x7f));
	aim(md, command | 0x80);
	end_transfer(md);
	if (!repair) return;
	aim(md, command);
	data(md, peek16(md, from));
	data(md, peek16(md, from + 2));
}

static void fill_transfer(struct karashi_md *md, uint32_t command, unsigned length, unsigned value) {
	begin_transfer(md, length);
	control(md, 0x8f01);
	control(md, 0x9780);
	aim(md, command | 0x80);
	data(md, value << 8 | (value & 0xff));
	end_transfer(md);
}

static void fill(struct karashi_md *md, uint32_t command, unsigned length, unsigned value) {
	aim(md, command);
	do data(md, value);
	while (length--);
}

static void clear_video(struct karashi_md *md) {
	fill_transfer(md, 0x40000000, 0xffff, 0);
	fill(md, 0x40000010, 39, 0);
}

static void clear_tables(struct karashi_md *md) {
	fill_transfer(md, 0x60000002, 0x0fff, 0);
	fill_transfer(md, 0x40000003, 0x0fff, 0);
	fill_transfer(md, 0x60000003, 0x0fff, 0);
	fill(md, 0x78000002, 1, 0);
}

static void clear_memory(struct karashi_md *md, uint32_t address, uint32_t longs) {
	uint32_t index;

	for (index = 0; index <= longs; index++) poke32(md, address + index * 4, 0);
}

static void load_palette(struct karashi_md *md, bool update) {
	uint32_t from = md->cpu.a[1];
	unsigned place = peek8(md, from);
	unsigned count = peek8(md, from + 1);
	unsigned index;

	for (index = 0; index <= count; index++) poke16(md, PALETTE_CACHE + ((place + index * 2) & 0x7f), peek16(md, from + 2 + index * 2));
	md->cpu.a[1] = from + 2 + (count + 1) * 2;
	if (update) poke8(md, UPDATE_FLAGS, peek8(md, UPDATE_FLAGS) | 1);
}

static void copy_palette(struct karashi_md *md) {
	unsigned flags = peek8(md, UPDATE_FLAGS);

	if (!(flags & 1)) return;
	poke8(md, UPDATE_FLAGS, flags & 0xfe);
	transfer(md, 0xc0000000, PALETTE_CACHE, 64, false);
}

static void copy_sprites(struct karashi_md *md) {
	if (peek8(md, FRAME_FLAGS) & 1) transfer(md, 0x78000002, SPRITE_CACHE, 320, false);
}

static unsigned read_pad(struct karashi_md *md, unsigned port) {
	uint32_t address = PAD_DATA + port * 2;
	unsigned upper;
	unsigned lower;

	poke8(md, address, 0x00);
	upper = peek8(md, address);
	poke8(md, address, 0x40);
	lower = peek8(md, address);
	return ~((upper << 2 & 0xc0) | (lower & 0x3f)) & 0xff;
}

static void read_pads(struct karashi_md *md) {
	unsigned port;

	for (port = 0; port < 2; port++) {
		unsigned held = read_pad(md, port);
		unsigned before = peek8(md, PAD_STATE + port * 2);
		poke8(md, PAD_STATE + port * 2, held);
		poke8(md, PAD_STATE + port * 2 + 1, held & ~before);
	}
}

static void prepare_pads(struct karashi_md *md) {
	unsigned port;

	for (port = 0; port < 2; port++) {
		poke8(md, PAD_CONTROL + port * 2, 0x40);
		poke8(md, PAD_DATA + port * 2, 0x40);
	}
}

static void signal_sub(struct karashi_md *md) {
	poke8(md, GATE_SIGNAL, peek8(md, GATE_SIGNAL) | 1);
}

static void set_line_jump(struct karashi_md *md, uint32_t target, unsigned hint) {
	poke32(md, JUMPS + 14, target);
	poke16(md, GATE_HINT, hint);
	set_register(md, 0, cached(md, 0) | 0x10);
}

static void step_random(struct karashi_md *md) {
	unsigned seed = peek16(md, RANDOM);

	poke16(md, RANDOM, (seed * 0x3619 + 0x5d35) & 0xffff);
}

static void load_plain_tiles(struct karashi_md *md, uint32_t command, uint32_t colours, unsigned tiles, const uint8_t *font) {
	uint32_t from = md->cpu.a[1];
	unsigned rows = tiles * 8;

	aim(md, command);
	while (rows--) {
		unsigned pattern = font ? *font++ : peek8(md, from++);
		uint32_t row = 0;
		unsigned pair;
		for (pair = 0; pair < 4; pair++) row = row << 8 | (colours >> (24 - (pattern >> (6 - pair * 2) & 3) * 8) & 0xff);
		data(md, row >> 16);
		data(md, row & 0xffff);
	}
	if (!font) md->cpu.a[1] = from;
}

static void print(struct karashi_md *md) {
	uint32_t command = md->cpu.d[0];
	uint32_t text = md->cpu.a[1];
	unsigned base = peek16(md, FONT_BASE);
	unsigned letter;

	aim(md, command);
	while ((letter = peek8(md, text++)) != 0xff) {
		if (letter) data(md, base + letter);
		else {
			command = next_row(md, command);
			aim(md, command);
		}
	}
	md->cpu.a[1] = text;
	md->cpu.d[0] = command;
}

static void load_map(struct karashi_md *md, unsigned kind) {
	uint32_t command = md->cpu.d[0];
	uint32_t from = md->cpu.a[1];
	unsigned width = md->cpu.d[1] & 0xffff;
	unsigned height = md->cpu.d[2] & 0xffff;
	unsigned value = md->cpu.d[3] & 0xffff;
	unsigned row;
	unsigned column;

	for (row = 0; row <= height; row++) {
		aim(md, command);
		for (column = 0; column <= width; column++) {
			switch (kind) {
				case 0:
					data(md, peek16(md, from));
					from += 2;
					break;
				case 1: data(md, (value & 0xff00) | peek8(md, from++)); break;
				case 2: data(md, value); break;
				case 3: data(md, value++); break;
				default: data(md, value + row + column * (height + 1)); break;
			}
		}
		command = next_row(md, command);
	}
	md->cpu.d[0] = command;
	if (kind < 2) md->cpu.a[1] = from;
	if (kind == 3) md->cpu.d[3] = (md->cpu.d[3] & 0xffff0000) | (value & 0xffff);
}

struct bits {
	struct karashi_md *md;
	uint32_t from;
	uint32_t hold;
	unsigned count;
};

static unsigned look(struct bits *bits, unsigned count) {
	while (bits->count < count) {
		bits->hold = bits->hold << 8 | peek8(bits->md, bits->from++);
		bits->count += 8;
	}
	return bits->hold >> (bits->count - count) & ((1u << count) - 1);
}

static unsigned take(struct bits *bits, unsigned count) {
	unsigned value = count ? look(bits, count) : 0;

	bits->count -= count;
	return value;
}

static unsigned unpack_tiles(struct karashi_md *md, bool memory) {
	struct bits bits = {md, md->cpu.a[1] + 2, 0, 0};
	unsigned head = peek16(md, md->cpu.a[1]);
	unsigned rows = (head & 0x7fff) * 8;
	uint8_t size[256] = {0};
	uint8_t output[256] = {0};
	unsigned colour = 0;
	unsigned total = rows;
	uint32_t row = 0;
	uint32_t before = 0;
	uint32_t place = md->cpu.a[2];
	unsigned dots = 0;

	for (;;) {
		unsigned byte = peek8(md, bits.from++);
		unsigned length;
		unsigned code;
		if (byte == 0xff) break;
		if (byte & 0x80) {
			colour = byte & 15;
			byte = peek8(md, bits.from++);
			if (byte == 0xff) break;
		}
		length = byte & 15;
		code = peek8(md, bits.from++);
		if (!length || length > 8) continue;
		for (code <<= 8 - length; code < 256; code++) {
			size[code] = (uint8_t) length;
			output[code] = (uint8_t) ((byte & 0x70) | colour);
			if ((code + 1) % (256u >> length) == 0) break;
		}
	}
	while (rows) {
		unsigned code = look(&bits, 8);
		unsigned run;
		unsigned value;
		if (code >> 2 == 0x3f) {
			take(&bits, 6);
			run = take(&bits, 3) + 1;
			value = take(&bits, 4);
		} else {
			if (!size[code]) break;
			take(&bits, size[code]);
			run = (output[code] >> 4) + 1u;
			value = output[code] & 15;
		}
		while (run-- && rows) {
			row = row << 4 | value;
			if (++dots < 8) continue;
			if (head & 0x8000) row ^= before;
			before = row;
			if (memory) {
				poke32(md, place, row);
				place += 4;
			} else {
				data(md, row >> 16);
				data(md, row & 0xffff);
			}
			row = 0;
			dots = 0;
			rows--;
		}
	}
	return total * 400;
}

static unsigned inline_cell(struct bits *bits, unsigned mask, unsigned length, unsigned base) {
	unsigned flags = 0;
	unsigned bit;

	for (bit = 0; bit < 2; bit++) {
		if (mask & 2 >> bit && take(bits, 1)) flags |= 0x1000u >> bit;
	}
	return (base | flags) + take(bits, length);
}

static unsigned unpack_map(struct karashi_md *md) {
	uint32_t from = md->cpu.a[1];
	struct bits bits = {md, from + 6, 0, 0};
	unsigned base = md->cpu.d[0] & 0xffff;
	unsigned length = peek8(md, from) & 15;
	unsigned mask = peek8(md, from + 1);
	unsigned rising = (peek16(md, from + 2) + base) & 0xffff;
	unsigned plain = (peek16(md, from + 4) + base) & 0xffff;
	uint32_t place = md->cpu.a[2];
	unsigned limit = 0x8000;

	while (limit--) {
		unsigned mode = take(&bits, 1) ? 4 + take(&bits, 2) : take(&bits, 1);
		unsigned count = take(&bits, 4) + 1;
		unsigned value;
		if (mode == 7 && count == 16) break;
		value = mode >= 4 && mode < 7 ? inline_cell(&bits, mask, length, base) : mode ? plain : rising;
		while (count--) {
			if (mode == 7) value = inline_cell(&bits, mask, length, base);
			poke16(md, place, value);
			place += 2;
			if (mode == 0 || mode == 5) value++;
			if (mode == 6) value--;
		}
		if (mode == 0) rising = value & 0xffff;
	}
	limit = (place - md->cpu.a[2]) * 40 + 2000;
	md->cpu.a[1] = (bits.from + 1) & ~1u;
	md->cpu.a[2] = place;
	return limit;
}

static void set_shared_flags(struct karashi_md *md, unsigned clear, unsigned set) {
	poke8(md, GATE_FLAGS, (peek8(md, GATE_FLAGS) & ~clear) | set);
}

static bool share_registers(struct karashi_md *md) {
	unsigned flags = peek8(md, FLAG_CACHE) & ~(unsigned) FLAG_SHARED;
	unsigned theirs = peek8(md, GATE_FLAGS + 1);
	bool running = (peek8(md, GATE_CONTROL) & 3) == 1;
	unsigned index;

	set_shared_flags(md, 0, SHARE_ACTIVE);
	if (running && (theirs & SHARE_ACTIVE)) {
		if (!(theirs & SHARE_TURN) == !(flags & FLAG_TURN)) return false;
		flags = (flags ^ FLAG_TURN) | FLAG_SHARED;
		poke8(md, FLAG_CACHE + 1, theirs);
		for (index = 0; index < 16; index += 2) {
			poke16(md, GATE_COMMAND + index, peek16(md, COMMAND_CACHE + index));
			poke16(md, COMMAND_CACHE + index, 0);
			poke16(md, ANSWER_CACHE + index, peek16(md, GATE_ANSWER + index));
		}
	}
	poke8(md, FLAG_CACHE, flags);
	if (!running) return true;
	signal_sub(md);
	set_shared_flags(md, 0, SHARE_TURN);
	return true;
}

static void queue_command(struct karashi_md *md, unsigned slot) {
	poke16(md, COMMAND_CACHE + slot * 4, md->cpu.d[0]);
	poke16(md, COMMAND_CACHE + slot * 4 + 2, md->cpu.d[1]);
}

static void clear_shared(struct karashi_md *md) {
	unsigned index;

	poke16(md, FLAG_CACHE, 0);
	poke8(md, GATE_FLAGS, 0);
	for (index = 0; index < 16; index += 2) {
		poke16(md, COMMAND_CACHE + index, 0);
		poke16(md, GATE_COMMAND + index, 0);
	}
}

static uint32_t decimal(unsigned value) {
	unsigned tens = value / 10 % 10;

	return tens << 16 | ((value / 1000 << 12 | value / 100 % 10 << 8 | tens << 4 | value % 10) & 0xffff);
}

static uint32_t choose_random(struct karashi_md *md, int16_t range) {
	int32_t seed = (int16_t) peek16(md, RANDOM);

	return (uint32_t) ((int32_t) (int16_t) (seed * range >> 16) + range / 2);
}

static unsigned darken(unsigned colour, unsigned step) {
	unsigned result = 0;
	unsigned shift;

	for (shift = 0; shift < 12; shift += 4) {
		unsigned part = colour >> shift & 14;
		if (part > step) result |= (part - step) << shift;
	}
	return result;
}

static bool fade_out(struct karashi_md *md) {
	unsigned place = md->cpu.d[0] & 0xff;
	unsigned count = md->cpu.d[1] & 0xffff;
	bool changed = false;
	unsigned index;

	for (index = 0; index <= count; index++) {
		uint32_t cell = PALETTE_CACHE + ((place + index * 2) & 0x7f);
		unsigned colour = peek16(md, cell);
		if (!(colour & 0xeee)) continue;
		poke16(md, cell, darken(colour, 2));
		changed = true;
	}
	poke8(md, UPDATE_FLAGS, peek8(md, UPDATE_FLAGS) | 1);
	return !changed;
}

static void aim_fade(struct karashi_md *md) {
	poke8(md, FADE_PLACE, peek8(md, md->cpu.a[1]));
	poke8(md, FADE_LENGTH, peek8(md, md->cpu.a[1] + 1));
	poke32(md, FADE_TARGET, md->cpu.a[1] + 2);
	poke16(md, FADE_STEP, 14);
}

static void fade_in(struct karashi_md *md) {
	unsigned step = peek16(md, FADE_STEP);
	unsigned place = peek8(md, FADE_PLACE);
	unsigned count = peek8(md, FADE_LENGTH);
	uint32_t target = peek32(md, FADE_TARGET);
	unsigned index;

	if (step) poke16(md, FADE_STEP, step - 2);
	for (index = 0; index <= count; index++) {
		poke16(md, PALETTE_CACHE + ((place + index * 2) & 0x7f), darken(peek16(md, target + index * 2), step));
	}
	poke8(md, UPDATE_FLAGS, peek8(md, UPDATE_FLAGS) | 1);
}

static void repeat_input(struct karashi_md *md) {
	unsigned port = md->cpu.d[0] & 0xffff ? 1 : 0;
	unsigned held = peek8(md, PAD_STATE + port * 2) & 15;
	unsigned pressed = peek8(md, PAD_STATE + port * 2 + 1) & 15;
	unsigned delay = peek8(md, PAD_DELAY + port);

	if (pressed) delay = 20;
	else if (held && delay && !--delay) {
		pressed |= held;
		delay = 5;
	}
	poke8(md, PAD_DELAY + port, delay);
	poke8(md, md->cpu.a[1], pressed);
}

static void run_queue(struct karashi_md *md) {
	uint32_t entry = md->cpu.a[1];
	unsigned length;

	while ((length = peek16(md, entry)) != 0) {
		transfer(md, peek32(md, entry + 2), peek32(md, entry + 6), length, true);
		entry += 10;
	}
	md->cpu.a[1] = entry + 2;
}

static bool load_boot_program(struct karashi_md *md) {
	struct karashi_scd *scd = &md->scd;
	uint8_t boot[KARASHI_DISC_SECTOR];
	uint32_t from;
	uint32_t size;
	uint32_t sector;
	uint32_t place = 0;

	if (!scd->cdd.disc || !karashi_disc_read(scd->cdd.disc, 0, boot) || memcmp(boot + 16, "SEGA", 4) != 0) return false;
	from = get32(boot + 16 + 0x40);
	size = get32(boot + 16 + 0x44);
	memcpy(md->work_ram, boot + 16 + 0x200, SECTOR - 0x200);
	for (sector = 1; sector < BOOT_SECTORS; sector++) {
		uint8_t next[KARASHI_DISC_SECTOR];
		if (karashi_disc_read(scd->cdd.disc, sector, next)) memcpy(md->work_ram + sector * SECTOR - 0x200, next + 16, SECTOR);
	}
	for (sector = from / SECTOR; place < size && PROGRAM + place + SECTOR <= KARASHI_SCD_PROGRAM_SIZE; sector++, place += SECTOR) {
		uint8_t next[KARASHI_DISC_SECTOR];
		if (!karashi_disc_read(scd->cdd.disc, sector, next)) return false;
		memcpy(scd->program + PROGRAM + place, next + 16, SECTOR);
	}
	return true;
}

static void put_jumps(struct karashi_md *md) {
	unsigned index;

	for (index = 0; index < 30; index++) {
		poke16(md, JUMPS + index * 6, OP_JUMP);
		poke32(md, JUMPS + index * 6 + 2, IMAGE_IGNORE);
	}
	poke32(md, JUMPS + 28 * 6 + 2, IMAGE_NOTHING);
	poke32(md, JUMPS + 29 * 6 + 2, IMAGE_CART);
	poke32(md, JUMPS + 2, LIBRARY + 4);
	poke32(md, JUMPS + 8, IMAGE_SIGNAL);
}

static void start_sound(struct karashi_md *md) {
	static const uint8_t idle[] = {0xf3, 0x18, 0xfe};
	unsigned index;

	poke16(md, SOUND_BUS, 0x100);
	poke16(md, SOUND_RESET, 0x100);
	for (index = 0; index < sizeof(idle); index++) poke8(md, SOUND_RAM + index, idle[index]);
	poke16(md, SOUND_RESET, 0);
	poke16(md, SOUND_RESET, 0x100);
	poke16(md, SOUND_BUS, 0);
}

static void start_machine(struct karashi_md *md) {
	struct karashi_m68k *cpu = &md->cpu;

	cpu->sr = 0x2700;
	poke8(md, GATE_CONTROL, 2);
	poke8(md, GATE_CONTROL, 0);
	memset(md->work_ram, 0, sizeof(md->work_ram));
	karashi_scdbios_start(&md->scd);
	put_jumps(md);
	load_default_registers(md);
	clear_video(md);
	fill(md, 0xc0000000, 63, 0);
	prepare_pads(md);
	start_sound(md);
	poke16(md, RANDOM, 0x5a17);
	poke8(md, GATE_FLAGS, 0x80);
	if (!load_boot_program(md)) return;
	poke8(md, GATE_PROTECT, 0x2a);
	md->scd.cpu.bus.write(md->scd.cpu.bus.context, 0xff8003, 5);
	poke8(md, GATE_CONTROL, 1);
	memset(cpu->d, 0, sizeof(cpu->d));
	memset(cpu->a, 0, sizeof(cpu->a));
	cpu->a[7] = ENTRY_STACK;
	cpu->sr = 0x2000;
	cpu->pc = ENTRY;
	set_register(md, 1, 0x64);
}

static bool call_cart(struct karashi_md *md) {
	static const char missing[] = "NOT_EXIST__";
	struct karashi_m68k *cpu = &md->cpu;
	const struct karashi_scdsave save = {cpu, md->scd.backup + KARASHI_SCD_BACKUP_SIZE, KARASHI_SCD_CART_SIZE, CART_START};
	unsigned index;

	if (md->scd.cart_present) return karashi_scdsave_call(&save);
	for (index = 0; !(cpu->d[0] & 0xff) && index < sizeof(missing); index++) poke8(md, cpu->a[1] + index, (uint8_t) missing[index]);
	cpu->d[0] = 0;
	return false;
}

static bool repeat(struct karashi_md *md) {
	md->cpu.pc = md->cpu.instruction_pc;
	return true;
}

static unsigned show_logo(struct karashi_md *md) {
	unsigned count = peek8(md, FRAME_COUNT);

	md->cpu.sr &= 0xf8ff;
	if (count < LOGO_FRAMES) {
		repeat(md);
		return 64;
	}
	poke8(md, FRAME_COUNT, 0);
	return 40;
}

static unsigned call_library(struct karashi_md *md, unsigned number) {
	struct karashi_m68k *cpu = &md->cpu;
	uint32_t *d = cpu->d;
	uint32_t *a = cpu->a;
	unsigned cycles = 200;

	switch (0x280 + number * 4) {
		case 0x280:
		case 0x284:
		case 0x288:
		case 0x28c: start_machine(md); return 1000;
		case 0x294: set_line_jump(md, a[1], (JUMPS + 12) & 0xffff); break;
		case 0x298: read_pads(md); break;
		case 0x29c: d[7] = (d[7] & 0xffffff00) | (a[6] >> 8 == 0xa100 ? 0x0d : 0); break;
		case 0x2a0: clear_video(md); break;
		case 0x2a4: clear_tables(md); break;
		case 0x2a8: fill(md, 0x40000010, 39, 0); break;
		case 0x2ac: load_default_registers(md); break;
		case 0x2b0:
			while (peek16(md, a[1]) & 0x8000) {
				unsigned word = peek16(md, a[1]);
				set_register(md, word >> 8 & 31, word & 0xff);
				a[1] += 2;
			}
			break;
		case 0x2b4: fill(md, d[0], d[1] & 0xffff, d[2]); break;
		case 0x2b8: fill(md, d[0], d[1] & 0xffff, 0); break;
		case 0x2bc: fill_transfer(md, d[0], d[1], 0); break;
		case 0x2c0: fill_transfer(md, d[0], d[1], d[2]); break;
		case 0x2c4: load_map(md, 0); break;
		case 0x2c8: load_map(md, 1); break;
		case 0x2cc: load_map(md, 2); break;
		case 0x2d0: transfer(md, d[0], d[1], d[2] & 0xffff, false); break;
		case 0x2d4: transfer(md, d[0], d[1], d[2] & 0xffff, true); break;
		case 0x2d8: set_register(md, 1, cached(md, 1) | 0x40); break;
		case 0x2dc: set_register(md, 1, cached(md, 1) & 0xbf); break;
		case 0x2e0: load_palette(md, false); break;
		case 0x2e4: load_palette(md, true); break;
		case 0x2e8: copy_palette(md); break;
		case 0x2ec: return unpack_tiles(md, false);
		case 0x2f0: return unpack_tiles(md, true);
		case 0x2f8: clear_memory(md, a[0], d[7]); cycles += (d[7] & 0xffff) * 22; break;
		case 0x304:
		case 0x308:
			if (cpu->instruction_pc != md->scd.frame_wait) {
				poke8(md, FRAME_FLAGS, number * 4 + 0x280 == 0x308 ? 3 : d[0]);
				md->scd.frame_wait = cpu->instruction_pc;
				cpu->sr &= 0xf8ff;
			}
			step_random(md);
			if (peek8(md, FRAME_FLAGS)) repeat(md);
			else md->scd.frame_wait = 0;
			return 100;
		case 0x30c: copy_sprites(md); break;
		case 0x314: set_line_jump(md, a[1], a[1] & 0xffff); break;
		case 0x318: set_register(md, 0, cached(md, 0) & 0xef); break;
		case 0x31c: print(md); break;
		case 0x320: load_plain_tiles(md, d[0], d[1], d[2] & 0xffff, NULL); cycles += (d[2] & 0xffff) * 1600; break;
		case 0x324: load_plain_tiles(md, d[0], d[1], KARASHI_FONT_GLYPHS, karashi_font); cycles += KARASHI_FONT_GLYPHS * 1600; break;
		case 0x328:
			poke16(md, FONT_BASE, 0);
			load_plain_tiles(md, 0x44000000, 0x00011011, KARASHI_FONT_GLYPHS, karashi_font);
			cycles += KARASHI_FONT_GLYPHS * 1600;
			break;
		case 0x32c: repeat_input(md); break;
		case 0x330: return unpack_map(md);
		case 0x334: load_map(md, 4); break;
		case 0x338:
			step_random(md);
			d[0] = choose_random(md, (int16_t) (d[0] & 0xffff));
			break;
		case 0x33c: step_random(md); break;
		case 0x340: clear_shared(md); break;
		case 0x344:
			if (!share_registers(md)) repeat(md);
			break;
		case 0x348: set_shared_flags(md, SHARE_TURN, 0); break;
		case 0x34c:
			if (!(peek8(md, GATE_FLAGS + 1) & 0x40)) {
				repeat(md);
				return 60;
			}
			set_shared_flags(md, SHARE_LOAD, 0);
			break;
		case 0x350: queue_command(md, 0); break;
		case 0x354: queue_command(md, 2); break;
		case 0x358: queue_command(md, 3); break;
		case 0x35c:
			if ((d[0] & 0xffff) == 1) set_shared_flags(md, 0, SHARE_LOAD);
			queue_command(md, 1);
			break;
		case 0x360: signal_sub(md); break;
		case 0x364: return show_logo(md);
		case 0x368: poke32(md, JUMPS + 8, a[1]); break;
		case 0x36c: load_map(md, 3); break;
		case 0x374:
			begin_transfer(md, d[2] & 0xffff);
			control(md, 0x8f01);
			control(md, 0x9500 | (d[1] & 0xff));
			control(md, 0x9600 | (d[1] >> 8 & 0xff));
			control(md, 0x97c0);
			aim(md, d[0] | 0xc0);
			end_transfer(md);
			break;
		case 0x37c: d[1] = (d[1] & 0xff) / 10 << 16 | (((d[1] & 0xff) / 10 << 4 | (d[1] & 0xff) % 10) & 0xff); break;
		case 0x380: d[1] = decimal(d[1] & 0xffff); break;
		case 0x384:
			fill(md, 0xc0000000, 0, 0);
			set_register(md, 1, cached(md, 1) & 0xbf);
			break;
		case 0x388: set_flag(md, FLAG_ZERO, fade_out(md)); break;
		case 0x38c: fade_in(md); break;
		case 0x390: aim_fade(md); break;
		case 0x394: run_queue(md); break;
		default: break;
	}
	return cycles;
}

unsigned karashi_scdmain_service(void *context, uint16_t opcode) {
	struct karashi_md *md = context;
	struct karashi_m68k *cpu = &md->cpu;
	unsigned number = opcode & 0xff;

	if (!md->scd_present || md->scd.boot_present || cpu->instruction_pc >= KARASHI_SCD_BIOS_SIZE || opcode >> 8 != SERVICE >> 8) return 0;
	switch (number) {
		case SERVICE_BOOT: start_machine(md); return 1000;
		case SERVICE_FRAME:
			if (!share_registers(md)) {
				repeat(md);
				return 60;
			}
			if (!peek8(md, FRAME_FAST)) {
				copy_palette(md);
				if (!(peek8(md, FRAME_FLAGS) & 2)) cpu->pc += 4;
				poke8(md, FRAME_COUNT, peek8(md, FRAME_COUNT) + 1);
			} else cpu->pc += 4;
			return 300;
		case SERVICE_FRAME_END:
			read_pads(md);
			poke8(md, FRAME_FLAGS, 0);
			return 300;
		case SERVICE_SIGNAL:
			signal_sub(md);
			poke8(md, FRAME_COUNT, peek8(md, FRAME_COUNT) + 1);
			return 60;
		case SERVICE_CART: set_flag(md, FLAG_CARRY, !call_cart(md)); return 1500;
		default: return number < LIBRARY_CALLS ? call_library(md, number) : 0;
	}
}

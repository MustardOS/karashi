#include "scd.h"

#include "scdmain.h"
#include "scdsave.h"

#include <string.h>

enum {
	CART_ID = 4,
	REG_RESET = 0x00,
	REG_MEMORY = 0x02,
	REG_CDC_MODE = 0x04,
	REG_CDC_DATA = 0x06,
	REG_HOST_DATA = 0x08,
	REG_DMA_ADDRESS = 0x0a,
	REG_STOPWATCH = 0x0c,
	REG_FLAGS = 0x0e,
	REG_COMMAND = 0x10,
	REG_STATUS = 0x20,
	REG_TIMER = 0x30,
	REG_INTERRUPTS = 0x32,
	REG_FADER = 0x34,
	REG_DRIVE = 0x36,
	REG_REPLY = 0x38,
	REG_ORDER = 0x42,
	REG_FONT_COLOUR = 0x4c,
	REG_FONT_BITS = 0x4e,
	REG_FONT_DATA = 0x50,
	REG_STAMP_SIZE = 0x58,
	REG_STAMP_MAP = 0x5a,
	REG_IMAGE_CELLS = 0x5c,
	REG_IMAGE_START = 0x5e,
	REG_IMAGE_OFFSET = 0x60,
	REG_IMAGE_WIDTH = 0x62,
	REG_IMAGE_HEIGHT = 0x64,
	REG_TRACE = 0x66,
	SUB_RUN = 1,
	SUB_HOLD = 2,
	MEMORY_RETURN = 1,
	MEMORY_NO_ACCESS = 2,
	MEMORY_SPLIT = 4,
	MODE_END = 0x8000,
	MODE_READY = 0x4000,
	DRIVE_ACTIVE = 4,
	INTERRUPT_GRAPHICS = 1,
	INTERRUPT_MAIN,
	INTERRUPT_TIMER,
	INTERRUPT_DRIVE,
	INTERRUPT_CDC,
	SLICE = 384,
	WATCH_SLICE = 64,
	DRIVE_RATE = 75,
	FULL_VOLUME = 1024,
	CD_FRAMES = KARASHI_DISC_SECTOR / 4,
	DOT_CYCLES = 5,
	TRANSFER_CYCLES = 8,
	SAMPLE_CYCLES = 40,
	READY_CYCLES = 1250000,
	DECODE_UNITS = 2352,
	DECODE_LEAD = 300,
	DECODE_RELEASE = 940,
	DECODE_EXPIRE = 2048,
	PCM_GAIN = 176,
	CD_GAIN = 176
};

static const uint64_t never = UINT64_MAX;

static uint64_t sub_now(const struct karashi_scd *scd) {
	return scd->cpu.cycles;
}

static void note_change(struct karashi_scd *scd) {
	if (!scd->changed) scd->change_time = sub_now(scd);
	scd->changed = true;
}

static void update_level(struct karashi_scd *scd) {
	unsigned active = scd->pending;
	unsigned level = 0;

	while (active >>= 1) level++;
	karashi_m68k_set_irq(&scd->cpu, level);
}

static void raise_interrupt(struct karashi_scd *scd, unsigned level) {
	if (scd->reg[REG_INTERRUPTS >> 1] >> level & 1) scd->pending |= (uint8_t) (1u << level);
	update_level(scd);
}

static void update_cdc(struct karashi_scd *scd) {
	bool line = karashi_cdc_interrupt(&scd->cdc);

	if (line && !scd->cdc_line) raise_interrupt(scd, INTERRUPT_CDC);
	scd->cdc_line = line;
}

static void sub_acknowledge(void *context, unsigned level) {
	struct karashi_scd *scd = context;

	scd->pending &= (uint8_t) ~(1u << level);
	update_level(scd);
}

static bool halted(const struct karashi_scd *scd) {
	return (scd->control & (SUB_RUN | SUB_HOLD)) != SUB_RUN;
}

static uint8_t *split_bank(struct karashi_scd *scd, bool sub) {
	return scd->word + (scd->swapped != sub ? KARASHI_SCD_WORD_SIZE / 2 : 0);
}

static uint32_t protected_size(const struct karashi_scd *scd) {
	return (uint32_t) (scd->reg[REG_MEMORY >> 1] >> 8) << 9;
}

static void map_sub(struct karashi_scd *scd) {
	struct karashi_m68k_bus *bus = &scd->cpu.bus;
	uint32_t guarded = protected_size(scd);
	unsigned page;

	for (page = 0; page < 8; page++) {
		bus->read_map[page] = scd->program + (page << 16);
		bus->write_map[page] = page << 16 >= guarded ? scd->program + (page << 16) : NULL;
	}
	for (page = 0; page < 4; page++) {
		uint8_t *data = !scd->wide && scd->sub_owner ? scd->word + (page << 16) : NULL;
		bus->read_map[8 + page] = bus->write_map[8 + page] = data;
	}
	for (page = 0; page < 2; page++) {
		uint8_t *data = scd->wide ? split_bank(scd, true) + (page << 16) : NULL;
		bus->read_map[12 + page] = bus->write_map[12 + page] = data;
	}
	scd->cpu.guarded = !scd->wide && !scd->sub_owner;
	if (!scd->cpu.guarded) scd->stalled = false;
	scd->mapped = false;
}

static void change_layout(struct karashi_scd *scd, bool wide) {
	static uint8_t copy[KARASHI_SCD_WORD_SIZE];
	uint32_t index;

	if (wide == scd->wide) return;
	memcpy(copy, scd->word, sizeof(copy));
	for (index = 0; index < KARASHI_SCD_WORD_SIZE / 4; index++) {
		uint8_t *first = scd->word + (wide ? index * 2 : index * 4);
		uint8_t *second = wide ? first + KARASHI_SCD_WORD_SIZE / 2 : first + 2;
		const uint8_t *from = copy + (wide ? index * 4 : index * 2);
		const uint8_t *other = wide ? from + 2 : from + KARASHI_SCD_WORD_SIZE / 2;
		memcpy(first, from, 2);
		memcpy(second, other, 2);
	}
	scd->wide = wide;
}

static uint16_t memory_mode(const struct karashi_scd *scd) {
	uint16_t mode = scd->reg[REG_MEMORY >> 1] & 0xff18;

	if (scd->wide) return (uint16_t) (mode | MEMORY_SPLIT | (scd->wanted ? MEMORY_NO_ACCESS : 0) | (scd->swapped ? MEMORY_RETURN : 0));
	return mode | (scd->sub_owner ? MEMORY_NO_ACCESS : MEMORY_RETURN);
}

static void draw_stamps(struct karashi_scd *scd);
static void move_block(struct karashi_scd *scd);

static void apply_ownership(struct karashi_scd *scd) {
	map_sub(scd);
	if (scd->graphics_held && !scd->wide && scd->sub_owner) draw_stamps(scd);
	if (scd->transfer_held && (scd->wide || scd->sub_owner)) move_block(scd);
}

static void write_memory_mode(struct karashi_scd *scd, uint16_t value) {
	uint16_t *mode = &scd->reg[REG_MEMORY >> 1];
	bool give = (value & MEMORY_RETURN) != 0;

	*mode = (uint16_t) ((*mode & 0xff00) | (value & 0x18));
	if (give) scd->sub_owner = false;
	if (give != scd->swapped) scd->wanted = false;
	scd->swapped = give;
	change_layout(scd, (value & MEMORY_SPLIT) != 0);
	note_change(scd);
	apply_ownership(scd);
}

static void push(struct karashi_scd_stream *stream, int16_t left, int16_t right) {
	uint32_t place = stream->head & (KARASHI_SCD_STREAM_SIZE - 1);

	if (stream->head - stream->tail >= KARASHI_SCD_STREAM_SIZE) stream->tail++;
	stream->samples[place * 2] = left;
	stream->samples[place * 2 + 1] = right;
	stream->head++;
}

static void sync_pcm(struct karashi_scd *scd, uint64_t time) {
	int16_t samples[128];

	while (time >= scd->pcm_time + KARASHI_SCD_TICK) {
		uint64_t due = (time - scd->pcm_time) / KARASHI_SCD_TICK;
		unsigned count = due < 64 ? (unsigned) due : 64;
		unsigned index;
		karashi_pcm_generate(&scd->pcm, samples, count);
		for (index = 0; index < count; index++) push(&scd->pcm_stream, samples[index * 2], samples[index * 2 + 1]);
		scd->pcm_time += (uint64_t) count * KARASHI_SCD_TICK;
	}
}

static void sync_cd(struct karashi_scd *scd, unsigned place) {
	unsigned target = scd->reg[REG_FADER >> 1] >> 4 & 0x7ff;
	const uint8_t *data = scd->cdd.data + scd->audio_place * 4;

	if (target > FULL_VOLUME) target = FULL_VOLUME;
	for (; scd->audio_place < place; scd->audio_place++, data += 4) {
		int32_t left = 0;
		int32_t right = 0;
		if (scd->volume < target) scd->volume++;
		else if (scd->volume > target) scd->volume--;
		if (scd->cdd.audible) {
			left = (int16_t) (data[0] | data[1] << 8) * scd->volume / FULL_VOLUME;
			right = (int16_t) (data[2] | data[3] << 8) * scd->volume / FULL_VOLUME;
		}
		push(&scd->cd_stream, (int16_t) left, (int16_t) right);
	}
}

static uint64_t drive_start(const struct karashi_scd *scd) {
	return scd->drive_time - KARASHI_SCD_CLOCK / DRIVE_RATE;
}

static void sync_audio(struct karashi_scd *scd, uint64_t time) {
	uint64_t since = time > drive_start(scd) ? time - drive_start(scd) : 0;
	uint64_t place = since * KARASHI_SCD_CD_RATE / KARASHI_SCD_CLOCK;

	sync_pcm(scd, time);
	sync_cd(scd, place < CD_FRAMES ? (unsigned) place : CD_FRAMES);
}

static void show_reply(struct karashi_scd *scd) {
	unsigned index;

	for (index = 0; index < KARASHI_CDD_REPLY / 2; index++) {
		scd->reg[(REG_REPLY >> 1) + index] = (uint16_t) (scd->cdd.reply[index * 2] << 8 | scd->cdd.reply[index * 2 + 1]);
	}
}

static uint64_t part_of_frame(unsigned units) {
	return (uint64_t) KARASHI_SCD_CLOCK * units / (DRIVE_RATE * DECODE_UNITS);
}

static void drive_tick(struct karashi_scd *scd) {
	sync_cd(scd, CD_FRAMES);
	scd->audio_place = 0;
	if (karashi_cdd_tick(&scd->cdd)) scd->fresh = true;
	if (scd->reg[REG_DRIVE >> 1] & DRIVE_ACTIVE) {
		karashi_cdd_answer(&scd->cdd);
		show_reply(scd);
		raise_interrupt(scd, INTERRUPT_DRIVE);
	}
	scd->drive_part += KARASHI_SCD_CLOCK % DRIVE_RATE;
	scd->drive_time += KARASHI_SCD_CLOCK / DRIVE_RATE + scd->drive_part / DRIVE_RATE;
	scd->drive_part %= DRIVE_RATE;
}

static void decode_step(struct karashi_scd *scd) {
	switch (scd->decode_stage++) {
		case 0:
			karashi_cdc_decode(&scd->cdc, scd->fresh ? scd->cdd.data : NULL);
			scd->fresh = false;
			scd->decode_start = scd->decode_time;
			scd->decode_time = scd->decode_start + part_of_frame(DECODE_RELEASE);
			break;
		case 1:
			karashi_cdc_release(&scd->cdc);
			scd->decode_time = scd->decode_start + part_of_frame(DECODE_EXPIRE);
			break;
		default:
			karashi_cdc_expire(&scd->cdc);
			scd->decode_time = scd->decode_start + part_of_frame(DECODE_UNITS);
			scd->decode_stage = 0;
			break;
	}
	update_cdc(scd);
}

static void end_transfer(struct karashi_scd *scd) {
	scd->reg[REG_CDC_MODE >> 1] |= MODE_END;
	note_change(scd);
	update_cdc(scd);
}

static void fetch_host(struct karashi_scd *scd) {
	scd->host = karashi_cdc_word(&scd->cdc);
	scd->reg[REG_CDC_MODE >> 1] |= MODE_READY;
	note_change(scd);
	if (!scd->cdc.active) end_transfer(scd);
}

static uint16_t host_word(struct karashi_scd *scd, unsigned target) {
	uint16_t *mode = &scd->reg[REG_CDC_MODE >> 1];
	uint16_t value = scd->host;

	if ((*mode >> 8 & 7) != target || !(*mode & MODE_READY)) return value;
	*mode &= (uint16_t) ~MODE_READY;
	if (scd->cdc.active) fetch_host(scd);
	return value;
}

static void move_block(struct karashi_scd *scd) {
	uint32_t address = (uint32_t) scd->reg[REG_DMA_ADDRESS >> 1] << 3;
	unsigned target = scd->reg[REG_CDC_MODE >> 1] >> 8 & 7;
	unsigned words = (karashi_cdc_remaining(&scd->cdc) + 1) / 2;
	const struct karashi_cdc *cdc = &scd->cdc;
	uint16_t source = cdc->source;
	unsigned index;

	scd->transfer_held = false;
	if (target == 4) sync_pcm(scd, sub_now(scd));
	for (index = 0; index < words; index++, address += 2, source += 2) {
		uint8_t *place;
		if (target == 4) place = scd->pcm.ram + ((uint32_t) scd->pcm.bank << 12 | (address >> 1 & 0xffe));
		else if (target == 5) place = scd->program + (address & (KARASHI_SCD_PROGRAM_SIZE - 2));
		else if (scd->wide) place = split_bank(scd, true) + (address & (KARASHI_SCD_WORD_SIZE / 2 - 2));
		else place = scd->word + (address & (KARASHI_SCD_WORD_SIZE - 2));
		if (target == 4) address += 2;
		place[0] = cdc->ram[source & (KARASHI_CDC_RAM_SIZE - 1)];
		place[1] = cdc->ram[(source + 1) & (KARASHI_CDC_RAM_SIZE - 1)];
	}
	scd->cdc.source = source;
	scd->reg[REG_DMA_ADDRESS >> 1] = (uint16_t) (address >> 3);
	scd->transfer_time = sub_now(scd) + (uint64_t) words * (target == 4 ? SAMPLE_CYCLES : TRANSFER_CYCLES);
}

static void start_transfer(struct karashi_scd *scd) {
	uint16_t *mode = &scd->reg[REG_CDC_MODE >> 1];
	unsigned target = *mode >> 8 & 7;

	*mode &= (uint16_t) ~(MODE_END | MODE_READY);
	note_change(scd);
	if (target == 2 || target == 3) fetch_host(scd);
	else if (target == 7 && !scd->wide && !scd->sub_owner) scd->transfer_held = true;
	else if (target == 4 || target == 5 || target == 7) move_block(scd);
}

static void write_cdc(struct karashi_scd *scd, uint8_t value) {
	bool decoding = karashi_cdc_decoding(&scd->cdc);

	if (karashi_cdc_write(&scd->cdc, value)) start_transfer(scd);
	if (!scd->cdc.active) {
		scd->transfer_time = never;
		scd->transfer_held = false;
	}
	if (!karashi_cdc_decoding(&scd->cdc)) scd->decode_time = never;
	else if (!decoding) {
		scd->decode_stage = 0;
		scd->decode_time = sub_now(scd) + part_of_frame(DECODE_UNITS - DECODE_LEAD);
	}
	update_cdc(scd);
}

static uint8_t mixed(uint8_t old, uint8_t value, unsigned priority) {
	uint8_t high = value & 0xf0;
	uint8_t low = value & 0x0f;

	if (priority == 1) {
		if (old & 0xf0) high = old & 0xf0;
		if (old & 0x0f) low = old & 0x0f;
	} else if (priority == 2) {
		if (!high) high = old & 0xf0;
		if (!low) low = old & 0x0f;
	}
	return high | low;
}

static void draw_stamps(struct karashi_scd *scd) {
	uint8_t *memory = scd->word;
	uint32_t mask = KARASHI_SCD_WORD_SIZE - 1;
	uint16_t size = scd->reg[REG_STAMP_SIZE >> 1];
	unsigned priority = scd->reg[REG_MEMORY >> 1] >> 3 & 3;
	unsigned stamp = size & 2 ? 5 : 4;
	unsigned span = size & 4 ? 12 : 8;
	uint32_t area = 1u << (span + 11);
	unsigned columns = span - stamp;
	uint32_t map = ((uint32_t) scd->reg[REG_STAMP_MAP >> 1] << 2) & ~((2u << (columns * 2)) - 1) & mask;
	uint32_t column = ((scd->reg[REG_IMAGE_CELLS >> 1] & 31) + 1) * 32;
	uint32_t start = ((uint32_t) (scd->reg[REG_IMAGE_START >> 1] & 0xfff8) << 2);
	unsigned offset = scd->reg[REG_IMAGE_OFFSET >> 1];
	unsigned width = scd->reg[REG_IMAGE_WIDTH >> 1] & 0x1ff;
	unsigned height = scd->reg[REG_IMAGE_HEIGHT >> 1] & 0xff;
	uint32_t trace = ((uint32_t) (scd->reg[REG_TRACE >> 1] & 0xfffe) << 2) & mask;
	unsigned line;

	for (line = 0; line < height; line++, trace = (trace + 8) & mask) {
		uint32_t x = (uint32_t) (memory[trace] << 8 | memory[trace + 1]) << 8;
		uint32_t y = (uint32_t) (memory[trace + 2] << 8 | memory[trace + 3]) << 8;
		uint32_t step_x = (uint32_t) (int32_t) (int16_t) (memory[trace + 4] << 8 | memory[trace + 5]);
		uint32_t step_y = (uint32_t) (int32_t) (int16_t) (memory[trace + 6] << 8 | memory[trace + 7]);
		uint32_t row = start + ((offset >> 3 & 7) + line) * 4;
		unsigned dot = offset & 7;
		unsigned left;
		uint32_t held = UINT32_MAX;
		uint16_t entry = 0;

		for (left = width; left; left--, dot++, x += step_x, y += step_y) {
			uint32_t place = (row + (dot >> 3) * column + (dot >> 1 & 3)) & mask;
			unsigned colour = 0;
			uint8_t value;
			x &= 0xffffff;
			y &= 0xffffff;
			if ((size & 1) || (x < area && y < area)) {
				uint32_t across = x & (area - 1);
				uint32_t down = y & (area - 1);
				uint32_t cell = (down >> (11 + stamp) << columns | across >> (11 + stamp)) * 2;
				if (cell != held) {
					held = cell;
					entry = (uint16_t) (memory[(map + cell) & mask] << 8 | memory[(map + cell + 1) & mask]);
				}
				if (entry & (stamp == 5 ? 0x7fc : 0x7ff)) {
					unsigned edge = (1u << stamp) - 1;
					unsigned inner_x = across >> 11 & edge;
					unsigned inner_y = down >> 11 & edge;
					uint32_t source;
					if (entry & 0x8000) inner_x ^= edge;
					if (entry & 0x4000) {
						inner_x ^= edge;
						inner_y ^= edge;
					}
					if (entry & 0x2000) {
						unsigned turned = inner_x;
						inner_x = inner_y ^ edge;
						inner_y = turned;
					}
					source = ((uint32_t) (entry & (stamp == 5 ? 0x7fc : 0x7ff)) << 7)
					         + (inner_x >> 3 << (stamp + 2)) + inner_y * 4 + (inner_x >> 1 & 3);
					colour = memory[source & mask] >> (inner_x & 1 ? 0 : 4) & 15;
				}
			}
			value = dot & 1 ? (uint8_t) ((memory[place] & 0xf0) | colour) : (uint8_t) ((memory[place] & 0x0f) | colour << 4);
			if (priority == 1 && memory[place] & (dot & 1 ? 0x0f : 0xf0)) continue;
			if (priority == 2 && !colour) continue;
			memory[place] = value;
		}
	}
	scd->graphics_held = false;
	scd->reg[REG_TRACE >> 1] = (uint16_t) (trace >> 2);
	scd->graphics_time = sub_now(scd) + (uint64_t) width * height * DOT_CYCLES + 1;
}

static unsigned lines_left(const struct karashi_scd *scd) {
	unsigned width = scd->reg[REG_IMAGE_WIDTH >> 1];
	unsigned height = scd->reg[REG_IMAGE_HEIGHT >> 1];
	uint64_t left;

	if (scd->graphics_time == never || !width) return height;
	left = (scd->graphics_time - sub_now(scd)) / ((uint64_t) width * DOT_CYCLES) + 1;
	return left < height ? (unsigned) left : height;
}

static uint16_t font_word(const struct karashi_scd *scd, unsigned index) {
	unsigned bits = scd->reg[REG_FONT_BITS >> 1] >> ((3 - index) * 4);
	unsigned colour = scd->reg[REG_FONT_COLOUR >> 1];
	uint16_t value = 0;
	unsigned bit;

	for (bit = 4; bit; bit--) value = (uint16_t) (value << 4 | (bits >> (bit - 1) & 1 ? colour >> 4 & 15 : colour & 15));
	return value;
}

static uint16_t gate_read(struct karashi_scd *scd, unsigned offset, uint16_t lanes) {
	uint16_t value;

	switch (offset) {
		case REG_RESET: return (uint16_t) ((scd->reg[REG_RESET >> 1] & 0x0300) | (sub_now(scd) >= scd->ready_time));
		case REG_MEMORY: return memory_mode(scd);
		case REG_CDC_MODE: return (uint16_t) ((scd->reg[offset >> 1] & 0xff00) | scd->cdc.address);
		case REG_CDC_DATA:
			value = lanes & 0xff ? karashi_cdc_read(&scd->cdc) : 0;
			update_cdc(scd);
			return value;
		case REG_HOST_DATA: return host_word(scd, 3);
		case REG_STOPWATCH: return (uint16_t) ((sub_now(scd) - scd->watch_start) / KARASHI_SCD_TICK & 0xfff);
		case REG_FADER: return (scd->reg[offset >> 1] >> 4 & 0x7ff) == scd->volume ? 0 : 0x8000;
		case REG_DRIVE: return (uint16_t) ((scd->reg[offset >> 1] & 4) | (scd->cdd.audible ? 0 : 0x100));
		case REG_IMAGE_HEIGHT: return (uint16_t) lines_left(scd);
		case REG_FONT_DATA:
		case REG_FONT_DATA + 2:
		case REG_FONT_DATA + 4:
		case REG_FONT_DATA + 6: return font_word(scd, (offset - REG_FONT_DATA) >> 1);
		default: return scd->reg[offset >> 1];
	}
}

static void set_timer(struct karashi_scd *scd, unsigned ticks) {
	uint64_t next = sub_now(scd) + KARASHI_SCD_TICK;

	if (scd->timer_time != never) next -= (KARASHI_SCD_TICK - (scd->timer_time - sub_now(scd)) % KARASHI_SCD_TICK) % KARASHI_SCD_TICK;
	scd->reg[REG_TIMER >> 1] = (uint16_t) ticks;
	scd->timer_time = ticks ? next + (uint64_t) ticks * KARASHI_SCD_TICK : never;
}

static uint16_t refuse(struct karashi_scd *scd) {
	scd->cpu.refused = scd->stalled = true;
	return 0;
}

static void gate_write(struct karashi_scd *scd, unsigned offset, uint16_t value, uint16_t lanes) {
	uint16_t *reg = &scd->reg[offset >> 1];
	uint16_t merged = (uint16_t) ((*reg & ~lanes) | (value & lanes));

	switch (offset) {
		case REG_RESET:
			if (lanes & 0xff00) *reg = (uint16_t) ((*reg & 0xfcff) | (value & 0x0200));
			if ((lanes & 0xff) && !(value & 1)) {
				karashi_cdc_reset(&scd->cdc);
				scd->decode_time = scd->transfer_time = never;
				scd->transfer_held = scd->cdc_line = false;
				scd->ready_time = sub_now(scd) + READY_CYCLES;
			}
			return;
		case REG_MEMORY:
			write_memory_mode(scd, value);
			return;
		case REG_CDC_MODE:
			if (lanes & 0xff00) {
				*reg = (uint16_t) (value & 0x0700);
				scd->reg[REG_DMA_ADDRESS >> 1] = 0;
			}
			if (lanes & 0xff) scd->cdc.address = value & 31;
			return;
		case REG_CDC_DATA:
			if (lanes & 0xff) write_cdc(scd, (uint8_t) value);
			return;
		case REG_HOST_DATA: return;
		case REG_STOPWATCH: scd->watch_start = sub_now(scd); return;
		case REG_FLAGS:
			*reg = (uint16_t) ((*reg & 0xff00) | (value & 0xff));
			note_change(scd);
			return;
		case REG_TIMER:
			set_timer(scd, value & 0xff);
			return;
		case REG_INTERRUPTS:
			if (lanes & 0xff) *reg = value & 0x7e;
			return;
		case REG_FADER:
			sync_audio(scd, sub_now(scd));
			*reg = merged & 0x7ffe;
			return;
		case REG_DRIVE: *reg = merged & 4; return;
		case REG_ORDER:
		case REG_ORDER + 2:
		case REG_ORDER + 4:
		case REG_ORDER + 6:
		case REG_ORDER + 8:
			*reg = merged & 0x0f0f;
			if (lanes & 0xff00) scd->cdd.command[offset - REG_ORDER] = value >> 8 & 15;
			if (lanes & 0xff) scd->cdd.command[offset - REG_ORDER + 1] = value & 15;
			if (offset == REG_ORDER + 8) scd->cdd.ordered = true;
			return;
		case REG_FONT_COLOUR: *reg = merged & 0xff; return;
		case REG_STAMP_SIZE: *reg = (uint16_t) ((*reg & 0x8000) | (merged & 7)); return;
		case REG_IMAGE_CELLS: *reg = merged & 31; return;
		case REG_IMAGE_START: *reg = merged & 0xfff8; return;
		case REG_IMAGE_OFFSET: *reg = merged & 63; return;
		case REG_IMAGE_WIDTH: *reg = merged & 0x1ff; return;
		case REG_IMAGE_HEIGHT: *reg = merged & 0xff; return;
		case REG_TRACE:
			*reg = merged & 0xfffe;
			if (scd->reg[REG_STAMP_SIZE >> 1] & 0x8000) return;
			scd->reg[REG_STAMP_SIZE >> 1] |= 0x8000;
			if (!scd->wide && scd->sub_owner) draw_stamps(scd);
			else scd->graphics_held = true;
			return;
		default: break;
	}
	if (offset >= REG_COMMAND && offset < REG_STATUS) return;
	if (offset >= REG_REPLY && offset < REG_ORDER) return;
	if (offset >= REG_FONT_DATA && offset < REG_STAMP_SIZE) return;
	if (offset >= REG_STATUS && offset < REG_TIMER) note_change(scd);
	*reg = merged;
}

static uint8_t *sub_word(struct karashi_scd *scd, uint32_t address) {
	unsigned page = address >> 16 & 15;

	if (page >= 8 && page < 12 && !scd->wide && scd->sub_owner) return scd->word + (address & (KARASHI_SCD_WORD_SIZE - 2));
	if ((page == 12 || page == 13) && scd->wide) return split_bank(scd, true) + (address & (KARASHI_SCD_WORD_SIZE / 2 - 2));
	return NULL;
}

static uint16_t sub_read(struct karashi_scd *scd, uint32_t address, uint16_t lanes) {
	unsigned page = address >> 16 & 15;
	const uint8_t *word = sub_word(scd, address);

	if (word) return (uint16_t) (word[0] << 8 | word[1]);

	if (page < 8) {
		const uint8_t *data = scd->program + (address & (KARASHI_SCD_PROGRAM_SIZE - 2));
		return (uint16_t) (data[0] << 8 | data[1]);
	}
	if (page < 12 && scd->wide) {
		uint8_t value = split_bank(scd, true)[address >> 1 & 0x1ffff];
		return (uint16_t) ((value & 0xf0) << 4 | (value & 0x0f));
	}
	if (page < 12) return refuse(scd);
	if (page == 15) {
		unsigned offset = address & 0xffff;
		if (offset >= 0x8000) {
			offset &= 0x1fe;
			if ((offset >= REG_COMMAND && offset < REG_STATUS) || offset == REG_FLAGS || offset == REG_MEMORY) {
				scd->cpu.steady_events++;
				scd->cpu.steady_cycles = scd->cpu.cycles;
			}
			return gate_read(scd, offset, lanes);
		}
		if (offset < 0x4000) {
			if (offset < 0x2000) sync_pcm(scd, sub_now(scd));
			return karashi_pcm_read(&scd->pcm, offset >> 1 & 0x1fff);
		}
	}
	if (page == 14) return (uint16_t) (0xff00 | scd->backup[address >> 1 & (KARASHI_SCD_BACKUP_SIZE - 1)]);
	return 0xffff;
}

static void sub_write(struct karashi_scd *scd, uint32_t address, uint16_t value, uint16_t lanes) {
	unsigned page = address >> 16 & 15;
	uint8_t *word = sub_word(scd, address);

	if (word) {
		if (lanes & 0xff00) word[0] = (uint8_t) (value >> 8);
		if (lanes & 0xff) word[1] = (uint8_t) value;
		return;
	}

	if (page < 8) {
		uint32_t place = address & (KARASHI_SCD_PROGRAM_SIZE - 2);
		if (place < protected_size(scd)) return;
		if (lanes & 0xff00) scd->program[place] = (uint8_t) (value >> 8);
		if (lanes & 0xff) scd->program[place + 1] = (uint8_t) value;
		return;
	}
	if (page < 12 && scd->wide) {
		uint8_t *data = split_bank(scd, true) + (address >> 1 & 0x1ffff);
		uint8_t packed = (uint8_t) ((value >> 4 & 0xf0) | (value & 0x0f));
		uint8_t keep = (uint8_t) ((lanes & 0xff00 ? 0 : 0xf0) | (lanes & 0xff ? 0 : 0x0f));
		packed = mixed(*data, packed, scd->reg[REG_MEMORY >> 1] >> 3 & 3);
		*data = (uint8_t) ((*data & keep) | (packed & ~keep));
		return;
	}
	if (page < 12) {
		refuse(scd);
		return;
	}
	if (page == 15) {
		unsigned offset = address & 0xffff;
		if (offset >= 0x8000) gate_write(scd, offset & 0x1fe, value, lanes);
		else if (offset < 0x4000 && (lanes & 0xff)) {
			sync_pcm(scd, sub_now(scd));
			karashi_pcm_write(&scd->pcm, offset >> 1 & 0x1fff, (uint8_t) value);
		}
		return;
	}
	if (page == 14 && (lanes & 0xff)) scd->backup[address >> 1 & (KARASHI_SCD_BACKUP_SIZE - 1)] = (uint8_t) value;
}

static uint8_t bus_read8(void *context, uint32_t address) {
	return (uint8_t) (sub_read(context, address, address & 1 ? 0x00ff : 0xff00) >> (address & 1 ? 0 : 8));
}

static void bus_write8(void *context, uint32_t address, uint8_t value) {
	sub_write(context, address, (uint16_t) (value << 8 | value), address & 1 ? 0x00ff : 0xff00);
}

static uint16_t bus_read16(void *context, uint32_t address) {
	return sub_read(context, address, 0xffff);
}

static void bus_write16(void *context, uint32_t address, uint16_t value) {
	sub_write(context, address, value, 0xffff);
}

static uint64_t bus_await(void *context, uint64_t limit) {
	(void) context;
	return limit;
}

void karashi_scd_init(struct karashi_scd *scd, const uint8_t *bios, struct karashi_disc *disc) {
	memset(scd, 0, sizeof(*scd));
	scd->boot_present = bios != NULL;
	if (bios) memcpy(scd->boot, bios, sizeof(scd->boot));
	else karashi_scdmain_image(scd->boot);
	scd->cdd.disc = disc;
	karashi_scdsave_format(scd->backup, KARASHI_SCD_BACKUP_SIZE, false);
	karashi_scdsave_format(scd->backup + KARASHI_SCD_BACKUP_SIZE, KARASHI_SCD_CART_SIZE, false);
}

static void set_hint(struct karashi_scd *scd, uint16_t value) {
	scd->hint = value;
	scd->boot[0x70] = scd->boot[0x71] = 0xff;
	scd->boot[0x72] = (uint8_t) (value >> 8);
	scd->boot[0x73] = (uint8_t) value;
}

void karashi_scd_rebind(struct karashi_scd *scd) {
	scd->cpu.bus.context = scd;
	set_hint(scd, scd->hint);
	map_sub(scd);
}

void karashi_scd_reset(struct karashi_scd *scd, uint32_t main_clock) {
	struct karashi_m68k_bus bus;

	memset(&bus, 0, sizeof(bus));
	bus.context = scd;
	bus.read = bus_read8;
	bus.write = bus_write8;
	bus.read16 = bus_read16;
	bus.write16 = bus_write16;
	bus.acknowledge = sub_acknowledge;
	bus.await = bus_await;
	bus.service = karashi_scdbios_service;
	memset(scd->program, 0, sizeof(scd->program));
	memset(scd->word, 0, sizeof(scd->word));
	memset(scd->reg, 0, sizeof(scd->reg));
	memset(&scd->pcm_stream, 0, sizeof(scd->pcm_stream));
	memset(&scd->cd_stream, 0, sizeof(scd->cd_stream));
	scd->main_clock = main_clock;
	scd->main_time = scd->clock_part = scd->time = scd->watch_start = scd->pcm_time = 0;
	scd->drive_time = KARASHI_SCD_CLOCK / DRIVE_RATE;
	scd->timer_time = scd->graphics_time = scd->transfer_time = scd->decode_time = never;
	scd->decode_start = scd->ready_time = 0;
	scd->drive_part = 0;
	scd->audio_place = 0;
	scd->volume = FULL_VOLUME;
	scd->reg[REG_FADER >> 1] = FULL_VOLUME << 4;
	set_hint(scd, 0xffff);
	scd->pending = scd->bank = scd->control = scd->decode_stage = 0;
	scd->host = 0;
	scd->frame_wait = 0;
	scd->cart_writable = false;
	memset(&scd->bios, 0, sizeof(scd->bios));
	scd->wide = scd->sub_owner = scd->wanted = scd->stalled = false;
	scd->swapped = true;
	scd->changed = scd->fresh = scd->cdc_line = scd->graphics_held = scd->transfer_held = false;
	karashi_pcm_reset(&scd->pcm);
	karashi_cdc_reset(&scd->cdc);
	karashi_cdd_reset(&scd->cdd);
	show_reply(scd);
	karashi_m68k_init(&scd->cpu, &bus);
	map_sub(scd);
}

static uint64_t next_event(const struct karashi_scd *scd) {
	uint64_t next = scd->drive_time;

	if (scd->timer_time < next) next = scd->timer_time;
	if (scd->graphics_time < next) next = scd->graphics_time;
	if (scd->transfer_time < next) next = scd->transfer_time;
	if (scd->decode_time < next) next = scd->decode_time;
	return next;
}

static void serve_events(struct karashi_scd *scd) {
	while (scd->timer_time <= scd->time) {
		scd->timer_time += ((uint64_t) scd->reg[REG_TIMER >> 1] + 1) * KARASHI_SCD_TICK;
		raise_interrupt(scd, INTERRUPT_TIMER);
	}
	if (scd->graphics_time <= scd->time) {
		scd->graphics_time = never;
		scd->reg[REG_STAMP_SIZE >> 1] &= 0x7fff;
		scd->reg[REG_IMAGE_HEIGHT >> 1] = 0;
		raise_interrupt(scd, INTERRUPT_GRAPHICS);
	}
	if (scd->transfer_time <= scd->time) {
		scd->transfer_time = never;
		karashi_cdc_finish(&scd->cdc);
		end_transfer(scd);
	}
	while (scd->decode_time <= scd->time) decode_step(scd);
	while (scd->drive_time <= scd->time) drive_tick(scd);
}

static void advance(struct karashi_scd *scd, uint64_t limit) {
	while (scd->time < limit) {
		uint64_t stop = next_event(scd);
		if (stop > limit) stop = limit;
		if (stop > scd->time + SLICE) stop = scd->time + SLICE;
		if (stop <= scd->time) stop = scd->time + 1;
		if (halted(scd) || scd->stalled) {
			if (scd->cpu.cycles < stop) scd->cpu.cycles = stop;
		} else if (scd->cpu.cycles < stop) karashi_m68k_run(&scd->cpu, stop);
		scd->time = stop;
		serve_events(scd);
	}
}

static uint64_t sub_target(struct karashi_scd *scd, uint64_t main_time, bool commit) {
	uint64_t scaled = scd->clock_part + (main_time - scd->main_time) * KARASHI_SCD_CLOCK;

	if (main_time <= scd->main_time) return scd->time;
	if (commit) {
		scd->clock_part = scaled % scd->main_clock;
		scd->main_time = main_time;
	}
	return scaled / scd->main_clock;
}

void karashi_scd_run(struct karashi_scd *scd, uint64_t main_time) {
	if (main_time > scd->main_time) {
		uint64_t steps = sub_target(scd, main_time, true);
		advance(scd, scd->time + steps);
	}
}

uint64_t karashi_scd_await(struct karashi_scd *scd, uint64_t main_time) {
	scd->changed = false;
	while (!scd->changed && scd->main_time < main_time) {
		uint64_t step = (uint64_t) WATCH_SLICE * scd->main_clock / KARASHI_SCD_CLOCK;
		karashi_scd_run(scd, scd->main_time + step < main_time ? scd->main_time + step : main_time);
	}
	if (scd->changed && scd->time > scd->change_time) {
		uint64_t since = (scd->time - scd->change_time) * scd->main_clock / KARASHI_SCD_CLOCK;
		return since < scd->main_time ? scd->main_time - since : 0;
	}
	return scd->main_time;
}

bool karashi_scd_owns(uint32_t address) {
	return address < 0x400000 || (address & 0xffff00) == 0xa12000;
}

bool karashi_scd_steady(uint32_t address) {
	return (address & 0xfffffe) == 0xa1200e || (address & 0xfffff0) == 0xa12020 || (address & 0xfffffe) == 0xa12002;
}

static uint32_t cell_place(uint32_t address) {
	unsigned lines = 8;
	uint32_t base = 0;
	uint32_t line;

	address &= 0x1ffff;
	if (address >= 0x10000) {
		if (address < 0x18000) {
			lines = 7;
			base = 0x10000;
		} else if (address < 0x1c000) {
			lines = 6;
			base = 0x18000;
		} else {
			lines = 5;
			base = address & 0x1e000;
		}
	}
	line = address >> 2 & ((1u << lines) - 1);
	return base + line * 256 + ((address - base) >> (2 + lines)) * 4 + (address & 3);
}

static uint16_t word_at(const uint8_t *data) {
	return (uint16_t) (data[0] << 8 | data[1]);
}

static uint8_t *window_page(struct karashi_scd *scd, unsigned page) {
	return halted(scd) ? scd->program + ((size_t) scd->bank << 17) + ((page & 1) << 16) : NULL;
}

static uint8_t *word_page(struct karashi_scd *scd, unsigned page) {
	if (!scd->wide) return scd->sub_owner ? NULL : scd->word + ((page & 3) << 16);
	return (page & 3) < 2 ? split_bank(scd, false) + ((page & 1) << 16) : NULL;
}

const uint8_t *karashi_scd_read_page(struct karashi_scd *scd, unsigned page) {
	if (page < 0x20 && ((page & 3) < 2 || !halted(scd))) return scd->boot + ((size_t) (page & 1) << 16);
	return karashi_scd_write_page(scd, page);
}

uint8_t *karashi_scd_write_page(struct karashi_scd *scd, unsigned page) {
	if (page >= 0x40 || (page < 0x20 && (page & 3) < 2)) return NULL;
	if (page < 0x20) return window_page(scd, page);
	return scd->wide ? NULL : word_page(scd, page);
}

static uint8_t *main_place(struct karashi_scd *scd, uint32_t address) {
	unsigned page = address >> 16;
	uint8_t *data;

	if (page < 0x20) data = page & 2 ? window_page(scd, page) : NULL;
	else if (scd->wide && (page & 2)) return split_bank(scd, false) + cell_place(address);
	else data = word_page(scd, page);
	return data ? data + (address & 0xfffe) : NULL;
}

static uint16_t main_register(struct karashi_scd *scd, unsigned offset) {
	switch (offset) {
		case REG_RESET:
			return (uint16_t) ((scd->reg[REG_INTERRUPTS >> 1] >> INTERRUPT_MAIN & 1 ? 0x8000 : 0)
			                   | (scd->pending >> INTERRUPT_MAIN & 1 ? 0x0100 : 0) | (halted(scd) ? SUB_HOLD : 0)
			                   | (scd->control & SUB_RUN));
		case REG_MEMORY: return (uint16_t) ((memory_mode(scd) & 0xff07) | scd->bank << 6);
		case REG_CDC_MODE: return scd->reg[offset >> 1] & 0xff00;
		case REG_CDC_DATA: return scd->hint;
		case REG_HOST_DATA: return host_word(scd, 2);
		case REG_STOPWATCH: return (uint16_t) ((scd->time - scd->watch_start) / KARASHI_SCD_TICK & 0xfff);
		case REG_DMA_ADDRESS: return 0xffff;
		default: return offset < REG_TIMER ? scd->reg[offset >> 1] : 0xffff;
	}
}

static void write_control(struct karashi_scd *scd, uint8_t value) {
	bool started = !(scd->control & SUB_RUN) && (value & SUB_RUN);

	scd->control = value & (SUB_RUN | SUB_HOLD);
	if (!(value & SUB_RUN)) {
		scd->pending = 0;
		scd->stalled = false;
	}
	if (started) {
		uint64_t cycles = scd->cpu.cycles;
		karashi_m68k_reset(&scd->cpu);
		scd->cpu.cycles = cycles;
		update_level(scd);
	}
	scd->mapped = false;
}

static void main_register_write(struct karashi_scd *scd, unsigned offset, uint16_t value, uint16_t lanes) {
	uint16_t *reg = &scd->reg[offset >> 1];

	switch (offset) {
		case REG_RESET:
			if ((lanes & 0xff00) && (value & 0x0100)) raise_interrupt(scd, INTERRUPT_MAIN);
			if (lanes & 0xff) write_control(scd, (uint8_t) value);
			return;
		case REG_MEMORY:
			if (lanes & 0xff00) *reg = (uint16_t) ((*reg & 0x00ff) | (value & 0xff00));
			if (lanes & 0xff) {
				scd->bank = value >> 6 & 3;
				if (value & MEMORY_NO_ACCESS) scd->sub_owner = true;
				else scd->wanted = true;
			}
			apply_ownership(scd);
			return;
		case REG_CDC_DATA: set_hint(scd, value); return;
		case REG_FLAGS:
			*reg = (uint16_t) ((*reg & 0x00ff) | (value & 0xff00));
			return;
		default: break;
	}
	if (offset >= REG_COMMAND && offset < REG_STATUS) *reg = (uint16_t) ((*reg & ~lanes) | (value & lanes));
}

uint8_t karashi_scd_cart_read(const struct karashi_scd *scd, uint32_t address) {
	if (!(address & 1)) return 0xff;
	switch (address >> 20) {
		case 4: return CART_ID;
		case 6: return scd->backup[KARASHI_SCD_BACKUP_SIZE + (address >> 1 & (KARASHI_SCD_CART_SIZE - 1))];
		case 7: return scd->cart_writable;
		default: return 0xff;
	}
}

void karashi_scd_cart_write(struct karashi_scd *scd, uint32_t address, uint8_t value) {
	if (!(address & 1)) return;
	if (address >> 20 == 7) scd->cart_writable = value & 1;
	else if (address >> 20 == 6 && scd->cart_writable) {
		scd->backup[KARASHI_SCD_BACKUP_SIZE + (address >> 1 & (KARASHI_SCD_CART_SIZE - 1))] = value;
	}
}

uint16_t karashi_scd_read16(struct karashi_scd *scd, uint32_t address) {
	const uint8_t *place;

	address &= 0xfffffe;
	if (address >= 0xa12000) return main_register(scd, address & 0xfe);
	if (address < 0x200000 && !(address & 0x20000)) return word_at(scd->boot + (address & 0x1fffe));
	place = main_place(scd, address);
	if (!place && address < 0x200000) place = scd->boot + (address & 0x1fffe);
	return place ? word_at(place) : 0xffff;
}

void karashi_scd_write(struct karashi_scd *scd, uint32_t address, uint16_t value, uint16_t lanes) {
	uint8_t *place;

	address &= 0xfffffe;
	if (address >= 0xa12000) {
		main_register_write(scd, address & 0xfe, value, lanes);
		return;
	}
	if (address < 0x200000 && !(address & 0x20000)) return;
	place = main_place(scd, address);
	if (!place) return;
	if (lanes & 0xff00) place[0] = (uint8_t) (value >> 8);
	if (lanes & 0xff) place[1] = (uint8_t) value;
}

uint16_t karashi_scd_dma_read(struct karashi_scd *scd, uint32_t address) {
	return karashi_scd_read16(scd, address >= 0x200000 || (address & 0x20000) ? address - 2 : address);
}

static int32_t between(const struct karashi_scd_stream *stream, unsigned side, uint32_t phase) {
	int32_t point[4];
	int32_t slope;
	unsigned index;

	for (index = 0; index < 4; index++) {
		point[index] = stream->samples[((stream->tail + index) & (KARASHI_SCD_STREAM_SIZE - 1)) * 2 + side];
	}
	slope = (int32_t) (phase >> 17);
	{
		int32_t c1 = point[2] - point[0];
		int32_t c2 = 2 * point[0] - 5 * point[1] + 4 * point[2] - point[3];
		int32_t c3 = 3 * (point[1] - point[2]) + point[3] - point[0];
		int64_t value = ((int64_t) c3 * slope >> 15) + c2;
		value = (value * slope >> 15) + c1;
		return point[1] + (int32_t) (value * slope >> 16);
	}
}

static void add_stream(struct karashi_scd_stream *stream, int32_t *mix, unsigned frames, uint64_t step, int32_t gain) {
	unsigned index;

	for (index = 0; index < frames; index++) {
		uint64_t next = stream->phase + step;
		if (stream->head - stream->tail < 4) break;
		mix[index * 2] += between(stream, 0, stream->phase) * gain >> 8;
		mix[index * 2 + 1] += between(stream, 1, stream->phase) * gain >> 8;
		stream->tail += (uint32_t) (next >> 32);
		stream->phase = (uint32_t) next;
	}
}

void karashi_scd_mix_audio(struct karashi_scd *scd, int16_t *audio, unsigned frames, unsigned rate) {
	int32_t mix[256];

	sync_audio(scd, scd->time);
	while (frames) {
		unsigned count = frames < 128 ? frames : 128;
		unsigned index;
		memset(mix, 0, count * 2 * sizeof(*mix));
		add_stream(&scd->pcm_stream, mix, count, ((uint64_t) KARASHI_SCD_CLOCK << 32) / ((uint64_t) KARASHI_SCD_TICK * rate), PCM_GAIN);
		add_stream(&scd->cd_stream, mix, count, ((uint64_t) KARASHI_SCD_CD_RATE << 32) / rate, CD_GAIN);
		for (index = 0; index < count * 2; index++) {
			int32_t value = audio[index] + mix[index];
			audio[index] = (int16_t) (value > 32767 ? 32767 : value < -32768 ? -32768 : value);
		}
		audio += count * 2;
		frames -= count;
	}
}

static void save_stream(const struct karashi_scd_stream *stream, struct karashi_state_writer *writer) {
	uint32_t held = stream->head - stream->tail;
	uint32_t index;

	karashi_state_write_u32(writer, stream->phase);
	karashi_state_write_u16(writer, (uint16_t) held);
	for (index = 0; index < KARASHI_SCD_STREAM_SIZE; index++) {
		uint32_t place = ((stream->tail + index) & (KARASHI_SCD_STREAM_SIZE - 1)) * 2;
		karashi_state_write_u16(writer, index < held ? (uint16_t) stream->samples[place] : 0);
		karashi_state_write_u16(writer, index < held ? (uint16_t) stream->samples[place + 1] : 0);
	}
}

static bool load_stream(struct karashi_scd_stream *stream, struct karashi_state_reader *reader) {
	bool loaded = karashi_state_read_u32(reader, &stream->phase);
	uint16_t held = 0;
	uint32_t index;

	loaded = karashi_state_read_u16(reader, &held) && loaded;
	for (index = 0; index < KARASHI_SCD_STREAM_SIZE * 2; index++) {
		uint16_t sample = 0;
		loaded = karashi_state_read_u16(reader, &sample) && loaded;
		stream->samples[index] = (int16_t) sample;
	}
	stream->tail = 0;
	stream->head = held <= KARASHI_SCD_STREAM_SIZE ? held : KARASHI_SCD_STREAM_SIZE;
	return loaded;
}

bool karashi_scd_save(const struct karashi_scd *scd, struct karashi_state_writer *writer) {
	unsigned index;

	karashi_m68k_save(&scd->cpu, writer);
	karashi_pcm_save(&scd->pcm, writer);
	karashi_cdc_save(&scd->cdc, writer);
	karashi_cdd_save(&scd->cdd, writer);
	karashi_state_write_u64(writer, scd->main_time);
	karashi_state_write_u64(writer, scd->clock_part);
	karashi_state_write_u64(writer, scd->time);
	karashi_state_write_u64(writer, scd->drive_time);
	karashi_state_write_u64(writer, scd->timer_time);
	karashi_state_write_u64(writer, scd->graphics_time);
	karashi_state_write_u64(writer, scd->transfer_time);
	karashi_state_write_u64(writer, scd->watch_start);
	karashi_state_write_u64(writer, scd->pcm_time);
	karashi_state_write_u64(writer, scd->decode_time);
	karashi_state_write_u64(writer, scd->decode_start);
	karashi_state_write_u64(writer, scd->ready_time);
	karashi_state_write_u32(writer, scd->drive_part);
	karashi_state_write_u16(writer, scd->audio_place);
	for (index = 0; index < 0x100; index++) karashi_state_write_u16(writer, scd->reg[index]);
	karashi_state_write_u16(writer, scd->hint);
	karashi_state_write_u8(writer, scd->pending);
	karashi_state_write_u8(writer, scd->bank);
	karashi_state_write_u8(writer, scd->control);
	karashi_state_write_u8(writer, scd->decode_stage);
	karashi_state_write_u32(writer, scd->frame_wait);
	karashi_state_write_bool(writer, false);
	karashi_scdbios_save(&scd->bios, writer);
	karashi_state_write_u16(writer, scd->host);
	karashi_state_write_u16(writer, scd->volume);
	karashi_state_write_bool(writer, scd->wide);
	karashi_state_write_bool(writer, scd->sub_owner);
	karashi_state_write_bool(writer, scd->swapped);
	karashi_state_write_bool(writer, scd->wanted);
	karashi_state_write_bool(writer, scd->stalled);
	karashi_state_write_bool(writer, scd->fresh);
	karashi_state_write_bool(writer, scd->cdc_line);
	karashi_state_write_bool(writer, scd->graphics_held);
	karashi_state_write_bool(writer, scd->transfer_held);
	karashi_state_write_bytes(writer, scd->program, sizeof(scd->program));
	karashi_state_write_bytes(writer, scd->word, sizeof(scd->word));
	karashi_state_write_bool(writer, scd->cart_writable);
	karashi_state_write_bytes(writer, scd->backup, scd->cart_present ? sizeof(scd->backup) : KARASHI_SCD_BACKUP_SIZE);
	save_stream(&scd->pcm_stream, writer);
	save_stream(&scd->cd_stream, writer);
	return !writer->failed;
}

bool karashi_scd_load(struct karashi_scd *scd, struct karashi_state_reader *reader) {
	bool loaded = karashi_m68k_load(&scd->cpu, reader) && karashi_pcm_load(&scd->pcm, reader)
	              && karashi_cdc_load(&scd->cdc, reader) && karashi_cdd_load(&scd->cdd, reader);
	bool unused;
	unsigned index;

	loaded = karashi_state_read_u64(reader, &scd->main_time) && loaded;
	loaded = karashi_state_read_u64(reader, &scd->clock_part) && loaded;
	loaded = karashi_state_read_u64(reader, &scd->time) && loaded;
	loaded = karashi_state_read_u64(reader, &scd->drive_time) && loaded;
	loaded = karashi_state_read_u64(reader, &scd->timer_time) && loaded;
	loaded = karashi_state_read_u64(reader, &scd->graphics_time) && loaded;
	loaded = karashi_state_read_u64(reader, &scd->transfer_time) && loaded;
	loaded = karashi_state_read_u64(reader, &scd->watch_start) && loaded;
	loaded = karashi_state_read_u64(reader, &scd->pcm_time) && loaded;
	loaded = karashi_state_read_u64(reader, &scd->decode_time) && loaded;
	loaded = karashi_state_read_u64(reader, &scd->decode_start) && loaded;
	loaded = karashi_state_read_u64(reader, &scd->ready_time) && loaded;
	loaded = karashi_state_read_u32(reader, &scd->drive_part) && loaded;
	loaded = karashi_state_read_u16(reader, &scd->audio_place) && loaded;
	for (index = 0; index < 0x100; index++) loaded = karashi_state_read_u16(reader, &scd->reg[index]) && loaded;
	loaded = karashi_state_read_u16(reader, &scd->hint) && loaded;
	loaded = karashi_state_read_u8(reader, &scd->pending) && loaded;
	loaded = karashi_state_read_u8(reader, &scd->bank) && loaded;
	loaded = karashi_state_read_u8(reader, &scd->control) && loaded;
	loaded = karashi_state_read_u8(reader, &scd->decode_stage) && loaded;
	loaded = karashi_state_read_u32(reader, &scd->frame_wait) && loaded;
	loaded = karashi_state_read_bool(reader, &unused) && loaded;
	loaded = karashi_scdbios_load(&scd->bios, reader) && loaded;
	loaded = karashi_state_read_u16(reader, &scd->host) && loaded;
	loaded = karashi_state_read_u16(reader, &scd->volume) && loaded;
	loaded = karashi_state_read_bool(reader, &scd->wide) && loaded;
	loaded = karashi_state_read_bool(reader, &scd->sub_owner) && loaded;
	loaded = karashi_state_read_bool(reader, &scd->swapped) && loaded;
	loaded = karashi_state_read_bool(reader, &scd->wanted) && loaded;
	loaded = karashi_state_read_bool(reader, &scd->stalled) && loaded;
	loaded = karashi_state_read_bool(reader, &scd->fresh) && loaded;
	loaded = karashi_state_read_bool(reader, &scd->cdc_line) && loaded;
	loaded = karashi_state_read_bool(reader, &scd->graphics_held) && loaded;
	loaded = karashi_state_read_bool(reader, &scd->transfer_held) && loaded;
	loaded = karashi_state_read_bytes(reader, scd->program, sizeof(scd->program)) && loaded;
	loaded = karashi_state_read_bytes(reader, scd->word, sizeof(scd->word)) && loaded;
	loaded = karashi_state_read_bool(reader, &scd->cart_writable) && loaded;
	loaded = karashi_state_read_bytes(reader, scd->backup, scd->cart_present ? sizeof(scd->backup) : KARASHI_SCD_BACKUP_SIZE) && loaded;
	loaded = load_stream(&scd->pcm_stream, reader) && loaded;
	loaded = load_stream(&scd->cd_stream, reader) && loaded;
	if (!loaded || scd->bank > 3 || scd->audio_place > CD_FRAMES || scd->volume > FULL_VOLUME
	    || scd->drive_time <= scd->time || scd->pcm_time > scd->time + SLICE) return false;
	set_hint(scd, scd->hint);
	map_sub(scd);
	return true;
}

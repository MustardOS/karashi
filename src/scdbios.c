#include "scdbios.h"

#include "scd.h"
#include "scdsave.h"

#include <string.h>

enum {
	KERNEL = 0x200,
	KERNEL_RESIDENT = 0x216,
	STACK = 0x5e80,
	STATUS = 0x5e80,
	BOOT_STATE = 0x5ea0,
	MAIN_RESULT = 0x5ea2,
	WAIT_FLAG = 0x5ea4,
	JUMP_SETUP = 0x5f0a,
	JUMP_GAME = 0x5f28,
	JUMP_ERROR = 0x5f40,
	JUMP_LEVEL = 0x5f76,
	JUMP_TRAP = 0x5fa0,
	PROGRAM = 0x6000,
	GATE = 0xff8000,
	GATE_LIGHTS = GATE + 0x00,
	GATE_CDC_MODE = GATE + 0x04,
	GATE_CDC_ADDRESS = GATE + 0x05,
	GATE_CDC_DATA = GATE + 0x07,
	GATE_HOST = GATE + 0x08,
	GATE_INTERRUPTS = GATE + 0x33,
	GATE_FADER = GATE + 0x34,
	GATE_DRIVE = GATE + 0x37,
	HOST_READY = 0x40,
	HOST_END = 0x80,
	TARGET_MAIN = 2,
	TARGET_SUB = 3,
	LEVEL_VSYNC = 0x04,
	LEVEL_DRIVE = 0x10,
	LEVEL_DATA = 0x20,
	FLAG_CARRY = 1,
	SERVICE = 0xff00,
	OP_JUMP = 0x4ef9,
	OP_CALL = 0x4eb8,
	OP_RETURN = 0x4e75,
	OP_EXCEPTION_RETURN = 0x4e73,
	OP_STAY = 0x60fe,
	SECONDS_LEAD = KARASHI_DISC_LEAD,
	PRE_SEEK = 2,
	SETTLE = 3,
	FULL = 0x400,
	SECTOR_DATA = 2048,
	SECTOR_HEAD = 4,
	TRACK_DATA = 0x80,
	ANSWER_BUSY = 0x7f,
	ANSWER_PAUSE_TIME = 0x10,
	ANSWER_STOP = 0x24,
	ANSWER_MOVE = 0x30,
	ANSWER_DONE = 0x34,
	ANSWER_READY = 0x8000
};

enum phase {
	PHASE_STOPPED = 0x00,
	PHASE_PLAYING = 0x01,
	PHASE_SCANNING = 0x03,
	PHASE_PAUSED = 0x05,
	PHASE_SEEKING = 0x08,
	PHASE_EMPTY = 0x10,
	PHASE_CONTENTS = 0x20,
	PHASE_OPEN = 0x40
};

enum play_mode {
	PLAY_ON,
	PLAY_ONCE,
	PLAY_REPEAT
};

enum service {
	SERVICE_START,
	SERVICE_ENTER,
	SERVICE_BEFORE_MAIN,
	SERVICE_AFTER_MAIN,
	SERVICE_VSYNC,
	SERVICE_DRIVE,
	SERVICE_DATA,
	SERVICE_SETUP,
	SERVICE_BACKUP,
	SERVICE_BOOT,
	SERVICE_CALL
};

enum call {
	CALL_STOP = 0x02,
	CALL_PAUSE = 0x03,
	CALL_RESUME = 0x04,
	CALL_FORWARD = 0x05,
	CALL_REWIND = 0x06,
	CALL_SCAN_END = 0x07,
	CALL_DATA_PAUSE = 0x08,
	CALL_DATA_RESUME = 0x09,
	CALL_OPEN = 0x0a,
	CALL_INIT = 0x10,
	CALL_PLAY = 0x11,
	CALL_PLAY_ONCE = 0x12,
	CALL_PLAY_REPEAT = 0x13,
	CALL_PLAY_TIME = 0x14,
	CALL_SEEK = 0x15,
	CALL_SEEK_TIME = 0x16,
	CALL_READ = 0x17,
	CALL_READ_SEEK = 0x18,
	CALL_SEEK_ONCE = 0x19,
	CALL_READ_COUNT = 0x20,
	CALL_READ_RANGE = 0x21,
	CALL_BUSY = 0x80,
	CALL_STATUS = 0x81,
	CALL_CONTENTS_WRITE = 0x82,
	CALL_CONTENTS_READ = 0x83,
	CALL_PAUSE_TIME = 0x84,
	CALL_FADER_SET = 0x85,
	CALL_FADER_CHANGE = 0x86,
	CALL_DATA_START = 0x87,
	CALL_DATA_START_ALL = 0x88,
	CALL_DATA_STOP = 0x89,
	CALL_DATA_READY = 0x8a,
	CALL_DATA_READ = 0x8b,
	CALL_DATA_MOVE = 0x8c,
	CALL_DATA_DONE = 0x8d,
	CALL_CODE_START = 0x8f,
	CALL_CODE_STATE = 0x91,
	CALL_CODE_READ = 0x92,
	CALL_CODE_NEXT = 0x93,
	CALL_CODE_LAST = 0x94,
	CALL_DATA_MODE = 0x96
};

static const uint16_t kernel[] = {
	SERVICE | SERVICE_START,
	OP_CALL, JUMP_GAME,
	SERVICE | SERVICE_ENTER,
	OP_CALL, JUMP_SETUP + 6,
	SERVICE | SERVICE_BEFORE_MAIN,
	OP_CALL, JUMP_GAME + 6,
	SERVICE | SERVICE_AFTER_MAIN,
	0x60f2,
	0x48e7, 0xfffe, OP_CALL, JUMP_GAME + 12, SERVICE | SERVICE_VSYNC, 0x4cdf, 0x7fff, OP_EXCEPTION_RETURN,
	SERVICE | SERVICE_DRIVE, OP_EXCEPTION_RETURN,
	SERVICE | SERVICE_DATA, OP_EXCEPTION_RETURN,
	SERVICE | SERVICE_SETUP, OP_RETURN,
	0x08f8, 0x0000, WAIT_FLAG, 0x0838, 0x0000, WAIT_FLAG, 0x66f8, OP_RETURN,
	SERVICE | SERVICE_BACKUP, OP_RETURN,
	SERVICE | SERVICE_BOOT, OP_RETURN,
	SERVICE | SERVICE_CALL, OP_RETURN,
	OP_STAY
};

enum {
	KERNEL_VSYNC = 0x216,
	KERNEL_DRIVE = 0x226,
	KERNEL_IGNORE = 0x228,
	KERNEL_DATA = 0x22a,
	KERNEL_SETUP = 0x22e,
	KERNEL_WAIT = 0x232,
	KERNEL_NOTHING = 0x240,
	KERNEL_BACKUP = 0x242,
	KERNEL_BOOT = 0x246,
	KERNEL_CALL = 0x24a,
	KERNEL_STAY = 0x24e
};

static void put16(uint8_t *place, unsigned value) {
	place[0] = (uint8_t) (value >> 8);
	place[1] = (uint8_t) value;
}

static void put32(uint8_t *place, uint32_t value) {
	put16(place, value >> 16);
	put16(place + 2, value & 0xffff);
}

static unsigned get16(const uint8_t *place) {
	return (unsigned) place[0] << 8 | place[1];
}

static uint32_t get32(const uint8_t *place) {
	return (uint32_t) get16(place) << 16 | get16(place + 2);
}

static uint8_t peek8(struct karashi_scd *scd, uint32_t address) {
	return scd->cpu.bus.read(scd->cpu.bus.context, address);
}

static uint16_t peek16(struct karashi_scd *scd, uint32_t address) {
	return scd->cpu.bus.read16(scd->cpu.bus.context, address);
}

static uint32_t peek32(struct karashi_scd *scd, uint32_t address) {
	return (uint32_t) peek16(scd, address) << 16 | peek16(scd, address + 2);
}

static void poke8(struct karashi_scd *scd, uint32_t address, unsigned value) {
	scd->cpu.bus.write(scd->cpu.bus.context, address, (uint8_t) value);
}

static void poke16(struct karashi_scd *scd, uint32_t address, unsigned value) {
	scd->cpu.bus.write16(scd->cpu.bus.context, address, (uint16_t) value);
}

static void put_jump(uint8_t *program, unsigned place, uint32_t target) {
	put16(program + place, OP_JUMP);
	put32(program + place + 2, target);
}

static uint32_t clock_of(uint32_t frames) {
	uint8_t time[3];

	karashi_disc_time(frames, time);
	return (uint32_t) time[0] << 24 | (uint32_t) time[1] << 16 | (uint32_t) time[2] << 8;
}

static unsigned binary(unsigned value) {
	return (value >> 4 & 15) * 10 + (value & 15);
}

static uint32_t frames_of(uint32_t clock) {
	return (binary(clock >> 24 & 0xff) * 60 + binary(clock >> 16 & 0xff)) * 75 + binary(clock >> 8 & 0xff);
}

static void set_low(uint32_t *place, unsigned value) {
	*place = (*place & 0xffff0000) | (value & 0xffff);
}

static void set_carry(struct karashi_scd *scd, bool carry) {
	scd->cpu.sr = (uint16_t) ((scd->cpu.sr & ~FLAG_CARRY) | (carry ? FLAG_CARRY : 0));
}

static void install_table(struct karashi_scd *scd, uint32_t table, uint32_t place) {
	unsigned limit;

	for (limit = 0; limit < 64; limit++, place += 6) {
		uint16_t offset = peek16(scd, table + limit * 2);
		if (!offset) return;
		poke16(scd, place, OP_JUMP);
		poke16(scd, place + 2, (table + (uint32_t) (int32_t) (int16_t) offset) >> 16);
		poke16(scd, place + 4, (table + (uint32_t) (int32_t) (int16_t) offset) & 0xffff);
	}
}

static void read_contents(struct karashi_scd *scd) {
	struct karashi_scdbios *bios = &scd->bios;
	unsigned number;

	memset(bios->contents, 0, sizeof(bios->contents));
	for (number = 1; number < KARASHI_SCDBIOS_TRACKS; number++) {
		const struct karashi_disc_track *track = scd->cdd.disc ? karashi_disc_track(scd->cdd.disc, number) : NULL;
		if (!track) break;
		bios->contents[number] = clock_of(track->start + SECONDS_LEAD) | number | (track->data ? TRACK_DATA << 8 : 0);
	}
	bios->range = scd->cdd.disc ? clock_of(karashi_disc_end(scd->cdd.disc) + SECONDS_LEAD) : 0;
}

static unsigned track_count(const struct karashi_scdbios *bios) {
	unsigned number = 1;

	while (number < KARASHI_SCDBIOS_TRACKS && bios->contents[number]) number++;
	return number - 1;
}

static uint32_t track_frames(const struct karashi_scdbios *bios, unsigned number) {
	if (number < KARASHI_SCDBIOS_TRACKS && bios->contents[number]) return frames_of(bios->contents[number] & 0xffff7f00);
	return number > 1 ? frames_of(bios->range) : SECONDS_LEAD;
}

void karashi_scdbios_start(struct karashi_scd *scd) {
	uint8_t *program = scd->program;
	unsigned index;

	memset(program, 0, PROGRAM);
	put32(program, STACK);
	put32(program + 4, KERNEL);
	for (index = 0; index < 10; index++) put32(program + 8 + index * 4, JUMP_ERROR + (index ? index - 1 : 0) * 6);
	for (index = 12; index < 25; index++) put32(program + index * 4, JUMP_ERROR);
	for (index = 0; index < 7; index++) put32(program + 0x64 + index * 4, JUMP_LEVEL + index * 6);
	for (index = 0; index < 16; index++) put32(program + 0x80 + index * 4, JUMP_TRAP + index * 6);
	for (index = 0; index < sizeof(kernel) / sizeof(kernel[0]); index++) put16(program + KERNEL + index * 2, kernel[index]);
	put_jump(program, JUMP_SETUP, KERNEL_SETUP);
	put_jump(program, JUMP_SETUP + 6, KERNEL_WAIT);
	put_jump(program, JUMP_SETUP + 12, KERNEL_BACKUP);
	put_jump(program, JUMP_SETUP + 18, KERNEL_BOOT);
	put_jump(program, JUMP_SETUP + 24, KERNEL_CALL);
	for (index = 0; index < 4; index++) put_jump(program, JUMP_GAME + index * 6, KERNEL_NOTHING);
	for (index = 0; index < 9; index++) put_jump(program, JUMP_ERROR + index * 6, KERNEL_STAY);
	for (index = 0; index < 7; index++) put_jump(program, JUMP_LEVEL + index * 6, KERNEL_IGNORE);
	put_jump(program, JUMP_LEVEL + 6, KERNEL_VSYNC);
	put_jump(program, JUMP_LEVEL + 18, KERNEL_DRIVE);
	put_jump(program, JUMP_LEVEL + 24, KERNEL_DATA);
	for (index = 0; index < 16; index++) put_jump(program, JUMP_TRAP + index * 6, KERNEL_IGNORE);
	put16(program + BOOT_STATE, 4);
}

static void send(struct karashi_scd *scd, unsigned command, uint32_t clock) {
	uint8_t *digit = scd->cdd.command;

	memset(digit, 0, sizeof(scd->cdd.command));
	digit[0] = (uint8_t) command;
	digit[2] = clock >> 28 & 15;
	digit[3] = clock >> 24 & 15;
	digit[4] = clock >> 20 & 15;
	digit[5] = clock >> 16 & 15;
	digit[6] = clock >> 12 & 15;
	digit[7] = clock >> 8 & 15;
	scd->cdd.ordered = true;
	scd->bios.sent = true;
}

static void ask(struct karashi_scd *scd) {
	struct karashi_scdbios *bios = &scd->bios;

	bios->report = (uint8_t) (bios->report < 2 ? bios->report + 1 : 0);
	send(scd, 2, (uint32_t) bios->report << 24);
	bios->sent = false;
}

static void move_to(struct karashi_scd *scd, uint32_t frames, enum phase next, enum phase shown) {
	struct karashi_scdbios *bios = &scd->bios;

	send(scd, next == PHASE_PLAYING ? 3 : 4, clock_of(frames));
	bios->phase = (uint8_t) shown;
	bios->next = (uint8_t) next;
	bios->settle = SETTLE;
	bios->busy = false;
}

static void change_to(struct karashi_scd *scd, unsigned command, enum phase next) {
	struct karashi_scdbios *bios = &scd->bios;

	send(scd, command, 0);
	bios->next = (uint8_t) next;
	bios->settle = SETTLE;
	bios->busy = true;
}

static void write_register(struct karashi_scd *scd, unsigned number, unsigned value) {
	poke8(scd, GATE_CDC_ADDRESS, number);
	poke8(scd, GATE_CDC_DATA, value);
}

static void allow_level(struct karashi_scd *scd, bool on) {
	unsigned mask = peek8(scd, GATE_INTERRUPTS);

	poke8(scd, GATE_INTERRUPTS, on ? mask | LEVEL_DATA : mask & ~(unsigned) LEVEL_DATA);
}

static void capture(struct karashi_scd *scd, bool on) {
	write_register(scd, 10, on ? 0xa7 : 0xa0);
	write_register(scd, 11, on ? 0xf0 : 0xf8);
}

static void open_data(struct karashi_scd *scd) {
	struct karashi_scdbios *bios = &scd->bios;

	write_register(scd, 15, 0);
	write_register(scd, 1, 0x3a);
	write_register(scd, 8, 0);
	write_register(scd, 9, 0);
	write_register(scd, 12, 0);
	write_register(scd, 13, 0);
	capture(scd, false);
	allow_level(scd, true);
	bios->count = 0;
	bios->reading = true;
	bios->any = bios->stalled = false;
}

static void start_read(struct karashi_scd *scd, uint32_t sector, uint32_t count, bool endless) {
	struct karashi_scdbios *bios = &scd->bios;

	bios->expected = sector + SECONDS_LEAD;
	bios->left = count;
	bios->endless = endless;
	open_data(scd);
	move_to(scd, bios->expected - PRE_SEEK, PHASE_PLAYING, PHASE_SEEKING);
	bios->data_phase = PHASE_SEEKING;
}

static void stop_data(struct karashi_scdbios *bios) {
	bios->reading = bios->stalled = false;
	bios->count = 0;
	bios->data_phase = 0;
}

static void play(struct karashi_scd *scd, uint32_t frames, enum play_mode mode, enum phase next) {
	struct karashi_scdbios *bios = &scd->bios;

	stop_data(bios);
	bios->start = frames;
	bios->mode = (uint8_t) mode;
	move_to(scd, frames, next, PHASE_SEEKING);
}

static void begin(struct karashi_scd *scd) {
	struct karashi_scdbios *bios = &scd->bios;
	unsigned number = bios->value[0] >> 16;
	uint32_t from = track_frames(bios, number);

	bios->ordered = false;
	bios->stop = track_frames(bios, number + 1);
	switch (bios->order) {
		case CALL_STOP:
			stop_data(bios);
			change_to(scd, 1, PHASE_STOPPED);
			break;
		case CALL_PAUSE:
		case CALL_DATA_PAUSE:
			if (bios->phase == PHASE_STOPPED || (bios->busy && bios->next == PHASE_PAUSED)) break;
			change_to(scd, 6, PHASE_PAUSED);
			break;
		case CALL_RESUME:
		case CALL_DATA_RESUME:
			change_to(scd, 7, PHASE_PLAYING);
			break;
		case CALL_FORWARD:
		case CALL_REWIND:
			bios->held = bios->phase == PHASE_PAUSED;
			change_to(scd, bios->order == CALL_FORWARD ? 8 : 9, PHASE_SCANNING);
			break;
		case CALL_SCAN_END:
			if (bios->phase != PHASE_SCANNING) break;
			change_to(scd, bios->held ? 6 : 7, bios->held ? PHASE_PAUSED : PHASE_PLAYING);
			break;
		case CALL_OPEN:
			stop_data(bios);
			send(scd, 13, 0);
			break;
		case CALL_INIT:
			read_contents(scd);
			stop_data(bios);
			bios->mode = PLAY_ON;
			if (bios->value[0] >> 31) move_to(scd, SECONDS_LEAD, PHASE_PLAYING, PHASE_CONTENTS);
			else move_to(scd, SECONDS_LEAD - 5, PHASE_PAUSED, PHASE_CONTENTS);
			break;
		case CALL_PLAY: play(scd, from, PLAY_ON, PHASE_PLAYING); break;
		case CALL_PLAY_ONCE: play(scd, from, PLAY_ONCE, PHASE_PLAYING); break;
		case CALL_PLAY_REPEAT: play(scd, from, PLAY_REPEAT, PHASE_PLAYING); break;
		case CALL_PLAY_TIME: play(scd, frames_of(bios->value[0]), PLAY_ON, PHASE_PLAYING); break;
		case CALL_SEEK: play(scd, from, PLAY_ON, PHASE_PAUSED); break;
		case CALL_SEEK_ONCE: play(scd, from, PLAY_ONCE, PHASE_PAUSED); break;
		case CALL_SEEK_TIME: play(scd, frames_of(bios->value[0]), PLAY_ON, PHASE_PAUSED); break;
		case CALL_READ: start_read(scd, bios->value[0], 0, true); break;
		case CALL_READ_COUNT: start_read(scd, bios->value[0], bios->value[1], false); break;
		case CALL_READ_RANGE:
			start_read(scd, bios->value[0], bios->value[1] > bios->value[0] ? bios->value[1] - bios->value[0] + 1 : 1, false);
			break;
		case CALL_READ_SEEK:
			bios->expected = bios->value[0] + SECONDS_LEAD;
			bios->endless = true;
			open_data(scd);
			move_to(scd, bios->expected, PHASE_PAUSED, PHASE_SEEKING);
			bios->data_phase = PHASE_SEEKING;
			break;
		default: break;
	}
}

static void read_reply(struct karashi_scd *scd) {
	const uint8_t *digit = scd->cdd.reply;
	uint8_t *status = scd->program + STATUS;
	uint32_t clock = 0;
	unsigned index;

	status[4] = digit[0];
	status[5] = digit[1];
	for (index = 2; index < 8; index++) clock = clock << 4 | digit[index];
	clock = clock << 8 | digit[8];
	switch (digit[1]) {
		case 0: put32(status + 8, clock); break;
		case 1: put32(status + 12, clock); break;
		case 2: put16(status + 6, clock >> 24); break;
		case 15:
			memset(status + 6, 0xff, 10);
			break;
		default: break;
	}
}

static void follow(struct karashi_scd *scd) {
	struct karashi_scdbios *bios = &scd->bios;
	const uint8_t *digit = scd->cdd.reply;
	unsigned drive = digit[0];

	if (bios->settle) {
		bios->settle--;
		return;
	}
	if (bios->busy || bios->phase == PHASE_SEEKING || bios->phase == PHASE_CONTENTS) {
		if (drive == KARASHI_CDD_SEEKING || drive == KARASHI_CDD_READING) return;
		bios->busy = false;
		bios->phase = bios->next;
		if (bios->data_phase) bios->data_phase = bios->next;
		if (!bios->reading) bios->data_phase = 0;
		return;
	}
	if (drive == KARASHI_CDD_FINISHED && (bios->phase == PHASE_PLAYING || bios->phase == PHASE_SCANNING)) {
		bios->phase = PHASE_PAUSED;
		if (bios->mode == PLAY_REPEAT && !bios->reading) move_to(scd, bios->start, PHASE_PLAYING, PHASE_SEEKING);
		return;
	}
	if (bios->phase == PHASE_PLAYING && !bios->reading && bios->mode != PLAY_ON && digit[1] == 0) {
		uint32_t place = frames_of(get32(scd->program + STATUS + 8));
		if (place < bios->stop) return;
		if (bios->mode == PLAY_REPEAT) move_to(scd, bios->start, PHASE_PLAYING, PHASE_SEEKING);
		else change_to(scd, 6, PHASE_PAUSED);
	}
}

static void fade(struct karashi_scd *scd) {
	struct karashi_scdbios *bios = &scd->bios;

	if (bios->level == bios->level_target) return;
	if (bios->level < bios->level_target) {
		bios->level = (uint16_t) (bios->level_target - bios->level > bios->level_step ? bios->level + bios->level_step : bios->level_target);
	} else bios->level = (uint16_t) (bios->level - bios->level_target > bios->level_step ? bios->level - bios->level_step : bios->level_target);
	poke16(scd, GATE_FADER, (unsigned) bios->level << 4);
}

static uint16_t scaled(const struct karashi_scdbios *bios, unsigned level) {
	if (level > FULL) level = FULL;
	return (uint16_t) (level * bios->master / FULL);
}

static void serve_drive(struct karashi_scd *scd) {
	struct karashi_scdbios *bios = &scd->bios;

	read_reply(scd);
	bios->sent = false;
	bios->light++;
	if (scd->cdd.reply[0] == KARASHI_CDD_OPEN) {
		if (bios->phase != PHASE_OPEN) {
			stop_data(bios);
			bios->busy = false;
			bios->phase = PHASE_OPEN;
		}
	} else if (bios->phase == PHASE_OPEN) {
		if (bios->ordered) read_contents(scd);
		else {
			bios->order = CALL_INIT;
			bios->value[0] = 0;
		}
		begin(scd);
	} else {
		follow(scd);
		if (bios->ordered) begin(scd);
	}
	if (!bios->sent) ask(scd);
	fade(scd);
}

static void show_status(struct karashi_scd *scd) {
	struct karashi_scdbios *bios = &scd->bios;
	uint8_t *status = scd->program + STATUS;
	unsigned lights = 0x0201;
	unsigned tracks = track_count(bios);
	unsigned shown = bios->busy ? bios->next : bios->phase;

	if (shown == PHASE_PLAYING || shown == PHASE_SCANNING) lights = 0x0302;
	else if (shown == PHASE_CONTENTS) lights = 0x0300;
	else if (bios->phase == PHASE_OPEN) lights = bios->light / 15 & 1 ? 0x0004 : 0x0304;
	status[0] = (uint8_t) (bios->phase | (bios->busy ? 0x80 : 0));
	status[1] = bios->data_phase;
	put16(status + 2, lights);
	if (bios->phase == PHASE_OPEN || !tracks) memset(status + 16, 0xff, 8);
	else {
		status[16] = 1;
		status[17] = (uint8_t) (tracks / 10 << 4 | tracks % 10);
		put16(status + 18, 0);
		put32(status + 20, bios->range);
	}
	put16(status + 24, bios->master);
	put16(status + 26, (unsigned) bios->level << 4);
	put32(status + 28, bios->last_head);
	put32(status + 32, 0x00040000);
}

static bool real_head(uint32_t head) {
	return (head & 0xff) == 1 || (head & 0xff) == 2;
}

static void serve_data(struct karashi_scd *scd) {
	struct karashi_scdbios *bios = &scd->bios;
	struct karashi_scdbios_sector sector;
	bool written;

	if (!karashi_cdc_take(&scd->cdc, &sector.head, &sector.block, &written) || !bios->reading || bios->stalled) return;
	if (bios->any) {
		if (!real_head(sector.head)) return;
		bios->expected = frames_of(sector.head) + 1;
		bios->any = false;
		capture(scd, true);
		return;
	}
	if (!written) {
		if (!real_head(sector.head)) return;
		if (frames_of(sector.head) + 1 == bios->expected) capture(scd, true);
		else if (frames_of(sector.head) >= bios->expected && bios->phase == PHASE_PLAYING) {
			move_to(scd, bios->expected - PRE_SEEK, PHASE_PLAYING, PHASE_PLAYING);
		}
		return;
	}
	if (frames_of(sector.head) != bios->expected) {
		capture(scd, false);
		return;
	}
	bios->queue[bios->count++] = sector;
	bios->expected++;
	if (!bios->endless && !--bios->left) {
		capture(scd, false);
		bios->reading = false;
		change_to(scd, 6, PHASE_PAUSED);
	} else if (bios->count == KARASHI_SCDBIOS_QUEUE) {
		capture(scd, false);
		bios->stalled = true;
		send(scd, 6, 0);
	}
}

static void resume_data(struct karashi_scd *scd) {
	struct karashi_scdbios *bios = &scd->bios;

	if (!bios->stalled || bios->count > 1 || bios->phase != PHASE_PLAYING) return;
	bios->stalled = false;
	send(scd, 3, clock_of(bios->expected - PRE_SEEK));
}

static bool read_sector(struct karashi_scd *scd) {
	struct karashi_scdbios *bios = &scd->bios;
	struct karashi_scdbios_sector sector;
	unsigned target = peek8(scd, GATE_CDC_MODE) & 7;
	unsigned skip = target == TARGET_MAIN || target == TARGET_SUB ? 0 : SECTOR_HEAD;
	unsigned count = SECTOR_DATA + SECTOR_HEAD - skip - 1;

	if (!bios->count) return false;
	sector = bios->queue[0];
	memmove(bios->queue, bios->queue + 1, (KARASHI_SCDBIOS_QUEUE - 1) * sizeof(sector));
	bios->count--;
	write_register(scd, 2, count & 0xff);
	write_register(scd, 3, count >> 8);
	write_register(scd, 4, (sector.block + skip) & 0xff);
	write_register(scd, 5, (sector.block + skip) >> 8 & 0xff);
	write_register(scd, 6, 0);
	bios->last_head = scd->cpu.d[0] = sector.head;
	resume_data(scd);
	return true;
}

static bool move_sector(struct karashi_scd *scd) {
	uint32_t *address = scd->cpu.a;
	unsigned index;

	if ((peek8(scd, GATE_CDC_MODE) & 7) != TARGET_SUB || !(peek8(scd, GATE_CDC_MODE) & HOST_READY)) return false;
	for (index = 0; index < SECTOR_HEAD; index += 2) poke16(scd, address[1] + index, peek16(scd, GATE_HOST));
	for (index = 0; index < SECTOR_DATA; index += 2) poke16(scd, address[0] + index, peek16(scd, GATE_HOST));
	address[0] += SECTOR_DATA;
	address[1] += SECTOR_HEAD;
	return true;
}

static void write_contents(struct karashi_scd *scd) {
	uint32_t place = scd->cpu.a[0];
	unsigned limit;

	for (limit = 0; limit < KARASHI_SCDBIOS_TRACKS; limit++, place += 4) {
		uint32_t entry = peek32(scd, place);
		unsigned number = binary(entry & 0xff);
		if (entry == 0xffffffff) break;
		if (number && number < KARASHI_SCDBIOS_TRACKS) scd->bios.contents[number] = (entry & 0xffffff00) | number;
	}
	scd->cpu.a[0] = place;
}

static void read_entry(struct karashi_scd *scd) {
	const struct karashi_scdbios *bios = &scd->bios;
	unsigned number = binary(scd->cpu.d[1] & 0xff);
	uint32_t entry = number && number < KARASHI_SCDBIOS_TRACKS ? bios->contents[number] : 0;

	scd->cpu.d[1] = (scd->cpu.d[1] & 0xffffff00) | (entry & TRACK_DATA << 8 ? 0xff : 0);
	scd->cpu.d[0] = entry ? (entry & 0xffff7f00) | number / 10 << 4 | number % 10 : bios->contents[1] & 0xffff7f00;
}

static void set_fader(struct karashi_scd *scd) {
	struct karashi_scdbios *bios = &scd->bios;
	unsigned level = scd->cpu.d[1] & 0xffff;

	if (level & 0x8000) {
		unsigned old = bios->master ? bios->master : 1;
		unsigned plain = (unsigned) bios->level * FULL / old;
		bios->master = (uint16_t) ((level & 0x7fff) > FULL ? FULL : level & 0x7fff);
		level = plain;
	}
	bios->level = bios->level_target = scaled(bios, level);
	poke16(scd, GATE_FADER, (unsigned) bios->level << 4);
}

static unsigned call_disc(struct karashi_scd *scd) {
	struct karashi_scdbios *bios = &scd->bios;
	struct karashi_m68k *cpu = &scd->cpu;
	unsigned function = cpu->d[0] & 0xff;
	bool carry = false;
	unsigned cycles = 300;

	if (function < CALL_BUSY) {
		bool pair = function == CALL_READ_COUNT || function == CALL_READ_RANGE;
		if (function >= CALL_INIT) {
			bios->value[0] = peek32(scd, cpu->a[0]);
			if (pair) bios->value[1] = peek32(scd, cpu->a[0] + 4);
			cpu->a[0] += pair ? 8 : 4;
		}
		bios->order = (uint8_t) function;
		bios->ordered = true;
		set_carry(scd, false);
		return cycles;
	}
	switch (function) {
		case CALL_BUSY:
			carry = bios->ordered;
			set_low(&cpu->d[0], carry ? ANSWER_BUSY : 0);
			break;
		case CALL_STATUS:
			show_status(scd);
			cpu->a[0] = STATUS;
			cycles = 900;
			break;
		case CALL_CONTENTS_WRITE: write_contents(scd); break;
		case CALL_CONTENTS_READ: read_entry(scd); break;
		case CALL_PAUSE_TIME: set_low(&cpu->d[0], ANSWER_PAUSE_TIME); break;
		case CALL_FADER_SET: set_fader(scd); break;
		case CALL_FADER_CHANGE:
			bios->level_target = scaled(bios, cpu->d[1] >> 16);
			bios->level_step = (uint16_t) (cpu->d[1] & 0xffff);
			break;
		case CALL_DATA_START:
		case CALL_DATA_START_ALL:
			open_data(scd);
			bios->any = bios->endless = true;
			bios->data_phase = bios->phase;
			break;
		case CALL_DATA_STOP:
			carry = !bios->reading;
			if (bios->reading) capture(scd, false);
			bios->reading = bios->stalled = false;
			set_low(&cpu->d[0], ANSWER_STOP);
			break;
		case CALL_DATA_READY:
			carry = !bios->count;
			set_low(&cpu->d[0], ANSWER_READY);
			resume_data(scd);
			break;
		case CALL_DATA_READ:
			carry = !read_sector(scd);
			set_low(&cpu->d[1], 0);
			cycles = 600;
			break;
		case CALL_DATA_MOVE:
			carry = !move_sector(scd);
			cycles = carry ? 300 : 22000;
			set_low(&cpu->d[0], ANSWER_MOVE);
			if (!carry) set_low(&cpu->d[1], SECTOR_DATA);
			break;
		case CALL_DATA_DONE:
			carry = true;
			set_low(&cpu->d[0], ANSWER_DONE);
			resume_data(scd);
			break;
		case CALL_CODE_START:
		case CALL_CODE_READ:
		case CALL_CODE_NEXT:
		case CALL_CODE_LAST:
		case CALL_DATA_MODE: carry = true; break;
		case CALL_CODE_STATE: cpu->d[0] = cpu->d[1] = 0; break;
		default: break;
	}
	set_carry(scd, carry);
	return cycles;
}

static bool load_sectors(struct karashi_scd *scd, uint32_t sector, unsigned count, uint32_t address) {
	uint8_t data[KARASHI_DISC_SECTOR];
	unsigned index;

	while (count--) {
		if (!scd->cdd.disc || !karashi_disc_read(scd->cdd.disc, sector++, data)) return false;
		for (index = 0; index < SECTOR_DATA; index += 2) poke16(scd, address + index, get16(data + 16 + index));
		address += SECTOR_DATA;
	}
	return true;
}

static void call_boot(struct karashi_scd *scd) {
	struct karashi_m68k *cpu = &scd->cpu;

	set_carry(scd, false);
	switch (cpu->d[0] & 0xff) {
		case 0x2:
			scd->bios.order = CALL_OPEN;
			scd->bios.ordered = true;
			break;
		case 0x4: load_sectors(scd, 0, 1, cpu->a[0]); break;
		case 0x5: cpu->d[0] = scd->cdd.disc ? 7 : 0; break;
		case 0x6: load_sectors(scd, 0, 2, cpu->a[1]); break;
		case 0x8: {
			uint8_t data[KARASHI_DISC_SECTOR];
			if (!scd->cdd.disc || !karashi_disc_read(scd->cdd.disc, 0, data)) break;
			load_sectors(scd, get32(data + 16 + 0x40) / SECTOR_DATA, (get32(data + 16 + 0x44) + SECTOR_DATA - 1) / SECTOR_DATA, cpu->a[1]);
			break;
		}
		default: break;
	}
}

static void start_program(struct karashi_scd *scd) {
	struct karashi_scdbios *bios = &scd->bios;
	struct karashi_m68k *cpu = &scd->cpu;
	uint32_t header = PROGRAM;

	memset(bios, 0, sizeof(*bios));
	bios->active = true;
	bios->master = bios->level = bios->level_target = FULL;
	memset(cpu->d, 0, sizeof(cpu->d));
	memset(cpu->a, 0, 7 * sizeof(cpu->a[0]));
	cpu->a[7] = STACK;
	cpu->sr = 0x2200;
	poke8(scd, GATE_LIGHTS, 2);
	poke8(scd, GATE_CDC_MODE, TARGET_SUB);
	poke16(scd, GATE_FADER, FULL << 4);
	read_contents(scd);
	bios->phase = PHASE_CONTENTS;
	bios->next = PHASE_PAUSED;
	bios->settle = SETTLE;
	poke8(scd, GATE_INTERRUPTS, LEVEL_VSYNC | LEVEL_DRIVE);
	poke8(scd, GATE_DRIVE, 4);
	install_table(scd, header + peek32(scd, header + 0x18), JUMP_GAME);
}

unsigned karashi_scdbios_service(void *context, uint16_t opcode) {
	struct karashi_scd *scd = context;
	struct karashi_m68k *cpu = &scd->cpu;
	const struct karashi_scdsave save = {cpu, scd->backup, KARASHI_SCD_BACKUP_SIZE, 0xfe0000};
	uint8_t *result = scd->program + MAIN_RESULT;

	if (scd->boot_present || cpu->instruction_pc < KERNEL || cpu->instruction_pc >= STACK) return 0;
	switch (opcode & 0xff) {
		case SERVICE_START: start_program(scd); return 2000;
		case SERVICE_ENTER: cpu->sr = 0x2000; return 20;
		case SERVICE_BEFORE_MAIN: cpu->d[0] = (cpu->d[0] & 0xffff0000) | get16(result); return 16;
		case SERVICE_AFTER_MAIN:
			if (cpu->sr & FLAG_CARRY) put16(result, cpu->d[0] & 0xffff);
			return 16;
		case SERVICE_VSYNC: scd->program[WAIT_FLAG] &= 0xfe; return 40;
		case SERVICE_DRIVE: serve_drive(scd); return 2500;
		case SERVICE_DATA: serve_data(scd); return 900;
		case SERVICE_SETUP: install_table(scd, cpu->a[1] + peek32(scd, cpu->a[1] + 0x18), cpu->a[0]); return 600;
		case SERVICE_BACKUP: set_carry(scd, !karashi_scdsave_call(&save)); return 1500;
		case SERVICE_BOOT: call_boot(scd); return 600;
		case SERVICE_CALL: return call_disc(scd);
		default: return 0;
	}
}

bool karashi_scdbios_save(const struct karashi_scdbios *bios, struct karashi_state_writer *writer) {
	const bool flags[] = {bios->active, bios->ordered, bios->busy, bios->stalled, bios->reading, bios->endless, bios->any, bios->held, bios->sent};
	const uint8_t bytes[] = {bios->order, bios->phase, bios->data_phase, bios->next, bios->mode, bios->settle, bios->report, bios->count};
	const uint16_t words[] = {bios->light, bios->master, bios->level, bios->level_target, bios->level_step};
	const uint32_t longs[] = {
		bios->value[0], bios->value[1], bios->start, bios->stop, bios->expected, bios->left, bios->range, bios->last_head
	};
	bool saved = true;
	unsigned index;

	for (index = 0; index < sizeof(flags) / sizeof(flags[0]); index++) karashi_state_write_bool(writer, flags[index]);
	for (index = 0; index < sizeof(bytes) / sizeof(bytes[0]); index++) karashi_state_write_u8(writer, bytes[index]);
	for (index = 0; index < sizeof(words) / sizeof(words[0]); index++) karashi_state_write_u16(writer, words[index]);
	for (index = 0; index < sizeof(longs) / sizeof(longs[0]); index++) karashi_state_write_u32(writer, longs[index]);
	for (index = 0; index < KARASHI_SCDBIOS_TRACKS; index++) karashi_state_write_u32(writer, bios->contents[index]);
	for (index = 0; index < KARASHI_SCDBIOS_QUEUE; index++) {
		karashi_state_write_u32(writer, bios->queue[index].head);
		saved = karashi_state_write_u16(writer, bios->queue[index].block);
	}
	return saved;
}

bool karashi_scdbios_load(struct karashi_scdbios *bios, struct karashi_state_reader *reader) {
	bool *const flags[] = {&bios->active, &bios->ordered, &bios->busy, &bios->stalled, &bios->reading, &bios->endless, &bios->any, &bios->held, &bios->sent};
	uint8_t *const bytes[] = {&bios->order, &bios->phase, &bios->data_phase, &bios->next, &bios->mode, &bios->settle, &bios->report, &bios->count};
	uint16_t *const words[] = {&bios->light, &bios->master, &bios->level, &bios->level_target, &bios->level_step};
	uint32_t *const longs[] = {
		&bios->value[0], &bios->value[1], &bios->start, &bios->stop, &bios->expected, &bios->left, &bios->range, &bios->last_head
	};
	bool loaded = true;
	unsigned index;

	for (index = 0; index < sizeof(flags) / sizeof(flags[0]); index++) loaded = karashi_state_read_bool(reader, flags[index]) && loaded;
	for (index = 0; index < sizeof(bytes) / sizeof(bytes[0]); index++) loaded = karashi_state_read_u8(reader, bytes[index]) && loaded;
	for (index = 0; index < sizeof(words) / sizeof(words[0]); index++) loaded = karashi_state_read_u16(reader, words[index]) && loaded;
	for (index = 0; index < sizeof(longs) / sizeof(longs[0]); index++) loaded = karashi_state_read_u32(reader, longs[index]) && loaded;
	for (index = 0; index < KARASHI_SCDBIOS_TRACKS; index++) loaded = karashi_state_read_u32(reader, &bios->contents[index]) && loaded;
	for (index = 0; index < KARASHI_SCDBIOS_QUEUE; index++) {
		loaded = karashi_state_read_u32(reader, &bios->queue[index].head) && loaded;
		loaded = karashi_state_read_u16(reader, &bios->queue[index].block) && loaded;
	}
	if (bios->count > KARASHI_SCDBIOS_QUEUE) bios->count = 0;
	return loaded;
}

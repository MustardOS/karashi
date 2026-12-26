#include "cdd.h"

#include <string.h>

enum {
	REPORT_ABSOLUTE = 0,
	REPORT_RELATIVE = 1,
	REPORT_TRACK = 2,
	REPORT_LENGTH = 3,
	REPORT_RANGE = 4,
	REPORT_START = 5,
	REPORT_ERROR = 6,
	REPORT_BUSY = 15,
	SETTLE = 11,
	ARRIVING = 2,
	SEEK_TICKS = 120,
	SEEK_SPAN = 270000,
	SPIRAL_START = 70798,
	SPIRAL_TURN = 4359,
	SCAN_STEP = 30,
	LOADING = 30
};

void karashi_cdd_reset(struct karashi_cdd *cdd) {
	struct karashi_disc *disc = cdd->disc;

	memset(cdd, 0, sizeof(*cdd));
	cdd->disc = disc;
	cdd->status = disc ? KARASHI_CDD_STOPPED : KARASHI_CDD_EMPTY;
	cdd->next = disc ? KARASHI_CDD_READING : KARASHI_CDD_EMPTY;
	cdd->reply[0] = cdd->status;
	cdd->reply[9] = (uint8_t) (~cdd->status & 15);
}

void karashi_cdd_insert(struct karashi_cdd *cdd, struct karashi_disc *disc) {
	cdd->disc = disc;
	cdd->audible = false;
	cdd->status = disc ? KARASHI_CDD_STOPPED : KARASHI_CDD_EMPTY;
	cdd->next = disc ? KARASHI_CDD_READING : KARASHI_CDD_EMPTY;
	cdd->delay = 0;
	cdd->sector = 0;
}

void karashi_cdd_eject(struct karashi_cdd *cdd) {
	cdd->disc = NULL;
	cdd->audible = false;
	cdd->status = cdd->next = KARASHI_CDD_OPEN;
	cdd->delay = 0;
	cdd->sector = 0;
}

static unsigned track_number(const struct karashi_cdd *cdd) {
	return karashi_disc_find(cdd->disc, cdd->sector > 0 ? (uint32_t) cdd->sector : 0);
}

static int32_t disc_end(const struct karashi_cdd *cdd) {
	return (int32_t) karashi_disc_end(cdd->disc);
}

bool karashi_cdd_on_data(const struct karashi_cdd *cdd) {
	const struct karashi_disc_track *track = karashi_disc_track(cdd->disc, track_number(cdd));

	return track && track->data;
}

static uint8_t shown_status(const struct karashi_cdd *cdd) {
	return cdd->status == KARASHI_CDD_SEEKING && cdd->delay <= ARRIVING ? cdd->next : cdd->status;
}

static void put_time(struct karashi_cdd *cdd, uint32_t frames) {
	uint8_t time[3];
	unsigned index;

	karashi_disc_time(frames, time);
	for (index = 0; index < 3; index++) {
		cdd->reply[2 + index * 2] = time[index] >> 4;
		cdd->reply[3 + index * 2] = time[index] & 15;
	}
}

static void put_decimal(struct karashi_cdd *cdd, unsigned place, unsigned value) {
	cdd->reply[place] = (uint8_t) (value / 10);
	cdd->reply[place + 1] = (uint8_t) (value % 10);
}

static void put_report(struct karashi_cdd *cdd) {
	unsigned number = track_number(cdd);
	const struct karashi_disc_track *track = karashi_disc_track(cdd->disc, number);
	uint8_t kind = track && track->data ? 4 : 0;

	memset(cdd->reply + 1, 0, sizeof(cdd->reply) - 1);
	cdd->reply[1] = cdd->report;
	if (cdd->status == KARASHI_CDD_STOPPED && cdd->report < REPORT_LENGTH) return;
	if (shown_status(cdd) == KARASHI_CDD_SEEKING || cdd->status == KARASHI_CDD_OPEN || !track) {
		cdd->reply[1] = track ? REPORT_BUSY : cdd->report;
		return;
	}
	switch (cdd->report) {
		case REPORT_ABSOLUTE:
			put_time(cdd, (uint32_t) (cdd->sector + KARASHI_DISC_LEAD));
			cdd->reply[8] = kind;
			break;
		case REPORT_RELATIVE:
			put_time(cdd, (uint32_t) (cdd->sector > (int32_t) track->start ? cdd->sector - (int32_t) track->start : (int32_t) track->start - cdd->sector));
			cdd->reply[8] = kind;
			break;
		case REPORT_TRACK:
			if (cdd->sector >= disc_end(cdd)) cdd->reply[2] = cdd->reply[3] = 10;
			else put_decimal(cdd, 2, number);
			cdd->reply[8] = kind;
			break;
		case REPORT_LENGTH: put_time(cdd, (uint32_t) disc_end(cdd) + KARASHI_DISC_LEAD); break;
		case REPORT_RANGE:
			put_decimal(cdd, 2, 1);
			put_decimal(cdd, 4, karashi_disc_tracks(cdd->disc));
			break;
		case REPORT_START: {
			const struct karashi_disc_track *asked;
			number = cdd->asked;
			asked = karashi_disc_track(cdd->disc, number);
			if (!asked) break;
			put_time(cdd, asked->start + KARASHI_DISC_LEAD);
			if (asked->data) cdd->reply[6] |= 8;
			cdd->reply[8] = (uint8_t) (number % 10);
			break;
		}
		default: break;
	}
}

void karashi_cdd_seek(struct karashi_cdd *cdd, int32_t sector, enum karashi_cdd_status next) {
	uint32_t distance = (uint32_t) (sector > cdd->sector ? sector - cdd->sector : cdd->sector - sector);

	if (!cdd->disc) {
		if (cdd->status != KARASHI_CDD_OPEN) cdd->status = KARASHI_CDD_EMPTY;
		return;
	}
	cdd->delay = (uint16_t) (SETTLE + distance * SEEK_TICKS / SEEK_SPAN);
	cdd->sector = sector < -KARASHI_DISC_LEAD ? -KARASHI_DISC_LEAD : sector < disc_end(cdd) ? sector : disc_end(cdd);
	cdd->status = KARASHI_CDD_SEEKING;
	cdd->next = (uint8_t) next;
	cdd->audible = false;
}

static int32_t asked_sector(const struct karashi_cdd *cdd) {
	const uint8_t *digit = cdd->command + 2;
	unsigned frames = ((digit[0] * 10u + digit[1]) * 60 + digit[2] * 10u + digit[3]) * 75 + digit[4] * 10u + digit[5];

	return (int32_t) frames - KARASHI_DISC_LEAD;
}

static uint32_t square_root(uint64_t value) {
	uint64_t root = 0;
	uint64_t bit = (uint64_t) 1 << 40;

	while (bit > value) bit >>= 2;
	for (; bit; bit >>= 2) {
		if (value >= root + bit) {
			value -= root + bit;
			root = (root >> 1) + bit;
		} else root >>= 1;
	}
	return (uint32_t) root;
}

static void jump(struct karashi_cdd *cdd) {
	const uint8_t *digit = cdd->command;
	int64_t turns = digit[4] << 12 | digit[5] << 8 | digit[6] << 4 | digit[7];
	int64_t radius = square_root((uint64_t) (cdd->sector + KARASHI_DISC_LEAD + SPIRAL_START) << 16);
	int64_t sector;

	if (!cdd->disc || cdd->sector < -KARASHI_DISC_LEAD) return;
	if (cdd->status != KARASHI_CDD_PLAYING && cdd->status != KARASHI_CDD_PAUSED) return;
	radius += (digit[3] ? -turns : turns) * SPIRAL_TURN / 1000;
	sector = (radius > 0 ? radius * radius >> 16 : 0) - SPIRAL_START - KARASHI_DISC_LEAD;
	if (sector < 0) sector = 0;
	if (sector >= disc_end(cdd)) sector = disc_end(cdd) - 1;
	karashi_cdd_seek(cdd, (int32_t) sector, KARASHI_CDD_PAUSED);
	cdd->delay = (uint16_t) (cdd->delay - SETTLE + 1);
}

static void obey(struct karashi_cdd *cdd) {
	switch (cdd->command[0]) {
		case 0x0:
			if (cdd->status == KARASHI_CDD_STOPPED && cdd->next == KARASHI_CDD_READING && !cdd->delay) cdd->delay = LOADING;
			break;
		case 0x1:
			if (cdd->disc) cdd->status = cdd->next = KARASHI_CDD_STOPPED;
			cdd->audible = false;
			cdd->delay = 0;
			break;
		case 0x2:
			cdd->report = cdd->command[3];
			cdd->asked = (uint8_t) (cdd->command[4] * 10 + cdd->command[5]);
			if (cdd->status == KARASHI_CDD_STOPPED && cdd->report >= REPORT_LENGTH) cdd->next = KARASHI_CDD_READING;
			break;
		case 0x3: karashi_cdd_seek(cdd, asked_sector(cdd), KARASHI_CDD_PLAYING); break;
		case 0x4: karashi_cdd_seek(cdd, asked_sector(cdd), KARASHI_CDD_PAUSED); break;
		case 0x6:
			if (cdd->status == KARASHI_CDD_SEEKING) cdd->next = KARASHI_CDD_PAUSED;
			else if (cdd->disc) cdd->status = KARASHI_CDD_PAUSED;
			cdd->audible = false;
			break;
		case 0x7:
			if (cdd->status == KARASHI_CDD_SEEKING) cdd->next = KARASHI_CDD_PLAYING;
			else if (cdd->disc) cdd->status = KARASHI_CDD_PLAYING;
			break;
		case 0x8:
		case 0x9:
			if (cdd->disc) cdd->status = KARASHI_CDD_SCANNING;
			cdd->direction = cdd->command[0] == 0x8 ? 1 : -1;
			break;
		case 0xa: jump(cdd); break;
		case 0xc:
			if (cdd->status == KARASHI_CDD_OPEN || cdd->status == KARASHI_CDD_STOPPED) {
				cdd->status = cdd->disc ? KARASHI_CDD_READING : KARASHI_CDD_EMPTY;
			}
			break;
		case 0xd:
			cdd->status = KARASHI_CDD_OPEN;
			cdd->audible = false;
			break;
		default: break;
	}
}

void karashi_cdd_answer(struct karashi_cdd *cdd) {
	unsigned sum = 0;
	unsigned index;

	if (cdd->ordered) obey(cdd);
	cdd->ordered = false;
	put_report(cdd);
	cdd->reply[0] = shown_status(cdd);
	for (index = 0; index < 9; index++) sum += cdd->reply[index];
	cdd->reply[9] = (uint8_t) (~sum & 15);
}

bool karashi_cdd_tick(struct karashi_cdd *cdd) {
	bool data;

	cdd->audible = false;
	if (cdd->delay) {
		if (!--cdd->delay) cdd->status = cdd->next;
		return false;
	}
	if (!cdd->disc || (cdd->status != KARASHI_CDD_PLAYING && cdd->status != KARASHI_CDD_SCANNING)) return false;
	if (cdd->sector >= disc_end(cdd)) {
		cdd->status = KARASHI_CDD_FINISHED;
		return false;
	}
	data = karashi_cdd_on_data(cdd);
	if (cdd->sector < 0) karashi_disc_blank((uint32_t) (cdd->sector + KARASHI_DISC_LEAD), cdd->data);
	else karashi_disc_read(cdd->disc, (uint32_t) cdd->sector, cdd->data);
	cdd->audible = !data;
	if (cdd->status == KARASHI_CDD_PLAYING) cdd->sector++;
	else if (cdd->direction > 0) cdd->sector += SCAN_STEP;
	else if (cdd->sector > SCAN_STEP) cdd->sector -= SCAN_STEP;
	else {
		cdd->sector = 0;
		cdd->status = KARASHI_CDD_PAUSED;
	}
	return data && cdd->status == KARASHI_CDD_PLAYING;
}

bool karashi_cdd_save(const struct karashi_cdd *cdd, struct karashi_state_writer *writer) {
	karashi_state_write_bytes(writer, cdd->command, sizeof(cdd->command));
	karashi_state_write_bytes(writer, cdd->reply, sizeof(cdd->reply));
	karashi_state_write_u8(writer, cdd->status);
	karashi_state_write_u8(writer, cdd->next);
	karashi_state_write_u8(writer, cdd->report);
	karashi_state_write_u8(writer, cdd->asked);
	karashi_state_write_u8(writer, (uint8_t) cdd->direction);
	karashi_state_write_u16(writer, cdd->delay);
	karashi_state_write_u32(writer, (uint32_t) cdd->sector);
	karashi_state_write_bool(writer, cdd->audible);
	karashi_state_write_bool(writer, cdd->ordered);
	return karashi_state_write_bytes(writer, cdd->data, sizeof(cdd->data));
}

bool karashi_cdd_load(struct karashi_cdd *cdd, struct karashi_state_reader *reader) {
	bool loaded = karashi_state_read_bytes(reader, cdd->command, sizeof(cdd->command));
	uint8_t direction = 0;
	uint32_t sector = 0;

	loaded = karashi_state_read_bytes(reader, cdd->reply, sizeof(cdd->reply)) && loaded;
	loaded = karashi_state_read_u8(reader, &cdd->status) && loaded;
	loaded = karashi_state_read_u8(reader, &cdd->next) && loaded;
	loaded = karashi_state_read_u8(reader, &cdd->report) && loaded;
	loaded = karashi_state_read_u8(reader, &cdd->asked) && loaded;
	loaded = karashi_state_read_u8(reader, &direction) && loaded;
	loaded = karashi_state_read_u16(reader, &cdd->delay) && loaded;
	loaded = karashi_state_read_u32(reader, &sector) && loaded;
	loaded = karashi_state_read_bool(reader, &cdd->audible) && loaded;
	loaded = karashi_state_read_bool(reader, &cdd->ordered) && loaded;
	loaded = karashi_state_read_bytes(reader, cdd->data, sizeof(cdd->data)) && loaded;
	cdd->direction = (int8_t) direction;
	cdd->sector = (int32_t) sector;
	if (cdd->sector < -KARASHI_DISC_LEAD) loaded = false;
	return loaded;
}

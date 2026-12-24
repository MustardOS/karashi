#include "cdc.h"

#include <string.h>

enum {
	SECTOR = 2352,
	RAM_MASK = KARASHI_CDC_RAM_SIZE - 1,
	FLAG_TRANSFER_END = 0x40,
	FLAG_DECODED = 0x20,
	FLAG_TRANSFER = 0x0a,
	ENABLE_OUTPUT = 0x02,
	CONTROL_DECODE = 0x80,
	CONTROL_AUTOMATIC = 0x10,
	CONTROL_WRITE = 0x04,
	CONTROL_SYNC = 0x80,
	CONTROL_MODE = 0x08,
	CONTROL_FORM = 0x04,
	CONTROL_SUBHEADER = 0x01,
	STATUS_INVALID = 0x80,
	ADDRESS_MASK = 31
};

static const uint8_t blank_head[8] = {0x01, 0x80, 0x00, 0x60, 0, 0, 0, 0};

static void stop_registers(struct karashi_cdc *cdc) {
	cdc->enabled = cdc->control[0] = cdc->control[1] = cdc->form = 0;
	cdc->flags = 0xff;
	cdc->active = false;
	memcpy(cdc->head, blank_head, sizeof(cdc->head));
}

void karashi_cdc_reset(struct karashi_cdc *cdc) {
	stop_registers(cdc);
	cdc->address = 0;
	cdc->invalid = STATUS_INVALID;
	cdc->count = cdc->source = cdc->write = cdc->block = cdc->next = 0;
	cdc->stored = false;
}

static void next_register(struct karashi_cdc *cdc) {
	if (cdc->address) cdc->address = (cdc->address + 1) & ADDRESS_MASK;
}

uint8_t karashi_cdc_read(struct karashi_cdc *cdc) {
	const uint8_t *head = cdc->head + (cdc->control[1] & CONTROL_SUBHEADER ? 4 : 0);
	uint8_t value;

	switch (cdc->address) {
		case 0x1: value = cdc->flags; break;
		case 0x2: value = (uint8_t) cdc->count; break;
		case 0x3: value = (uint8_t) ((cdc->count >> 8 & 15) | (cdc->flags & FLAG_TRANSFER_END ? 0 : 0xf0)); break;
		case 0x4:
		case 0x5:
		case 0x6:
		case 0x7: value = head[cdc->address & 3]; break;
		case 0x8: value = (uint8_t) cdc->block; break;
		case 0x9: value = (uint8_t) (cdc->block >> 8); break;
		case 0xa: value = (uint8_t) cdc->write; break;
		case 0xb: value = (uint8_t) (cdc->write >> 8); break;
		case 0xc: value = cdc->control[0] & CONTROL_DECODE; break;
		case 0xd: value = 0; break;
		case 0xe: value = cdc->form; break;
		case 0xf:
			value = cdc->invalid;
			cdc->flags |= FLAG_DECODED;
			break;
		default: value = 0xff; break;
	}
	next_register(cdc);
	return value;
}

static void set_form(struct karashi_cdc *cdc) {
	uint8_t form = cdc->control[1] & CONTROL_MODE;

	if (cdc->control[0] & CONTROL_AUTOMATIC) form |= cdc->control[1] & CONTROL_FORM;
	cdc->form = form;
}

bool karashi_cdc_write(struct karashi_cdc *cdc, uint8_t value) {
	bool started = false;

	switch (cdc->address) {
		case 0x1:
			cdc->enabled = value;
			if (!(value & ENABLE_OUTPUT)) {
				cdc->active = false;
				cdc->flags |= FLAG_TRANSFER | FLAG_TRANSFER_END;
			}
			break;
		case 0x2: cdc->count = (uint16_t) ((cdc->count & 0x0f00) | value); break;
		case 0x3: cdc->count = (uint16_t) ((cdc->count & 0x00ff) | (value & 15) << 8); break;
		case 0x4: cdc->source = (uint16_t) ((cdc->source & 0xff00) | value); break;
		case 0x5: cdc->source = (uint16_t) ((cdc->source & 0x00ff) | value << 8); break;
		case 0x6:
			if (cdc->enabled & ENABLE_OUTPUT) {
				cdc->flags &= (uint8_t) ~FLAG_TRANSFER;
				cdc->active = started = true;
			}
			break;
		case 0x7: cdc->flags |= FLAG_TRANSFER_END; break;
		case 0x8: cdc->write = (uint16_t) ((cdc->write & 0xff00) | value); break;
		case 0x9: cdc->write = (uint16_t) ((cdc->write & 0x00ff) | value << 8); break;
		case 0xa:
			cdc->control[0] = value;
			set_form(cdc);
			if (!(value & CONTROL_DECODE)) {
				cdc->flags |= FLAG_DECODED;
				memcpy(cdc->head, blank_head, sizeof(cdc->head));
			}
			break;
		case 0xb:
			cdc->control[1] = value;
			set_form(cdc);
			if (!(value & CONTROL_SYNC)) cdc->flags |= FLAG_DECODED;
			break;
		case 0xc: cdc->block = cdc->next = (uint16_t) ((cdc->next & 0xff00) | value); break;
		case 0xd: cdc->block = cdc->next = (uint16_t) ((cdc->next & 0x00ff) | value << 8); break;
		case 0xf: stop_registers(cdc); break;
		default: break;
	}
	next_register(cdc);
	return started;
}

bool karashi_cdc_decoding(const struct karashi_cdc *cdc) {
	return (cdc->control[0] & CONTROL_DECODE) != 0;
}

static void store(struct karashi_cdc *cdc, uint16_t place, const uint8_t *data, unsigned size) {
	unsigned first = KARASHI_CDC_RAM_SIZE - (place & RAM_MASK);

	if (first > size) first = size;
	memcpy(cdc->ram + (place & RAM_MASK), data, first);
	memcpy(cdc->ram, data + first, size - first);
}

void karashi_cdc_decode(struct karashi_cdc *cdc, const uint8_t *sector) {
	memcpy(cdc->head, blank_head, sizeof(cdc->head));
	cdc->stored = sector && (cdc->control[0] & CONTROL_WRITE);
	if (sector) {
		memcpy(cdc->head, sector + 12, sector[15] == 2 ? 8 : 4);
		if (cdc->stored) {
			store(cdc, cdc->next, sector + 12, SECTOR - 12);
			cdc->block = cdc->next;
			cdc->next = (uint16_t) (cdc->next + SECTOR);
			cdc->write = (uint16_t) (cdc->write + SECTOR);
		}
	}
	cdc->invalid = 0;
	if (cdc->control[1] & CONTROL_SYNC) cdc->flags &= (uint8_t) ~FLAG_DECODED;
}

bool karashi_cdc_take(struct karashi_cdc *cdc, uint32_t *head, uint16_t *block, bool *stored) {
	if (cdc->flags & FLAG_DECODED) return false;
	cdc->flags |= FLAG_DECODED;
	*head = (uint32_t) cdc->head[0] << 24 | (uint32_t) cdc->head[1] << 16 | (uint32_t) cdc->head[2] << 8 | cdc->head[3];
	*block = cdc->block;
	*stored = cdc->stored;
	return true;
}

void karashi_cdc_release(struct karashi_cdc *cdc) {
	cdc->flags |= FLAG_DECODED;
}

void karashi_cdc_expire(struct karashi_cdc *cdc) {
	cdc->invalid = STATUS_INVALID;
}

unsigned karashi_cdc_remaining(const struct karashi_cdc *cdc) {
	return cdc->active ? cdc->count + 1u : 0;
}

uint16_t karashi_cdc_word(struct karashi_cdc *cdc) {
	uint16_t value = (uint16_t) ((uint16_t) cdc->ram[cdc->source & RAM_MASK] << 8 | cdc->ram[(cdc->source + 1) & RAM_MASK]);

	cdc->source = (uint16_t) (cdc->source + 2);
	if (cdc->count < 2) karashi_cdc_finish(cdc);
	else cdc->count = (uint16_t) (cdc->count - 2);
	return value;
}

void karashi_cdc_finish(struct karashi_cdc *cdc) {
	cdc->active = false;
	cdc->count = 0x0fff;
	cdc->flags |= FLAG_TRANSFER;
	cdc->flags &= (uint8_t) ~FLAG_TRANSFER_END;
}

bool karashi_cdc_interrupt(const struct karashi_cdc *cdc) {
	return (~cdc->flags & cdc->enabled & (FLAG_TRANSFER_END | FLAG_DECODED)) != 0;
}

bool karashi_cdc_save(const struct karashi_cdc *cdc, struct karashi_state_writer *writer) {
	karashi_state_write_bytes(writer, cdc->ram, sizeof(cdc->ram));
	karashi_state_write_bytes(writer, cdc->head, sizeof(cdc->head));
	karashi_state_write_bytes(writer, cdc->control, sizeof(cdc->control));
	karashi_state_write_u8(writer, cdc->form);
	karashi_state_write_u8(writer, cdc->address);
	karashi_state_write_u8(writer, cdc->flags);
	karashi_state_write_u8(writer, cdc->enabled);
	karashi_state_write_u8(writer, cdc->invalid);
	karashi_state_write_u16(writer, cdc->count);
	karashi_state_write_u16(writer, cdc->source);
	karashi_state_write_u16(writer, cdc->write);
	karashi_state_write_u16(writer, cdc->block);
	karashi_state_write_u16(writer, cdc->next);
	karashi_state_write_bool(writer, cdc->stored);
	return karashi_state_write_bool(writer, cdc->active);
}

bool karashi_cdc_load(struct karashi_cdc *cdc, struct karashi_state_reader *reader) {
	bool loaded = karashi_state_read_bytes(reader, cdc->ram, sizeof(cdc->ram));

	loaded = karashi_state_read_bytes(reader, cdc->head, sizeof(cdc->head)) && loaded;
	loaded = karashi_state_read_bytes(reader, cdc->control, sizeof(cdc->control)) && loaded;
	loaded = karashi_state_read_u8(reader, &cdc->form) && loaded;
	loaded = karashi_state_read_u8(reader, &cdc->address) && loaded;
	loaded = karashi_state_read_u8(reader, &cdc->flags) && loaded;
	loaded = karashi_state_read_u8(reader, &cdc->enabled) && loaded;
	loaded = karashi_state_read_u8(reader, &cdc->invalid) && loaded;
	loaded = karashi_state_read_u16(reader, &cdc->count) && loaded;
	loaded = karashi_state_read_u16(reader, &cdc->source) && loaded;
	loaded = karashi_state_read_u16(reader, &cdc->write) && loaded;
	loaded = karashi_state_read_u16(reader, &cdc->block) && loaded;
	loaded = karashi_state_read_u16(reader, &cdc->next) && loaded;
	loaded = karashi_state_read_bool(reader, &cdc->stored) && loaded;
	loaded = karashi_state_read_bool(reader, &cdc->active) && loaded;
	cdc->address &= ADDRESS_MASK;
	cdc->count &= 0x0fff;
	return loaded;
}

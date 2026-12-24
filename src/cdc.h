#ifndef KARASHI_CDC_H
#define KARASHI_CDC_H

#include "state.h"

#include <stdbool.h>
#include <stdint.h>

#define KARASHI_CDC_RAM_SIZE 16384

struct karashi_cdc {
	uint8_t ram[KARASHI_CDC_RAM_SIZE];
	uint8_t head[8];
	uint8_t control[2];
	uint8_t form;
	uint8_t address;
	uint8_t flags;
	uint8_t enabled;
	uint8_t invalid;
	uint16_t count;
	uint16_t source;
	uint16_t write;
	uint16_t block;
	uint16_t next;
	bool active;
	bool stored;
};

void karashi_cdc_reset(struct karashi_cdc *cdc);
uint8_t karashi_cdc_read(struct karashi_cdc *cdc);
bool karashi_cdc_write(struct karashi_cdc *cdc, uint8_t value);
bool karashi_cdc_decoding(const struct karashi_cdc *cdc);
void karashi_cdc_decode(struct karashi_cdc *cdc, const uint8_t *sector);
bool karashi_cdc_take(struct karashi_cdc *cdc, uint32_t *head, uint16_t *block, bool *stored);
void karashi_cdc_release(struct karashi_cdc *cdc);
void karashi_cdc_expire(struct karashi_cdc *cdc);
uint16_t karashi_cdc_word(struct karashi_cdc *cdc);
unsigned karashi_cdc_remaining(const struct karashi_cdc *cdc);
void karashi_cdc_finish(struct karashi_cdc *cdc);
bool karashi_cdc_interrupt(const struct karashi_cdc *cdc);
bool karashi_cdc_save(const struct karashi_cdc *cdc, struct karashi_state_writer *writer);
bool karashi_cdc_load(struct karashi_cdc *cdc, struct karashi_state_reader *reader);

#endif

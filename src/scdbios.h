#ifndef KARASHI_SCDBIOS_H
#define KARASHI_SCDBIOS_H

#include "state.h"

#include <stdbool.h>
#include <stdint.h>

#define KARASHI_SCDBIOS_QUEUE 5
#define KARASHI_SCDBIOS_TRACKS 100

struct karashi_scd;

struct karashi_scdbios_sector {
	uint32_t head;
	uint16_t block;
};

struct karashi_scdbios {
	bool active;
	bool ordered;
	bool busy;
	bool stalled;
	bool reading;
	bool endless;
	bool any;
	bool held;
	bool sent;
	uint8_t order;
	uint8_t phase;
	uint8_t data_phase;
	uint8_t next;
	uint8_t mode;
	uint8_t settle;
	uint8_t report;
	uint8_t count;
	uint16_t light;
	uint16_t master;
	uint16_t level;
	uint16_t level_target;
	uint16_t level_step;
	uint32_t value[2];
	uint32_t start;
	uint32_t stop;
	uint32_t expected;
	uint32_t left;
	uint32_t range;
	uint32_t last_head;
	uint32_t contents[KARASHI_SCDBIOS_TRACKS];
	struct karashi_scdbios_sector queue[KARASHI_SCDBIOS_QUEUE];
};

void karashi_scdbios_start(struct karashi_scd *scd);
unsigned karashi_scdbios_service(void *context, uint16_t opcode);
bool karashi_scdbios_save(const struct karashi_scdbios *bios, struct karashi_state_writer *writer);
bool karashi_scdbios_load(struct karashi_scdbios *bios, struct karashi_state_reader *reader);

#endif

#ifndef KARASHI_CDD_H
#define KARASHI_CDD_H

#include "disc.h"
#include "state.h"

#include <stdbool.h>
#include <stdint.h>

#define KARASHI_CDD_REPLY 10

enum karashi_cdd_status {
	KARASHI_CDD_STOPPED = 0,
	KARASHI_CDD_PLAYING = 1,
	KARASHI_CDD_SEEKING = 2,
	KARASHI_CDD_SCANNING = 3,
	KARASHI_CDD_PAUSED = 4,
	KARASHI_CDD_OPEN = 5,
	KARASHI_CDD_READING = 9,
	KARASHI_CDD_EMPTY = 11,
	KARASHI_CDD_FINISHED = 12
};

struct karashi_cdd {
	struct karashi_disc *disc;
	uint8_t command[KARASHI_CDD_REPLY];
	uint8_t reply[KARASHI_CDD_REPLY];
	uint8_t status;
	uint8_t next;
	uint8_t report;
	uint8_t asked;
	int8_t direction;
	uint16_t delay;
	int32_t sector;
	bool audible;
	bool ordered;
	uint8_t data[KARASHI_DISC_SECTOR];
};

void karashi_cdd_reset(struct karashi_cdd *cdd);
void karashi_cdd_insert(struct karashi_cdd *cdd, struct karashi_disc *disc);
void karashi_cdd_eject(struct karashi_cdd *cdd);
void karashi_cdd_answer(struct karashi_cdd *cdd);
bool karashi_cdd_tick(struct karashi_cdd *cdd);
void karashi_cdd_seek(struct karashi_cdd *cdd, int32_t sector, enum karashi_cdd_status next);
bool karashi_cdd_on_data(const struct karashi_cdd *cdd);
bool karashi_cdd_save(const struct karashi_cdd *cdd, struct karashi_state_writer *writer);
bool karashi_cdd_load(struct karashi_cdd *cdd, struct karashi_state_reader *reader);

#endif

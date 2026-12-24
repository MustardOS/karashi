#ifndef KARASHI_DISC_H
#define KARASHI_DISC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define KARASHI_DISC_SECTOR 2352
#define KARASHI_DISC_TRACKS 99
#define KARASHI_DISC_LEAD 150

struct karashi_disc;

struct karashi_disc_track {
	uint32_t start;
	uint32_t end;
	bool data;
};

struct karashi_disc *karashi_disc_open(const char *path);
void karashi_disc_close(struct karashi_disc *disc);
unsigned karashi_disc_tracks(const struct karashi_disc *disc);
const struct karashi_disc_track *karashi_disc_track(const struct karashi_disc *disc, unsigned number);
unsigned karashi_disc_find(const struct karashi_disc *disc, uint32_t sector);
uint32_t karashi_disc_end(const struct karashi_disc *disc);
bool karashi_disc_read(struct karashi_disc *disc, uint32_t sector, uint8_t *data);
void karashi_disc_blank(uint32_t frames, uint8_t *data);
void karashi_disc_time(uint32_t frames, uint8_t *time);

#endif

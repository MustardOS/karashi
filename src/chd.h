#ifndef KARASHI_CHD_H
#define KARASHI_CHD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define KARASHI_CHD_FRAME 2448
#define KARASHI_CHD_SECTOR 2352

struct karashi_chd;

struct karashi_chd_track {
	unsigned number;
	unsigned frames;
	unsigned pregap;
	char type[32];
	char pregap_type[32];
};

struct karashi_chd *karashi_chd_open(const char *path);
void karashi_chd_close(struct karashi_chd *chd);
bool karashi_chd_track(struct karashi_chd *chd, unsigned index, struct karashi_chd_track *track);
const uint8_t *karashi_chd_frame(struct karashi_chd *chd, uint32_t frame);

#endif

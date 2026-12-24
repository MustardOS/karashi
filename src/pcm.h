#ifndef KARASHI_PCM_H
#define KARASHI_PCM_H

#include "state.h"

#include <stdbool.h>
#include <stdint.h>

#define KARASHI_PCM_CHANNELS 8
#define KARASHI_PCM_RAM_SIZE 65536

struct karashi_pcm_channel {
	uint8_t envelope;
	uint8_t pan;
	uint16_t step;
	uint16_t loop;
	uint8_t start;
	uint32_t address;
};

struct karashi_pcm {
	uint8_t ram[KARASHI_PCM_RAM_SIZE];
	struct karashi_pcm_channel channel[KARASHI_PCM_CHANNELS];
	uint8_t muted;
	uint8_t select;
	uint8_t bank;
	bool enabled;
};

void karashi_pcm_reset(struct karashi_pcm *pcm);
uint8_t karashi_pcm_read(const struct karashi_pcm *pcm, unsigned address);
void karashi_pcm_write(struct karashi_pcm *pcm, unsigned address, uint8_t value);
void karashi_pcm_generate(struct karashi_pcm *pcm, int16_t *samples, unsigned frames);
bool karashi_pcm_save(const struct karashi_pcm *pcm, struct karashi_state_writer *writer);
bool karashi_pcm_load(struct karashi_pcm *pcm, struct karashi_state_reader *reader);

#endif

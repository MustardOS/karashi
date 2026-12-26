#ifndef KARASHI_SCD_H
#define KARASHI_SCD_H

#include "cdc.h"
#include "cdd.h"
#include "m68k.h"
#include "pcm.h"
#include "scdbios.h"
#include "state.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define KARASHI_SCD_CLOCK 12500000
#define KARASHI_SCD_PROGRAM_SIZE 0x80000
#define KARASHI_SCD_WORD_SIZE 0x40000
#define KARASHI_SCD_BACKUP_SIZE 0x2000
#define KARASHI_SCD_CART_SIZE 0x20000
#define KARASHI_SCD_BIOS_SIZE 0x20000
#define KARASHI_SCD_STREAM_SIZE 4096
#define KARASHI_SCD_CD_RATE 44100
#define KARASHI_SCD_TICK 384

struct karashi_scd_stream {
	int16_t samples[KARASHI_SCD_STREAM_SIZE * 2];
	uint32_t head;
	uint32_t tail;
	uint32_t phase;
};

struct karashi_scd {
	struct karashi_m68k cpu;
	struct karashi_pcm pcm;
	struct karashi_cdc cdc;
	struct karashi_cdd cdd;
	struct karashi_scdbios bios;
	bool boot_present;
	bool cart_present;
	bool cart_writable;
	uint64_t main_time;
	uint64_t clock_part;
	uint64_t time;
	uint64_t drive_time;
	uint64_t timer_time;
	uint64_t graphics_time;
	uint64_t transfer_time;
	uint64_t watch_start;
	uint64_t pcm_time;
	uint64_t decode_time;
	uint64_t decode_start;
	uint64_t ready_time;
	uint32_t main_clock;
	uint32_t frame_wait;
	uint32_t drive_part;
	uint16_t audio_place;
	uint16_t reg[0x100];
	uint16_t hint;
	uint8_t pending;
	uint8_t bank;
	uint8_t control;
	uint8_t decode_stage;
	uint16_t host;
	uint16_t volume;
	bool wide;
	bool sub_owner;
	bool swapped;
	bool wanted;
	bool stalled;
	bool fresh;
	bool cdc_line;
	bool graphics_held;
	bool transfer_held;
	bool changed;
	uint64_t change_time;
	bool mapped;
	uint8_t program[KARASHI_SCD_PROGRAM_SIZE];
	uint8_t word[KARASHI_SCD_WORD_SIZE];
	uint8_t backup[KARASHI_SCD_BACKUP_SIZE + KARASHI_SCD_CART_SIZE];
	uint8_t boot[KARASHI_SCD_BIOS_SIZE];
	struct karashi_scd_stream pcm_stream;
	struct karashi_scd_stream cd_stream;
};

void karashi_scd_init(struct karashi_scd *scd, const uint8_t *bios, struct karashi_disc *disc);
void karashi_scd_rebind(struct karashi_scd *scd);
void karashi_scd_reset(struct karashi_scd *scd, uint32_t main_clock);
void karashi_scd_run(struct karashi_scd *scd, uint64_t main_time);
uint64_t karashi_scd_await(struct karashi_scd *scd, uint64_t main_time);
bool karashi_scd_owns(uint32_t address);
bool karashi_scd_steady(uint32_t address);
uint8_t karashi_scd_cart_read(const struct karashi_scd *scd, uint32_t address);
void karashi_scd_cart_write(struct karashi_scd *scd, uint32_t address, uint8_t value);
uint16_t karashi_scd_read16(struct karashi_scd *scd, uint32_t address);
void karashi_scd_write(struct karashi_scd *scd, uint32_t address, uint16_t value, uint16_t lanes);
uint16_t karashi_scd_dma_read(struct karashi_scd *scd, uint32_t address);
const uint8_t *karashi_scd_read_page(struct karashi_scd *scd, unsigned page);
uint8_t *karashi_scd_write_page(struct karashi_scd *scd, unsigned page);
void karashi_scd_mix_audio(struct karashi_scd *scd, int16_t *audio, unsigned frames, unsigned rate);
bool karashi_scd_save(const struct karashi_scd *scd, struct karashi_state_writer *writer);
bool karashi_scd_load(struct karashi_scd *scd, struct karashi_state_reader *reader);

#endif

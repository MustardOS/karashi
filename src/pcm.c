#include "pcm.h"

#include <string.h>

enum {
	FRACTION = 11,
	ADDRESS_MASK = 0x7ffffff,
	STOP_MARK = 0xff
};

void karashi_pcm_reset(struct karashi_pcm *pcm) {
	unsigned index;

	memset(pcm, 0, sizeof(*pcm));
	pcm->muted = 0xff;
	for (index = 0; index < KARASHI_PCM_CHANNELS; index++) pcm->channel[index].pan = 0xff;
}

uint8_t karashi_pcm_read(const struct karashi_pcm *pcm, unsigned address) {
	if (address >= 0x1000) return pcm->ram[(unsigned) pcm->bank << 12 | (address & 0xfff)];
	address = pcm->channel[address >> 1 & 7].address >> FRACTION >> (address & 1 ? 8 : 0);
	return (uint8_t) address;
}

static void rewind_channels(struct karashi_pcm *pcm) {
	unsigned index;

	for (index = 0; index < KARASHI_PCM_CHANNELS; index++) {
		if (pcm->enabled && !(pcm->muted >> index & 1)) continue;
		pcm->channel[index].address = (uint32_t) pcm->channel[index].start << (8 + FRACTION);
	}
}

void karashi_pcm_write(struct karashi_pcm *pcm, unsigned address, uint8_t value) {
	struct karashi_pcm_channel *channel = &pcm->channel[pcm->select];

	if (address >= 0x1000) {
		pcm->ram[(unsigned) pcm->bank << 12 | (address & 0xfff)] = value;
		return;
	}
	switch (address) {
		case 0: channel->envelope = value; break;
		case 1: channel->pan = value; break;
		case 2: channel->step = (uint16_t) ((channel->step & 0xff00) | value); break;
		case 3: channel->step = (uint16_t) ((channel->step & 0x00ff) | value << 8); break;
		case 4: channel->loop = (uint16_t) ((channel->loop & 0xff00) | value); break;
		case 5: channel->loop = (uint16_t) ((channel->loop & 0x00ff) | value << 8); break;
		case 6:
			channel->start = value;
			rewind_channels(pcm);
			break;
		case 7:
			pcm->enabled = (value & 0x80) != 0;
			if (value & 0x40) pcm->select = value & 7;
			else pcm->bank = value & 15;
			rewind_channels(pcm);
			break;
		case 8:
			pcm->muted = value;
			rewind_channels(pcm);
			break;
		default: break;
	}
}

static void add_channel(const struct karashi_pcm *pcm, struct karashi_pcm_channel *channel, int32_t *mix, unsigned frames) {
	int32_t left = channel->envelope * (channel->pan & 15);
	int32_t right = channel->envelope * (channel->pan >> 4);
	uint32_t address = channel->address;
	unsigned index;

	for (index = 0; index < frames; index++) {
		uint8_t value = pcm->ram[address >> FRACTION];
		int32_t level;
		if (value == STOP_MARK) {
			address = (uint32_t) channel->loop << FRACTION;
			value = pcm->ram[channel->loop];
			if (value == STOP_MARK) break;
		}
		address = (address + channel->step) & ADDRESS_MASK;
		level = value & 0x80 ? value & 0x7f : -(int32_t) (value & 0x7f);
		mix[index * 2] += level * left >> 5;
		mix[index * 2 + 1] += level * right >> 5;
	}
	channel->address = address;
}

static int16_t limit(int32_t value) {
	if (value > 32767) value = 32767;
	if (value < -32768) value = -32768;
	return (int16_t) value;
}

void karashi_pcm_generate(struct karashi_pcm *pcm, int16_t *samples, unsigned frames) {
	int32_t mix[128];
	unsigned index;

	if (!pcm->enabled || pcm->muted == 0xff) {
		memset(samples, 0, frames * 2 * sizeof(*samples));
		return;
	}
	while (frames) {
		unsigned count = frames < 64 ? frames : 64;
		memset(mix, 0, count * 2 * sizeof(*mix));
		for (index = 0; index < KARASHI_PCM_CHANNELS; index++) {
			if (!(pcm->muted >> index & 1)) add_channel(pcm, &pcm->channel[index], mix, count);
		}
		for (index = 0; index < count * 2; index++) samples[index] = limit(mix[index]);
		samples += count * 2;
		frames -= count;
	}
}

bool karashi_pcm_save(const struct karashi_pcm *pcm, struct karashi_state_writer *writer) {
	unsigned index;

	karashi_state_write_bytes(writer, pcm->ram, sizeof(pcm->ram));
	for (index = 0; index < KARASHI_PCM_CHANNELS; index++) {
		const struct karashi_pcm_channel *channel = &pcm->channel[index];
		karashi_state_write_u8(writer, channel->envelope);
		karashi_state_write_u8(writer, channel->pan);
		karashi_state_write_u16(writer, channel->step);
		karashi_state_write_u16(writer, channel->loop);
		karashi_state_write_u8(writer, channel->start);
		karashi_state_write_u32(writer, channel->address);
	}
	karashi_state_write_u8(writer, pcm->muted);
	karashi_state_write_u8(writer, pcm->select);
	karashi_state_write_u8(writer, pcm->bank);
	return karashi_state_write_bool(writer, pcm->enabled);
}

bool karashi_pcm_load(struct karashi_pcm *pcm, struct karashi_state_reader *reader) {
	bool loaded = karashi_state_read_bytes(reader, pcm->ram, sizeof(pcm->ram));
	unsigned index;

	for (index = 0; index < KARASHI_PCM_CHANNELS; index++) {
		struct karashi_pcm_channel *channel = &pcm->channel[index];
		loaded = karashi_state_read_u8(reader, &channel->envelope) && loaded;
		loaded = karashi_state_read_u8(reader, &channel->pan) && loaded;
		loaded = karashi_state_read_u16(reader, &channel->step) && loaded;
		loaded = karashi_state_read_u16(reader, &channel->loop) && loaded;
		loaded = karashi_state_read_u8(reader, &channel->start) && loaded;
		loaded = karashi_state_read_u32(reader, &channel->address) && loaded;
		channel->address &= ADDRESS_MASK;
	}
	loaded = karashi_state_read_u8(reader, &pcm->muted) && loaded;
	loaded = karashi_state_read_u8(reader, &pcm->select) && loaded;
	loaded = karashi_state_read_u8(reader, &pcm->bank) && loaded;
	loaded = karashi_state_read_bool(reader, &pcm->enabled) && loaded;
	pcm->select &= 7;
	pcm->bank &= 15;
	return loaded;
}

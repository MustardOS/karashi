#include "chd.h"
#include "unpack.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
	HEADER_SIZE = 124,
	CODES = 16,
	CODE_WIDTH = 8,
	HUNK_LIMIT = 1024 * 1024,
	CACHED = 4,
	STORED = 4,
	SAME,
	PARENT,
	REPEAT_FEW,
	REPEAT_MANY,
	SAME_LAST,
	SAME_NEXT,
	PARENT_HERE,
	PARENT_LAST,
	PARENT_NEXT
};

struct hunk {
	uint64_t offset;
	uint32_t size;
	uint8_t kind;
};

struct cached {
	uint8_t *data;
	uint32_t hunk;
	uint32_t age;
};

struct karashi_chd {
	FILE *file;
	uint32_t codec[4];
	uint32_t hunk_size;
	uint32_t hunk_count;
	uint64_t metadata;
	struct hunk *hunks;
	uint8_t *packed;
	uint8_t *work;
	struct cached cache[CACHED];
	uint32_t clock;
};

struct reader {
	const uint8_t *data;
	size_t size;
	size_t bit;
};

static uint64_t big(const uint8_t *data, unsigned size) {
	uint64_t value = 0;

	while (size--) value = value << 8 | *data++;
	return value;
}

static uint32_t take(struct reader *in, unsigned count) {
	uint32_t value = 0;

	for (; count; count--, in->bit++) {
		value <<= 1;
		if (in->bit >> 3 < in->size) value |= in->data[in->bit >> 3] >> (7 - (in->bit & 7)) & 1;
	}
	return value;
}

static bool load(struct karashi_chd *chd, uint64_t offset, void *data, size_t size) {
	return !fseeko(chd->file, (off_t) offset, SEEK_SET) && fread(data, 1, size, chd->file) == size;
}

static bool read_codes(struct reader *in, uint8_t *table, uint8_t *widths) {
	uint32_t start[33] = {0};
	uint32_t next = 0;
	unsigned index = 0;
	unsigned width;

	while (index < CODES) {
		unsigned value = take(in, 4);
		unsigned repeat = 1;
		if (value == 1) {
			value = take(in, 4);
			if (value != 1) repeat = take(in, 4) + 3;
		}
		if (index + repeat > CODES || value > CODE_WIDTH) return false;
		while (repeat--) widths[index++] = (uint8_t) value;
	}
	for (index = 0; index < CODES; index++) if (widths[index]) start[widths[index]]++;
	for (width = 32; width; width--) {
		uint32_t following = (next + start[width]) >> 1;
		start[width] = next;
		next = following;
	}
	for (index = 0; index < CODES; index++) {
		uint32_t first;
		uint32_t span;
		if (!widths[index]) continue;
		first = start[widths[index]]++ << (CODE_WIDTH - widths[index]);
		span = 1u << (CODE_WIDTH - widths[index]);
		if (first + span > 1u << CODE_WIDTH) return false;
		memset(table + first, (int) index, span);
	}
	return true;
}

static unsigned take_code(struct reader *in, const uint8_t *table, const uint8_t *widths) {
	struct reader ahead = *in;
	unsigned code = table[take(&ahead, CODE_WIDTH)];

	in->bit += widths[code] ? widths[code] : 1;
	return code;
}

static bool read_map(struct karashi_chd *chd, uint64_t position) {
	uint8_t header[16];
	uint8_t table[1u << CODE_WIDTH] = {0};
	uint8_t widths[CODES] = {0};
	uint8_t *data;
	struct reader in;
	uint64_t offset;
	uint32_t repeat = 0;
	uint32_t same = 0;
	uint8_t kind = 0;
	uint32_t index;
	size_t size;

	if (!load(chd, position, header, sizeof(header))) return false;
	size = (size_t) big(header, 4);
	if (size > 64u * 1024 * 1024 || !(data = malloc(size ? size : 1))) return false;
	in = (struct reader) {data, size, 0};
	if (!load(chd, position + sizeof(header), data, size) || !read_codes(&in, table, widths)) {
		free(data);
		return false;
	}
	for (index = 0; index < chd->hunk_count; index++) {
		if (repeat) repeat--;
		else {
			unsigned code = take_code(&in, table, widths);
			if (code == REPEAT_FEW) repeat = 2 + take_code(&in, table, widths);
			else if (code == REPEAT_MANY) {
				repeat = 18 + (take_code(&in, table, widths) << 4);
				repeat += take_code(&in, table, widths);
			} else kind = (uint8_t) code;
		}
		chd->hunks[index].kind = kind;
	}
	offset = big(header + 4, 6);
	for (index = 0; index < chd->hunk_count; index++) {
		struct hunk *hunk = &chd->hunks[index];
		hunk->offset = offset;
		if (hunk->kind < STORED) {
			hunk->size = take(&in, header[12]);
			take(&in, 16);
			offset += hunk->size;
		} else if (hunk->kind == STORED) {
			hunk->size = chd->hunk_size;
			take(&in, 16);
			offset += hunk->size;
		} else if (hunk->kind == SAME || hunk->kind == SAME_LAST || hunk->kind == SAME_NEXT) {
			if (hunk->kind == SAME) same = take(&in, header[13]);
			else if (hunk->kind == SAME_NEXT) same++;
			hunk->kind = SAME;
			hunk->offset = same;
			if (same >= index) break;
		} else break;
	}
	free(data);
	return index == chd->hunk_count;
}

static bool read_plain_map(struct karashi_chd *chd, uint64_t position) {
	uint32_t index;

	for (index = 0; index < chd->hunk_count; index++) {
		uint8_t entry[4];
		if (!load(chd, position + index * 4, entry, sizeof(entry))) return false;
		chd->hunks[index].kind = STORED;
		chd->hunks[index].size = chd->hunk_size;
		chd->hunks[index].offset = big(entry, 4) * chd->hunk_size;
	}
	return true;
}

struct karashi_chd *karashi_chd_open(const char *path) {
	static const uint8_t no_parent[20];
	struct karashi_chd *chd = calloc(1, sizeof(*chd));
	uint8_t header[HEADER_SIZE];
	uint64_t size;
	unsigned index;

	if (!chd) return NULL;
	chd->file = fopen(path, "rb");
	if (!chd->file || !load(chd, 0, header, sizeof(header)) || memcmp(header, "MComprHD", 8) || big(header + 12, 4) != 5
	    || memcmp(header + 104, no_parent, sizeof(no_parent))) goto failed;
	for (index = 0; index < 4; index++) chd->codec[index] = (uint32_t) big(header + 16 + index * 4, 4);
	size = big(header + 32, 8);
	chd->metadata = big(header + 48, 8);
	chd->hunk_size = (uint32_t) big(header + 56, 4);
	if (!chd->hunk_size || chd->hunk_size > HUNK_LIMIT || chd->hunk_size % KARASHI_CHD_FRAME || big(header + 60, 4) != KARASHI_CHD_FRAME
	    || size / chd->hunk_size > 4u * 1024 * 1024) goto failed;
	chd->hunk_count = (uint32_t) ((size + chd->hunk_size - 1) / chd->hunk_size);
	chd->hunks = calloc(chd->hunk_count + 1, sizeof(*chd->hunks));
	chd->packed = malloc(chd->hunk_size + 1024);
	chd->work = malloc(chd->hunk_size + 1024);
	if (!chd->hunks || !chd->packed || !chd->work) goto failed;
	for (index = 0; index < CACHED; index++) {
		chd->cache[index].data = malloc(chd->hunk_size);
		chd->cache[index].hunk = UINT32_MAX;
		if (!chd->cache[index].data) goto failed;
	}
	if (!(chd->codec[0] ? read_map(chd, big(header + 40, 8)) : read_plain_map(chd, big(header + 40, 8)))) goto failed;
	return chd;
failed:
	karashi_chd_close(chd);
	return NULL;
}

void karashi_chd_close(struct karashi_chd *chd) {
	unsigned index;

	if (!chd) return;
	if (chd->file) fclose(chd->file);
	for (index = 0; index < CACHED; index++) free(chd->cache[index].data);
	free(chd->hunks);
	free(chd->packed);
	free(chd->work);
	free(chd);
}

static bool field(const char *text, const char *name, char *value, size_t size) {
	const char *place = strstr(text, name);
	size_t length;

	value[0] = 0;
	if (!place) return false;
	place += strlen(name);
	length = strcspn(place, " ");
	if (length >= size) length = size - 1;
	memcpy(value, place, length);
	value[length] = 0;
	return true;
}

bool karashi_chd_track(struct karashi_chd *chd, unsigned index, struct karashi_chd_track *track) {
	uint64_t offset = chd->metadata;
	unsigned guard;

	for (guard = 0; offset && guard < 1000; guard++) {
		uint8_t header[16];
		char text[256];
		char number[16];
		size_t size;

		if (!load(chd, offset, header, sizeof(header))) return false;
		size = (size_t) big(header + 5, 3);
		offset = big(header + 8, 8);
		if (memcmp(header, "CHT2", 4) && memcmp(header, "CHTR", 4)) continue;
		if (index--) continue;
		if (size >= sizeof(text)) size = sizeof(text) - 1;
		if (fread(text, 1, size, chd->file) != size) return false;
		text[size] = 0;
		if (!field(text, "TRACK:", number, sizeof(number))) return false;
		track->number = (unsigned) strtoul(number, NULL, 10);
		if (!field(text, "FRAMES:", number, sizeof(number))) return false;
		track->frames = (unsigned) strtoul(number, NULL, 10);
		track->pregap = field(text, "PREGAP:", number, sizeof(number)) ? (unsigned) strtoul(number, NULL, 10) : 0;
		field(text, "PGTYPE:", track->pregap_type, sizeof(track->pregap_type));
		return field(text, " TYPE:", track->type, sizeof(track->type));
	}
	return false;
}

static void spread(struct karashi_chd *chd, const uint8_t *sync, uint8_t *target) {
	static const uint8_t mark[12] = {0, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 0};
	uint32_t frames = chd->hunk_size / KARASHI_CHD_FRAME;
	uint32_t index;

	for (index = 0; index < frames; index++) {
		uint8_t *frame = target + index * KARASHI_CHD_FRAME;
		memcpy(frame, chd->work + index * KARASHI_CHD_SECTOR, KARASHI_CHD_SECTOR);
		if (sync && sync[index >> 3] >> (index & 7) & 1) memcpy(frame, mark, sizeof(mark));
	}
}

static bool unpack(struct karashi_chd *chd, uint32_t codec, size_t size, uint8_t *target) {
	uint32_t frames = chd->hunk_size / KARASHI_CHD_FRAME;
	size_t length = (size_t) frames * KARASHI_CHD_SECTOR;
	size_t sync = (frames + 7) / 8;
	unsigned width = chd->hunk_size < 65536 ? 2 : 3;
	size_t packed;

	if (codec == 0x6364666c) {
		int16_t *samples = (int16_t *) (void *) chd->work;
		size_t index;
		if (!karashi_unpack_flac(chd->packed, size, samples, length / 4)) return false;
		for (index = 0; index < length / 2; index++) {
			uint16_t sample = (uint16_t) samples[index];
			chd->work[index * 2] = (uint8_t) (sample >> 8);
			chd->work[index * 2 + 1] = (uint8_t) sample;
		}
		spread(chd, NULL, target);
		return true;
	}
	if (size < sync + width) return false;
	packed = (size_t) big(chd->packed + sync, width);
	if (packed > size - sync - width) return false;
	if (codec == 0x63646c7a) {
		if (!karashi_unpack_lzma(chd->packed + sync + width, packed, chd->work, length)) return false;
	} else if (codec == 0x63647a6c) {
		if (!karashi_unpack_deflate(chd->packed + sync + width, packed, chd->work, length)) return false;
	} else return false;
	spread(chd, chd->packed, target);
	return true;
}

static const uint8_t *read_hunk(struct karashi_chd *chd, uint32_t index) {
	struct cached *slot = &chd->cache[0];
	const struct hunk *hunk;
	unsigned entry;

	if (index >= chd->hunk_count) return NULL;
	hunk = &chd->hunks[index];
	for (entry = 0; hunk->kind == SAME && entry < 1000; entry++) {
		index = (uint32_t) hunk->offset;
		hunk = &chd->hunks[index];
	}
	for (entry = 0; entry < CACHED; entry++) {
		if (chd->cache[entry].hunk == index) {
			chd->cache[entry].age = ++chd->clock;
			return chd->cache[entry].data;
		}
		if (chd->cache[entry].age < slot->age) slot = &chd->cache[entry];
	}
	slot->hunk = UINT32_MAX;
	if (hunk->kind == STORED) {
		if (!load(chd, hunk->offset, slot->data, chd->hunk_size)) return NULL;
	} else if (hunk->kind > STORED || hunk->size > chd->hunk_size || !load(chd, hunk->offset, chd->packed, hunk->size)
	           || !unpack(chd, chd->codec[hunk->kind], hunk->size, slot->data)) return NULL;
	slot->hunk = index;
	slot->age = ++chd->clock;
	return slot->data;
}

const uint8_t *karashi_chd_frame(struct karashi_chd *chd, uint32_t frame) {
	uint32_t frames = chd->hunk_size / KARASHI_CHD_FRAME;
	const uint8_t *data = read_hunk(chd, frame / frames);

	return data ? data + frame % frames * KARASHI_CHD_FRAME : NULL;
}

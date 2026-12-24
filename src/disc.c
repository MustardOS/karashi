#include "disc.h"
#include "chd.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { AHEAD = 16 };

struct source {
	FILE *file;
	uint64_t size;
	uint64_t offset;
	uint32_t held;
	uint32_t count;
	uint32_t unit;
	uint8_t data[AHEAD * KARASHI_DISC_SECTOR];
};

struct part {
	uint32_t first;
	uint32_t stored;
	uint32_t base;
	uint32_t unit;
	uint64_t offset;
	unsigned source;
	bool swapped;
};

struct karashi_disc {
	struct karashi_disc_track track[KARASHI_DISC_TRACKS];
	struct part part[KARASHI_DISC_TRACKS];
	struct source *source[KARASHI_DISC_TRACKS];
	struct karashi_chd *chd;
	unsigned tracks;
	unsigned sources;
	uint32_t end;
};

static uint8_t decimal(uint32_t value) {
	return (uint8_t) (value / 10 << 4 | value % 10);
}

void karashi_disc_time(uint32_t frames, uint8_t *time) {
	time[0] = decimal(frames / (75 * 60) % 100);
	time[1] = decimal(frames / 75 % 60);
	time[2] = decimal(frames % 75);
}

static uint32_t little(const uint8_t *data) {
	return (uint32_t) data[3] << 24 | (uint32_t) data[2] << 16 | (uint32_t) data[1] << 8 | data[0];
}

static bool ends_with(const char *path, const char *extension) {
	size_t length = strlen(path);
	size_t size = strlen(extension);
	size_t index;

	if (length < size) return false;
	for (index = 0; index < size; index++) {
		if (tolower((unsigned char) path[length - size + index]) != extension[index]) return false;
	}
	return true;
}

static struct source *open_source(struct karashi_disc *disc, const char *path) {
	struct source *source;
	off_t size;

	if (disc->sources == KARASHI_DISC_TRACKS || !(source = calloc(1, sizeof(*source)))) return NULL;
	source->file = fopen(path, "rb");
	if (!source->file || fseeko(source->file, 0, SEEK_END) || (size = ftello(source->file)) < 0) {
		if (source->file) fclose(source->file);
		free(source);
		return NULL;
	}
	source->size = (uint64_t) size;
	disc->source[disc->sources++] = source;
	return source;
}

static bool find_samples(struct source *source) {
	uint8_t chunk[24];
	uint64_t position = 12;
	bool matched = false;

	if (fseeko(source->file, 0, SEEK_SET) || fread(chunk, 1, 12, source->file) != 12 || memcmp(chunk, "RIFF", 4) || memcmp(chunk + 8, "WAVE", 4)) {
		return false;
	}
	for (;;) {
		uint32_t size;
		if (fseeko(source->file, (off_t) position, SEEK_SET) || fread(chunk, 1, 8, source->file) != 8) return false;
		size = little(chunk + 4);
		if (!memcmp(chunk, "fmt ", 4) && size >= 16) {
			if (fread(chunk + 8, 1, 16, source->file) != 16) return false;
			matched = chunk[10] == 2 && little(chunk + 12) == 44100 && chunk[22] == 16;
		} else if (!memcmp(chunk, "data", 4)) {
			source->offset = position + 8;
			if (source->offset + size < source->size) source->size = source->offset + size;
			return matched;
		}
		position += 8 + (uint64_t) size + (size & 1);
	}
}

static bool parse_time(const char *text, uint32_t *frames) {
	unsigned minute;
	unsigned second;
	unsigned frame;

	if (sscanf(text, "%u:%u:%u", &minute, &second, &frame) != 3 || second > 59 || frame > 74) return false;
	*frames = (minute * 60 + second) * 75 + frame;
	return true;
}

static void close_part(struct karashi_disc *disc, uint32_t limit) {
	if (disc->tracks) {
		struct part *part = &disc->part[disc->tracks - 1];
		part->stored = limit > part->base ? limit - part->base : 0;
		disc->end = part->first + part->stored;
		disc->track[disc->tracks - 1].end = disc->end;
	}
}

static uint32_t source_frames(const struct source *source, uint64_t offset, uint32_t unit) {
	return source->size > offset ? (uint32_t) ((source->size - offset + unit - 1) / unit) : 0;
}

static bool open_cue(struct karashi_disc *disc, const char *path) {
	FILE *file = fopen(path, "r");
	char line[1024];
	struct source *source = NULL;
	bool swapped = false;
	bool opened = false;
	uint32_t silence = 0;
	uint32_t before = 0;
	uint32_t base = 0;
	bool has_before = false;
	bool data = false;
	uint32_t unit = KARASHI_DISC_SECTOR;
	bool valid = file != NULL;

	while (valid && fgets(line, sizeof(line), file)) {
		char *text = line + strspn(line, "\xef\xbb\xbf \t");
		char word[16] = {0};
		sscanf(text, "%15s", word);
		if (!strcmp(word, "FILE")) {
			char name[1024];
			char full[4096];
			const char *slash = strrchr(path, '/');
			char *first = strchr(text, '"');
			char *last = strrchr(text, '"');
			if (!first || first == last) {
				first = text + 4 + strspn(text + 4, " \t") - 1;
				last = first + 1 + strcspn(first + 1, " \t\r\n");
			}
			if (source) close_part(disc, source_frames(source, disc->part[disc->tracks ? disc->tracks - 1 : 0].offset, unit));
			snprintf(name, sizeof(name), "%.*s", (int) (last - first - 1), first + 1);
			if (name[0] == '/') snprintf(full, sizeof(full), "%s", name);
			else snprintf(full, sizeof(full), "%.*s%s", slash ? (int) (slash - path + 1) : 0, path, name);
			source = open_source(disc, full);
			swapped = strstr(last, "MOTOROLA") != NULL;
			if (!source || (strstr(last, "WAVE") && !find_samples(source)) || strstr(last, "MP3")) valid = false;
			opened = true;
		} else if (!strcmp(word, "TRACK")) {
			char kind[32] = {0};
			sscanf(text, "%*s %*u %31s", kind);
			data = strcmp(kind, "AUDIO") != 0;
			unit = strstr(kind, "2048") ? 2048 : strstr(kind, "2336") ? 2336 : KARASHI_DISC_SECTOR;
			silence = 0;
			has_before = false;
		} else if (!strcmp(word, "PREGAP")) valid = parse_time(text + 6, &silence);
		else if (!strcmp(word, "INDEX")) {
			unsigned number = 0;
			char time[16] = {0};
			uint32_t frames;
			if (sscanf(text, "%*s %u %15s", &number, time) != 2 || !parse_time(time, &frames) || !source) {
				valid = false;
				break;
			}
			if (number == 0) {
				before = frames;
				has_before = true;
			} else if (number == 1) {
				struct part *part;
				uint32_t start = has_before ? before : frames;
				if (disc->tracks == KARASHI_DISC_TRACKS) break;
				if (!opened) close_part(disc, start);
				else base = 0;
				part = &disc->part[disc->tracks];
				part->first = disc->end + silence;
				part->base = start;
				part->unit = unit;
				part->offset = source->offset;
				if (!opened && disc->tracks && disc->part[disc->tracks - 1].unit != unit) {
					part->offset = disc->part[disc->tracks - 1].offset + (uint64_t) (start - base) * disc->part[disc->tracks - 1].unit
					               - (uint64_t) start * unit;
				} else if (!opened && disc->tracks) part->offset = disc->part[disc->tracks - 1].offset;
				part->source = disc->sources - 1;
				part->swapped = swapped;
				disc->track[disc->tracks].data = data;
				disc->track[disc->tracks].start = part->first + (frames - start);
				disc->tracks++;
				opened = false;
			}
		}
	}
	if (file) fclose(file);
	if (source && disc->tracks) close_part(disc, source_frames(source, disc->part[disc->tracks - 1].offset, disc->part[disc->tracks - 1].unit));
	return valid && disc->tracks;
}

static bool open_plain(struct karashi_disc *disc, const char *path) {
	static const uint8_t mark[12] = {0, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 0};
	struct source *source = open_source(disc, path);
	uint8_t head[12];

	if (!source || fseeko(source->file, 0, SEEK_SET) || fread(head, 1, sizeof(head), source->file) != sizeof(head)) return false;
	disc->part[0].unit = memcmp(head, mark, sizeof(mark)) ? 2048 : KARASHI_DISC_SECTOR;
	disc->track[0].data = true;
	disc->tracks = 1;
	close_part(disc, source_frames(source, 0, disc->part[0].unit));
	return true;
}

static bool open_chd(struct karashi_disc *disc, const char *path) {
	struct karashi_chd_track entry;
	uint32_t base = 0;

	disc->chd = karashi_chd_open(path);
	while (disc->chd && disc->tracks < KARASHI_DISC_TRACKS && karashi_chd_track(disc->chd, disc->tracks, &entry)) {
		struct part *part = &disc->part[disc->tracks];
		struct karashi_disc_track *track = &disc->track[disc->tracks];
		bool kept = entry.pregap_type[0] == 'V';
		part->first = disc->end + (kept ? 0 : entry.pregap);
		part->base = base;
		part->stored = entry.frames;
		part->unit = !strcmp(entry.type, "MODE1") ? 2048 : KARASHI_DISC_SECTOR;
		part->swapped = true;
		track->data = strcmp(entry.type, "AUDIO") != 0;
		track->start = part->first + (kept ? entry.pregap : 0);
		disc->end = track->end = part->first + part->stored;
		base += (entry.frames + 3) & ~3u;
		disc->tracks++;
	}
	return disc->tracks != 0;
}

struct karashi_disc *karashi_disc_open(const char *path) {
	struct karashi_disc *disc = calloc(1, sizeof(*disc));

	if (!disc) return NULL;
	if (ends_with(path, ".cue") ? open_cue(disc, path) : ends_with(path, ".chd") ? open_chd(disc, path) : open_plain(disc, path)) return disc;
	karashi_disc_close(disc);
	return NULL;
}

void karashi_disc_close(struct karashi_disc *disc) {
	unsigned index;

	if (!disc) return;
	for (index = 0; index < disc->sources; index++) {
		fclose(disc->source[index]->file);
		free(disc->source[index]);
	}
	karashi_chd_close(disc->chd);
	free(disc);
}

unsigned karashi_disc_tracks(const struct karashi_disc *disc) {
	return disc ? disc->tracks : 0;
}

const struct karashi_disc_track *karashi_disc_track(const struct karashi_disc *disc, unsigned number) {
	return disc && number && number <= disc->tracks ? &disc->track[number - 1] : NULL;
}

unsigned karashi_disc_find(const struct karashi_disc *disc, uint32_t sector) {
	unsigned number = disc ? disc->tracks : 0;

	while (number > 1 && sector < disc->track[number - 2].end) number--;
	return number;
}

uint32_t karashi_disc_end(const struct karashi_disc *disc) {
	return disc ? disc->end : 0;
}

static const uint8_t *source_frame(struct source *source, const struct part *part, uint32_t frame) {
	if (source->unit != part->unit || frame < source->held || frame >= source->held + source->count) {
		size_t size;
		if (fseeko(source->file, (off_t) (part->offset + (uint64_t) frame * part->unit), SEEK_SET)) return NULL;
		size = fread(source->data, 1, (size_t) AHEAD * part->unit, source->file);
		memset(source->data + size, 0, sizeof(source->data) - size);
		source->held = frame;
		source->count = (uint32_t) ((size + part->unit - 1) / part->unit);
		source->unit = part->unit;
		if (!source->count) return NULL;
	}
	return source->data + (size_t) (frame - source->held) * part->unit;
}

void karashi_disc_blank(uint32_t frames, uint8_t *data) {
	memset(data, 0, KARASHI_DISC_SECTOR);
	memset(data + 1, 0xff, 10);
	karashi_disc_time(frames, data + 12);
	data[15] = 1;
}

bool karashi_disc_read(struct karashi_disc *disc, uint32_t sector, uint8_t *data) {
	unsigned number = karashi_disc_find(disc, sector);
	const struct part *part;
	const uint8_t *frame;
	unsigned index;

	if (!number) {
		memset(data, 0, KARASHI_DISC_SECTOR);
		return false;
	}
	part = &disc->part[number - 1];
	if (disc->track[number - 1].data) karashi_disc_blank(sector + KARASHI_DISC_LEAD, data);
	else memset(data, 0, KARASHI_DISC_SECTOR);
	if (sector < part->first || sector - part->first >= part->stored) return false;
	frame = disc->chd ? karashi_chd_frame(disc->chd, part->base + sector - part->first)
	                  : source_frame(disc->source[part->source], part, part->base + sector - part->first);
	if (!frame) return false;
	if (disc->track[number - 1].data) {
		if (part->unit == KARASHI_DISC_SECTOR) {
			memcpy(data, frame, KARASHI_DISC_SECTOR);
			return true;
		}
		data[15] = part->unit == 2048 ? 1 : 2;
		memcpy(data + 16, frame, part->unit);
	} else if (part->swapped) {
		for (index = 0; index < KARASHI_DISC_SECTOR; index += 2) {
			data[index] = frame[index + 1];
			data[index + 1] = frame[index];
		}
	} else memcpy(data, frame, KARASHI_DISC_SECTOR);
	return true;
}

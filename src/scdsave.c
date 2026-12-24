#include "scdsave.h"

#include "m68k.h"

#include <string.h>

enum {
	SYMBOLS = 48,
	WORDS = 8,
	WORD_SYMBOLS = 6,
	WORD_LENGTH = 8,
	FOOTER = 0x40,
	FOOTER_FREE = 0x30,
	FOOTER_FILES = 0x28,
	DIRECTORY = 0x80,
	COPIES = 4,
	NAME = 11,
	ENTRY = 16,
	ENTRY_MODE = 11,
	ENTRY_START = 12,
	ENTRY_SIZE = 14,
	UNFORMATTED = 1,
	READY = 12
};

enum call {
	CALL_INIT,
	CALL_STAT,
	CALL_SEARCH,
	CALL_READ,
	CALL_WRITE,
	CALL_DELETE,
	CALL_FORMAT,
	CALL_LIST,
	CALL_VERIFY
};

static unsigned get16(const uint8_t *place) {
	return (unsigned) place[0] << 8 | place[1];
}

static void put16(uint8_t *place, unsigned value) {
	place[0] = (uint8_t) (value >> 8);
	place[1] = (uint8_t) value;
}

static unsigned multiply(unsigned a, unsigned b, unsigned field, unsigned top) {
	unsigned product = 0;

	for (; b; b >>= 1) {
		if (b & 1) product ^= a;
		a <<= 1;
		if (a & top) a ^= field;
	}
	return product;
}

static unsigned small(unsigned a, unsigned b) {
	return multiply(a, b, 0x43, 0x40);
}

static unsigned large(unsigned a, unsigned b) {
	return multiply(a, b, 0x11d, 0x100);
}

static unsigned checksum(const uint8_t *data) {
	unsigned sum = 0;
	unsigned index;
	unsigned bit;

	for (index = 0; index < KARASHI_SCDSAVE_PLAIN; index++) {
		sum ^= (unsigned) data[index] << 8;
		for (bit = 0; bit < 8; bit++) sum = (sum & 0x8000 ? sum << 1 ^ 0x1021 : sum << 1) & 0xffff;
	}
	return sum;
}

static unsigned symbol_place(unsigned word, unsigned index) {
	unsigned place = word + index * 9;

	return place < SYMBOLS ? place : 8 + (word - 3) * 9;
}

void karashi_scdsave_encode(const uint8_t *plain, uint8_t *block) {
	uint8_t packed[KARASHI_SCDSAVE_PLAIN + 4];
	uint8_t symbol[KARASHI_SCDSAVE_BLOCK] = {0};
	unsigned sum = checksum(plain);
	unsigned index;
	unsigned word;

	put16(packed, sum);
	memcpy(packed + 2, plain, KARASHI_SCDSAVE_PLAIN);
	put16(packed + 2 + KARASHI_SCDSAVE_PLAIN, sum ^ 0xffff);
	for (index = 0; index < SYMBOLS; index += 4) {
		const uint8_t *three = packed + index / 4 * 3;
		symbol[index] = three[0] >> 2;
		symbol[index + 1] = (uint8_t) ((three[0] << 4 | three[1] >> 4) & 63);
		symbol[index + 2] = (uint8_t) ((three[1] << 2 | three[2] >> 6) & 63);
		symbol[index + 3] = three[2] & 63;
	}
	for (word = 0; word < WORDS; word++) {
		unsigned first = 0;
		unsigned second = 0;
		for (index = 0; index < WORD_SYMBOLS; index++) {
			unsigned turn = symbol[symbol_place(word, index)] ^ first;
			first = second ^ small(turn, 3);
			second = small(turn, 2);
		}
		symbol[SYMBOLS + word] = (uint8_t) first;
		symbol[SYMBOLS + WORDS + word] = (uint8_t) second;
	}
	for (word = 0; word < WORDS; word++) {
		unsigned total = 0;
		for (index = 0; index < WORD_LENGTH; index++) {
			uint8_t *place = block + word + index * WORDS;
			unsigned value = (unsigned) symbol[word + index * WORDS] << 2;
			*place = (uint8_t) (value | (unsigned) __builtin_parity(value) << 1);
			total = large(total, 2) ^ *place;
		}
		total = large(total, 0xf4);
		for (index = 0; index < WORD_LENGTH; index++) {
			if (total << index & 0x80) block[word + index * WORDS] ^= 3;
		}
	}
}

bool karashi_scdsave_decode(const uint8_t *block, uint8_t *plain) {
	uint8_t packed[KARASHI_SCDSAVE_PLAIN + 4];
	unsigned index;

	for (index = 0; index < SYMBOLS; index += 4) {
		const uint8_t *four = block + index;
		uint8_t *three = packed + index / 4 * 3;
		three[0] = (uint8_t) ((four[0] & 0xfc) | four[1] >> 6);
		three[1] = (uint8_t) ((four[1] & 0x3c) << 2 | four[2] >> 4);
		three[2] = (uint8_t) ((four[2] & 0x0c) << 4 | four[3] >> 2);
	}
	memcpy(plain, packed + 2, KARASHI_SCDSAVE_PLAIN);
	return get16(packed) == checksum(plain);
}

static unsigned total(const struct karashi_scdsave *save) {
	return save->size / KARASHI_SCDSAVE_BLOCK - 2;
}

static unsigned directory_blocks(unsigned files) {
	return files / 2 + 1;
}

static unsigned file_count(const struct karashi_scdsave *save) {
	unsigned files = get16(save->data + save->size - FOOTER_FILES);

	return files < total(save) ? files : 0;
}

static void read_entry(const struct karashi_scdsave *save, unsigned number, uint8_t *entry) {
	uint8_t plain[KARASHI_SCDSAVE_PLAIN];

	karashi_scdsave_decode(save->data + save->size - DIRECTORY - number / 2 * KARASHI_SCDSAVE_BLOCK, plain);
	memcpy(entry, plain + (number & 1 ? 0 : ENTRY), ENTRY);
}

static void write_entry(const struct karashi_scdsave *save, unsigned number, const uint8_t *entry) {
	uint8_t *block = save->data + save->size - DIRECTORY - number / 2 * KARASHI_SCDSAVE_BLOCK;
	uint8_t plain[KARASHI_SCDSAVE_PLAIN];

	karashi_scdsave_decode(block, plain);
	if (!(number & 1)) memset(plain, 0, sizeof(plain));
	memcpy(plain + (number & 1 ? 0 : ENTRY), entry, ENTRY);
	karashi_scdsave_encode(plain, block);
}

static unsigned used_blocks(const struct karashi_scdsave *save, unsigned files) {
	uint8_t entry[ENTRY];

	if (!files) return 0;
	read_entry(save, files - 1, entry);
	return get16(entry + ENTRY_START) + get16(entry + ENTRY_SIZE) - 1;
}

static unsigned free_blocks(const struct karashi_scdsave *save, unsigned files) {
	unsigned taken = used_blocks(save, files) + directory_blocks(files);

	return taken < total(save) ? total(save) - taken : 0;
}

static void write_counts(const struct karashi_scdsave *save, unsigned files) {
	unsigned room = free_blocks(save, files);
	unsigned index;

	for (index = 0; index < COPIES; index++) {
		put16(save->data + save->size - FOOTER_FREE + index * 2, room);
		put16(save->data + save->size - FOOTER_FILES + index * 2, files);
	}
}

void karashi_scdsave_format(uint8_t *data, uint32_t size, bool used) {
	static const uint8_t footer[KARASHI_SCDSAVE_BLOCK] = {
		'_', '_', '_', '_', '_', '_', '_', '_', '_', '_', '_', 0, 0, 0, 0, 0x40,
		0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
		'S', 'E', 'G', 'A', '_', 'C', 'D', '_', 'R', 'O', 'M', 0, 1, 0, 0, 0,
		'R', 'A', 'M', '_', 'C', 'A', 'R', 'T', 'R', 'I', 'D', 'G', 'E', '_', '_', '_'
	};
	uint8_t *place = data + size - FOOTER;
	unsigned index;

	if (!used) memset(data, 0, size - FOOTER);
	memcpy(place, footer, sizeof(footer));
	for (index = 0; index < COPIES; index++) put16(place + FOOTER - FOOTER_FREE + index * 2, size / KARASHI_SCDSAVE_BLOCK - 3);
}

static bool formatted(const struct karashi_scdsave *save) {
	return memcmp(save->data + save->size - FOOTER + 0x20, "SEGA_CD_ROM", NAME) == 0;
}

static uint8_t peek(const struct karashi_scdsave *save, uint32_t address) {
	return save->cpu->bus.read(save->cpu->bus.context, address);
}

static void poke(const struct karashi_scdsave *save, uint32_t address, uint8_t value) {
	save->cpu->bus.write(save->cpu->bus.context, address, value);
}

static void take(const struct karashi_scdsave *save, uint32_t address, uint8_t *data, unsigned size) {
	while (size--) *data++ = peek(save, address++);
}

static void give(const struct karashi_scdsave *save, uint32_t address, const void *data, unsigned size) {
	const uint8_t *byte = data;

	while (size--) poke(save, address++, *byte++);
}

static bool matches(const uint8_t *pattern, const uint8_t *name) {
	unsigned index;

	for (index = 0; index < NAME; index++) {
		if (pattern[index] == '*') return true;
		if (pattern[index] != name[index]) return false;
	}
	return true;
}

static int find(const struct karashi_scdsave *save, const uint8_t *name, uint8_t *entry) {
	unsigned files = file_count(save);
	unsigned number;

	for (number = 0; number < files; number++) {
		read_entry(save, number, entry);
		if (memcmp(entry, name, NAME) == 0) return (int) number;
	}
	return -1;
}

static void delete_file(const struct karashi_scdsave *save, unsigned number, const uint8_t *entry) {
	unsigned files = file_count(save);
	unsigned start = get16(entry + ENTRY_START);
	unsigned size = get16(entry + ENTRY_SIZE);
	unsigned end = used_blocks(save, files) + 1;
	uint8_t moved[ENTRY];

	if (end > start + size && end <= total(save) + 1) {
		memmove(save->data + start * KARASHI_SCDSAVE_BLOCK, save->data + (start + size) * KARASHI_SCDSAVE_BLOCK,
		        (size_t) (end - start - size) * KARASHI_SCDSAVE_BLOCK);
	}
	for (; number + 1 < files; number++) {
		read_entry(save, number + 1, moved);
		put16(moved + ENTRY_START, get16(moved + ENTRY_START) - size);
		write_entry(save, number, moved);
	}
	write_counts(save, files - 1);
}

static bool copy_file(const struct karashi_scdsave *save, const uint8_t *entry, uint32_t address, bool compare) {
	unsigned start = get16(entry + ENTRY_START);
	unsigned size = get16(entry + ENTRY_SIZE);
	unsigned length = entry[ENTRY_MODE] ? KARASHI_SCDSAVE_PLAIN : KARASHI_SCDSAVE_BLOCK;
	unsigned index;
	unsigned place;

	if (start + size > total(save) + 1) return false;
	for (index = 0; index < size; index++) {
		const uint8_t *block = save->data + (start + index) * KARASHI_SCDSAVE_BLOCK;
		uint8_t plain[KARASHI_SCDSAVE_PLAIN];
		if (entry[ENTRY_MODE]) {
			if (!karashi_scdsave_decode(block, plain)) return false;
			block = plain;
		}
		if (!compare) give(save, address, block, length);
		else {
			for (place = 0; place < length; place++) {
				if (peek(save, address + place) != block[place]) return false;
			}
		}
		address += length;
	}
	return true;
}

static bool write_file(const struct karashi_scdsave *save, uint32_t address) {
	uint8_t entry[ENTRY];
	uint8_t old[ENTRY];
	unsigned files = file_count(save);
	unsigned size;
	unsigned index;
	int number;

	take(save, save->cpu->a[0], entry, NAME + 3);
	size = get16(entry + NAME + 1);
	number = find(save, entry, old);
	if (number >= 0 && (get16(old + ENTRY_SIZE) != size || old[ENTRY_MODE] != entry[ENTRY_MODE])) {
		if (free_blocks(save, files) + get16(old + ENTRY_SIZE) < size) return false;
		delete_file(save, (unsigned) number, old);
		files--;
		number = -1;
	}
	if (number < 0) {
		if (free_blocks(save, files) < size) return false;
		put16(entry + ENTRY_SIZE, size);
		put16(entry + ENTRY_START, used_blocks(save, files) + 1);
		write_entry(save, files, entry);
		write_counts(save, files + 1);
	} else memcpy(entry, old, sizeof(entry));
	for (index = 0; index < size; index++) {
		uint8_t *block = save->data + (get16(entry + ENTRY_START) + index) * KARASHI_SCDSAVE_BLOCK;
		uint8_t plain[KARASHI_SCDSAVE_PLAIN];
		if (entry[ENTRY_MODE]) {
			take(save, address, plain, sizeof(plain));
			karashi_scdsave_encode(plain, block);
			address += sizeof(plain);
		} else {
			take(save, address, block, KARASHI_SCDSAVE_BLOCK);
			address += KARASHI_SCDSAVE_BLOCK;
		}
	}
	return true;
}

static bool list_files(const struct karashi_scdsave *save) {
	struct karashi_m68k *cpu = save->cpu;
	unsigned skip = cpu->d[1] >> 16;
	unsigned room = cpu->d[1] & 0xffff;
	unsigned files = file_count(save);
	uint32_t address = cpu->a[1];
	uint8_t pattern[NAME];
	uint8_t entry[ENTRY];
	unsigned listed = 0;
	unsigned number;

	take(save, cpu->a[0], pattern, NAME);
	for (number = 0; number < files; number++) {
		read_entry(save, number, entry);
		if (!matches(pattern, entry)) continue;
		if (skip) {
			skip--;
			continue;
		}
		if (!room--) return false;
		give(save, address, entry, ENTRY);
		address += ENTRY;
		cpu->d[0] = ++listed;
	}
	if (!listed) cpu->d[0] = 0;
	return true;
}

static void give_name(const struct karashi_scdsave *save) {
	give(save, save->cpu->a[1], formatted(save) ? "SEGA_CD_ROM" : "UNFORMAT___", NAME + 1);
}

bool karashi_scdsave_call(const struct karashi_scdsave *save) {
	struct karashi_m68k *cpu = save->cpu;
	uint8_t name[NAME];
	uint8_t entry[ENTRY];
	int number = -1;
	bool stored;
	unsigned function = cpu->d[0] & 0xff;

	switch (function) {
		case CALL_INIT:
			cpu->d[0] = save->size >> 12;
			give_name(save);
			cpu->d[1] = (cpu->d[1] & 0xffff0000) | (formatted(save) ? READY : UNFORMATTED);
			return formatted(save);
		case CALL_STAT:
			give_name(save);
			cpu->d[0] = get16(save->data + save->size - FOOTER_FREE);
			cpu->d[1] = file_count(save);
			return true;
		case CALL_WRITE:
			stored = write_file(save, cpu->a[1]);
			cpu->d[0] = stored ? 0 : 2;
			return stored;
		case CALL_FORMAT: karashi_scdsave_format(save->data, save->size, true); return true;
		case CALL_LIST: return list_files(save);
		default: break;
	}
	take(save, cpu->a[0], name, NAME);
	if (formatted(save)) number = find(save, name, entry);
	if (number < 0) {
		cpu->d[0] = 0;
		return false;
	}
	switch (function) {
		case CALL_SEARCH:
			cpu->a[0] = save->place + get16(entry + ENTRY_START) * KARASHI_SCDSAVE_BLOCK * 2;
			break;
		case CALL_READ:
			if (copy_file(save, entry, cpu->a[1], false)) break;
			cpu->d[0] = 1;
			return false;
		case CALL_DELETE: delete_file(save, (unsigned) number, entry); return true;
		case CALL_VERIFY:
			cpu->d[0] = 0xffff;
			return copy_file(save, entry, cpu->a[1], true);
		default: break;
	}
	cpu->d[0] = get16(entry + ENTRY_SIZE);
	cpu->d[1] = (cpu->d[1] & 0xffffff00) | entry[ENTRY_MODE];
	return true;
}

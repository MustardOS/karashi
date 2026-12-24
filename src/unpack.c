#include "unpack.h"

#include <string.h>

struct bits {
	const uint8_t *data;
	size_t size;
	size_t position;
	uint64_t hold;
	unsigned count;
	bool failed;
};

static uint32_t low_bits(struct bits *in, unsigned count) {
	uint32_t value;

	while (in->count < count) {
		if (in->position >= in->size) {
			in->failed = true;
			return 0;
		}
		in->hold |= (uint64_t) in->data[in->position++] << in->count;
		in->count += 8;
	}
	value = (uint32_t) (in->hold & ((1u << count) - 1));
	in->hold >>= count;
	in->count -= count;
	return value;
}

struct prefix {
	uint16_t count[16];
	uint16_t symbol[288];
};

static bool build_prefix(struct prefix *code, const uint8_t *lengths, unsigned symbols) {
	uint16_t offset[16];
	unsigned index;
	int left = 1;

	memset(code->count, 0, sizeof(code->count));
	for (index = 0; index < symbols; index++) code->count[lengths[index]]++;
	code->count[0] = 0;
	offset[1] = 0;
	for (index = 1; index < 16; index++) {
		left = left * 2 - code->count[index];
		if (left < 0) return false;
		if (index < 15) offset[index + 1] = (uint16_t) (offset[index] + code->count[index]);
	}
	for (index = 0; index < symbols; index++) {
		if (lengths[index]) code->symbol[offset[lengths[index]]++] = (uint16_t) index;
	}
	return true;
}

static unsigned read_symbol(struct bits *in, const struct prefix *code) {
	int value = 0;
	int first = 0;
	int index = 0;
	unsigned length;

	for (length = 1; length < 16; length++) {
		int count = code->count[length];
		value |= (int) low_bits(in, 1);
		if (in->failed) return 0;
		if (value - count < first) return code->symbol[index + value - first];
		index += count;
		first = (first + count) << 1;
		value <<= 1;
	}
	in->failed = true;
	return 0;
}

static bool read_tables(struct bits *in, struct prefix *literals, struct prefix *distances) {
	static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
	uint8_t lengths[320] = {0};
	unsigned literal_count = low_bits(in, 5) + 257;
	unsigned distance_count = low_bits(in, 5) + 1;
	unsigned length_count = low_bits(in, 4) + 4;
	unsigned index;

	for (index = 0; index < length_count; index++) lengths[order[index]] = (uint8_t) low_bits(in, 3);
	if (in->failed || !build_prefix(literals, lengths, 19)) return false;
	memset(lengths, 0, sizeof(lengths));
	for (index = 0; index < literal_count + distance_count;) {
		unsigned symbol = read_symbol(in, literals);
		unsigned repeat = 1;
		uint8_t value = (uint8_t) symbol;
		if (symbol == 16) {
			if (!index) return false;
			value = lengths[index - 1];
			repeat = low_bits(in, 2) + 3;
		} else if (symbol > 16) {
			value = 0;
			repeat = symbol == 17 ? low_bits(in, 3) + 3 : low_bits(in, 7) + 11;
		}
		if (in->failed || index + repeat > literal_count + distance_count) return false;
		while (repeat--) lengths[index++] = value;
	}
	return literal_count <= 288 && build_prefix(literals, lengths, literal_count)
	       && build_prefix(distances, lengths + literal_count, distance_count);
}

bool karashi_unpack_deflate(const uint8_t *source, size_t size, uint8_t *target, size_t length) {
	static const uint16_t length_base[29] = {
		3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
	};
	static const uint8_t length_extra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
	struct bits in = {source, size, 0, 0, 0, false};
	size_t position = 0;
	bool last = false;

	while (!last) {
		struct prefix literals;
		struct prefix distances;
		unsigned kind;

		last = low_bits(&in, 1);
		kind = low_bits(&in, 2);
		if (in.failed || kind == 3) return false;
		if (!kind) {
			unsigned count;
			low_bits(&in, in.count & 7);
			count = low_bits(&in, 16);
			if ((low_bits(&in, 16) ^ 0xffff) != count || count > length - position) return false;
			while (count--) target[position++] = (uint8_t) low_bits(&in, 8);
			if (in.failed) return false;
			continue;
		}
		if (kind == 1) {
			uint8_t lengths[288];
			memset(lengths, 8, 144);
			memset(lengths + 144, 9, 112);
			memset(lengths + 256, 7, 24);
			memset(lengths + 280, 8, 8);
			build_prefix(&literals, lengths, 288);
			memset(lengths, 5, 30);
			build_prefix(&distances, lengths, 30);
		} else if (!read_tables(&in, &literals, &distances)) return false;
		for (;;) {
			unsigned symbol = read_symbol(&in, &literals);
			unsigned count;
			unsigned code;
			uint32_t distance;

			if (in.failed) return false;
			if (symbol < 256) {
				if (position >= length) return false;
				target[position++] = (uint8_t) symbol;
				continue;
			}
			if (symbol == 256) break;
			if (symbol > 285) return false;
			count = length_base[symbol - 257] + low_bits(&in, length_extra[symbol - 257]);
			code = read_symbol(&in, &distances);
			if (in.failed || code > 29) return false;
			if (code < 4) distance = code + 1;
			else distance = ((2 + (code & 1)) << (code / 2 - 1)) + 1 + low_bits(&in, code / 2 - 1);
			if (in.failed || distance > position || count > length - position) return false;
			for (; count; count--, position++) target[position] = target[position - distance];
		}
	}
	return position == length;
}

enum {
	LZMA_POSITION_STATES = 4,
	LZMA_STATES = 12,
	LZMA_LITERALS = 0x300 << 3,
	LZMA_HALF = 1024
};

struct lengths {
	uint16_t choice;
	uint16_t second;
	uint16_t low[LZMA_POSITION_STATES][8];
	uint16_t middle[LZMA_POSITION_STATES][8];
	uint16_t high[256];
};

struct lzma {
	const uint8_t *data;
	size_t size;
	size_t position;
	uint32_t range;
	uint32_t code;
	uint16_t match[LZMA_STATES][LZMA_POSITION_STATES];
	uint16_t repeat[LZMA_STATES];
	uint16_t repeat_first[LZMA_STATES];
	uint16_t repeat_second[LZMA_STATES];
	uint16_t repeat_third[LZMA_STATES];
	uint16_t repeat_long[LZMA_STATES][LZMA_POSITION_STATES];
	uint16_t slot[4][64];
	uint16_t special[128];
	uint16_t align[16];
	struct lengths match_length;
	struct lengths repeat_length;
	uint16_t literal[LZMA_LITERALS];
};

static void refill(struct lzma *in) {
	if (in->range < 1u << 24) {
		in->range <<= 8;
		in->code = in->code << 8 | (in->position < in->size ? in->data[in->position] : 0);
		in->position++;
	}
}

static unsigned coded_bit(struct lzma *in, uint16_t *chance) {
	uint32_t bound = (in->range >> 11) * *chance;
	unsigned bit = in->code >= bound;

	if (bit) {
		in->range -= bound;
		in->code -= bound;
		*chance = (uint16_t) (*chance - (*chance >> 5));
	} else {
		in->range = bound;
		*chance = (uint16_t) (*chance + ((2048 - *chance) >> 5));
	}
	refill(in);
	return bit;
}

static unsigned coded_tree(struct lzma *in, uint16_t *chances, unsigned width) {
	unsigned value = 1;
	unsigned index;

	for (index = 0; index < width; index++) value = value << 1 | coded_bit(in, chances + value);
	return value - (1u << width);
}

static unsigned coded_reverse(struct lzma *in, uint16_t *chances, unsigned width) {
	unsigned node = 1;
	unsigned value = 0;
	unsigned index;

	for (index = 0; index < width; index++) {
		unsigned bit = coded_bit(in, chances + node);
		node = node << 1 | bit;
		value |= bit << index;
	}
	return value;
}

static unsigned coded_length(struct lzma *in, struct lengths *model, unsigned place) {
	if (!coded_bit(in, &model->choice)) return 2 + coded_tree(in, model->low[place], 3);
	if (!coded_bit(in, &model->second)) return 10 + coded_tree(in, model->middle[place], 3);
	return 18 + coded_tree(in, model->high, 8);
}

static uint32_t coded_distance(struct lzma *in, unsigned length) {
	unsigned slot = coded_tree(in, in->slot[length < 6 ? length - 2 : 3], 6);
	unsigned width = (slot >> 1) - 1;
	uint32_t distance;

	if (slot < 4) return slot;
	distance = (2 | (slot & 1)) << width;
	if (slot < 14) return distance + coded_reverse(in, in->special + distance - slot, width);
	for (width -= 4; width; width--) {
		in->range >>= 1;
		if (in->code >= in->range) {
			in->code -= in->range;
			distance += 1u << (width + 3);
		}
		refill(in);
	}
	return distance + coded_reverse(in, in->align, 4);
}

static void coded_literal(struct lzma *in, uint8_t *target, size_t position, unsigned state, uint32_t distance) {
	uint16_t *chances = in->literal + 0x300 * (position ? target[position - 1] >> 5 : 0);
	unsigned symbol = 1;

	if (state >= 7) {
		unsigned match = target[position - distance - 1];
		while (symbol < 0x100) {
			unsigned expected = match >> 7 & 1;
			unsigned bit = coded_bit(in, chances + ((1 + expected) << 8) + symbol);
			match <<= 1;
			symbol = symbol << 1 | bit;
			if (bit != expected) break;
		}
	}
	while (symbol < 0x100) symbol = symbol << 1 | coded_bit(in, chances + symbol);
	target[position] = (uint8_t) symbol;
}

bool karashi_unpack_lzma(const uint8_t *source, size_t size, uint8_t *target, size_t length) {
	static const uint8_t after_literal[LZMA_STATES] = {0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 4, 5};
	struct lzma in;
	uint32_t recent[4] = {0, 0, 0, 0};
	uint16_t *chance;
	unsigned state = 0;
	size_t position = 0;

	if (size < 5 || source[0]) return false;
	in.data = source;
	in.size = size;
	in.position = 5;
	in.range = UINT32_MAX;
	in.code = (uint32_t) source[1] << 24 | (uint32_t) source[2] << 16 | (uint32_t) source[3] << 8 | source[4];
	for (chance = &in.match[0][0]; chance < in.literal + LZMA_LITERALS; chance++) *chance = LZMA_HALF;
	while (position < length) {
		unsigned place = position & (LZMA_POSITION_STATES - 1);
		unsigned count;

		if (in.position > size + 5) return false;
		if (!coded_bit(&in, &in.match[state][place])) {
			if (state >= 7 && recent[0] >= position) return false;
			coded_literal(&in, target, position++, state, recent[0]);
			state = after_literal[state];
			continue;
		}
		if (!coded_bit(&in, &in.repeat[state])) {
			recent[3] = recent[2];
			recent[2] = recent[1];
			recent[1] = recent[0];
			count = coded_length(&in, &in.match_length, place);
			recent[0] = coded_distance(&in, count);
			state = state < 7 ? 7 : 10;
		} else {
			if (!coded_bit(&in, &in.repeat_first[state])) {
				if (!coded_bit(&in, &in.repeat_long[state][place])) {
					if (recent[0] >= position) return false;
					target[position] = target[position - recent[0] - 1];
					position++;
					state = state < 7 ? 9 : 11;
					continue;
				}
			} else {
				unsigned which = !coded_bit(&in, &in.repeat_second[state]) ? 1 : 2 + coded_bit(&in, &in.repeat_third[state]);
				uint32_t distance = recent[which];
				for (; which; which--) recent[which] = recent[which - 1];
				recent[0] = distance;
			}
			count = coded_length(&in, &in.repeat_length, place);
			state = state < 7 ? 8 : 11;
		}
		if (recent[0] >= position || count > length - position) return false;
		for (; count; count--, position++) target[position] = target[position - recent[0] - 1];
	}
	return true;
}

static uint32_t high_bits(struct bits *in, unsigned count) {
	uint32_t value;

	while (in->count < count) {
		if (in->position >= in->size) {
			in->failed = true;
			return 0;
		}
		in->hold = in->hold << 8 | in->data[in->position++];
		in->count += 8;
	}
	value = count ? (uint32_t) (in->hold >> (in->count - count)) & (UINT32_MAX >> (32 - count)) : 0;
	in->count -= count;
	return value;
}

static int32_t signed_bits(struct bits *in, unsigned count) {
	uint32_t value = high_bits(in, count);

	return count && count < 32 && value >> (count - 1) ? (int32_t) (value | ~0u << count) : (int32_t) value;
}

static unsigned zero_run(struct bits *in) {
	unsigned count = 0;

	while (!high_bits(in, 1)) {
		if (in->failed || ++count > 1u << 20) {
			in->failed = true;
			return 0;
		}
	}
	return count;
}

static void read_residual(struct bits *in, int32_t *samples, unsigned block, unsigned order) {
	unsigned method = high_bits(in, 2);
	unsigned width = method ? 5 : 4;
	unsigned partitions = high_bits(in, 4);
	unsigned size = block >> partitions;
	unsigned position = order;
	unsigned index;

	if (method > 1 || size < order || (block & ((1u << partitions) - 1))) in->failed = true;
	for (index = 0; index < 1u << partitions && !in->failed; index++) {
		unsigned parameter = high_bits(in, width);
		unsigned end = size * (index + 1);
		if (parameter == (1u << width) - 1) {
			unsigned plain = high_bits(in, 5);
			for (; position < end; position++) samples[position] = signed_bits(in, plain);
			continue;
		}
		for (; position < end && !in->failed; position++) {
			uint32_t value = zero_run(in) << parameter;
			value |= high_bits(in, parameter);
			samples[position] = (int32_t) (value >> 1) ^ -(int32_t) (value & 1);
		}
	}
}

static void predict(int32_t *samples, unsigned block, const int32_t *weights, unsigned order, unsigned shift) {
	unsigned position;

	for (position = order; position < block; position++) {
		int64_t sum = 0;
		unsigned index;
		for (index = 0; index < order; index++) sum += (int64_t) weights[index] * samples[position - 1 - index];
		samples[position] += (int32_t) (sum >> shift);
	}
}

static void read_channel(struct bits *in, int32_t *samples, unsigned block, unsigned depth) {
	static const int32_t fixed[5][4] = {{0}, {1}, {2, -1}, {3, -3, 1}, {4, -6, 4, -1}};
	unsigned kind;
	unsigned wasted = 0;
	unsigned order;
	unsigned index;

	high_bits(in, 1);
	kind = high_bits(in, 6);
	if (high_bits(in, 1)) wasted = zero_run(in) + 1;
	if (wasted >= depth) {
		in->failed = true;
		return;
	}
	depth -= wasted;
	if (kind == 0) {
		int32_t value = signed_bits(in, depth);
		for (index = 0; index < block; index++) samples[index] = value;
	} else if (kind == 1) {
		for (index = 0; index < block; index++) samples[index] = signed_bits(in, depth);
	} else if ((kind >= 8 && kind <= 12) || kind >= 32) {
		int32_t weights[32];
		unsigned shift = 0;
		order = kind >= 32 ? kind - 31 : kind - 8;
		if (order > block) {
			in->failed = true;
			return;
		}
		for (index = 0; index < order; index++) samples[index] = signed_bits(in, depth);
		if (kind >= 32) {
			unsigned precision = high_bits(in, 4) + 1;
			shift = high_bits(in, 5);
			for (index = 0; index < order; index++) weights[index] = signed_bits(in, precision);
		} else memcpy(weights, fixed[order], sizeof(fixed[order]));
		read_residual(in, samples, block, order);
		if (!in->failed) predict(samples, block, weights, order, shift);
	} else in->failed = true;
	if (wasted) for (index = 0; index < block; index++) samples[index] = (int32_t) ((uint32_t) samples[index] << wasted);
}

bool karashi_unpack_flac(const uint8_t *source, size_t size, int16_t *target, size_t frames) {
	enum { BLOCK_LIMIT = 8192 };
	struct bits in = {source, size, 0, 0, 0, false};
	int32_t samples[2][BLOCK_LIMIT];
	size_t done = 0;

	while (done < frames) {
		unsigned code;
		unsigned rate;
		unsigned layout;
		unsigned block;
		unsigned lead;
		unsigned index;

		if (high_bits(&in, 14) != 0x3ffe) return false;
		high_bits(&in, 2);
		code = high_bits(&in, 4);
		rate = high_bits(&in, 4);
		layout = high_bits(&in, 4);
		high_bits(&in, 4);
		lead = high_bits(&in, 8);
		for (index = 7; index && lead >> index & 1; index--) {
			if (index < 7) high_bits(&in, 8);
		}
		if (code == 1) block = 192;
		else if (code >= 2 && code <= 5) block = 576u << (code - 2);
		else if (code == 6) block = high_bits(&in, 8) + 1;
		else if (code == 7) block = high_bits(&in, 16) + 1;
		else block = 256u << (code - 8);
		if (rate == 12) high_bits(&in, 8);
		else if (rate == 13 || rate == 14) high_bits(&in, 16);
		high_bits(&in, 8);
		if (in.failed || !code || block > BLOCK_LIMIT || (layout != 1 && (layout < 8 || layout > 10))) return false;
		read_channel(&in, samples[0], block, 16 + (layout == 9));
		read_channel(&in, samples[1], block, 16 + (layout == 8 || layout == 10));
		if (in.failed) return false;
		in.count -= in.count & 7;
		high_bits(&in, 16);
		for (index = 0; index < block && done < frames; index++, done++) {
			int32_t left = samples[0][index];
			int32_t right = samples[1][index];
			if (layout == 8) right = left - right;
			else if (layout == 9) left += right;
			else if (layout == 10) {
				int32_t middle = (int32_t) ((uint32_t) left << 1) | (right & 1);
				left = (middle + right) >> 1;
				right = (middle - right) >> 1;
			}
			target[done * 2] = (int16_t) left;
			target[done * 2 + 1] = (int16_t) right;
		}
	}
	return !in.failed;
}

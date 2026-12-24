#include "scd.h"

#include <string.h>

#include "disc.h"
#include "disc_test.h"
#include "md.h"

static const uint8_t main_program[] = {
	0x46, 0xfc, 0x20, 0x00,
	0x4a, 0x39, 0x00, 0xa1, 0x20, 0x0f,
	0x67, 0xf8,
	0x23, 0xf9, 0x00, 0xa1, 0x20, 0x20, 0x00, 0xff, 0x10, 0x00,
	0x60, 0xfe
};

static const uint8_t sub_program[] = {
	'M', 'A', 'I', 'N', ' ', ' ', ' ', ' ', ' ', ' ', ' ', 0,
	0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x0a, 0x00, 0x0c, 0x00, 0x0a, 0x00, 0x0a, 0x00, 0x00,
	0x4e, 0x75,
	0x13, 0xfc, 0x00, 0x03, 0x00, 0xff, 0x80, 0x04,
	0x41, 0xfa, 0x00, 0x5a,
	0x30, 0x3c, 0x00, 0x20, 0x4e, 0xb9, 0x00, 0x00, 0x5f, 0x22,
	0x30, 0x3c, 0x00, 0x8a, 0x4e, 0xb9, 0x00, 0x00, 0x5f, 0x22, 0x65, 0xf4,
	0x30, 0x3c, 0x00, 0x8b, 0x4e, 0xb9, 0x00, 0x00, 0x5f, 0x22, 0x65, 0xf4,
	0x41, 0xf9, 0x00, 0x01, 0x00, 0x00, 0x43, 0xf9, 0x00, 0x00, 0xf0, 0x00,
	0x30, 0x3c, 0x00, 0x8c, 0x4e, 0xb9, 0x00, 0x00, 0x5f, 0x22, 0x65, 0xe8,
	0x30, 0x3c, 0x00, 0x8d, 0x4e, 0xb9, 0x00, 0x00, 0x5f, 0x22,
	0x23, 0xf9, 0x00, 0x01, 0x00, 0x00, 0x00, 0xff, 0x80, 0x20,
	0x13, 0xfc, 0x00, 0x01, 0x00, 0xff, 0x80, 0x0f,
	0x60, 0xfe,
	0x00, 0x00, 0x01, 0x2c, 0x00, 0x00, 0x00, 0x01
};

static void put32(uint8_t *data, uint32_t value) {
	data[0] = (uint8_t) (value >> 24);
	data[1] = (uint8_t) (value >> 16);
	data[2] = (uint8_t) (value >> 8);
	data[3] = (uint8_t) value;
}

static size_t save_state(const struct karashi_md *machine, uint8_t *state, size_t capacity) {
	struct karashi_state_writer writer;
	size_t size;

	assert(karashi_state_writer_begin(&writer, state, capacity, 7, 1));
	assert(karashi_md_save(machine, &writer));
	assert(karashi_state_writer_finish(&writer, &size));
	return size;
}

int main(void) {
	enum { STATE = 2 * 1024 * 1024 };
	static struct karashi_md machine;
	static uint8_t start[0x1800];
	static uint8_t work[0x10000];
	static uint8_t program[0x20000];
	struct karashi_state_reader reader;
	struct karashi_disc *disc;
	uint8_t *state = malloc(STATE);
	size_t size;
	unsigned frame;

	assert(state);
	memset(start, ' ', 0x200);
	memcpy(start, "SEGADISCSYSTEM  ", 16);
	put32(start + 0x30, 0x800);
	put32(start + 0x34, 0x800);
	put32(start + 0x38, 0);
	put32(start + 0x3c, 0);
	put32(start + 0x40, 0x1000);
	put32(start + 0x44, 0x800);
	put32(start + 0x48, 0);
	put32(start + 0x4c, 0);
	memcpy(start + 0x100, "SEGA MEGA DRIVE ", 16);
	start[0x1f0] = 'U';
	memcpy(start + 0x200, main_program, sizeof(main_program));
	memcpy(start + 0x1000, sub_program, sizeof(sub_program));
	make_test_disc(start, sizeof(start));
	disc = karashi_disc_open(test_path("disc.cue"));
	assert(disc);

	karashi_md_init(&machine, NULL, 0);
	karashi_md_attach_scd(&machine, NULL, disc);
	karashi_md_reset(&machine);
	for (frame = 0; machine.scd.cdd.status != KARASHI_CDD_SEEKING || !machine.scd.program[0x6000]; frame++) {
		assert(frame < 400);
		karashi_md_run_frame(&machine);
	}
	size = save_state(&machine, state, STATE);
	for (frame = 0; machine.work_ram[0x1000] != 0xc0; frame++) {
		assert(frame < 200);
		karashi_md_run_frame(&machine);
	}
	assert(machine.work_ram[0x1001] == 0 && machine.work_ram[0x1002] == 1 && machine.work_ram[0x1003] == 44);
	assert(machine.scd.program[0x10000 + 2047] == 44 && machine.scd.program[0x10000 + 2045] == 0xff);
	assert(machine.scd.program[0xf000] == 0 && machine.scd.program[0xf001] == 6 && machine.scd.program[0xf002] == 0);
	memcpy(work, machine.work_ram, sizeof(work));
	memcpy(program, machine.scd.program, sizeof(program));

	assert(karashi_state_reader_begin(&reader, state, size));
	assert(karashi_md_load(&machine, &reader));
	assert(karashi_state_reader_finished(&reader));
	karashi_md_rebind(&machine);
	assert(machine.work_ram[0x1000] != 0xc0);
	while (frame--) karashi_md_run_frame(&machine);
	assert(!memcmp(work, machine.work_ram, sizeof(work)));
	assert(!memcmp(program, machine.scd.program, sizeof(program)));

	karashi_disc_close(disc);
	remove_test_disc();
	free(state);
	puts("Mega-CD built-in start-up, disc start, sector transfer, processor mailbox and state: pass");
	return 0;
}

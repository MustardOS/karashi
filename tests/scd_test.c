#include "scd.h"

#include <string.h>

#include "disc.h"
#include "disc_test.h"
#include "md.h"
#include "scdmain.h"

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

static void test_shared_memory(struct karashi_scd *scd) {
	const struct karashi_m68k_bus *bus = &scd->cpu.bus;

	bus->write16(bus->context, 0xff8002, 0x0004);
	bus->write16(bus->context, 0xc0010, 0x1234);
	assert(bus->read16(bus->context, 0xc0010) == 0x1234);
	bus->write(bus->context, 0xc0011, 0x56);
	assert(bus->read16(bus->context, 0xc0010) == 0x1256);
	bus->write16(bus->context, 0xff8002, 0x0005);
	assert(bus->read16(bus->context, 0xc0010) == 0);
	bus->write16(bus->context, 0xff8002, 0x0000);
	karashi_scd_write(scd, 0xa12002, 0x0002, 0x00ff);
	bus->write16(bus->context, 0x80020, 0x789a);
	assert(bus->read16(bus->context, 0x80020) == 0x789a);
	assert(scd->word[0x20] == 0x78 && scd->word[0x21] == 0x9a);
}

static uint64_t flag_time(struct karashi_md *machine, unsigned wait) {
	static const uint8_t raise[] = {0x13, 0xfc, 0x00, 0x01, 0x00, 0xff, 0x80, 0x0f, 0x60, 0xfe};
	struct karashi_scd *scd = &machine->scd;
	unsigned index;

	karashi_md_reset(machine);
	put32(scd->program, 0x5000);
	put32(scd->program + 4, 0x1000);
	for (index = 0; index < wait; index++) memcpy(scd->program + 0x1000 + index * 2, "\x4e\x71", 2);
	memcpy(scd->program + 0x1000 + wait * 2, raise, sizeof(raise));
	karashi_scd_write(scd, 0xa12000, 0x0001, 0x00ff);
	return karashi_scd_await(scd, scd->main_time + 100000);
}

static void test_flag_time(struct karashi_md *machine) {
	uint64_t last = flag_time(machine, 0);
	unsigned wait;

	for (wait = 1; wait < 48; wait++) {
		uint64_t next = flag_time(machine, wait);
		assert(next > last && next < last + 64);
		last = next;
	}
}

static void call_library(struct karashi_md *machine, unsigned address) {
	machine->cpu.instruction_pc = address;
	assert(karashi_scdmain_service(machine, (uint16_t) (0xfe00 | (address - 0x280) / 4)));
}

static void test_library(struct karashi_md *machine) {
	static const uint16_t places[4] = {0xfde0, 0xfde8, 0xfdec, 0xfde4};
	unsigned index;

	for (index = 0; index < 4; index++) {
		machine->cpu.d[0] = 0x10 + index;
		machine->cpu.d[1] = 0x20 + index;
		call_library(machine, 0x350 + index * 4);
		assert(machine->work_ram[places[index] + 1] == 0x10 + index);
		assert(machine->work_ram[places[index] + 3] == 0x20 + index);
	}
	machine->cpu.bus.write(machine->cpu.bus.context, 0xa1200e, 0x30);
	call_library(machine, 0x344);
	assert((machine->cpu.bus.read(machine->cpu.bus.context, 0xa1200e) & 0x31) == 0x31);
}

static void test_repeated_pause(struct karashi_md *machine) {
	unsigned frame;

	machine->scd.bios.phase = 1;
	for (frame = 0; machine->scd.bios.phase != 5; frame++) {
		assert(frame < 60);
		machine->scd.bios.order = 8;
		machine->scd.bios.ordered = true;
		karashi_md_run_frame(machine);
	}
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
	test_shared_memory(&machine.scd);
	test_flag_time(&machine);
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

	test_repeated_pause(&machine);
	test_library(&machine);

	karashi_disc_close(disc);
	remove_test_disc();
	free(state);
	puts("Mega-CD built-in start-up, disc start, sector transfer, shared memory, flag timing, main library, repeated pause, processor mailbox and state: pass");
	return 0;
}

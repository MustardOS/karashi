#include "disc.h"

#include <string.h>

#include "cdd.h"
#include "disc_test.h"
#include "tray.h"

static void order(struct karashi_cdd *cdd, const uint8_t *command) {
	memcpy(cdd->command, command, KARASHI_CDD_REPLY);
	cdd->ordered = true;
}

static unsigned wait_for(struct karashi_cdd *cdd, enum karashi_cdd_status status) {
	static const uint8_t nothing[KARASHI_CDD_REPLY] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 15};
	unsigned ticks;

	for (ticks = 0; cdd->status != status; ticks++) {
		assert(ticks < 400);
		karashi_cdd_answer(cdd);
		karashi_cdd_tick(cdd);
		order(cdd, nothing);
	}
	return ticks;
}

static void test_drive(struct karashi_disc *disc) {
	static const uint8_t play[KARASHI_CDD_REPLY] = {3, 0, 0, 0, 1, 1, 0, 0, 0, 0};
	static const uint8_t back[KARASHI_CDD_REPLY] = {0xa, 0, 0, 0xf, 0, 0, 0, 5, 0, 0};
	static const uint8_t stop[KARASHI_CDD_REPLY] = {1, 0, 0, 0, 0, 0, 0, 0, 0, 14};
	static const uint8_t length[KARASHI_CDD_REPLY] = {2, 0, 0, 3, 0, 0, 0, 0, 0, 10};
	static struct karashi_cdd cdd;
	int32_t reached;

	karashi_cdd_insert(&cdd, disc);
	karashi_cdd_reset(&cdd);
	assert(cdd.status == KARASHI_CDD_STOPPED);
	wait_for(&cdd, KARASHI_CDD_READING);
	order(&cdd, play);
	karashi_cdd_answer(&cdd);
	karashi_cdd_tick(&cdd);
	assert(cdd.status == KARASHI_CDD_SEEKING);
	karashi_cdd_answer(&cdd);
	assert(cdd.reply[0] == KARASHI_CDD_SEEKING);
	while (cdd.delay > 2) karashi_cdd_tick(&cdd);
	karashi_cdd_answer(&cdd);
	assert(cdd.status == KARASHI_CDD_SEEKING && cdd.reply[0] == KARASHI_CDD_PLAYING);
	wait_for(&cdd, KARASHI_CDD_PLAYING);
	reached = cdd.sector;
	assert(reached >= 670 && reached < 680 && !karashi_cdd_on_data(&cdd));
	order(&cdd, back);
	karashi_cdd_answer(&cdd);
	karashi_cdd_tick(&cdd);
	wait_for(&cdd, KARASHI_CDD_PAUSED);
	assert(cdd.sector < reached - 20 && cdd.sector > reached - 80);
	order(&cdd, stop);
	karashi_cdd_answer(&cdd);
	karashi_cdd_tick(&cdd);
	assert(cdd.status == KARASHI_CDD_STOPPED);
	order(&cdd, length);
	karashi_cdd_answer(&cdd);
	karashi_cdd_tick(&cdd);
	wait_for(&cdd, KARASHI_CDD_READING);
	karashi_cdd_eject(&cdd);
	order(&cdd, play);
	karashi_cdd_answer(&cdd);
	assert(cdd.status == KARASHI_CDD_OPEN && cdd.reply[0] == KARASHI_CDD_OPEN);
	karashi_cdd_insert(&cdd, disc);
	wait_for(&cdd, KARASHI_CDD_READING);
	karashi_cdd_insert(&cdd, NULL);
	assert(cdd.status == KARASHI_CDD_EMPTY);
}

static void test_tray(void) {
	char label[32];
	FILE *file = fopen(test_path("games.m3u"), "wb");

	assert(file);
	fputs("\xef\xbb\xbf# discs\r\n\r\n  Game (Disc 1).chd  \r\n/other/Game (Disc 2).cue\n", file);
	assert(!fclose(file));
	assert(karashi_tray_load(test_path("games.m3u")) && karashi_tray_count() == 2);
	assert(!strcmp(karashi_tray_path(0), test_path("Game (Disc 1).chd")));
	assert(!strcmp(karashi_tray_path(1), "/other/Game (Disc 2).cue") && !karashi_tray_path(2));
	assert(karashi_tray_label(1, label, sizeof(label)) && !strcmp(label, "Game (Disc 2)"));
	assert(karashi_tray_label(1, label, 5) && !strcmp(label, "Game"));
	assert(karashi_tray_add() && karashi_tray_count() == 3 && !karashi_tray_path(2));
	assert(karashi_tray_replace(2, "/third.iso") && !strcmp(karashi_tray_path(2), "/third.iso"));
	assert(karashi_tray_replace(0, NULL) && karashi_tray_count() == 2 && !strcmp(karashi_tray_path(1), "/third.iso"));
	assert(karashi_tray_load(test_path("disc.cue")) && karashi_tray_count() == 1);
	karashi_tray_clear();
	assert(!karashi_tray_count() && !karashi_tray_load(test_path("missing.m3u")));
	unlink(test_path("games.m3u"));
}

int main(void) {
	static uint8_t data[KARASHI_DISC_SECTOR];
	const struct karashi_disc_track *track;
	struct karashi_disc *disc;

	make_test_disc((const uint8_t *) "SEGADISCSYSTEM", 14);
	assert(!karashi_disc_open(test_path("missing.cue")));
	disc = karashi_disc_open(test_path("disc.cue"));
	assert(disc && karashi_disc_tracks(disc) == 2);
	track = karashi_disc_track(disc, 1);
	assert(track && track->data && track->start == 0);
	track = karashi_disc_track(disc, 2);
	assert(track && !track->data && track->start == TEST_SECTORS + 150);
	assert(karashi_disc_end(disc) == TEST_SECTORS + 150 + TEST_AUDIO);
	assert(karashi_disc_find(disc, 20) == 1 && karashi_disc_find(disc, 700) == 2);
	assert(karashi_disc_read(disc, 0, data) && !memcmp(data + 16, "SEGADISCSYSTEM", 14));
	assert(data[0] == 0 && data[1] == 0xff && data[12] == 0 && data[13] == 2 && data[14] == 0 && data[15] == 1);
	assert(karashi_disc_read(disc, 300, data));
	assert(data[13] == 6 && data[16] == 0xc0 && data[18] == 1 && data[19] == 44);
	assert(karashi_disc_read(disc, 560, data) && data[1] == 0x20 && data[3] == 0xe0);
	test_drive(disc);
	karashi_disc_close(disc);
	disc = karashi_disc_open(test_path("data.iso"));
	assert(disc && karashi_disc_tracks(disc) == 1);
	karashi_disc_close(disc);
	test_tray();
	remove_test_disc();
	puts("Disc images, playlists, table of contents and drive play, jump, stop, swap and spin-up: pass");
	return 0;
}

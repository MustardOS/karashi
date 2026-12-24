#include "tray.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
	DISC_LIMIT = 16,
	PATH_LIMIT = 4096
};

static char *disc_path[DISC_LIMIT];
static unsigned disc_count;

static char *copy_text(const char *text) {
	size_t size = strlen(text) + 1;
	char *copy = malloc(size);

	if (copy) memcpy(copy, text, size);
	return copy;
}

static bool is_playlist(const char *path) {
	size_t length = strlen(path);

	return length > 4 && path[length - 4] == '.' && (path[length - 3] | 32) == 'm' && path[length - 2] == '3'
	       && (path[length - 1] | 32) == 'u';
}

static bool append(const char *path) {
	if (disc_count == DISC_LIMIT) return false;
	disc_path[disc_count] = copy_text(path);
	if (!disc_path[disc_count]) return false;
	disc_count++;
	return true;
}

static bool read_playlist(const char *path) {
	const char *slash = strrchr(path, '/');
	size_t folder = slash ? (size_t) (slash - path) + 1 : 0;
	char full[PATH_LIMIT];
	char line[PATH_LIMIT];
	FILE *file = fopen(path, "r");

	if (!file) return false;
	while (disc_count < DISC_LIMIT && fgets(line, sizeof(line), file)) {
		char *text = line;
		size_t length;

		if (!strncmp(text, "\xef\xbb\xbf", 3)) text += 3;
		text += strspn(text, " \t");
		length = strcspn(text, "\r\n");
		while (length && (text[length - 1] == ' ' || text[length - 1] == '\t')) length--;
		text[length] = 0;
		if (!length || *text == '#') continue;
		if (*text == '/') append(text);
		else if (folder + length < sizeof(full)) {
			memcpy(full, path, folder);
			memcpy(full + folder, text, length + 1);
			append(full);
		}
	}
	fclose(file);
	return disc_count > 0;
}

bool karashi_tray_load(const char *path) {
	karashi_tray_clear();
	return is_playlist(path) ? read_playlist(path) : append(path);
}

void karashi_tray_clear(void) {
	while (disc_count) {
		disc_count--;
		free(disc_path[disc_count]);
		disc_path[disc_count] = NULL;
	}
}

unsigned karashi_tray_count(void) {
	return disc_count;
}

const char *karashi_tray_path(unsigned index) {
	return index < disc_count ? disc_path[index] : NULL;
}

bool karashi_tray_label(unsigned index, char *label, size_t size) {
	const char *path = karashi_tray_path(index);
	const char *name;
	const char *dot;
	size_t length;

	if (!path || !size) return false;
	name = strrchr(path, '/');
	name = name ? name + 1 : path;
	dot = strrchr(name, '.');
	length = dot ? (size_t) (dot - name) : strlen(name);
	if (length >= size) length = size - 1;
	memcpy(label, name, length);
	label[length] = 0;
	return true;
}

bool karashi_tray_add(void) {
	if (disc_count == DISC_LIMIT) return false;
	disc_path[disc_count++] = NULL;
	return true;
}

bool karashi_tray_replace(unsigned index, const char *path) {
	char *copy = NULL;

	if (index >= disc_count) return false;
	if (path) {
		copy = copy_text(path);
		if (!copy) return false;
	}
	free(disc_path[index]);
	disc_path[index] = copy;
	if (path) return true;
	disc_count--;
	memmove(disc_path + index, disc_path + index + 1, (disc_count - index) * sizeof(*disc_path));
	disc_path[disc_count] = NULL;
	return true;
}

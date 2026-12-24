#ifndef KARASHI_TRAY_H
#define KARASHI_TRAY_H

#include <stdbool.h>
#include <stddef.h>

bool karashi_tray_load(const char *path);
void karashi_tray_clear(void);
unsigned karashi_tray_count(void);
const char *karashi_tray_path(unsigned index);
bool karashi_tray_label(unsigned index, char *label, size_t size);
bool karashi_tray_add(void);
bool karashi_tray_replace(unsigned index, const char *path);

#endif

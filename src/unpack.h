#ifndef KARASHI_UNPACK_H
#define KARASHI_UNPACK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool karashi_unpack_deflate(const uint8_t *source, size_t size, uint8_t *target, size_t length);
bool karashi_unpack_lzma(const uint8_t *source, size_t size, uint8_t *target, size_t length);
bool karashi_unpack_flac(const uint8_t *source, size_t size, int16_t *target, size_t frames);

#endif

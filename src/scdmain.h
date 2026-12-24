#ifndef KARASHI_SCDMAIN_H
#define KARASHI_SCDMAIN_H

#include <stdint.h>

void karashi_scdmain_image(uint8_t *boot);
unsigned karashi_scdmain_service(void *context, uint16_t opcode);

#endif

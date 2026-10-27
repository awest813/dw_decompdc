#ifndef DW_MAIN_H
#define DW_MAIN_H

#include <dw/types.h>
#include <dw/psx_addr.h>

#define GENERAL_BUFFER		((uint8_t *)PSX_ADDR(0x80010000))
#define TEXTURE_BUFFER		((uint8_t *)PSX_ADDR(0x80088800))
#define BOSS_EFE_TMD_BUFFER	((uint8_t *)PSX_ADDR(0x80058000))

extern uint8_t *GENERAL_BUFFER_PTR;

#endif

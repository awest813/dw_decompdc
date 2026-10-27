/*
 * PsyQ libetc for the port: controller polling and vertical blank
 * waiting, through the backend hooks.
 */
#include <stddef.h>
#include <stdio.h>
#include <libetc.h>

#include "dw_backend.h"

int ResetCallback(void)
{
	return 0;
}

void PadInit(int mode)
{
	(void)mode;
}

u_long PadRead(int id)
{
	if (dw_backend.read_pad == NULL) {
		return 0;
	}
	return dw_backend.read_pad(id);
}

/*
 * PsyQ semantics: VSync(0) waits for one blank, VSync(n) waits n blanks,
 * VSync(-1) returns the blank counter without waiting.
 */
int VSync(int mode)
{
	static int dw_vs_trace;
	if (dw_vs_trace++ < 3) {
		printf("[libetc] VSync(#%d, %d)", dw_vs_trace, (int)mode);
	}
	if (mode < 0) {
		if (dw_backend.vblank_count == NULL) {
			return 0;
		}
		return (long)dw_backend.vblank_count();
	}
	if (dw_backend.vblank_wait != NULL) {
		dw_backend.vblank_wait((int)(mode == 0 ? 1 : mode));
	}
	if (dw_backend.vblank_count != NULL) {
		return (long)dw_backend.vblank_count();
	}
	return 0;
}

int get_mode(void)
{
	return 0;
}

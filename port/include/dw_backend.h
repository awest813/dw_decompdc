/*
 * Interface between the reimplemented PsyQ SDK (port/psyq) and the
 * per-platform backend (port/backend/<platform>).
 *
 * The PsyQ layer is shared by every backend: it owns the shadow VRAM, the
 * ordering-table walker, the CD state machine and so on, and calls these
 * hooks for the few platform-specific things: opening a window and
 * presenting the framebuffer, reading the controller, waiting for vsync,
 * allocating the game heap, and serving disc sectors.
 *
 * port/platform/port_core.c defines a default backend that logs and does
 * nothing (used by the SH-4 link check). A backend overrides fields in its
 * dw_backend_init(). Only built-in types here: this header is also
 * included from game-code translations units, which are built with
 * -nostdinc and the PsyQ headers.
 */
#ifndef DW_PORT_BACKEND_H
#define DW_PORT_BACKEND_H

#define DW_BACKEND_ABI_VERSION 1

typedef struct DwBackend {
	int abi_version;
	const char *name;

	/* Parse arguments, open windows/devices. Called once, before main(). */
	void (*init)(int *argc, char ***argv);
	void (*shutdown)(void);

	/*
	 * Large, 16-byte-aligned allocation for the game heap arena. Returns
	 * NULL if the platform has no preference (the caller falls back to
	 * malloc).
	 */
	void *(*alloc_aligned)(unsigned long size, unsigned long align);

	/* VSync(count) with count >= 0: wait `count` blanks (0 means one). */
	void (*vblank_wait)(int count);
	/* VSync(-1): return the number of blanks since start, without waiting. */
	unsigned long (*vblank_count)(void);

	/* PsyQ pad button mask, active high: pressed = 1. */
	unsigned short (*read_pad)(int port);

	/*
	 * DrawSync(0): the frame in the display area is complete. The backend
	 * presents dw_vram[y * DW_VRAM_W + x ..] for the display rectangle.
	 */
	void (*present)(int x, int y, int w, int h);

	/* Pump the platform's event queue (windows, input). */
	void (*poll_events)(void);

	/*
	 * Disc access. read_sectors() reads `count` 2048-byte sectors starting
	 * at `sector`; returns 0 on success, -1 if out of range. find_file()
	 * looks up `name` (path like "\\MAP\\FILE.DAT;1", case-insensitive,
	 * ignoring the ";1" version suffix) and fills sector/size; returns 0 on
	 * success, -1 if not found.
	 */
	int (*cd_read_sectors)(unsigned long sector, unsigned long count,
			       void *buf);
	int (*cd_find_file)(const char *name, unsigned long *sector,
			    unsigned long *size);
} DwBackend;

/* The backend selected at build time; defined by port/backend/<platform>. */
extern DwBackend dw_backend;

/*
 * Shadow VRAM: 1024 x 512, 15-bit pixels in u16 (PS1 VRAM layout, bit 15 is
 * the STP mask bit). Defined by port/psyq/libgpu.c.
 */
#define DW_VRAM_W 1024
#define DW_VRAM_H 512
extern unsigned short dw_vram[DW_VRAM_W * DW_VRAM_H];

/*
 * Game-memory range registry: primitive links hold 24-bit addresses, and
 * the walker maps them back through these ranges. The platform layer
 * registers its static blocks; heap.c registers the game heap.
 */
void dw_register_range(const void *start, unsigned long size);
void dw_register_default_ranges(void);
void *dw_prim_ptr(unsigned long addr24);

/* Walk an ordering table (org array of `n` entries) through the rasterizer. */
void dw_gpu_walk_ot(unsigned long *org, int n);

/* Present-marking used by libgs. */
void dw_gpu_present_mark(void);

#endif /* DW_PORT_BACKEND_H */

/*
 * Software rasterizer for PS1 GPU primitives (port/psyq/raster.c).
 * Internal to the PsyQ reimplementation; the ordering-table walker in
 * libgpu.c is the only caller.
 */
#ifndef DW_PORT_RASTER_H
#define DW_PORT_RASTER_H

#include <sys/types.h>

#include "dw_backend.h"

typedef struct {
	int ofx, ofy;		/* GPU drawing offset (DR_OFFSET / GsSetOrign) */
	int area_x, area_y;	/* current draw buffer rectangle, VRAM coords */
	int area_w, area_h;
	unsigned short tpage;	/* draw-mode texture page (sprites) */
	int dtd;		/* dithering flag (unused: game runs undithered) */
} DwDrawState;

extern DwDrawState dw_draw;

void dw_raster_init(void);

/* Blend rate selected by the current draw-mode texture page. */
int dw_raster_cur_abr(void);

void dw_raster_poly_ft4(short x0, short y0, short x1, short y1, short x2,
			short y2, short x3, short y3, int u0, int v0, int u1,
			int v1, int u2, int v2, int u3, int v3, int r, int g,
			int b, unsigned short tpage, unsigned short clut,
			int semi, int modulate);
void dw_raster_poly_gt4(short x0, short y0, short x1, short y1, short x2,
			short y2, short x3, short y3, int u0, int v0, int u1,
			int v1, int u2, int v2, int u3, int v3, int r0, int g0,
			int b0, int r1, int g1, int b1, int r2, int g2, int b2,
			int r3, int g3, int b3, unsigned short tpage,
			unsigned short clut, int semi, int modulate);
void dw_raster_poly_ft3(short x0, short y0, short x1, short y1, short x2,
			short y2, int u0, int v0, int u1, int v1, int u2,
			int v2, int r, int g, int b, unsigned short tpage,
			unsigned short clut, int semi, int modulate);
void dw_raster_poly_gt3(short x0, short y0, short x1, short y1, short x2,
			short y2, int u0, int v0, int u1, int v1, int u2,
			int v2, int r0, int g0, int b0, int r1, int g1, int b1,
			int r2, int g2, int b2, unsigned short tpage,
			unsigned short clut, int semi, int modulate);
void dw_raster_poly_f4(short x0, short y0, short x1, short y1, short x2,
		       short y2, short x3, short y3, int r, int g, int b,
		       int semi);
void dw_raster_poly_g4(short x0, short y0, short x1, short y1, short x2,
		       short y2, short x3, short y3, int r0, int g0, int b0,
		       int r1, int g1, int b1, int r2, int g2, int b2, int r3,
		       int g3, int b3, int semi);
void dw_raster_poly_f3(short x0, short y0, short x1, short y1, short x2,
		       short y2, int r, int g, int b, int semi);
void dw_raster_poly_g3(short x0, short y0, short x1, short y1, short x2,
		       short y2, int r0, int g0, int b0, int r1, int g1,
		       int b1, int r2, int g2, int b2, int semi);
void dw_raster_line(int x0, int y0, int x1, int y1, int r0, int g0, int b0,
		    int r1, int g1, int b1, int semi, int abr);
void dw_raster_tile(int x, int y, int w, int h, int r, int g, int b, int semi,
		    int abr);
void dw_raster_sprite(int x, int y, int w, int h, int u, int v, int r, int g,
		      int b, unsigned short tpage, unsigned short clut,
		      int semi, int modulate, int hflip, int vflip,
		      unsigned int scalex, unsigned int scaley);

#endif /* DW_PORT_RASTER_H */

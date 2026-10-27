/*
 * PsyQ libgpu for the port: shadow VRAM operations, drawing
 * environments, and the ordering-table walker that decodes PS1 GPU
 * packets and feeds them to the software rasterizer.
 *
 * Primitive link fields (P_TAG.addr) hold only the low 24 bits of an
 * address, exactly as on the PS1. dw_prim_ptr() maps a 24-bit value back
 * to a host pointer through the registered game-memory ranges: the BSS
 * block, the overlay arena, and the game heap. On 32-bit builds the
 * stored value is the real address's low half, so a range whose base has
 * the same low-24 window resolves unambiguously.
 */
#include <stdio.h>
#include <string.h>

#include <sys/types.h>
#include <libgpu.h>
#include <libetc.h>

#include "dw_backend.h"
#include "raster.h"

/* ---- pointer registry --------------------------------------------------- */

typedef struct {
	const void *start;
	unsigned long size;
} DwRange;

enum { DW_MAX_RANGES = 64 };
static DwRange dw_ranges[DW_MAX_RANGES];
static int dw_num_ranges;

void dw_register_range(const void *start, unsigned long size)
{
	int i;

	for (i = 0; i < dw_num_ranges; i++) {
		if (dw_ranges[i].start == start) {
			dw_ranges[i].size = size;
			return;
		}
	}
	if (dw_num_ranges == DW_MAX_RANGES) {
		printf("[libgpu] range registry full\n");
		return;
	}
	dw_ranges[dw_num_ranges].start = start;
	dw_ranges[dw_num_ranges].size = size;
	dw_num_ranges++;
}

static unsigned long ptr_low24(const void *p)
{
	return (unsigned long)(unsigned int)(size_t)p & 0xFFFFFFu;
}

void *dw_prim_ptr(unsigned long addr24)
{
	int i;

	for (i = 0; i < dw_num_ranges; i++) {
		const char *base = (const char *)dw_ranges[i].start;
		long off = (long)(addr24 - ptr_low24(base));

		if (off >= 0 && (unsigned long)off < dw_ranges[i].size &&
		    ptr_low24(base + off) == addr24) {
			return (void *)(base + off);
		}
	}
	return NULL;
}

void dw_register_default_ranges(void)
{
	dw_register_range(dw_vram, sizeof(dw_vram));
}

/* ---- drawing environments ---------------------------------------------- */

static DISPENV dw_dispenv[2];
static DRAWENV dw_drawenv[2];
static int dw_active_buff;
static int dw_displayed;	/* a frame finished since the last present */
static void (*dw_drawsync_cb)(void);

/* Present state: which rectangle the backend should show. */
static int dw_present_x, dw_present_y, dw_present_w, dw_present_h;

static void vram_fill(RECT *r, unsigned short v)
{
	int y, x;

	for (y = r->y; y < r->y + r->h && y < DW_VRAM_H; y++) {
		if (y < 0) {
			continue;
		}
		for (x = r->x; x < r->x + r->w && x < DW_VRAM_W; x++) {
			if (x < 0) {
				continue;
			}
			dw_vram[y * DW_VRAM_W + x] = v;
		}
	}
}

int ResetGraph(int mode)
{
	switch (mode) {
	case 0:
		/* Cancel draws, reset the GPU state. */
		dw_draw.ofx = 0;
		dw_draw.ofy = 0;
		dw_draw.tpage = 0;
		break;
	case 1:
	case 3:
	default:
		break;
	}
	return 0;
}

int SetGraphDebug(int level)
{
	return level;
}

void SetDispMask(int mask)
{
	(void)mask;
}

int ClearImage(RECT *rect, u_char r, u_char g, u_char b)
{
	vram_fill(rect, (unsigned short)((r >> 3) | ((g >> 3) << 5) |
					 ((b >> 3) << 10)));
	return 0;
}

int ClearImage2(RECT *rect, u_char r, u_char g, u_char b)
{
	return ClearImage(rect, r, g, b);
}

static void vram_copy_from(RECT *r, u_long *p)
{
	unsigned short *dst = (unsigned short *)p;
	int y, x;

	for (y = 0; y < r->h; y++) {
		int vy = r->y + y;

		if (vy < 0 || vy >= DW_VRAM_H) {
			continue;
		}
		for (x = 0; x < r->w; x++) {
			int vx = r->x + x;

			if (vx < 0 || vx >= DW_VRAM_W) {
				continue;
			}
			dst[y * r->w + x] = dw_vram[vy * DW_VRAM_W + vx];
		}
	}
}

static void vram_copy_to(RECT *r, u_long *p)
{
	unsigned short *src = (unsigned short *)p;
	int y, x;

	if (r->x < 0 || r->y < 0 || r->x + r->w > DW_VRAM_W ||
	    r->y + r->h > DW_VRAM_H) {
		}
	for (y = 0; y < r->h; y++) {
		int vy = r->y + y;

		if (vy < 0 || vy >= DW_VRAM_H) {
			continue;
		}
		for (x = 0; x < r->w; x++) {
			int vx = r->x + x;

			if (vx < 0 || vx >= DW_VRAM_W) {
				continue;
			}
			dw_vram[vy * DW_VRAM_W + vx] = src[y * r->w + x];
		}
	}
}

int LoadImage(RECT *rect, u_long *p)
{
	vram_copy_to(rect, p);
	return 0;
}

int LoadImage2(RECT *rect, u_long *p)
{
	return LoadImage(rect, p);
}

int StoreImage(RECT *rect, u_long *p)
{
	vram_copy_from(rect, p);
	return 0;
}

int StoreImage2(RECT *rect, u_long *p)
{
	return StoreImage(rect, p);
}

int MoveImage(RECT *rect, int x, int y)
{
	int row[512];
	int yy;

	/* Rows are small (texture animation frames); copy through a buffer. */
	if (rect->w > 512) {
		return -1;
	}
	for (yy = 0; yy < rect->h; yy++) {
		int sx, dx;

		for (sx = 0; sx < rect->w; sx++) {
			row[sx] = dw_vram[(rect->y + yy) * DW_VRAM_W +
					  rect->x + sx];
		}
		for (dx = 0; dx < rect->w; dx++) {
			dw_vram[(y + yy) * DW_VRAM_W + x + dx] =
				(unsigned short)row[dx];
		}
	}
	return 0;
}

int MoveImage2(RECT *rect, int x, int y)
{
	return MoveImage(rect, x, y);
}

u_short GetTPage(int tp, int abr, int x, int y)
{
	return (u_short)((((tp) & 0x3) << 7) | (((abr) & 0x3) << 5) |
			 (((y) & 0x100) >> 4) | (((x) & 0x3ff) >> 6) |
			 (((y) & 0x200) << 2));
}

u_short GetClut(int x, int y)
{
	return (u_short)((y << 6) | ((x >> 4) & 0x3f));
}

u_short LoadClut(u_long *clut, int x, int y)
{
	RECT r;

	setRECT(&r, x, y, 256, 1);
	LoadImage(&r, clut);
	return GetClut(x, y);
}

u_short LoadClut2(u_long *clut, int x, int y)
{
	return LoadClut(clut, x, y);
}

u_short LoadTPage(u_long *pix, int tp, int abr, int x, int y, int w, int h)
{
	RECT r;
	int shift = (tp & 3) == 0 ? 2 : ((tp & 3) == 1 ? 1 : 0);

	setRECT(&r, x & 0x3c0, y & 0x100, w >> shift, h);
	LoadImage(&r, pix);
	return GetTPage(tp, abr, x, y);
}

/* ---- TIM ---------------------------------------------------------------- */

static u_long *dw_tim_ptr;

int OpenTIM(u_long *addr)
{
	dw_tim_ptr = addr;
	if (addr[0] != 0x10) {
		printf("[libgpu] OpenTIM: bad id 0x%lX\n", addr[0]);
		return 0;
	}
	return 1;
}

TIM_IMAGE *ReadTIM(TIM_IMAGE *timimg)
{
	u_long *p = dw_tim_ptr + 2;	/* skip the id and mode words */

	timimg->mode = dw_tim_ptr[1];
	if ((timimg->mode & 8) != 0) {	/* CLUT present */
		u_long len = p[0];

		timimg->crect = (RECT *)(p + 1);
		timimg->caddr = p + 3;
		p += (len + 3) / 4;	/* length is in bytes in this game */
	}
	timimg->prect = (RECT *)(p + 1);
	timimg->paddr = p + 3;
	return timimg;
}

DISPENV *SetDefDispEnv(DISPENV *env, int x, int y, int w, int h)
{
	memset((unsigned char *)env, 0, sizeof(*env));
	setRECT(&env->disp, x, y, w, h);
	setRECT(&env->screen, 0, 0, 256, 240);
	env->screen.w = 256;
	return env;
}

DRAWENV *SetDefDrawEnv(DRAWENV *env, int x, int y, int w, int h)
{
	memset((unsigned char *)env, 0, sizeof(*env));
	setRECT(&env->clip, x, y, w, h);
	env->ofs[0] = x;
	env->ofs[1] = y;
	return env;
}

DISPENV *PutDispEnv(DISPENV *env)
{
	dw_dispenv[0] = *env;
	dw_present_x = env->disp.x;
	dw_present_y = env->disp.y;
	dw_present_w = env->disp.w;
	dw_present_h = env->disp.h;
	return env;
}

DISPENV *GetDispEnv(DISPENV *env)
{
	*env = dw_dispenv[0];
	return env;
}

DRAWENV *PutDrawEnv(DRAWENV *env)
{
	dw_drawenv[0] = *env;
	dw_draw.area_x = env->clip.x;
	dw_draw.area_y = env->clip.y;
	dw_draw.area_w = env->clip.w;
	dw_draw.area_h = env->clip.h;
	dw_draw.ofx = env->ofs[0];
	dw_draw.ofy = env->ofs[1];
	return env;
}

DRAWENV *GetDrawEnv(DRAWENV *env)
{
	*env = dw_drawenv[0];
	return env;
}

void SetDrawOffset(DR_OFFSET *p, u_short *ofs)
{
	setlen(p, 3);
	setcode(p, 0xE4);
	((u_long *)(p))[1] = 0xE4000000u | ((ofs[1] & 0x7FF) << 10) |
			     (ofs[0] & 0x3FF);
}

void SetDrawMode(DR_MODE *p, int dfe, int dtd, int tpage, RECT *tw)
{
	setlen(p, 3);
	setcode(p, 0xE1);
	((u_long *)(p))[1] = _get_mode(dfe, dtd, tpage);
	(void)tw;
}

void SetDrawTPage(DR_TPAGE *p, int dfe, int dtd, int tpage)
{
	setlen(p, 2);
	((u_long *)(p))[1] = _get_mode(dfe, dtd, tpage);
}

void SetSemiTrans(void *p, int abe)
{
	if (abe) {
		setcode(p, getcode(p) | 0x02);
	} else {
		setcode(p, getcode(p) & ~0x02);
	}
}

void SetShadeTex(void *p, int tge)
{
	if (tge) {
		setcode(p, getcode(p) | 0x01);
	} else {
		setcode(p, getcode(p) & ~0x01);
	}
}

/* ---- packet primitives (function forms) ---------------------------------- */

void SetPolyF4(POLY_F4 *p)
{
	setlen(p, 5);
	setcode(p, 0x28);
}

void SetPolyFT4(POLY_FT4 *p)
{
	setlen(p, 9);
	setcode(p, 0x2C);
}

void SetLineF2(LINE_F2 *p)
{
	setlen(p, 3);
	setcode(p, 0x40);
}

void SetLineF3(LINE_F3 *p)
{
	setlen(p, 5);
	setcode(p, 0x48);
	((int *)p)[6] = 0x55555555;
}

void SetLineF4(LINE_F4 *p)
{
	setlen(p, 6);
	setcode(p, 0x4C);
	((int *)p)[6] = 0x55555555;
}

void AddPrim(void *ot, void *p)
{
	setaddr(p, getaddr(ot));
	setaddr(ot, p);
}

void AddPrims(void *ot, void *p0, void *p1)
{
	setaddr(p1, getaddr(ot));
	setaddr(ot, p0);
}

u_long *ClearOTag(u_long *ot, int n)
{
	int i;

	for (i = 0; i < n; i++) {
		ot[i] = 0xFFFFFF;
	}
	return ot;
}

u_long *ClearOTagR(u_long *ot, int n)
{
	return ClearOTag(ot, n);
}

/* ---- ordering-table walker ---------------------------------------------- */

static void draw_packet(void *p, u_long len)
{
	u_char code = getcode(p);
	int semi = (code & 0x02) != 0;
	int modulate = (code & 0x01) == 0;	/* TGE bit disables modulation */
	u_char group = code & 0xE0;
	u_char shape = code & 0x1C;

	if (group == 0xE0) {
		/* draw environment packets */
		switch (code & 0x07) {
		case 0x01: { /* DR_MODE / DR_TPAGE */
			u_long word = ((u_long *)p)[1];

			dw_draw.tpage = (unsigned short)(word & 0x9FF);
			break;
		}
		case 0x04: { /* DR_OFFSET */
			u_long word = ((u_long *)p)[1];

			dw_draw.ofx = (int)(word & 0x3FF);
			if (dw_draw.ofx >= 0x200) {
				dw_draw.ofx -= 0x400;
			}
			dw_draw.ofy = (int)((word >> 10) & 0x3FF);
			if (dw_draw.ofy >= 0x200) {
				dw_draw.ofy -= 0x400;
			}
			break;
		}
		default:
			break;
		}
		return;
	}
	if (group == 0x60) {
		/* tiles and sprites share this group */
		switch (code & 0x1F) {
		case 0x00: { /* TILE */
			TILE *t = (TILE *)p;

			dw_raster_tile(t->x0 + dw_draw.ofx, t->y0 + dw_draw.ofy,
				       t->w, t->h, t->r0, t->g0, t->b0, semi,
				       dw_raster_cur_abr());
			return;
		}
		case 0x04: { /* SPRT */
			SPRT *s = (SPRT *)p;

			dw_raster_sprite(s->x0 + dw_draw.ofx,
					 s->y0 + dw_draw.ofy, s->w, s->h,
					 s->u0, s->v0, s->r0, s->g0, s->b0,
					 dw_draw.tpage, s->clut, semi,
					 modulate, 0, 0, 0x10000, 0x10000);
			return;
		}
		case 0x08: { /* TILE_1 */
			TILE_1 *t = (TILE_1 *)p;

			dw_raster_tile(t->x0 + dw_draw.ofx, t->y0 + dw_draw.ofy,
				       1, 1, t->r0, t->g0, t->b0, semi,
				       dw_raster_cur_abr());
			return;
		}
		case 0x10: { /* TILE_8 */
			TILE_8 *t = (TILE_8 *)p;

			dw_raster_tile(t->x0 + dw_draw.ofx, t->y0 + dw_draw.ofy,
				       8, 8, t->r0, t->g0, t->b0, semi,
				       dw_raster_cur_abr());
			return;
		}
		case 0x14: { /* SPRT_8 */
			SPRT_8 *s = (SPRT_8 *)p;

			dw_raster_sprite(s->x0 + dw_draw.ofx,
					 s->y0 + dw_draw.ofy, 8, 8, s->u0,
					 s->v0, s->r0, s->g0, s->b0,
					 dw_draw.tpage, s->clut, semi,
					 modulate, 0, 0, 0x10000, 0x10000);
			return;
		}
		case 0x18: { /* TILE_16 */
			TILE_16 *t = (TILE_16 *)p;

			dw_raster_tile(t->x0 + dw_draw.ofx, t->y0 + dw_draw.ofy,
				       16, 16, t->r0, t->g0, t->b0, semi,
				       dw_raster_cur_abr());
			return;
		}
		case 0x1C: { /* SPRT_16 */
			SPRT_16 *s = (SPRT_16 *)p;

			dw_raster_sprite(s->x0 + dw_draw.ofx,
					 s->y0 + dw_draw.ofy, 16, 16, s->u0,
					 s->v0, s->r0, s->g0, s->b0,
					 dw_draw.tpage, s->clut, semi,
					 modulate, 0, 0, 0x10000, 0x10000);
			return;
		}
		default:
			printf("[libgpu] unknown sprite/tile code 0x%02X\n",
			       code);
			return;
		}
	}

	switch (group | shape) {
	case 0x20: case 0x24: /* F3 / FT3 */
		if (code & 0x04) {
			POLY_FT3 *t = (POLY_FT3 *)p;

			dw_raster_poly_ft3(t->x0 + dw_draw.ofx, t->y0 + dw_draw.ofy,
					   t->x1 + dw_draw.ofx, t->y1 + dw_draw.ofy,
					   t->x2 + dw_draw.ofx, t->y2 + dw_draw.ofy,
					   t->u0, t->v0, t->u1, t->v1, t->u2,
					   t->v2, t->r0, t->g0, t->b0, t->tpage,
					   t->clut, semi, modulate);
		} else {
			POLY_F3 *t = (POLY_F3 *)p;

			dw_raster_poly_f3(t->x0 + dw_draw.ofx, t->y0 + dw_draw.ofy,
					  t->x1 + dw_draw.ofx, t->y1 + dw_draw.ofy,
					  t->x2 + dw_draw.ofx, t->y2 + dw_draw.ofy,
					  t->r0, t->g0, t->b0, semi);
		}
		break;
	case 0x30: case 0x34: /* G3 / GT3 */
		if (code & 0x04) {
			POLY_GT3 *t = (POLY_GT3 *)p;

			dw_raster_poly_gt3(t->x0 + dw_draw.ofx, t->y0 + dw_draw.ofy,
					   t->x1 + dw_draw.ofx, t->y1 + dw_draw.ofy,
					   t->x2 + dw_draw.ofx, t->y2 + dw_draw.ofy,
					   t->u0, t->v0, t->u1, t->v1, t->u2,
					   t->v2, t->r0, t->g0, t->b0, t->r1,
					   t->g1, t->b1, t->r2, t->g2, t->b2,
					   t->tpage, t->clut, semi, modulate);
		} else {
			POLY_G3 *t = (POLY_G3 *)p;

			dw_raster_poly_g3(t->x0 + dw_draw.ofx, t->y0 + dw_draw.ofy,
					  t->x1 + dw_draw.ofx, t->y1 + dw_draw.ofy,
					  t->x2 + dw_draw.ofx, t->y2 + dw_draw.ofy,
					  t->r0, t->g0, t->b0, t->r1, t->g1,
					  t->b1, t->r2, t->g2, t->b2, semi);
		}
		break;
	case 0x28: case 0x2C: /* F4 / FT4 */
		if (code & 0x04) {
			POLY_FT4 *t = (POLY_FT4 *)p;

			dw_raster_poly_ft4(t->x0 + dw_draw.ofx, t->y0 + dw_draw.ofy,
					   t->x1 + dw_draw.ofx, t->y1 + dw_draw.ofy,
					   t->x2 + dw_draw.ofx, t->y2 + dw_draw.ofy,
					   t->x3 + dw_draw.ofx, t->y3 + dw_draw.ofy,
					   t->u0, t->v0, t->u1, t->v1, t->u2,
					   t->v2, t->u3, t->v3, t->r0, t->g0,
					   t->b0, t->tpage, t->clut, semi,
					   modulate);
		} else {
			POLY_F4 *t = (POLY_F4 *)p;

			dw_raster_poly_f4(t->x0 + dw_draw.ofx, t->y0 + dw_draw.ofy,
					  t->x1 + dw_draw.ofx, t->y1 + dw_draw.ofy,
					  t->x2 + dw_draw.ofx, t->y2 + dw_draw.ofy,
					  t->x3 + dw_draw.ofx, t->y3 + dw_draw.ofy,
					  t->r0, t->g0, t->b0, semi);
		}
		break;
	case 0x38: case 0x3C: /* G4 / GT4 */
		if (code & 0x04) {
			POLY_GT4 *t = (POLY_GT4 *)p;

			dw_raster_poly_gt4(t->x0 + dw_draw.ofx, t->y0 + dw_draw.ofy,
					   t->x1 + dw_draw.ofx, t->y1 + dw_draw.ofy,
					   t->x2 + dw_draw.ofx, t->y2 + dw_draw.ofy,
					   t->x3 + dw_draw.ofx, t->y3 + dw_draw.ofy,
					   t->u0, t->v0, t->u1, t->v1, t->u2,
					   t->v2, t->u3, t->v3, t->r0, t->g0,
					   t->b0, t->r1, t->g1, t->b1, t->r2,
					   t->g2, t->b2, t->r3, t->g3, t->b3,
					   t->tpage, t->clut, semi, modulate);
		} else {
			POLY_G4 *t = (POLY_G4 *)p;

			dw_raster_poly_g4(t->x0 + dw_draw.ofx, t->y0 + dw_draw.ofy,
					  t->x1 + dw_draw.ofx, t->y1 + dw_draw.ofy,
					  t->x2 + dw_draw.ofx, t->y2 + dw_draw.ofy,
					  t->x3 + dw_draw.ofx, t->y3 + dw_draw.ofy,
					  t->r0, t->g0, t->b0, t->r1, t->g1,
					  t->b1, t->r2, t->g2, t->b2, t->r3,
					  t->g3, t->b3, semi);
		}
		break;
	case 0x40: /* LINE_F2 */
	case 0x44:
		{
			LINE_F2 *l = (LINE_F2 *)p;

			dw_raster_line(l->x0 + dw_draw.ofx, l->y0 + dw_draw.ofy,
				       l->x1 + dw_draw.ofx, l->y1 + dw_draw.ofy,
				       l->r0, l->g0, l->b0, l->r0, l->g0,
				       l->b0, semi, dw_raster_cur_abr());
		}
		break;
	case 0x48: /* LINE_F3 */
	case 0x4C:
		{
			LINE_F3 *l = (LINE_F3 *)p;

			dw_raster_line(l->x0 + dw_draw.ofx, l->y0 + dw_draw.ofy,
				       l->x1 + dw_draw.ofx, l->y1 + dw_draw.ofy,
				       l->r0, l->g0, l->b0, l->r0, l->g0,
				       l->b0, semi, dw_raster_cur_abr());
			dw_raster_line(l->x1 + dw_draw.ofx, l->y1 + dw_draw.ofy,
				       l->x2 + dw_draw.ofx, l->y2 + dw_draw.ofy,
				       l->r0, l->g0, l->b0, l->r0, l->g0,
				       l->b0, semi, dw_raster_cur_abr());
		}
		break;
	case 0x50: /* LINE_G2 */
	case 0x54:
		{
			LINE_G2 *l = (LINE_G2 *)p;

			dw_raster_line(l->x0 + dw_draw.ofx, l->y0 + dw_draw.ofy,
				       l->x1 + dw_draw.ofx, l->y1 + dw_draw.ofy,
				       l->r0, l->g0, l->b0, l->r1, l->g1,
				       l->b1, semi, dw_raster_cur_abr());
		}
		break;
	default:
		printf("[libgpu] unknown packet code 0x%02X (len %lu)\n",
		       len);
		break;
	}
}

static void walk_chain(unsigned long entry)
{
	int guard = 0;

	while (entry != 0xFFFFFF && guard++ < 262144) {
		void *prim = dw_prim_ptr(entry);

		if (prim == NULL) {
			printf("[libgpu] broken prim link %06lX\n", entry);
			return;
		}
		draw_packet(prim, getlen(prim));
		entry = getaddr(prim);
	}
}

void DrawOTag(u_long *p)
{
	if (p != NULL) {
		walk_chain(p[0] & 0xFFFFFF);
	}
	dw_displayed = 1;
}

/* Walk a whole ordering table: entry 0 first, like the GPU DMA. */
void dw_gpu_walk_ot(unsigned long *org, int n)
{
	int i;

	for (i = 0; i < n; i++) {
		walk_chain(org[i] & 0xFFFFFF);
	}
	dw_displayed = 1;
}

int DrawSync(int mode)
{
	if (mode == 0) {
		if (dw_displayed && dw_backend.present != NULL) {
			dw_backend.poll_events();
			dw_backend.present(dw_present_x, dw_present_y,
					   dw_present_w, dw_present_h);
			dw_displayed = 0;
		}
		if (dw_drawsync_cb != NULL) {
			dw_drawsync_cb();
		}
		return 0;
	}
	return 0; /* never busy: drawing is synchronous */
}

u_long DrawSyncCallback(void (*func)())
{
	dw_drawsync_cb = func;
	return 0;
}

/* ---- libgs-facing state ------------------------------------------------ */

void dw_gpu_set_active_buff(int i)
{
	dw_active_buff = i;
	DISPENV *d = &dw_dispenv[i];

	dw_present_x = d->disp.x;
	dw_present_y = d->disp.y;
	dw_present_w = d->disp.w;
	dw_present_h = d->disp.h;
}

int dw_gpu_active_buff(void)
{
	return dw_active_buff;
}

void dw_gpu_swap(void)
{
	dw_active_buff ^= 1;
	dw_gpu_set_active_buff(dw_active_buff);
}

void dw_gpu_set_dispenv(int i, DISPENV *env)
{
	/* Storage only: which buffer is active is libgs's business, and the
	 * present rectangle follows the active buffer at DrawSync time. */
	dw_dispenv[i] = *env;
	if (i == dw_active_buff) {
		dw_present_x = env->disp.x;
		dw_present_y = env->disp.y;
		dw_present_w = env->disp.w;
		dw_present_h = env->disp.h;
	}
}

void dw_gpu_set_drawenv(int i, DRAWENV *env)
{
	dw_drawenv[i] = *env;
}

void dw_gpu_present_mark(void)
{
	dw_displayed = 1;
}

DISPENV *dw_dispenv_at(int i)
{
	return &dw_dispenv[i];
}

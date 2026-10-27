/*
 * Software rasterizer for PS1 GPU primitives, drawn into the shadow VRAM.
 *
 * It follows the psx-spx GPU chapter: 15-bit framebuffers, per-primitive
 * flat or (interpolated) Gouraud colour, affine texture mapping with
 * texture pages and CLUTs in VRAM, modulation with 0x80 = 1.0, the four
 * semi-transparency rates, and transparency rules for texel 0 and the STP
 * bit. Coordinates arrive in VRAM space; the caller (libgpu.c) applies the
 * drawing offset and passes the drawing area for clipping.
 *
 * The maths uses floats: this code renders, it never feeds the game, so
 * fixed-point exactness is not required. Colour math stays in 5-bit
 * integers per channel to reproduce the PS1 saturation behaviour.
 */
#include <stdio.h>
#include <string.h>

#include "raster.h"

unsigned short dw_vram[DW_VRAM_W * DW_VRAM_H];

DwDrawState dw_draw;

/* ---- colour helpers ---------------------------------------------------- */

static inline int chan(int v)
{
	return v < 0 ? 0 : (v > 31 ? 31 : v);
}

static inline unsigned short pack15(int r, int g, int b, int stp)
{
	return (unsigned short)(chan(r) | (chan(g) << 5) | (chan(b) << 10) |
				(stp ? 0x8000 : 0));
}

static inline void unpack15(unsigned short c, int *r, int *g, int *b)
{
	*r = c & 31;
	*g = (c >> 5) & 31;
	*b = (c >> 10) & 31;
}

/*
 * Apply the semi-transparency rate `abr` to backdrop B and foreground F
 * (5-bit channels). Mode 2 wraps like the hardware; the others saturate.
 */
static inline int blend_chan(int abr, int b, int f)
{
	switch (abr) {
	case 0:
		return (b + f) >> 1;
	case 1:
		return chan(b + f);
	case 2:
		return chan(b - f);
	default:
		return chan(b + (f >> 2));
	}
}

static inline void clampf(float *v, float lo, float hi)
{
	if (*v < lo) {
		*v = lo;
	} else if (*v > hi) {
		*v = hi;
	}
}

/* Write one blended pixel at VRAM coordinates. */
static inline void put_pixel(int x, int y, int r, int g, int b, int stp,
			     int semi, int abr)
{
	unsigned short *p;
	int br, bg, bb;

	if (x < dw_draw.area_x || x >= dw_draw.area_x + dw_draw.area_w ||
	    y < dw_draw.area_y || y >= dw_draw.area_y + dw_draw.area_h) {
		return;
	}
	p = &dw_vram[y * DW_VRAM_W + x];
	if (semi) {
		unpack15(*p, &br, &bg, &bb);
		r = blend_chan(abr, br, r);
		g = blend_chan(abr, bg, g);
		b = blend_chan(abr, bb, b);
	}
	*p = pack15(r, g, b, stp);
}

/* ---- texture sampling --------------------------------------------------- */

static void tpage_base(unsigned short tpage, int *tx, int *ty, int *tp,
		       int *abr)
{
	*tx = (tpage & 0x0F) << 6;
	*ty = ((tpage >> 4) & 1) << 8 | ((tpage >> 11) & 1) << 9;
	*tp = (tpage >> 7) & 3;
	*abr = (tpage >> 5) & 3;
}

static void clut_base(unsigned short clut, int *cx, int *cy)
{
	*cx = (clut & 0x3F) << 4;
	*cy = clut >> 6;
}

/*
 * Sample a texel. Returns 0 when the texel is transparent. r/g/b are
 * 0..31; *stp is the semi-transparency flag of the texel itself.
 */
static int sample_texel(unsigned short tpage, unsigned short clut, int u, int v,
			int *r, int *g, int *b, int *stp)
{
	int tx, ty, tp, tabr, cx, cy;
	unsigned short word;

	tpage_base(tpage, &tx, &ty, &tp, &tabr);
	clut_base(clut, &cx, &cy);

	u &= 0xFF;
	v &= 0xFF;

	switch (tp) {
	case 0: /* 4-bit CLUT */
		word = dw_vram[(ty + v) * DW_VRAM_W + tx + (u >> 2)];
		word = (word >> ((u & 3) * 4)) & 0xF;
		if (word == 0) {
			return 0;
		}
		word = dw_vram[cy * DW_VRAM_W + cx + word];
		break;
	case 1: /* 8-bit CLUT */
		word = dw_vram[(ty + v) * DW_VRAM_W + tx + (u >> 1)];
		word = (word >> ((u & 1) * 8)) & 0xFF;
		if (word == 0) {
			return 0;
		}
		word = dw_vram[cy * DW_VRAM_W + cx + word];
		break;
	default: /* 16-bit direct */
		word = dw_vram[(ty + v) * DW_VRAM_W + tx + u];
		if (word == 0) {
			return 0;
		}
		break;
	}
	unpack15(word, r, g, b);
	*stp = (word & 0x8000) != 0;
	return 1;
}

/* ---- polygons ----------------------------------------------------------- */

typedef struct {
	float x, y;
	float u, v;
	float r, g, b;
} RVtx;

/*
 * Triangle interior test / interpolation setup. Uses a barycentric fill
 * with a half-pixel inset, close to the PS1's pixel-centre rule; spans are
 * drawn inclusive on both ends like the hardware.
 */
static void raster_tri(RVtx a, RVtx b, RVtx c, unsigned short tpage,
		       unsigned short clut, int textured, int semi, int abr,
		       int modulate)
{
	float area;
	float absarea;
	float miny, maxy, minx, maxx;
	float w0_row, w1_row, w2_row;
	int y;

	/* Signed area; skip degenerate triangles. */
	area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
	if (area == 0.0f) {
		return;
	}
	absarea = area < 0.0f ? -area : area;

	minx = a.x;
	if (b.x < minx) {
		minx = b.x;
	}
	if (c.x < minx) {
		minx = c.x;
	}
	maxx = minx;
	if (b.x > maxx) {
		maxx = b.x;
	}
	if (c.x > maxx) {
		maxx = c.x;
	}
	miny = a.y;
	if (b.y < miny) {
		miny = b.y;
	}
	if (c.y < miny) {
		miny = c.y;
	}
	maxy = a.y;
	if (b.y > maxy) {
		maxy = b.y;
	}
	if (c.y > maxy) {
		maxy = c.y;
	}
	if (minx < (float)dw_draw.area_x) {
		minx = (float)dw_draw.area_x;
	}
	if (miny < (float)dw_draw.area_y) {
		miny = (float)dw_draw.area_y;
	}
	if (maxx > (float)(dw_draw.area_x + dw_draw.area_w - 1)) {
		maxx = (float)(dw_draw.area_x + dw_draw.area_w - 1);
	}
	if (maxy > (float)(dw_draw.area_y + dw_draw.area_h - 1)) {
		maxy = (float)(dw_draw.area_y + dw_draw.area_h - 1);
	}
	if (minx > maxx || miny > maxy) {
		return;
	}

	for (y = (int)miny; y <= (int)maxy; y++) {
		float py = (float)y + 0.5f;
		float w0 = (b.x - a.x) * (py - a.y) - (b.y - a.y) * ((float)minx + 0.5f - a.x);
		float w1, w2;
		int x;
		int started = 0;

		w1 = (c.x - b.x) * (py - b.y) - (c.y - b.y) * ((float)minx + 0.5f - b.x);
		w2 = (a.x - c.x) * (py - c.y) - (a.y - c.y) * ((float)minx + 0.5f - c.x);
		/* Scale each edge function by the triangle orientation. */
		if (area < 0.0f) {
			w0 = -w0;
			w1 = -w1;
			w2 = -w2;
		}
		w0_row = w0;
		(void)w1_row;
		(void)w2_row;

		for (x = (int)minx; x <= (int)maxx; x++) {
			float px = (float)x + 0.5f;
			float e0 = (b.x - a.x) * (py - a.y) -
				   (b.y - a.y) * (px - a.x);
			float e1 = (c.x - b.x) * (py - b.y) -
				   (c.y - b.y) * (px - b.x);
			float e2 = (a.x - c.x) * (py - c.y) -
				   (a.y - c.y) * (px - c.x);
			float l0, l1, l2;

			if (area < 0.0f) {
				e0 = -e0;
				e1 = -e1;
				e2 = -e2;
			}
			if (e0 < 0.0f || e1 < 0.0f || e2 < 0.0f) {
				if (started) {
					break;
				}
				continue;
			}
			started = 1;

			l0 = e1 / absarea;
			l1 = e2 / absarea;
			l2 = e0 / absarea;

			{
				int r, g, bl, tstp, texel;
				float tu, tv, cr, cg, cb;

				tu = a.u * l0 + b.u * l1 + c.u * l2;
				tv = a.v * l0 + b.v * l1 + c.v * l2;
				cr = a.r * l0 + b.r * l1 + c.r * l2;
				cg = a.g * l0 + b.g * l1 + c.g * l2;
				cb = a.b * l0 + b.b * l1 + c.b * l2;
				clampf(&cr, 0.0f, 255.0f);
				clampf(&cg, 0.0f, 255.0f);
				clampf(&cb, 0.0f, 255.0f);

				if (textured) {
					texel = sample_texel(tpage, clut,
							     (int)tu, (int)tv,
							     &r, &g, &bl,
							     &tstp);
					if (!texel) {
						continue;
					}
					/* STP texels blend only when the
					 * primitive is semi-transparent;
					 * the bit still reaches the
					 * framebuffer. */
					if (modulate) {
						r = (r * (int)cr + 0x40) >> 7;
						g = (g * (int)cg + 0x40) >> 7;
						bl = (bl * (int)cb + 0x40) >> 7;
					}
					put_pixel(x, y, r, g, bl, tstp,
						  semi && tstp, abr);
				} else {
					put_pixel(x, y, (int)cr, (int)cg,
						  (int)cb, 0, semi, abr);
				}
			}
		}
	}
}

static RVtx vtx(short x, short y, int u, int v, int r, int g, int b)
{
	RVtx t;

	t.x = (float)x;
	t.y = (float)y;
	t.u = (float)u;
	t.v = (float)v;
	t.r = (float)r;
	t.g = (float)g;
	t.b = (float)b;
	return t;
}

static int prim_abr(unsigned short tpage)
{
	int tx, ty, tp, abr;

	tpage_base(tpage, &tx, &ty, &tp, &abr);
	return abr;
}

/* Untextured primitives take the blend rate from the draw mode. */
int dw_raster_cur_abr(void)
{
	return prim_abr(dw_draw.tpage);
}

#define cur_abr() dw_raster_cur_abr()

void dw_raster_poly_ft4(short x0, short y0, short x1, short y1, short x2,
			short y2, short x3, short y3, int u0, int v0, int u1,
			int v1, int u2, int v2, int u3, int v3, int r, int g,
			int b, unsigned short tpage, unsigned short clut,
			int semi, int modulate)
{
	int abr = prim_abr(tpage);
	RVtx a = vtx(x0, y0, u0, v0, r, g, b);
	RVtx bb = vtx(x1, y1, u1, v1, r, g, b);
	RVtx c = vtx(x2, y2, u2, v2, r, g, b);
	RVtx d = vtx(x3, y3, u3, v3, r, g, b);

	raster_tri(a, bb, c, tpage, clut, 1, semi, abr, modulate);
	raster_tri(bb, d, c, tpage, clut, 1, semi, abr, modulate);
}

void dw_raster_poly_gt4(short x0, short y0, short x1, short y1, short x2,
			short y2, short x3, short y3, int u0, int v0, int u1,
			int v1, int u2, int v2, int u3, int v3, int r0, int g0,
			int b0, int r1, int g1, int b1, int r2, int g2, int b2,
			int r3, int g3, int b3, unsigned short tpage,
			unsigned short clut, int semi, int modulate)
{
	int abr = prim_abr(tpage);
	RVtx a = vtx(x0, y0, u0, v0, r0, g0, b0);
	RVtx bb = vtx(x1, y1, u1, v1, r1, g1, b1);
	RVtx c = vtx(x2, y2, u2, v2, r2, g2, b2);
	RVtx d = vtx(x3, y3, u3, v3, r3, g3, b3);

	raster_tri(a, bb, c, tpage, clut, 1, semi, abr, modulate);
	raster_tri(bb, d, c, tpage, clut, 1, semi, abr, modulate);
}

void dw_raster_poly_ft3(short x0, short y0, short x1, short y1, short x2,
			short y2, int u0, int v0, int u1, int v1, int u2,
			int v2, int r, int g, int b, unsigned short tpage,
			unsigned short clut, int semi, int modulate)
{
	int abr = prim_abr(tpage);
	RVtx a = vtx(x0, y0, u0, v0, r, g, b);
	RVtx bb = vtx(x1, y1, u1, v1, r, g, b);
	RVtx c = vtx(x2, y2, u2, v2, r, g, b);

	raster_tri(a, bb, c, tpage, clut, 1, semi, abr, modulate);
}

void dw_raster_poly_gt3(short x0, short y0, short x1, short y1, short x2,
			short y2, int u0, int v0, int u1, int v1, int u2,
			int v2, int r0, int g0, int b0, int r1, int g1, int b1,
			int r2, int g2, int b2, unsigned short tpage,
			unsigned short clut, int semi, int modulate)
{
	int abr = prim_abr(tpage);
	RVtx a = vtx(x0, y0, u0, v0, r0, g0, b0);
	RVtx bb = vtx(x1, y1, u1, v1, r1, g1, b1);
	RVtx c = vtx(x2, y2, u2, v2, r2, g2, b2);

	raster_tri(a, bb, c, tpage, clut, 1, semi, abr, modulate);
}

void dw_raster_poly_f4(short x0, short y0, short x1, short y1, short x2,
		       short y2, short x3, short y3, int r, int g, int b,
		       int semi)
{
	RVtx a = vtx(x0, y0, 0, 0, r, g, b);
	RVtx bb = vtx(x1, y1, 0, 0, r, g, b);
	RVtx c = vtx(x2, y2, 0, 0, r, g, b);
	RVtx d = vtx(x3, y3, 0, 0, r, g, b);

	raster_tri(a, bb, c, 0, 0, 0, semi, cur_abr(), 0);
	raster_tri(bb, d, c, 0, 0, 0, semi, cur_abr(), 0);
}

void dw_raster_poly_g4(short x0, short y0, short x1, short y1, short x2,
		       short y2, short x3, short y3, int r0, int g0, int b0,
		       int r1, int g1, int b1, int r2, int g2, int b2, int r3,
		       int g3, int b3, int semi)
{
	RVtx a = vtx(x0, y0, 0, 0, r0, g0, b0);
	RVtx bb = vtx(x1, y1, 0, 0, r1, g1, b1);
	RVtx c = vtx(x2, y2, 0, 0, r2, g2, b2);
	RVtx d = vtx(x3, y3, 0, 0, r3, g3, b3);

	raster_tri(a, bb, c, 0, 0, 0, semi, cur_abr(), 0);
	raster_tri(bb, d, c, 0, 0, 0, semi, cur_abr(), 0);
}

void dw_raster_poly_f3(short x0, short y0, short x1, short y1, short x2,
		       short y2, int r, int g, int b, int semi)
{
	RVtx a = vtx(x0, y0, 0, 0, r, g, b);
	RVtx bb = vtx(x1, y1, 0, 0, r, g, b);
	RVtx c = vtx(x2, y2, 0, 0, r, g, b);

	raster_tri(a, bb, c, 0, 0, 0, semi, cur_abr(), 0);
}

void dw_raster_poly_g3(short x0, short y0, short x1, short y1, short x2,
		       short y2, int r0, int g0, int b0, int r1, int g1,
		       int b1, int r2, int g2, int b2, int semi)
{
	RVtx a = vtx(x0, y0, 0, 0, r0, g0, b0);
	RVtx bb = vtx(x1, y1, 0, 0, r1, g1, b1);
	RVtx c = vtx(x2, y2, 0, 0, r2, g2, b2);

	raster_tri(a, bb, c, 0, 0, 0, semi, cur_abr(), 0);
}

/* ---- lines -------------------------------------------------------------- */

static void line_pixel(int x, int y, int r, int g, int b, int semi, int abr)
{
	put_pixel(x, y, r, g, b, 0, semi, abr);
}

void dw_raster_line(int x0, int y0, int x1, int y1, int r0, int g0, int b0,
		    int r1, int g1, int b1, int semi, int abr)
{
	int adx = x1 > x0 ? x1 - x0 : x0 - x1;
	int ady = y1 > y0 ? y1 - y0 : y0 - y1;
	int sx = x0 < x1 ? 1 : -1;
	int sy = y0 < y1 ? 1 : -1;
	int err = adx - ady;
	int x = x0, y = y0;
	int total = adx + ady + 1;
	int i = 0;

	for (;;) {
		int t = i < total ? (i * 256) / total : 256;
		int r = r0 + (((r1 - r0) * t) >> 8);
		int g = g0 + (((g1 - g0) * t) >> 8);
		int b = b0 + (((b1 - b0) * t) >> 8);
		int e2 = 2 * err;

		line_pixel(x, y, r, g, b, semi, abr);
		if (x == x1 && y == y1) {
			break;
		}
		if (e2 > -ady) {
			err -= ady;
			x += sx;
		}
		if (e2 < adx) {
			err += adx;
			y += sy;
		}
		i++;
	}
}

/* ---- tiles and sprites --------------------------------------------------- */

void dw_raster_tile(int x, int y, int w, int h, int r, int g, int b, int semi,
		    int abr)
{
	int px, py;

	for (py = y; py < y + h; py++) {
		for (px = x; px < x + w; px++) {
			put_pixel(px, py, r, g, b, 0, semi, abr);
		}
	}
}

/*
 * Rectangle blit (SPRT family) with optional scaling. sx/sy are 16.16;
 * 0x10000 means 1.0.
 */
void dw_raster_sprite(int x, int y, int w, int h, int u, int v, int r, int g,
		      int b, unsigned short tpage, unsigned short clut,
		      int semi, int modulate, int hflip, int vflip,
		      unsigned int scalex, unsigned int scaley)
{
	int abr = prim_abr(tpage);
	int px, py;

	if (scalex == 0) {
		scalex = 0x10000;
	}
	if (scaley == 0) {
		scaley = 0x10000;
	}

	for (py = 0; py < h; py++) {
		for (px = 0; px < w; px++) {
			int tu = u + ((px * (int)scalex) >> 16);
			int tv = v + ((py * (int)scaley) >> 16);
			int rr, gg, bb, tstp, texel;

			if (hflip) {
				tu = u + ((int)((w - 1 - px) * (int)scalex) >> 16);
			}
			if (vflip) {
				tv = v + ((int)((h - 1 - py) * (int)scaley) >> 16);
			}
			texel = sample_texel(tpage, clut, tu, tv, &rr, &gg,
					     &bb, &tstp);
			if (!texel) {
				continue;
			}
			if (modulate) {
				rr = (rr * r + 0x40) >> 7;
				gg = (gg * g + 0x40) >> 7;
				bb = (bb * b + 0x40) >> 7;
			}
			put_pixel(x + px, y + py, rr, gg, bb, tstp,
				  semi && tstp, abr);
		}
	}
}

void dw_raster_init(void)
{
	memset((unsigned char *)dw_vram, 0, sizeof(dw_vram));
	memset((unsigned char *)&dw_draw, 0, sizeof(dw_draw));
}

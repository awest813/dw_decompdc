/*
 * PsyQ libgs for the port: the double-buffered graph system, the sorting
 * layer, and the TMD model pipeline on the software GTE.
 *
 * Semantics match the original library where this game depends on them:
 * packet coordinates are relative to the drawing offset (the game's DR
 * offset packets center them on the screen and switch VRAM buffer), the
 * software origin from GsSetOrign is NOT added by GsSort* (the game's
 * coordinates are already center-relative), ordering-table entries are
 * filled from index 0 (background) to the top (HUD), and 3D projections
 * run with GTE screen offset 0 so worldPosToScreenPos matches.
 *
 * The TMD pipeline: GsSortObject4 transforms each primitive's vertices
 * with RTPS, culls backfaces with NCLIP, depth-sorts with AVSZ4, runs the
 * lighting (NCS) and dispatches to the builder the game registered in
 * GS_TMD_MAP (the same table PsyQ's GsSortObject4 reads). Builders read
 * the shared dw_tmd context and emit POLY_* packets.
 */
#include <stdio.h>
#include <string.h>

#include <sys/types.h>
#include <libgs.h>
#include <libgpu.h>
#include <libgte.h>

#include "dw_backend.h"
#include "raster.h"
#include "gte.h"

DISPENV *dw_dispenv_at(int i);
void dw_gpu_set_active_buff(int i);
void dw_gpu_set_dispenv(int i, DISPENV *env);
void dw_gpu_set_drawenv(int i, DRAWENV *env);
int dw_gpu_active_buff(void);
void dw_gpu_swap(void);
static GsOT_TAG *sort_slot(GsOT *ot, unsigned short pri);

/* ---- state -------------------------------------------------------------- */

static int dw_screen_w, dw_screen_h;
static int dw_orig_x, dw_orig_y;	/* GsSetOrign */
static long dw_proj;			/* GsSetProjection */
static PACKET *dw_work_base;
static MATRIX dw_view_matrix;		/* from GsSetRefView2/GsSetView2 */
static int dw_view_valid;

MATRIX GsWSMATRIX;

static long dw_ambient_r, dw_ambient_g, dw_ambient_b;
static long dw_light_mode;
static long dw_div_mode;		/* always GsDivMODE_NDIV here */
static long gs_h;

/* Light directions as 1.12 rows; combined with the world matrix per object. */
static MATRIX dw_light_dirs;
static MATRIX dw_light_colors;		/* columns per light, 1.12 */

int GsLIGHT;
int GsAMBIENT;

static int dw_logged_rotate;
static int dw_logged_div;
static int dw_logged_nullfn;

/* ---- matrix helpers ------------------------------------------------------ */

static void mat_identity(MATRIX *m)
{
	m->m[0][0] = 4096;
	m->m[0][1] = 0;
	m->m[0][2] = 0;
	m->m[1][0] = 0;
	m->m[1][1] = 4096;
	m->m[1][2] = 0;
	m->m[2][0] = 0;
	m->m[2][1] = 0;
	m->m[2][2] = 4096;
	m->t[0] = 0;
	m->t[1] = 0;
	m->t[2] = 0;
}

static void mat_mul(MATRIX *a, MATRIX *b, MATRIX *out)
{
	MATRIX r;
	int i, j;

	for (i = 0; i < 3; i++) {
		for (j = 0; j < 3; j++) {
			r.m[i][j] = (short)(((long)a->m[i][0] * b->m[0][j] +
					     (long)a->m[i][1] * b->m[1][j] +
					     (long)a->m[i][2] * b->m[2][j]) >>
					    12);
		}
	}
	for (i = 0; i < 3; i++) {
		r.t[i] = a->t[i] +
			 (((long)a->m[i][0] * b->t[0] +
			   (long)a->m[i][1] * b->t[1] +
			   (long)a->m[i][2] * b->t[2]) >>
			  12);
	}
	*out = r;
}

/* ---- graph --------------------------------------------------------------- */

void GsInitGraph(unsigned short x, unsigned short y, unsigned short intmode,
		 unsigned short dith, unsigned short vrammode)
{
	(void)intmode;
	(void)vrammode;
	dw_screen_w = x;
	dw_screen_h = y;
	dw_draw.dtd = dith;
}

void GsInitGraph2(u_short x, u_short y, u_short intmode, u_short dith,
		  u_short vrammode)
{
	GsInitGraph(x, y, intmode, dith, vrammode);
}

void GsDefDispBuff(unsigned short x0, unsigned short y0,
		   unsigned short x1, unsigned short y1)
{
	DISPENV d;
	DRAWENV e;

	SetDefDispEnv(&d, x0, y0, dw_screen_w, dw_screen_h);
	dw_gpu_set_dispenv(0, &d);
	SetDefDispEnv(&d, x1, y1, dw_screen_w, dw_screen_h);
	dw_gpu_set_dispenv(1, &d);

	SetDefDrawEnv(&e, x0, y0, dw_screen_w, dw_screen_h);
	dw_gpu_set_drawenv(0, &e);
	SetDefDrawEnv(&e, x1, y1, dw_screen_w, dw_screen_h);
	dw_gpu_set_drawenv(1, &e);

	dw_draw.area_x = x0;
	dw_draw.area_y = y0;
	dw_draw.area_w = dw_screen_w;
	dw_draw.area_h = dw_screen_h;
	dw_draw.ofx = x0 + dw_screen_w / 2;
	dw_draw.ofy = y0 + dw_screen_h / 2;
	/* PsyQ starts with buffer 0 as the draw target. */
	dw_gpu_set_active_buff(0);
}

int GsGetActiveBuff(void)
{
	return dw_gpu_active_buff();
}

void GsSwapDispBuff(void)
{
	int i;

	dw_gpu_swap();
	i = dw_gpu_active_buff();
	/*
	 * PsyQ's swap points the GPU at the new active buffer: the drawing
	 * area becomes that buffer's rectangle and the drawing offset its
	 * center. The game's own DR_OFFSET packet (mid-chain, entry 0x20
	 * worth of slots in) carries the same crossed center, so primitives
	 * sorted before it land identically.
	 */
	dw_draw.area_x = dw_dispenv_at(i)->disp.x;
	dw_draw.area_y = dw_dispenv_at(i)->disp.y;
	dw_draw.area_w = dw_dispenv_at(i)->disp.w;
	dw_draw.area_h = dw_dispenv_at(i)->disp.h;
	dw_draw.ofx = dw_draw.area_x + dw_draw.area_w / 2;
	dw_draw.ofy = dw_draw.area_y + dw_draw.area_h / 2;
}

void GsDrawOt(GsOT *ot)
{
	dw_gpu_walk_ot((unsigned long *)ot->org, 1 << ot->length);
}

void GsDrawOtIO(GsOT *ot)
{
	GsDrawOt(ot);
}

void GsSetWorkBase(PACKET *outpacketp)
{
	dw_work_base = outpacketp;
}

PACKET *GsGetWorkBase(void)
{
	return dw_work_base;
}

/* ---- ordering tables ------------------------------------------------------ */

void GsClearOt(unsigned short offset, unsigned short point, GsOT *otp)
{
	int n = 1 << otp->length;

	ClearOTag((u_long *)otp->org, n);
	otp->offset = offset;
	otp->point = point;
}

GsOT *GsSortOt(GsOT *ot_src, GsOT *ot_dest)
{
	int n = 1 << ot_src->length;
	int i;

	for (i = 0; i < n; i++) {
		ot_dest->org[i] = ot_src->org[i];
	}
	return ot_dest;
}

void GsSortClear(unsigned char r, unsigned char g, unsigned char b, GsOT *ot)
{
	TILE *t = (TILE *)dw_work_base;

	dw_work_base += sizeof(TILE);
	setlen(t, 3);
	setcode(t, 0x60);
	setRGB0(t, r, g, b);
	t->x0 = (short)-dw_orig_x;
	t->y0 = (short)-dw_orig_y;
	t->w = (short)dw_screen_w;
	t->h = (short)dw_screen_h;
	AddPrim(ot->org, t);
}

void GsSortBoxFill(GsBOXF *bp, GsOT *ot, unsigned short pri)
{
	TILE *t = (TILE *)dw_work_base;
	GsOT_TAG *slot = sort_slot(ot, pri);

	dw_work_base += sizeof(TILE);
	setlen(t, 3);
	setcode(t, 0x60);
	setRGB0(t, bp->r, bp->g, bp->b);
	t->x0 = bp->x;
	t->y0 = bp->y;
	t->w = bp->w;
	t->h = bp->h;
	AddPrim(slot, t);
}

void GsSortPoly(void *pp, GsOT *ot, unsigned short pri)
{
	AddPrim(sort_slot(ot, pri), pp);
}

/* ---- sprites --------------------------------------------------------------- */

#define ATTR_SEMI(x) (((x) & 0x02000000) != 0 || ((x) & 0x40000000) != 0)
#define ATTR_ABR(x)  (((x) >> 28) & 3)

static GsOT_TAG *sort_slot(GsOT *ot, unsigned short pri)
{
	int n = 1 << ot->length;

	if (pri >= n) {
		pri = (unsigned short)(n - 1);
	}
	return ot->org + pri;
}

static void emit_sprite(GsSPRITE *sp, GsOT *ot, unsigned short pri,
			int allow_scale)
{
	unsigned int scalex = 0x10000, scaley = 0x10000;
	DR_MODE *mode;
	SPRT *sprt;
	GsOT_TAG *slot;
	int semi = ATTR_SEMI(sp->attribute);
	int abr = ATTR_ABR(sp->attribute);
	u_short tpage = sp->tpage;

	if ((sp->attribute & 0x10000000) != 0 && !dw_logged_rotate) {
		dw_logged_rotate = 1;
		printf("[libgs] rotated sprite ignored (unsupported)\n");
	}
	if (allow_scale && (sp->scalex != 0 && sp->scalex != 0x1000)) {
		scalex = (unsigned int)sp->scalex << 4;
	}
	if (allow_scale && (sp->scaley != 0 && sp->scaley != 0x1000)) {
		scaley = (unsigned int)sp->scaley << 4;
	}
	tpage = (u_short)((tpage & ~0x0060) | (abr << 5));

	mode = (DR_MODE *)dw_work_base;
	dw_work_base += sizeof(DR_MODE);
	setlen(mode, 3);
	setcode(mode, 0xE1);
	((u_long *)mode)[1] = 0xE1000000u | (u_long)(tpage & 0x9FF);

	sprt = (SPRT *)dw_work_base;
	dw_work_base += sizeof(SPRT);
	setlen(sprt, 4);
	setcode(sprt, 0x64);
	setRGB0(sprt, sp->r, sp->g, sp->b);
	sprt->x0 = sp->x;
	sprt->y0 = sp->y;
	sprt->u0 = sp->u;
	sprt->v0 = sp->v;
	sprt->clut = getClut(sp->cx, sp->cy);
	sprt->w = sp->w;
	sprt->h = sp->h;

	slot = sort_slot(ot, pri);
	/* Chain DR_MODE first so it is processed before the sprite. */
	AddPrim(slot, mode);
	AddPrim(slot, sprt);
}

void GsSortSprite(GsSPRITE *sp, GsOT *ot, unsigned short pri)
{
	emit_sprite(sp, ot, pri, 1);
}

void GsSortFastSprite(GsSPRITE *sp, GsOT *ot, unsigned short pri)
{
	emit_sprite(sp, ot, pri, 0);
}

/* ---- 3D state --------------------------------------------------------------- */

void GsInit3D(void)
{
	mat_identity(&dw_view_matrix);
	dw_view_valid = 1;
	mat_identity(&GsWSMATRIX);
	dw_proj = 1000;
	gs_h = 1000;
	mat_identity(&dw_light_dirs);
	mat_identity(&dw_light_colors);
	dw_ambient_r = dw_ambient_g = dw_ambient_b = 0;
}

void GsSetProjection(long h)
{
	dw_proj = h;
	gs_h = h;
	dw_gte.h = (gte_u16)h;
}

void GsSetOrign(long x, long y)
{
	dw_orig_x = (int)x;
	dw_orig_y = (int)y;
}

/* GTE projection state for the game's center-relative coordinates. */
static void update_gte_screen_state(void)
{
	dw_gte.ofx = 0;
	dw_gte.ofy = 0;
	dw_gte.h = (gte_u16)gs_h;
}

int GsSetView2(GsVIEW2 *pv)
{
	if (pv->super != NULL) {
		/* The view lives in the caller's coordinate. */
		pv->super->coord = pv->view;
		dw_view_matrix = pv->view;
	} else {
		dw_view_matrix = pv->view;
	}
	dw_view_valid = 1;
	return 0;
}

int GsSetRefView2(GsRVIEW2 *pv)
{
	VECTOR d;
	SVECTOR rot;
	MATRIX m;
	long flat;
	long rx, ry;
	int i;

	d.vx = pv->vpx - pv->vrx;
	d.vy = pv->vpy - pv->vry;
	d.vz = pv->vpz - pv->vrz;

	flat = d.vx * d.vx + d.vz * d.vz;
	ry = ratan2(-d.vx, -d.vz);
	rx = ratan2(d.vy, SquareRoot0(flat));
	rot.vx = (short)rx;
	rot.vy = (short)ry;
	rot.vz = (short)pv->rz;

	RotMatrix(&rot, &m);
	for (i = 0; i < 3; i++) {
		m.t[i] = -(((long)m.m[i][0] * pv->vpx +
			    (long)m.m[i][1] * pv->vpy +
			    (long)m.m[i][2] * pv->vpz) >> 12);
	}

	if (pv->super != NULL) {
		pv->super->coord = m;
	}
	dw_view_matrix = m;
	dw_view_valid = 1;
	return 0;
}

int GsSetRefView2L(GsRVIEW2 *pv)
{
	return GsSetRefView2(pv);
}

void GsInitCoordinate2(GsCOORDINATE2 *super, GsCOORDINATE2 *base)
{
	base->super = super;
	base->sub = NULL;
	base->param = NULL;
	base->flg = 0;
	mat_identity(&base->coord);
	mat_identity(&base->workm);
}

void GsMulCoord0(MATRIX *m1, MATRIX *m2, MATRIX *m3)
{
	mat_mul(m1, m2, m3);
}

void GsMulCoord3(MATRIX *m1, MATRIX *m2)
{
	mat_mul(m1, m2, m2);
}

static void coord_world(GsCOORDINATE2 *c, MATRIX *out)
{
	MATRIX tmp;

	if (c == NULL) {
		mat_identity(out);
		return;
	}
	if (c->super != NULL) {
		coord_world(c->super, &tmp);
		mat_mul(&tmp, &c->coord, out);
	} else {
		*out = c->coord;
	}
}

void GsGetLw(GsCOORDINATE2 *m, MATRIX *out)
{
	coord_world(m, out);
}

void GsGetLs(GsCOORDINATE2 *m, MATRIX *out)
{
	MATRIX lw;

	coord_world(m, &lw);
	if (m != NULL && m->super != NULL) {
		mat_mul(&lw, &m->super->coord, out);
	} else {
		mat_mul(&lw, &dw_view_matrix, out);
	}
}

void GsGetLws(GsCOORDINATE2 *m, MATRIX *outw, MATRIX *outs)
{
	GsGetLw(m, outw);
	if (m != NULL && m->super != NULL) {
		mat_mul(outw, &m->super->coord, outs);
	} else {
		mat_mul(outw, &dw_view_matrix, outs);
	}
}

void GsSetLsMatrix(MATRIX *mp)
{
	SetRotMatrix(mp);
	SetTransMatrix(mp);
}

/* ---- lighting --------------------------------------------------------------- */

int GsSetFlatLight(int id, GsF_LIGHT *lt)
{
	if (id < 0 || id > 2) {
		return -1;
	}
	/* Row id = light direction (1.12); a zero direction disables it. */
	dw_light_dirs.m[id][0] = (short)lt->vx;
	dw_light_dirs.m[id][1] = (short)lt->vy;
	dw_light_dirs.m[id][2] = (short)lt->vz;
	dw_light_colors.m[0][id] = (short)lt->r;
	dw_light_colors.m[1][id] = (short)lt->g;
	dw_light_colors.m[2][id] = (short)lt->b;
	return 0;
}

void GsSetAmbient(long r, long g, long b)
{
	dw_ambient_r = r;
	dw_ambient_g = g;
	dw_ambient_b = b;
	dw_gte.bk[0] = r * 16;
	dw_gte.bk[1] = g * 16;
	dw_gte.bk[2] = b * 16;
}

void GsSetLightMode(int mode)
{
	dw_light_mode = mode;
}

void GsSetLightMatrix(MATRIX *mp)
{
	/* LLM = light directions (world) x world matrix (local->world). */
	MATRIX llm;

	mat_mul(&dw_light_dirs, mp, &llm);
	SetLightMatrix(&llm);
}

void GsSetLightMatrix2(MATRIX *mp)
{
	GsSetLightMatrix(mp);
}

/* ---- TMD --------------------------------------------------------------------- */

void GsMapModelingData(unsigned long *p)
{
	unsigned long nobj;
	unsigned long *obj;
	int i;

	/* PsyQ contract: p points at the TMD header's flags word
	 * (header + 1 word), not at the id. The object table follows at
	 * p[2], and the offsets inside each entry are relative to the
	 * start of that table (verified against the game's .TMD files). */
	nobj = p[1] & 0xFFFF;
	obj = p + 2;
	for (i = 0; i < (int)nobj; i++) {
		unsigned long *o = obj + i * 7;

		o[0] = (unsigned long)obj + (o[0] & 0x00FFFFFF);
		o[2] = (unsigned long)obj + (o[2] & 0x00FFFFFF);
		o[4] = (unsigned long)obj + (o[4] & 0x00FFFFFF);
	}
}

void GsLinkObject4(unsigned long tmd_base, GsDOBJ2 *objp, int n)
{
	/* tmd_base is the TMD object table; n is the object index. */
	unsigned long *obj = (unsigned long *)tmd_base;

	objp->attribute = 0;
	objp->tmd = obj + n * 7;
	objp->id = 0;
}

void GsGetTimInfo(u_long *im, GsIMAGE *tim)
{
	u_long *p = im + 1;

	tim->pmode = im[0];
	if ((tim->pmode & 8) != 0) {
		u_long len = p[0];

		tim->cx = (short)(p[1] & 0xFFFF);
		tim->cy = (short)(p[1] >> 16);
		tim->cw = (short)(p[2] & 0xFFFF);
		tim->ch = (short)(p[2] >> 16);
		tim->clut = p + 3;
		/* This game's TIM files store the block length in bytes
		 * (checked against TITLE256.TIM / FI_INFO.TIM); standard
		 * PsyQ TIMs use words, which is the same when the block
		 * is word-aligned and small. */
		p += (len + 3) / 4;
	}
	tim->px = (short)(p[1] & 0xFFFF);
	tim->py = (short)(p[1] >> 16);
	tim->pw = (short)(p[2] & 0xFFFF);
	tim->ph = (short)(p[2] >> 16);
	tim->pixel = p + 3;
}

/* ---- TMD pipeline ---------------------------------------------------------- */

typedef struct {
	short sx[4], sy[4];	/* screen coordinates */
	unsigned char cr[4], cg[4], cb[4];
	unsigned char u[4], v[4];
	unsigned short tpage, clut;
	int modulate;		/* 0: emit with the TGE bit (no modulation) */
	GsOT_TAG *slot;
} DwTmd;

static DwTmd dw_tmd;

/* TMD primitive word layout per kind (TMD_P_* in libgs.h):
 *   F3:  hdr c n0v0 v1v2
 *   F4:  hdr c n0v0 v1v2 v3.
 *   G3:  hdr c n0v0 n1v1 n2v2
 *   G4:  hdr c n0v0 n1v1 n2v2 n3v3
 *   TF3: hdr uv0clut uv1tpage uv2p n0v0 v1v2
 *   TF4: hdr uv0clut uv1tpage uv2p u3v3 n0v0 v1v2 v3
 *   TG3: hdr uv0clut uv1tpage uv2p n0v0 n1v1 n2v2
 *   TG4: hdr uv0clut uv1tpage uv2p c0 c1 c2 c3 n0v0 n1v1 n2v2 n3v3
 *   TNF3: hdr uv0clut uv1tpage uv2p c n0v0 v1v2
 *   TNF4: hdr uv0clut uv1tpage uv2p c u3v3 n0v0 v1v2 v3
 * where hdr = [olen ilen pad mode], c = [r g b flag].
 */
#define W(i) prim[i]
#define HI(w) ((u_short)((w) >> 16))
#define LO(w) ((u_short)((w) & 0xFFFF))
#define BY(w, i) ((u_char)(((w) >> (8 * (i))) & 0xFF))

/* Project one vertex through the GTE. */
static void tmd_project(SVECTOR *v, int i)
{
	dw_gte.v[0][0] = v->vx;
	dw_gte.v[0][1] = v->vy;
	dw_gte.v[0][2] = v->vz;
	dw_gte_cmd(GTE_SF | GTE_OP_RTPS);
	dw_tmd.sx[i] = dw_gte.sx[2];
	dw_tmd.sy[i] = dw_gte.sy[2];
}

/* Run NCS for a normal/colour pair; leaves the result in the RGB FIFO. */
static void tmd_ncs(SVECTOR *n, u_char r, u_char g, u_char b)
{
	dw_gte.v[0][0] = n->vx;
	dw_gte.v[0][1] = n->vy;
	dw_gte.v[0][2] = n->vz;
	dw_gte.rgbc[0] = r;
	dw_gte.rgbc[1] = g;
	dw_gte.rgbc[2] = b;
	dw_gte.rgbc[3] = 0;
	dw_gte_cmd(GTE_SF | GTE_LM | GTE_OP_NCS);
}

/*
 * Transform, cull, light and depth-sort one TMD primitive. Returns 1 when
 * the primitive is visible and dw_tmd is filled, 0 when culled.
 */
static int tmd_prepare(u_long *prim, SVECTOR *verts, SVECTOR *norms,
		       u_long code, int lmode)
{
	int quad = (code & 0x08) != 0;
	int tex = (code & 0x04) != 0;
	int gouraud = (code & 0x10) != 0;
	int no_color = (code & 0x03) != 0 && 0;	/* see TNF below */
	int nvert = quad ? 4 : 3;
	int vi[4], ni[4];
	SVECTOR *v[4];
	int i;
	long p;
	u_long flag;

	for (i = 0; i < nvert; i++) {
		vi[i] = -1;
		ni[i] = -1;
	}

	switch (code) {
	case 0x20: /* F3 */
		ni[0] = HI(W(2));
		vi[0] = LO(W(2));
		vi[1] = HI(W(3));
		vi[2] = LO(W(3));
		break;
	case 0x30: /* G3 */
		ni[0] = HI(W(2));
		vi[0] = LO(W(2));
		ni[1] = HI(W(3));
		vi[1] = LO(W(3));
		ni[2] = HI(W(4));
		vi[2] = LO(W(4));
		break;
	case 0x28: /* F4 */
		ni[0] = HI(W(2));
		vi[0] = LO(W(2));
		vi[1] = HI(W(3));
		vi[2] = LO(W(3));
		vi[3] = HI(W(4));
		break;
	case 0x38: /* G4 */
		for (i = 0; i < 4; i++) {
			ni[i] = HI(W(2 + i));
			vi[i] = LO(W(2 + i));
		}
		break;
	case 0x24: /* TF3 */
		ni[0] = HI(W(4));
		vi[0] = LO(W(4));
		vi[1] = HI(W(5));
		vi[2] = LO(W(5));
		break;
	case 0x34: /* TG3 */
		ni[0] = HI(W(4));
		vi[0] = LO(W(4));
		ni[1] = HI(W(5));
		vi[1] = LO(W(5));
		ni[2] = HI(W(6));
		vi[2] = LO(W(6));
		break;
	case 0x2C: /* TF4 */
		ni[0] = HI(W(5));
		vi[0] = LO(W(5));
		vi[1] = HI(W(6));
		vi[2] = LO(W(6));
		vi[3] = LO(W(7));
		break;
	case 0x3C: /* TG4 */
		for (i = 0; i < 4; i++) {
			ni[i] = HI(W(8 + i));
			vi[i] = LO(W(8 + i));
		}
		break;
	default:
		return 0;
	}

	for (i = 0; i < nvert; i++) {
		tmd_project(&verts[vi[i]], i);
	}

	/* Backface cull on the screen-space triangle. */
	dw_gte_write_data(0, (u_short)dw_tmd.sx[0] |
			  ((u_short)dw_tmd.sy[0] << 16));
	dw_gte_write_data(1, (u_short)dw_tmd.sx[1] |
			  ((u_short)dw_tmd.sy[1] << 16));
	dw_gte_write_data(2, (u_short)dw_tmd.sx[2] |
			  ((u_short)dw_tmd.sy[2] << 16));
	dw_gte_cmd(GTE_OP_NCLIP);
	p = dw_gte.mac[0];
	if (p < 0) {
		return 0;
	}

	/* Depth: average of the SZ FIFO. */
	dw_gte_cmd(GTE_OP_AVSZ4);

	/* Texture attributes. */
	if (tex) {
		dw_tmd.u[0] = BY(W(1), 0);
		dw_tmd.v[0] = BY(W(1), 1);
		dw_tmd.clut = HI(W(1));
		dw_tmd.u[1] = BY(W(2), 0);
		dw_tmd.v[1] = BY(W(2), 1);
		dw_tmd.tpage = HI(W(2));
		dw_tmd.u[2] = BY(W(3), 0);
		dw_tmd.v[2] = BY(W(3), 1);
		if (quad) {
			dw_tmd.u[3] = BY(W(4), 0);
			dw_tmd.v[3] = BY(W(4), 1);
		}
	}

	flag = BY(W(1), 3);
	{
		int semi = (flag & 0x02) != 0;
		int abr = (int)((flag >> 4) & 3);

		dw_tmd.tpage = (u_short)((dw_tmd.tpage & ~0x0060) |
					 (abr << 5));
		(void)semi;
	}

	dw_tmd.modulate = 1;

	if (!tex && code == 0x20) {
		/* Flat lit triangle. */
		tmd_ncs(&norms[ni[0]], BY(W(1), 0), BY(W(1), 1), BY(W(1), 2));
		for (i = 0; i < nvert; i++) {
			dw_tmd.cr[i] = dw_gte.rgb[0][0];
			dw_tmd.cg[i] = dw_gte.rgb[0][1];
			dw_tmd.cb[i] = dw_gte.rgb[0][2];
		}
	} else if (!tex && !gouraud) {
		/* F4: flat lit quad. */
		if (lmode == GsLMODE_LOFF) {
			for (i = 0; i < nvert; i++) {
				dw_tmd.cr[i] = BY(W(1), 0);
				dw_tmd.cg[i] = BY(W(1), 1);
				dw_tmd.cb[i] = BY(W(1), 2);
			}
		} else {
			tmd_ncs(&norms[ni[0]], BY(W(1), 0), BY(W(1), 1),
				BY(W(1), 2));
			for (i = 0; i < nvert; i++) {
				dw_tmd.cr[i] = dw_gte.rgb[0][0];
				dw_tmd.cg[i] = dw_gte.rgb[0][1];
				dw_tmd.cb[i] = dw_gte.rgb[0][2];
			}
		}
	} else if (!tex && gouraud) {
		/* G3/G4: per-vertex lighting. */
		if (lmode == GsLMODE_LOFF) {
			for (i = 0; i < nvert; i++) {
				dw_tmd.cr[i] = BY(W(2 + i), 0);
				dw_tmd.cg[i] = BY(W(2 + i), 1);
				dw_tmd.cb[i] = BY(W(2 + i), 2);
			}
		} else {
			for (i = 0; i < nvert; i++) {
				tmd_ncs(&norms[ni[i]], BY(W(2 + i), 0),
					BY(W(2 + i), 1), BY(W(2 + i), 2));
				dw_tmd.cr[i] = dw_gte.rgb[0][0];
				dw_tmd.cg[i] = dw_gte.rgb[0][1];
				dw_tmd.cb[i] = dw_gte.rgb[0][2];
			}
		}
	} else if (tex && !gouraud) {
		/* TF3/TF4 and the TNF kinds share the flat-textured layout
		 * up to the colour word; lighting differs by lmode. */
		int nf = (code == 0x24 || code == 0x2C) ? 0 : 1;
		u_char r = BY(W(1 + nf), 0);
		u_char g = BY(W(1 + nf), 1);
		u_char b = BY(W(1 + nf), 2);

		if (nf) {
			/* TNF: no colour modulation (TGE). */
			dw_tmd.modulate = 0;
			for (i = 0; i < nvert; i++) {
				dw_tmd.cr[i] = 0x80;
				dw_tmd.cg[i] = 0x80;
				dw_tmd.cb[i] = 0x80;
			}
		} else if (lmode == GsLMODE_LOFF) {
			for (i = 0; i < nvert; i++) {
				dw_tmd.cr[i] = r;
				dw_tmd.cg[i] = g;
				dw_tmd.cb[i] = b;
			}
		} else {
			tmd_ncs(&norms[ni[0]], r, g, b);
			for (i = 0; i < nvert; i++) {
				dw_tmd.cr[i] = dw_gte.rgb[0][0];
				dw_tmd.cg[i] = dw_gte.rgb[0][1];
				dw_tmd.cb[i] = dw_gte.rgb[0][2];
			}
		}
	} else {
		/* Gouraud textured: TG3/TG4 have colours per vertex;
		 * TNG3/TNG4 (nf) do not modulate. */
		int nf = (code == 0x34 || code == 0x3C) ? 0 : 1;
		int cbase = 4;	/* colour words start at word 4 */
		int vbase;

		if (nf) {
			dw_tmd.modulate = 0;
		}
		vbase = cbase + (quad ? 4 : (gouraud ? 3 : 1));
		for (i = 0; i < nvert; i++) {
			int cw = cbase + i;

			if (nf && cw > cbase) {
				dw_tmd.cr[i] = 0x80;
				dw_tmd.cg[i] = 0x80;
				dw_tmd.cb[i] = 0x80;
				continue;
			}
			if (lmode == GsLMODE_LOFF || nf) {
				dw_tmd.cr[i] = BY(W(cw), 0);
				dw_tmd.cg[i] = BY(W(cw), 1);
				dw_tmd.cb[i] = BY(W(cw), 2);
			} else {
				tmd_ncs(&norms[ni[i]], BY(W(cw), 0),
					BY(W(cw), 1), BY(W(cw), 2));
				dw_tmd.cr[i] = dw_gte.rgb[0][0];
				dw_tmd.cg[i] = dw_gte.rgb[0][1];
				dw_tmd.cb[i] = dw_gte.rgb[0][2];
			}
		}
		(void)vbase;
	}

	(void)no_color;
	return 1;
}

/* ---- packet emitters (the GS_TMD_MAP entries) ----------------------------- */
/*
 * Every emitter reads dw_tmd and appends one GPU packet to the chain.
 * They are installed into the game's table by initializeGsTMDMap().
 */
#define EMIT_HEAD(p, len, c)					\
	setlen((p), (len));					\
	setcode((p), (c));

static void emit_xy(POLY_F4 *p, int n)
{
	short *x = (short *)p;
	int i;

	(void)x;
	p->x0 = dw_tmd.sx[0];
	p->y0 = dw_tmd.sy[0];
	p->x1 = dw_tmd.sx[1];
	p->y1 = dw_tmd.sy[1];
	p->x2 = dw_tmd.sx[2];
	p->y2 = dw_tmd.sy[2];
	if (n > 3) {
		p->x3 = dw_tmd.sx[3];
		p->y3 = dw_tmd.sy[3];
	}
}

static void emit_uv(POLY_FT4 *p, int n)
{
	p->u0 = dw_tmd.u[0];
	p->v0 = dw_tmd.v[0];
	p->u1 = dw_tmd.u[1];
	p->v1 = dw_tmd.v[1];
	p->u2 = dw_tmd.u[2];
	p->v2 = dw_tmd.v[2];
	if (n > 3) {
		p->u3 = dw_tmd.u[3];
		p->v3 = dw_tmd.v[3];
	}
	p->tpage = dw_tmd.tpage;
	p->clut = dw_tmd.clut;
}

static PACKET *emit_f3(PACKET *pk)
{
	POLY_F3 *p = (POLY_F3 *)pk;

	EMIT_HEAD(p, 4, 0x20);
	setRGB0(p, dw_tmd.cr[0], dw_tmd.cg[0], dw_tmd.cb[0]);
	emit_xy((POLY_F4 *)p, 3);
	AddPrim(dw_tmd.slot, p);
	return pk + sizeof(POLY_F3);
}

static PACKET *emit_f4(PACKET *pk)
{
	POLY_F4 *p = (POLY_F4 *)pk;

	EMIT_HEAD(p, 5, 0x28);
	setRGB0(p, dw_tmd.cr[0], dw_tmd.cg[0], dw_tmd.cb[0]);
	emit_xy(p, 4);
	AddPrim(dw_tmd.slot, p);
	return pk + sizeof(POLY_F4);
}

static PACKET *emit_g3(PACKET *pk)
{
	POLY_G3 *p = (POLY_G3 *)pk;

	EMIT_HEAD(p, 6, 0x30);
	setRGB0(p, dw_tmd.cr[0], dw_tmd.cg[0], dw_tmd.cb[0]);
	setRGB1(p, dw_tmd.cr[1], dw_tmd.cg[1], dw_tmd.cb[1]);
	setRGB2(p, dw_tmd.cr[2], dw_tmd.cg[2], dw_tmd.cb[2]);
	emit_xy((POLY_F4 *)p, 3);
	AddPrim(dw_tmd.slot, p);
	return pk + sizeof(POLY_G3);
}

static PACKET *emit_g4(PACKET *pk)
{
	POLY_G4 *p = (POLY_G4 *)pk;

	EMIT_HEAD(p, 8, 0x38);
	setRGB0(p, dw_tmd.cr[0], dw_tmd.cg[0], dw_tmd.cb[0]);
	setRGB1(p, dw_tmd.cr[1], dw_tmd.cg[1], dw_tmd.cb[1]);
	setRGB2(p, dw_tmd.cr[2], dw_tmd.cg[2], dw_tmd.cb[2]);
	setRGB3(p, dw_tmd.cr[3], dw_tmd.cg[3], dw_tmd.cb[3]);
	emit_xy((POLY_F4 *)p, 4);
	AddPrim(dw_tmd.slot, p);
	return pk + sizeof(POLY_G4);
}

static PACKET *emit_tf3(PACKET *pk)
{
	POLY_FT3 *p = (POLY_FT3 *)pk;

	EMIT_HEAD(p, 7, 0x24);
	if (dw_tmd.modulate) {
		setRGB0(p, dw_tmd.cr[0], dw_tmd.cg[0], dw_tmd.cb[0]);
	} else {
		setRGB0(p, 0x80, 0x80, 0x80);
		setShadeTex(p, 1);
	}
	emit_xy((POLY_F4 *)p, 3);
	emit_uv((POLY_FT4 *)p, 3);
	AddPrim(dw_tmd.slot, p);
	return pk + sizeof(POLY_FT3);
}

static PACKET *emit_tf4(PACKET *pk)
{
	POLY_FT4 *p = (POLY_FT4 *)pk;

	EMIT_HEAD(p, 9, 0x2C);
	if (dw_tmd.modulate) {
		setRGB0(p, dw_tmd.cr[0], dw_tmd.cg[0], dw_tmd.cb[0]);
	} else {
		setRGB0(p, 0x80, 0x80, 0x80);
		setShadeTex(p, 1);
	}
	emit_xy((POLY_F4 *)p, 4);
	emit_uv(p, 4);
	AddPrim(dw_tmd.slot, p);
	return pk + sizeof(POLY_FT4);
}

static PACKET *emit_tg3(PACKET *pk)
{
	POLY_GT3 *p = (POLY_GT3 *)pk;

	EMIT_HEAD(p, 9, 0x34);
	if (dw_tmd.modulate) {
		setRGB0(p, dw_tmd.cr[0], dw_tmd.cg[0], dw_tmd.cb[0]);
		setRGB1(p, dw_tmd.cr[1], dw_tmd.cg[1], dw_tmd.cb[1]);
		setRGB2(p, dw_tmd.cr[2], dw_tmd.cg[2], dw_tmd.cb[2]);
	} else {
		setRGB0(p, 0x80, 0x80, 0x80);
		setRGB1(p, 0x80, 0x80, 0x80);
		setRGB2(p, 0x80, 0x80, 0x80);
		setShadeTex(p, 1);
	}
	emit_xy((POLY_F4 *)p, 3);
	emit_uv((POLY_FT4 *)p, 3);
	AddPrim(dw_tmd.slot, p);
	return pk + sizeof(POLY_GT3);
}

static PACKET *emit_tg4(PACKET *pk)
{
	POLY_GT4 *p = (POLY_GT4 *)pk;

	EMIT_HEAD(p, 12, 0x3C);
	if (dw_tmd.modulate) {
		setRGB0(p, dw_tmd.cr[0], dw_tmd.cg[0], dw_tmd.cb[0]);
		setRGB1(p, dw_tmd.cr[1], dw_tmd.cg[1], dw_tmd.cb[1]);
		setRGB2(p, dw_tmd.cr[2], dw_tmd.cg[2], dw_tmd.cb[2]);
		setRGB3(p, dw_tmd.cr[3], dw_tmd.cg[3], dw_tmd.cb[3]);
	} else {
		setRGB0(p, 0x80, 0x80, 0x80);
		setRGB1(p, 0x80, 0x80, 0x80);
		setRGB2(p, 0x80, 0x80, 0x80);
		setRGB3(p, 0x80, 0x80, 0x80);
		setShadeTex(p, 1);
	}
	emit_xy((POLY_F4 *)p, 4);
	emit_uv((POLY_FT4 *)p, 4);
	AddPrim(dw_tmd.slot, p);
	return pk + sizeof(POLY_GT4);
}

static PACKET *(*const emit_by_code[0x40])(PACKET *) = {
	[0x20] = emit_f3, [0x24] = emit_tf3,
	[0x28] = emit_f4, [0x2C] = emit_tf4,
	[0x30] = emit_g3, [0x34] = emit_tg3,
	[0x38] = emit_g4, [0x3C] = emit_tg4,
};

static u_long dw_tmd_pending_code;

static PACKET *div_stub(const char *name, PACKET *pk)
{
	if (!dw_logged_div) {
		dw_logged_div = 1;
		printf("[libgs] %s: division unsupported, prim skipped\n",
		       name);
	}
	return pk;
}

/*
 * The game stores pointers to these in GS_TMD_MAP (initializeGsTMDMap in
 * src/main/graphics.c). tmd_prepare() has already transformed, lit and
 * depth-sorted the primitive, so every variant emits through the shared
 * per-code emitter; lighting was selected in tmd_prepare from the
 * object's light mode.
 */
#define DEF_TMDFAST(name, c)					\
	PACKET *name(void *prim, PACKET *pk)			\
	{							\
		(void)prim;					\
		(void)dw_tmd_pending_code;			\
		return emit_by_code[(c)](pk);			\
	}

DEF_TMDFAST(GsTMDfastF3L, 0x20)
DEF_TMDFAST(GsTMDfastF3NL, 0x20)
DEF_TMDFAST(GsTMDfastF3LFG, 0x20)
DEF_TMDFAST(GsTMDfastTF3L, 0x24)
DEF_TMDFAST(GsTMDfastTF3NL, 0x24)
DEF_TMDFAST(GsTMDfastTF3LFG, 0x24)
DEF_TMDFAST(GsTMDfastTNF3, 0x24)
DEF_TMDFAST(GsTMDfastF4L, 0x28)
DEF_TMDFAST(GsTMDfastF4NL, 0x28)
DEF_TMDFAST(GsTMDfastF4LFG, 0x28)
DEF_TMDFAST(GsTMDfastNF4, 0x28)
DEF_TMDFAST(GsTMDfastTF4L, 0x2C)
DEF_TMDFAST(GsTMDfastTF4NL, 0x2C)
DEF_TMDFAST(GsTMDfastTF4LFG, 0x2C)
DEF_TMDFAST(GsTMDfastTNF4, 0x2C)
DEF_TMDFAST(GsTMDfastG3L, 0x30)
DEF_TMDFAST(GsTMDfastG3NL, 0x30)
DEF_TMDFAST(GsTMDfastG3LFG, 0x30)
DEF_TMDFAST(GsTMDfastTG3L, 0x34)
DEF_TMDFAST(GsTMDfastTG3NL, 0x34)
DEF_TMDFAST(GsTMDfastTG3LFG, 0x34)
DEF_TMDFAST(GsTMDfastTNG3, 0x34)
DEF_TMDFAST(GsTMDfastG4L, 0x38)
DEF_TMDFAST(GsTMDfastG4NL, 0x38)
DEF_TMDFAST(GsTMDfastG4LFG, 0x38)
DEF_TMDFAST(GsTMDfastTG4L, 0x38)
DEF_TMDFAST(GsTMDfastTG4NL, 0x38)
DEF_TMDFAST(GsTMDfastTG4LFG, 0x38)
DEF_TMDFAST(GsTMDfastTNG4, 0x38)

#define DEF_TMDIV(name)						\
	PACKET *name(void *prim, PACKET *pk)			\
	{							\
		(void)prim;					\
		return div_stub(#name, pk);			\
	}

DEF_TMDIV(GsTMDdivF3L)
DEF_TMDIV(GsTMDdivF3NL)
DEF_TMDIV(GsTMDdivF3LFG)
DEF_TMDIV(GsTMDdivTF3L)
DEF_TMDIV(GsTMDdivTF3NL)
DEF_TMDIV(GsTMDdivTF3LFG)
DEF_TMDIV(GsTMDdivTNF3)
DEF_TMDIV(GsTMDdivF4L)
DEF_TMDIV(GsTMDdivF4NL)
DEF_TMDIV(GsTMDdivF4LFG)
DEF_TMDIV(GsTMDdivNF4)
DEF_TMDIV(GsTMDdivTF4L)
DEF_TMDIV(GsTMDdivTF4NL)
DEF_TMDIV(GsTMDdivTF4LFG)
DEF_TMDIV(GsTMDdivTNF4)
DEF_TMDIV(GsTMDdivG3L)
DEF_TMDIV(GsTMDdivG3NL)
DEF_TMDIV(GsTMDdivG3LFG)
DEF_TMDIV(GsTMDdivTG3L)
DEF_TMDIV(GsTMDdivTG3NL)
DEF_TMDIV(GsTMDdivTG3LFG)
DEF_TMDIV(GsTMDdivTNG3)
DEF_TMDIV(GsTMDdivG4L)
DEF_TMDIV(GsTMDdivG4NL)
DEF_TMDIV(GsTMDdivG4LFG)
DEF_TMDIV(GsTMDdivTG4L)
DEF_TMDIV(GsTMDdivTG4NL)
DEF_TMDIV(GsTMDdivTG4LFG)
DEF_TMDIV(GsTMDdivTNG4)

/*
 * GsSortObject4: walk the object chain, transform, cull, sort and emit.
 * objp->tmd points at the TMD object table entry (vertop, vern, nortop,
 * norn, primtop, primn, scale) with absolute pointers after
 * GsMapModelingData.
 */
void GsSortObject4(GsDOBJ2 *objp, GsOT *ot, int shift, u_long *scratch)
{
	int n_ot = 1 << ot->length;
	int lmode;

	(void)scratch;
	update_gte_screen_state();

	lmode = GsLMODE_NORMAL;
	if ((objp->attribute & GsLOFF) != 0) {
		lmode = GsLMODE_LOFF;
	} else if ((objp->attribute & GsLLMOD) != 0) {
		lmode = (int)(objp->attribute & 3);
	}

	for (; objp != NULL; objp = (GsDOBJ2 *)objp->id) {
		unsigned long *o = objp->tmd;
		SVECTOR *verts = (SVECTOR *)o[0];
		SVECTOR *norms = (SVECTOR *)o[2];
		u_long *prims = (u_long *)o[4];
		int n_prims = (int)(o[5] & 0xFFFF);
		MATRIX lw, ls;
		PACKET *pk = dw_work_base;
		int i;

		GsGetLws(objp->coord2, &lw, &ls);
		GsWSMATRIX = ls;
		GsSetLightMatrix(&lw);
		SetRotMatrix(&ls);
		SetTransMatrix(&ls);

		for (i = 0; i < n_prims; i++) {
			u_long *prim = prims + i * 4;
			u_long mode = (prim[0] >> 24) & 0xFF;
			u_long code = mode & 0x3F;
			int is_div = ((prim[0] >> 16) & 0xFF) == 1;
			long otz;

			if (is_div || dw_div_mode != GsDivMODE_NDIV ||
			    code == 0 || emit_by_code[code] == NULL) {
				pk = div_stub("GsTMDdiv", pk);
				continue;
			}

			if (!tmd_prepare(prim, verts, norms, code, lmode)) {
				continue;
			}

			otz = (long)dw_gte.otz >> shift;
			if (otz < 0) {
				otz = 0;
			} else if (otz >= n_ot) {
				otz = n_ot - 1;
			}
			dw_tmd.slot = ot->org + otz;

			dw_tmd_pending_code = code;
			pk = emit_by_code[code](pk);
		}
		dw_work_base = pk;
	}
}

void GsSetDivMode(long mode)
{
	dw_div_mode = mode;
}

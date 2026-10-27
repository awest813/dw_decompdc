/*
 * PsyQ libcd/libds for the port.
 *
 * The game drives the CD synchronously (readFile: CdControl(CdlSetloc) +
 * CdRead + CdReadSync(0)) and asynchronously (one queued read polled per
 * frame with CdReadSync(1)). Sectors are served by the backend: from the
 * extracted disc tree on PC, from a raw sector image on Dreamcast.
 *
 * CdlLOC values are BCD minute/second/sector, as on the PS1; the game
 * converts freely with CdIntToPos/CdPosToInt.
 */
#include <stdio.h>
#include <string.h>

#include <sys/types.h>
#include <libcd.h>
#include <libapi.h>

#include "dw_backend.h"

static CdlLOC dw_cur_loc;
static int dw_cur_mode;

static struct {
	int active;
	CdlLOC loc;
	int count;		/* sectors requested */
	u_long *buf;
} dw_cd_read;

int CdInit(void)
{
	memset((unsigned char *)&dw_cd_read, 0, sizeof(dw_cd_read));
	return 1;
}

int CdControl(u_char com, u_char *param, u_char *result)
{
	switch (com) {
	case CdlSetloc:
		if (param != NULL) {
			memcpy(&dw_cur_loc, param, sizeof(CdlLOC));
		}
		break;
	case CdlSetmode:
		if (param != NULL) {
			dw_cur_mode = param[0];
		}
		break;
	default:
		break;
	}
	(void)result;
	return 1;
}

int CdControlB(u_char com, u_char *param, u_char *result)
{
	return CdControl(com, param, result);
}

int CdControlF(u_char com, u_char *param)
{
	return CdControl(com, param, NULL);
}

int CdPosToInt(CdlLOC *p)
{
	return ((p->minute >> 4) * 10 + (p->minute & 0xF)) * (75 * 60) +
	       ((p->second >> 4) * 10 + (p->second & 0xF)) * 75 +
	       ((p->sector >> 4) * 10 + (p->sector & 0xF));
}

CdlLOC *CdIntToPos(int i, CdlLOC *p)
{
	int m, s, f;

	m = i / (75 * 60);
	i -= m * (75 * 60);
	s = i / 75;
	i -= s * 75;
	f = i;
	p->minute = (u_char)(((m / 10) << 4) | (m % 10));
	p->second = (u_char)(((s / 10) << 4) | (s % 10));
	p->sector = (u_char)(((f / 10) << 4) | (f % 10));
	p->track = 1;
	return p;
}

/*
 * Match a game-side path ("\MAP\FILE.DAT;1", "FILE.DAT;1") with a name
 * from the disc source: case-insensitive, backslashes ignored, trailing
 * ";1" version suffix ignored.
 */
static char canon_upper(char c)
{
	if (c >= 'a' && c <= 'z') {
		return (char)(c - 'a' + 'A');
	}
	return c;
}

static const char *basename_after(const char *p)
{
	const char *base = p;

	while (*p != '\0') {
		if (*p == 0x5C) {	/* backslash */
			base = p + 1;
		}
		p++;
	}
	return base;
}

/* Only the file name is significant: the game looks up
   DIR-style paths against the disc's directory entries. */
static int name_matches(const char *a, const char *b)
{
	a = basename_after(a);
	b = basename_after(b);
	while (*a != '\0' && *b != '\0') {
		if (a[0] == ';' || b[0] == ';') {
			break;
		}
		if (canon_upper(*a) != canon_upper(*b)) {
			return 0;
		}
		a++;
		b++;
	}
	if (a[0] == ';' || b[0] == ';') {
		return a[0] == b[0];
	}
	return *a == '\0' && *b == '\0';
}

CdlFILE *CdSearchFile(CdlFILE *file, char *name)
{
	printf("[libcd] CdSearchFile(%s)\n", name);
	unsigned long sector, size;

	if (dw_backend.cd_find_file == NULL ||
	    dw_backend.cd_find_file(name, &sector, &size) < 0) {
		printf("[libcd] CdSearchFile: not found: %s\n", name);
		return NULL;
	}
	CdIntToPos((int)sector, &file->pos);
	strncpy(file->name, name, sizeof(file->name));
	file->name[sizeof(file->name) - 1] = '\0';
	file->size = size;
	return file;
}

int CdRead(int sectors, u_long *buf, int mode)
{
	printf("[libcd] CdRead %d sectors\n", sectors);
	(void)mode;
	if (dw_cd_read.active) {
		printf("[libcd] CdRead: read already pending\n");
		return 0;
	}
	dw_cd_read.active = 1;
	dw_cd_read.loc = dw_cur_loc;
	dw_cd_read.count = sectors;
	dw_cd_read.buf = buf;
	return sectors;
}

int CdRead2(long mode)
{
	(void)mode;
	return dw_cd_read.active ? 0 : 1;
}

int CdReadSync(int mode, u_char *result)
{
	printf("[libcd] CdReadSync mode=%d active=%d\n", mode, dw_cd_read.active);
	if (dw_cd_read.active) {
		unsigned long s0 = (unsigned long)CdPosToInt(&dw_cd_read.loc);
		printf("[libcd] reading sector %lu x %d\n", s0, dw_cd_read.count);
	}
	if (dw_cd_read.active) {
		unsigned long sector =
			(unsigned long)CdPosToInt(&dw_cd_read.loc);

		if (dw_backend.cd_read_sectors == NULL ||
		    dw_backend.cd_read_sectors(sector,
					       (unsigned long)dw_cd_read.count,
					       dw_cd_read.buf) < 0) {
			printf("[libcd] read failed at sector %lu (%d sectors)\n",
			       sector, dw_cd_read.count);
			memset((unsigned char *)dw_cd_read.buf, 0,
			       (size_t)dw_cd_read.count * 2048);
		}
		dw_cd_read.active = 0;
	}
	(void)mode;
	(void)result;
	/* Always 0: reads finish instantly, so there is never an error or
	 * a remaining count. */
	return 0;
}

/* ---- FMV streaming (libds) ---------------------------------------------- */
/*
 * Placeholder until the MDEC milestone: every StGetNext() delivers a
 * synthetic frame header whose frame counter increments, so the MOV
 * overlay's playback loops terminate and the boot flow reaches the
 * landing screen. No picture is decoded.
 */

static StHEADER dw_st_header;
static u_long dw_st_dummy[512];
static unsigned long dw_st_frame_no;

void StSetRing(u_long *ring_addr, u_long ring_size)
{
	(void)ring_addr;
	(void)ring_size;
	dw_st_frame_no = 0;
}

void StUnSetRing(void)
{
}

void StSetStream(u_long mode, u_long start_frame, u_long end_frame,
		 void (*func1)(), void (*func2)())
{
	(void)mode;
	(void)start_frame;
	(void)end_frame;
	(void)func1;
	(void)func2;
	dw_st_frame_no = 0;
}

u_long StFreeRing(u_long *base)
{
	(void)base;
	return 0;
}

static unsigned long dw_st_next_calls;

u_long StGetNext(u_long **addr, u_long **header)
{
	StHEADER *h = &dw_st_header;

	dw_st_frame_no++;
	if (++dw_st_next_calls % 1000000 == 0) {
		printf("[libcd] StGetNext %lu\n", dw_st_next_calls);
	}
	memset((unsigned char *)h, 0, sizeof(*h));
	h->frameCount = dw_st_frame_no;
	h->width = 320;
	h->height = 240;
	*addr = dw_st_dummy;
	*header = (u_long *)h;
	return 0;	/* 0 = frame delivered */
}

int StGetBackloc(CdlLOC *loc)
{
	if (loc != NULL) {
		CdIntToPos(0x7FFFFFF, loc);
	}
	return 0x7FFFFFF;
}

void StCdInterrupt(void)
{
}

/*
 * PsyQ libpress for the port: MDEC stubs.
 *
 * The MDEC decoder is only needed for FMVs (the MOV overlay). These
 * stubs keep the link working; playing movies comes with the FMV
 * milestone.
 */
#include <sys/types.h>
#include <libpress.h>

void DecDCTReset(int mode)
{
	(void)mode;
}

void DecDCTin(u_long *buf, int mode)
{
	(void)buf;
	(void)mode;
}

void DecDCTout(u_long *buf, int size)
{
	(void)buf;
	(void)size;
}

int DecDCToutCallback(void (*func)())
{
	(void)func;
	return 0;
}

int DecDCTvlcSize(int size)
{
	(void)size;
	return 0;
}

int DecDCTvlc(u_long *bs, u_long *buf)
{
	(void)bs;
	(void)buf;
	return 0;
}

int DecDCTvlc2(u_long *bs, u_long *buf, DECDCTTAB table)
{
	(void)bs;
	(void)buf;
	(void)table;
	return 0;
}

void DecDCTvlcBuild(u_short *table)
{
	(void)table;
}

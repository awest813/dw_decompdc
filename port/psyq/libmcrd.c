/*
 * PsyQ libmcrd for the port: memory card emulation.
 *
 * For now the card is absent: the game proceeds with its "no memory
 * card" path, which is enough to boot and play. A file-backed card can
 * be added behind dw_backend later (the game only uses 11 calls, all in
 * main_menu.c and main.c).
 */
#include <stddef.h>
#include <kernel.h>
#include <libmcrd.h>

void MemCardInit(long flg)
{
	(void)flg;
}

void MemCardStart(void)
{
}

void MemCardStop(void)
{
}

long MemCardAccept(long chan)
{
	(void)chan;
	return 1;
}

long MemCardSync(long mode, unsigned long *cmds, unsigned long *rslt)
{
	(void)mode;
	if (cmds != NULL) {
		*cmds = 0;
	}
	if (rslt != NULL) {
		*rslt = 0;
	}
	return 1;	/* last command done */
}

long MemCardExist(long chan)
{
	(void)chan;
	return 0;	/* no card present */
}

long MemCardGetDirentry(long chan, char *name, struct DIRENTRY *pdir,
			long *files, long ofs, long max)
{
	(void)chan;
	(void)name;
	(void)pdir;
	(void)ofs;
	(void)max;
	if (files != NULL) {
		*files = 0;
	}
	return -1;
}

long MemCardFormat(long chan)
{
	(void)chan;
	return 1;
}

long MemCardCreateFile(long chan, char *fnam, long blocks)
{
	(void)chan;
	(void)fnam;
	(void)blocks;
	return -1;
}

long MemCardReadFile(long chan, char *fnam, long *adrs, long ofs, long bytes)
{
	(void)chan;
	(void)fnam;
	(void)adrs;
	(void)ofs;
	(void)bytes;
	return -1;
}

long MemCardWriteFile(long chan, char *fnam, long *adrs, long ofs, long bytes)
{
	(void)chan;
	(void)fnam;
	(void)adrs;
	(void)ofs;
	(void)bytes;
	return -1;
}

long MemCardDeleteFile(long chan, char *fnam)
{
	(void)chan;
	(void)fnam;
	return -1;
}

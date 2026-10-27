/*
 * PC backend for the port (Windows/Linux, SDL2).
 *
 * - Video: the shadow VRAM's display rectangle is presented into a
 *   320x240 texture, scaled to the window (integer scales 1-4; -/+
 *   adjust, F toggles fullscreen).
 * - Input: keyboard mapped to the PSX pad. Z/A = Cross, X/B = Circle,
 *   S = Square, D? see pad_key_map below; arrows = D-pad; Enter = Start.
 * - Timing: VSync waits for a 60 Hz tick.
 * - Disc: served from the extracted ISO tree (default disks/us, override
 *   with --disc=DIR). Sector and size come from the game's FILE_TABLE,
 *   so the extracted layout needs no metadata.
 *
 * Headless mode (--frames N, or DW_PORT_HEADLESS): no window or waiting;
 * exits after N frames, optionally saving the last frame (--screenshot
 * FILE) and forcing buttons (--input 0x...). Used by the smoke test.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>

#ifdef _WIN32
#include <windows.h>
#endif

#include <SDL.h>

#include "dw_backend.h"

/* ---- state -------------------------------------------------------------- */

static SDL_Window *dw_window;
static SDL_Renderer *dw_renderer;
static SDL_Texture *dw_texture;
static unsigned int dw_scale = 2;
static int dw_fullscreen;
static int dw_headless;
static long dw_max_frames = -1;
static const char *dw_screenshot_path;
static unsigned short dw_forced_input;
static long dw_frame_count;
static int dw_quit_requested;
static Uint32 dw_next_blank;

/* ---- disc: the extracted ISO tree --------------------------------------- */
/*
 * The tree mirrors the ISO9660 layout (disks/us/MAP/MAP1, ...), but file
 * names carry no sector information. Sectors and sizes come from the
 * game's own FILE_TABLE (compiled into the binary); this backend walks
 * the tree once at startup and resolves each FILE_TABLE name to a host
 * path.
 */

typedef struct {
	int sector;
	int size;
	char *path;		/* full host path */
	char name[64];		/* canonical (upper-case) file name */
} DwFileEntry;

static DwFileEntry *dw_files;
static int dw_num_files;
static int dw_files_cap;

/* FILE_TABLE's layout in the game binary (src/main/file_table.c). */
typedef struct {
	int sector;
	int size;
	const char *name;
} GameFileEntry;

extern const GameFileEntry FILE_TABLE[];

static int find_file_by_sector(unsigned long sector)
{
	int lo = 0, hi = dw_num_files - 1;

	while (lo <= hi) {
		int mid = (lo + hi) / 2;
		unsigned long start = (unsigned long)dw_files[mid].sector;
		unsigned long end = start +
				    (unsigned long)((dw_files[mid].size +
						     2047) / 2048);

		if (sector < start) {
			hi = mid - 1;
		} else if (sector >= end) {
			lo = mid + 1;
		} else {
			return mid;
		}
	}
	return -1;
}

/* Uppercase ASCII, keeping dots; stops at the ISO9660 ";1" version. */
static void canon_name(char *out, const char *name, size_t cap)
{
	size_t n = 0;

	while (*name != '\0' && n + 1 < cap) {
		char c = *name++;

		if (c == ';') {
			break;
		}
		if (c >= 'a' && c <= 'z') {
			c = (char)(c - 'a' + 'A');
		}
		out[n++] = c;
	}
	out[n] = '\0';
}

static void add_file(const char *dir, const char *name)
{
	char base[64];
	int i;

	canon_name(base, name, sizeof(base));
	for (i = 0; i < dw_num_files; i++) {
		if (strcmp(dw_files[i].name, base) == 0) {
			return;	/* already resolved (first match wins) */
		}
	}
	for (i = 0; FILE_TABLE[i].size != 0; i++) {
		char table_name[64];

		canon_name(table_name, FILE_TABLE[i].name, sizeof(table_name));
		if (strcmp(table_name, base) != 0) {
			continue;
		}
		if (dw_num_files == dw_files_cap) {
			dw_files_cap = dw_files_cap ? dw_files_cap * 2 : 256;
			dw_files = (DwFileEntry *)realloc(
				dw_files,
				sizeof(DwFileEntry) * (size_t)dw_files_cap);
		}
		{
			DwFileEntry *e = &dw_files[dw_num_files];

			e->sector = FILE_TABLE[i].sector;
			e->size = FILE_TABLE[i].size;
			e->path = (char *)malloc(strlen(dir) + strlen(name) + 2);
			sprintf(e->path, "%s/%s", dir, name);
			strcpy(e->name, base);
			dw_num_files++;
		}
		return;
	}
}

static void scan_tree(const char *dir)
{
	DIR *d = opendir(dir);
	struct dirent *ent;

	if (d == NULL) {
		return;
	}
	while ((ent = readdir(d)) != NULL) {
		char path[1024];

		if (ent->d_name[0] == '.') {
			continue;
		}
		snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
#ifdef _WIN32
		{
			DWORD attr = GetFileAttributesA(path);

			if (attr != INVALID_FILE_ATTRIBUTES &&
			    (attr & FILE_ATTRIBUTE_DIRECTORY)) {
				scan_tree(path);
				continue;
			}
		}
#else
		{
			DIR *sub = opendir(path);

			if (sub != NULL) {
				closedir(sub);
				scan_tree(path);
				continue;
			}
		}
#endif
		add_file(dir, ent->d_name);
	}
	closedir(d);
}

static int file_cmp(const void *a, const void *b)
{
	const DwFileEntry *ea = (const DwFileEntry *)a;
	const DwFileEntry *eb = (const DwFileEntry *)b;

	return ea->sector - eb->sector;
}

static int cd_find_file(const char *name, unsigned long *sector,
			unsigned long *size)
{
	char key[64];
	const char *base;
	int i;

	/* Only the name after the last backslash is significant. */
	base = strrchr(name, 0x5C);
	base = base != NULL ? base + 1 : name;
	canon_name(key, base, sizeof(key));
	for (i = 0; i < dw_num_files; i++) {
		if (strcmp(dw_files[i].name, key) == 0) {
			*sector = (unsigned long)dw_files[i].sector;
			*size = (unsigned long)dw_files[i].size;
			return 0;
		}
	}
	return -1;
}

static int cd_read_sectors(unsigned long sector, unsigned long count,
			   void *buf)
{
	printf("[pc] cd_read_sectors %lu x %lu\n", sector, count);
	unsigned char *out = (unsigned char *)buf;
	unsigned long done = 0;

	while (done < count) {
		FILE *f;
		int idx = find_file_by_sector(sector + done);
		unsigned long file_start, off, in_file, chunk;

		if (idx < 0) {
			printf("[pc] read of untracked sector %lu\n",
			       sector + done);
			memset(out + done * 2048, 0,
			       (count - done) * 2048);
			return -1;
		}
		file_start = (unsigned long)dw_files[idx].sector;
		off = sector + done - file_start;
		in_file = (unsigned long)(dw_files[idx].size + 2047) / 2048;
		chunk = in_file - off;
		if (chunk > count - done) {
			chunk = count - done;
		}

		f = fopen(dw_files[idx].path, "rb");
		if (f == NULL) {
			printf("[pc] cannot open %s\n", dw_files[idx].path);
			memset(out + done * 2048, 0, chunk * 2048);
			done += chunk;
			continue;
		}
		fseek(f, (long)(off * 2048), SEEK_SET);
		{
			size_t got = fread(out + done * 2048, 2048, chunk, f);

			if ((unsigned long)got != chunk) {
				memset(out + (done + got) * 2048, 0,
				       (chunk - (unsigned long)got) * 2048);
			}
		}
		fclose(f);
		done += chunk;
	}
	return 0;
}

static void disc_init(const char *dir)
{
	scan_tree(dir != NULL ? dir : "disks/us");
	qsort(dw_files, (size_t)dw_num_files, sizeof(DwFileEntry), file_cmp);
	printf("[pc] disc: %d files resolved\n", dw_num_files);
}

/* ---- video ---------------------------------------------------------------- */

static int video_init(void)
{
	if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER) < 0) {
		printf("[pc] SDL_Init: %s\n", SDL_GetError());
		return -1;
	}
	if (SDL_CreateWindowAndRenderer((int)(320 * dw_scale),
					(int)(240 * dw_scale),
					SDL_WINDOW_RESIZABLE, &dw_window,
					&dw_renderer) < 0) {
		printf("[pc] SDL_CreateWindowAndRenderer: %s\n",
		       SDL_GetError());
		return -1;
	}
	SDL_SetWindowTitle(dw_window, "Digimon World (port)");
	SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "nearest");
	dw_texture = SDL_CreateTexture(dw_renderer, SDL_PIXELFORMAT_ARGB1555,
				       SDL_TEXTUREACCESS_STREAMING, 320, 240);
	if (dw_texture == NULL) {
		printf("[pc] SDL_CreateTexture: %s\n", SDL_GetError());
		return -1;
	}
	return 0;
}

static void present_frame(int x, int y, int w, int h)
{
	unsigned short staging[320 * 240];
	void *pixels;
	int pitch;
	int row;

	if (dw_quit_requested) {
		return;
	}
	if (w > 320 || h > 240) {
		w = 320;
		h = 240;
	}
	for (row = 0; row < h; row++) {
		memcpy(staging + row * 320, &dw_vram[(y + row) * 1024 + x],
		       (size_t)w * 2);
	}
	SDL_UpdateTexture(dw_texture, NULL, staging, 320 * 2);
	SDL_SetRenderDrawColor(dw_renderer, 0, 0, 0, 255);
	SDL_RenderClear(dw_renderer);
	SDL_RenderCopy(dw_renderer, dw_texture, NULL, NULL);
	SDL_RenderPresent(dw_renderer);
}

static void save_screenshot(const char *path)
{
	/* Full shadow VRAM: shows where textures and primitives landed. */
	SDL_Surface *surf = SDL_CreateRGBSurfaceWithFormat(
		0, DW_VRAM_W, DW_VRAM_H, 16, SDL_PIXELFORMAT_ARGB1555);
	int row;

	if (surf == NULL) {
		return;
	}
	for (row = 0; row < DW_VRAM_H; row++) {
		memcpy((unsigned char *)surf->pixels + row * surf->pitch,
		       &dw_vram[row * DW_VRAM_W], DW_VRAM_W * 2);
	}
	SDL_SaveBMP(surf, path);
	SDL_FreeSurface(surf);
	printf("[pc] screenshot: %s\n", path);
}

/* ---- input ----------------------------------------------------------------- */

struct PadKey {
	SDL_Keycode key;
	unsigned short mask;
};

static const struct PadKey pad_key_map[] = {
	{ SDLK_UP, 0x0010 },	  { SDLK_RIGHT, 0x0020 },
	{ SDLK_DOWN, 0x0040 },	  { SDLK_LEFT, 0x0080 },
	{ SDLK_RETURN, 0x0008 },  { SDLK_KP_ENTER, 0x0008 },
	{ SDLK_z, 0x4000 },	  { SDLK_z - 'a' + 'Z', 0x4000 },
	{ SDLK_SPACE, 0x4000 },
	{ SDLK_x, 0x2000 },	  { SDLK_x - 'a' + 'Z', 0x2000 },
	{ SDLK_s, 0x8000 },	  { SDLK_s - 'a' + 'Z', 0x8000 },
	{ SDLK_a, 0x1000 },	  { SDLK_a - 'a' + 'Z', 0x1000 },
	{ SDLK_q, 0x0400 },	  { SDLK_e, 0x0800 },
	{ SDLK_1, 0x0100 },	  { SDLK_2, 0x0200 },
	{ SDLK_TAB, 0x0001 },	  { SDLK_BACKSPACE, 0x0001 },
};

static unsigned short pad_state;

static void poll_events(void)
{
	SDL_Event ev;

	while (SDL_PollEvent(&ev)) {
		switch (ev.type) {
		case SDL_QUIT:
			dw_quit_requested = 1;
			break;
		case SDL_KEYDOWN:
			if (ev.key.repeat) {
				break;
			}
			switch (ev.key.keysym.sym) {
			case SDLK_ESCAPE:
				dw_quit_requested = 1;
				break;
			case SDLK_F11:
				dw_fullscreen = !dw_fullscreen;
				SDL_SetWindowFullscreen(
					dw_window,
					dw_fullscreen ?
						SDL_WINDOW_FULLSCREEN_DESKTOP :
						0);
				break;
			case SDLK_MINUS:
			case SDLK_KP_MINUS:
				if (dw_scale > 1) {
					dw_scale--;
					SDL_SetWindowSize(dw_window,
							  (int)(320 * dw_scale),
							  (int)(240 * dw_scale));
				}
				break;
			case SDLK_EQUALS:
			case SDLK_KP_PLUS:
				if (dw_scale < 5) {
					dw_scale++;
					SDL_SetWindowSize(dw_window,
							  (int)(320 * dw_scale),
							  (int)(240 * dw_scale));
				}
				break;
			default: {
				size_t i;

				for (i = 0;
				     i < sizeof(pad_key_map) /
						 sizeof(pad_key_map[0]);
				     i++) {
					if (pad_key_map[i].key ==
					    ev.key.keysym.sym) {
						pad_state |= pad_key_map[i].mask;
					}
				}
				break;
			}
			}
			break;
		case SDL_KEYUP: {
			size_t i;

			for (i = 0; i < sizeof(pad_key_map) /
					     sizeof(pad_key_map[0]);
			     i++) {
				if (pad_key_map[i].key == ev.key.keysym.sym) {
					pad_state &=
						(unsigned short)~pad_key_map[i]
							.mask;
				}
			}
			break;
		}
		default:
			break;
		}
	}
}

/* ---- backend hooks ---------------------------------------------------------- */

static void *alloc_aligned(unsigned long size, unsigned long align)
{
#ifdef _WIN32
	return VirtualAlloc(NULL, size, MEM_COMMIT | MEM_RESERVE,
			    PAGE_READWRITE);
#else
	void *p = NULL;

	if (posix_memalign(&p, align < 4096 ? 4096 : align, size) != 0) {
		return NULL;
	}
	return p;
#endif
}

static void vblank_wait(int count)
{
	if (dw_headless) {
		dw_frame_count += count;
		if (dw_max_frames >= 0 && dw_frame_count >= dw_max_frames) {
			/* Clean exit through the destructors (which save
			 * the screenshot). */
			exit(0);
		}
		return;
	}
	if (dw_next_blank == 0) {
		dw_next_blank = SDL_GetTicks();
	}
	while (count-- > 0) {
		dw_next_blank += 1000 / 60;
		{
			Uint32 now = SDL_GetTicks();

			if (now + 5 < dw_next_blank) {
				SDL_Delay(dw_next_blank - now);
			}
		}
		poll_events();
		if (dw_quit_requested) {
			return;
		}
	}
}

static unsigned long vblank_count(void)
{
	return (unsigned long)(dw_frame_count);
}

static unsigned short read_pad(int port)
{
	if (port != 0) {
		return 0;
	}
	poll_events();
	return dw_forced_input ? dw_forced_input : pad_state;
}

static void backend_shutdown(void);

static void backend_init(int *argc, char ***argv)
{
	const char *disc = NULL;
	char **keep;
	int i, n;

	keep = (char **)malloc(sizeof(char *) * (size_t)(*argc + 1));
	keep[0] = (*argv)[0];
	n = 1;
	for (i = 1; i < *argc; i++) {
		const char *a = (*argv)[i];

		if (strncmp(a, "--disc=", 7) == 0) {
			disc = a + 7;
		} else if (strcmp(a, "--headless") == 0) {
			dw_headless = 1;
		} else if (strncmp(a, "--frames=", 9) == 0) {
			dw_headless = 1;
			dw_max_frames = atol(a + 9);
		} else if (strncmp(a, "--screenshot=", 13) == 0) {
			dw_screenshot_path = a + 13;
		} else if (strncmp(a, "--input=", 8) == 0) {
			dw_forced_input =
				(unsigned short)strtoul(a + 8, NULL, 0);
		} else {
			keep[n++] = (*argv)[i];
		}
	}
	keep[n] = NULL;
	*argc = n;
	*argv = keep;

	disc_init(disc);
	if (!dw_headless) {
		if (video_init() < 0) {
			printf("[pc] continuing without a window\n");
			dw_headless = 1;
		}
	}
}

/*
 * The game can exit() from anywhere; save the screenshot from a
 * destructor so it survives any exit path.
 */
__attribute__((destructor)) static void dw_pc_at_exit(void)
{
	if (dw_screenshot_path != NULL) {
		const char *path = dw_screenshot_path;

		dw_screenshot_path = NULL;
		save_screenshot(path);
	}
	if (dw_window != NULL) {
		SDL_DestroyTexture(dw_texture);
		SDL_DestroyRenderer(dw_renderer);
		SDL_DestroyWindow(dw_window);
		SDL_Quit();
		dw_window = NULL;
	}
}

static void backend_shutdown(void)
{
	if (dw_screenshot_path != NULL) {
		save_screenshot(dw_screenshot_path);
	}
	if (dw_window != NULL) {
		SDL_DestroyTexture(dw_texture);
		SDL_DestroyRenderer(dw_renderer);
		SDL_DestroyWindow(dw_window);
		SDL_Quit();
	}
}

DwBackend dw_backend_pc = {
	DW_BACKEND_ABI_VERSION,
	"pc",
	backend_init,
	backend_shutdown,
	alloc_aligned,
	vblank_wait,
	vblank_count,
	read_pad,
	present_frame,
	poll_events,
	cd_read_sectors,
	cd_find_file,
};

void dw_backend_pc_install(DwBackend *b)
{
	*b = dw_backend_pc;
}

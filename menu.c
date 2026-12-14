/*
	XMBIH (XrossMediaBar Item Hider)

	menu.c: on-screen XMB settings menu

	Hold L + R + START on the XMB for a second to open it (MENU_COMBO and
	MENU_HOLD_MS under [Global] in xmbih.ini change that).
	  L / R          previous / next ini section (Global, Settings, ...)
	  Up / Down      select an option
	  Left / Right   change the value (the confirm button also cycles it)
	  START          save xmbih.ini and close; if anything changed, offer to
	                 restart the XMB so the changes take effect
	  back button    close without saving (O, or X on Japanese consoles)

	Input: once the XMB has settled, the sceCtrl import stubs of vsh_module
	and scePaf_Module are pointed at hooks in this file. Normally a hook just
	calls the original stub code (copied into a trampoline), so the XMB and
	any CFW hook on the same stub behave exactly as before. As soon as all but
	one combo button are down (L + R by default) the hook reads the pad
	itself and hides the combo buttons until they are all released, so the
	last combo button reaches neither the XMB nor a CFW hook on that same
	stub. (That matters if MENU_COMBO includes SELECT: PRO's VSH-menu trigger
	hooks this stub; ARK and Adrenaline derive from it.) While the menu is
	open the XMB gets an idle pad.

	Display: while the menu is open the sceDisplaySetFrameBuf stubs are
	hooked too, and the menu is drawn into each finished XMB frame just before
	it is shown. If no such call is seen, the menu thread falls back to
	drawing on the displayed buffer after each vblank. Every stub is restored
	word for word when it is no longer needed (display) or on module_stop.

	Text is read when the menu opens, in the console's system language, from
	xmbih_<code>.txt (same codes as Game Categories Lite), the first found of:
	  1. <prx folder>/translations/
	  2. <prx folder>/
	  3. <device>:/seplugins/translations/
	  4. <device>:/seplugins/
	English is also compiled in, so the menu still works with no files. It is
	drawn with the PSP's own fonts (flash0:/font, the XMB's typeface), decoded
	for just the characters needed while the menu is open; a small Unifont
	subset compiled in covers anything they lack.

	This program is free software: you can redistribute it and/or modify
	it under the terms of the GNU General Public License as published by
	the Free Software Foundation, either version 3 of the License, or
	(at your option) any later version.
*/

#include <pspsdk.h>
#include <pspkernel.h>
#include <pspctrl.h>
#include <pspdisplay.h>
#include <pspreg.h>
#include <psploadcore.h>
#include <systemctrl.h>
#include <string.h>
#include "minGlue.h"
#include "minIni.h"
#include "menu.h"
#include "menu_data.h"

/* From main.c (main.h itself defines globals, so it is not included here). */
extern char ini_path[128];
extern void ClearCaches();

#ifdef XMBIH_LOG
extern void xmbih_menu_log(const char *what, const char *s, int a, int b);
#define MLOG(what, s, a, b) xmbih_menu_log((what), (s), (a), (b))
#else
#define MLOG(what, s, a, b) do { } while (0)
#endif

#define DEFAULT_COMBO   (PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER | PSP_CTRL_START)
#define DEFAULT_HOLD_MS 1000

static u32 menu_combo = DEFAULT_COMBO;
static int menu_hold_ms = DEFAULT_HOLD_MS;
/* Combo buttons that must be down before the stubs are armed and the combo
   is hidden from the XMB: all but one (at least two, so a single trigger or
   d-pad press never touches the XMB's input). */
static int combo_arm_count = 2;

/* Buttons withheld from the XMB while the menu is open. Status bits (HOLD,
   DISC, MS, HOME, ...) pass through untouched. */
#define PAD_MASK (PSP_CTRL_SELECT | PSP_CTRL_START | PSP_CTRL_UP | \
	PSP_CTRL_RIGHT | PSP_CTRL_DOWN | PSP_CTRL_LEFT | PSP_CTRL_LTRIGGER | \
	PSP_CTRL_RTRIGGER | PSP_CTRL_TRIANGLE | PSP_CTRL_CIRCLE | \
	PSP_CTRL_CROSS | PSP_CTRL_SQUARE)

#define ARRAY_SIZE(a) ((int)(sizeof(a) / sizeof((a)[0])))

/* ------------------------------------------------------------------------ */
/* Option table                                                             */
/* ------------------------------------------------------------------------ */

enum { T_FLAG, T_ITEM, T_CAT, T_CAT1 };

typedef struct {
	unsigned char sec;
	unsigned char type;
	unsigned short label;
	const char *key;
} MenuEntry;

#define SEC_COUNT 9
#define SEC_PSN   8

static const char *const sec_names[SEC_COUNT] = {
	"Global", "Settings", "Extras", "Photo", "Music", "Video", "Game",
	"Network", "PlayStation\xC2\xAENetwork"
};

/* Same keys, sections and order as xmbih.ini. Entries of one section must be
   contiguous. */
static const MenuEntry entries[] = {
	{ 0, T_FLAG, STR_G_USE_PLUGIN,      "USE_PLUGIN" },
	{ 0, T_FLAG, STR_G_MOVE_ARK_EXTRAS, "MOVE_ARK_EXTRAS" },
	{ 0, T_FLAG, STR_G_START_AT_MS,     "START_AT_MEMORY_STICK" },
	{ 0, T_CAT,  STR_G_HIDE_ALL,        "HIDE_ALL" },
	/* Extras cannot be fully hidden: "2" falls back to "1". Settings "2"
	   blanks the column in place (main.c settings_blanked). */
	{ 0, T_CAT,  STR_TAB_SETTINGS,      "HIDE_ALL_SETTINGS" },
	{ 0, T_CAT1, STR_TAB_EXTRAS,        "HIDE_ALL_EXTRAS" },
	{ 0, T_CAT,  STR_TAB_PHOTO,         "HIDE_ALL_PHOTO" },
	{ 0, T_CAT,  STR_TAB_MUSIC,         "HIDE_ALL_MUSIC" },
	{ 0, T_CAT,  STR_TAB_VIDEO,         "HIDE_ALL_VIDEO" },
	{ 0, T_CAT,  STR_TAB_GAME,          "HIDE_ALL_GAME" },
	{ 0, T_CAT,  STR_TAB_NETWORK,       "HIDE_ALL_NETWORK" },
	{ 0, T_CAT,  STR_TAB_PSN,           "HIDE_ALL_PSN" },

	{ 1, T_ITEM, STR_S_SYSTEM_UPDATE,   "SYSTEM_UPDATE" },
	{ 1, T_ITEM, STR_S_USB,             "USB" },
	{ 1, T_ITEM, STR_S_VIDEO,           "VIDEO" },
	{ 1, T_ITEM, STR_S_PHOTO,           "PHOTO" },
	{ 1, T_ITEM, STR_S_SYSTEM,          "SYSTEM" },
	{ 1, T_ITEM, STR_S_THEME,           "THEME" },
	{ 1, T_ITEM, STR_S_DATE,            "DATE" },
	{ 1, T_ITEM, STR_S_POWERSAVE,       "POWERSAVE" },
	{ 1, T_ITEM, STR_S_BLUETOOTH,       "BLUETOOTH" },
	{ 1, T_ITEM, STR_S_DISPLAY,         "DISPLAY" },
	{ 1, T_ITEM, STR_S_SOUND,           "SOUND" },
	{ 1, T_ITEM, STR_S_SECURITY,        "SECURITY" },
	{ 1, T_ITEM, STR_S_RSS,             "RSS" },
	{ 1, T_ITEM, STR_S_NETWORK,         "NETWORK" },

	{ 2, T_ITEM, STR_E_1SEG,            "1SEG" },
	{ 2, T_ITEM, STR_E_TDMB,            "T-DMB" },
	{ 2, T_ITEM, STR_E_BOOKREADER,      "JP_BOOKREADER" },
	{ 2, T_ITEM, STR_E_DIGITAL_COMICS,  "DIGITAL_COMICS" },
	{ 2, T_ITEM, STR_E_XRADAR,          "X-RADAR_PORTABLE" },
	{ 2, T_ITEM, STR_E_CFW_SETTINGS,    "CUSTOM_FIRMWARE_SETTINGS" },
	{ 2, T_ITEM, STR_E_PLUGINS_MANAGER, "PLUGINS_MANAGER" },
	{ 2, T_ITEM, STR_E_CUSTOM_LAUNCHER, "CUSTOM_LAUNCHER" },

	{ 3, T_ITEM, STR_P_CAMERA,          "CAMERA" },
	{ 3, T_ITEM, STR_MEMORY_STICK,      "MEMORY_STICK" },
	{ 3, T_ITEM, STR_SYSTEM_STORAGE,    "SYSTEM_STORAGE" },

	{ 4, T_ITEM, STR_M_MUSIC_UNLIMITED, "MUSIC_UNLIMITED" },
	{ 4, T_ITEM, STR_M_SENSME,          "SENSME_CHANNELS" },
	{ 4, T_ITEM, STR_MEMORY_STICK,      "MEMORY_STICK" },
	{ 4, T_ITEM, STR_SYSTEM_STORAGE,    "SYSTEM_STORAGE" },

	{ 5, T_ITEM, STR_MEMORY_STICK,      "MEMORY_STICK" },
	{ 5, T_ITEM, STR_SYSTEM_STORAGE,    "SYSTEM_STORAGE" },

	{ 6, T_ITEM, STR_GM_GAME_SHARING,   "GAME_SHARING" },
	{ 6, T_ITEM, STR_GM_UMD_UPDATE,     "UMD_UPDATE" },
	{ 6, T_ITEM, STR_GM_SAVEDATA_MS,    "SAVED_DATA_UTILITY_MS" },
	{ 6, T_ITEM, STR_GM_SAVEDATA_EF,    "SAVED_DATA_UTILITY_EF" },
	{ 6, T_ITEM, STR_GM_RESUME_GAME,    "RESUME_GAME" },
	{ 6, T_ITEM, STR_MEMORY_STICK,      "MEMORY_STICK" },
	{ 6, T_ITEM, STR_SYSTEM_STORAGE,    "SYSTEM_STORAGE" },

	{ 7, T_ITEM, STR_N_ONLINE_MANUAL,   "ONLINE_MANUAL" },
	{ 7, T_ITEM, STR_N_LOCATIONFREE,    "LOCATION_FREE_PLAYER" },
	{ 7, T_ITEM, STR_N_SKYPE,           "SKYPE" },
	{ 7, T_ITEM, STR_N_REMOTE_PLAY,     "REMOTE_PLAY" },
	{ 7, T_ITEM, STR_N_INTERNET_RADIO,  "INTERNET_RADIO" },
	{ 7, T_ITEM, STR_N_RSS_CHANNEL,     "RSS_CHANNEL" },
	{ 7, T_ITEM, STR_N_BROWSER,         "INTERNET_BROWSER" },
	{ 7, T_ITEM, STR_N_SEARCH,          "INTERNET_SEARCH" },
	{ 7, T_ITEM, STR_N_PSSPOT,          "PLAYSTATION_SPOT" },
	{ 7, T_ITEM, STR_N_GO_MESSENGER,    "GO_MESSENGER" },

	{ 8, T_ITEM, STR_PSN_ACCOUNT,       "SIGN_UP_OR_ACCOUNT_MANAGEMENT" },
	{ 8, T_ITEM, STR_PSN_STORE,         "PLAYSTATION_STORE" },
	{ 8, T_ITEM, STR_PSN_INFO_BOARD,    "INFORMATION_BOARD" },
};

#define ENTRY_COUNT ARRAY_SIZE(entries)

static unsigned char tab_first[SEC_COUNT];
static unsigned char tab_count[SEC_COUNT];

static int value_count(int type)
{
	return type == T_CAT ? 3 : 2;
}

static int value_string(int type, int v)
{
	switch (type) {
		case T_FLAG:
			return v ? STR_VAL_ON : STR_VAL_OFF;
		case T_ITEM:
			return v ? STR_VAL_HIDE : STR_VAL_SHOW;
		default:
			return v == 0 ? STR_VAL_SHOW :
				v == 1 ? STR_VAL_HIDE_ITEMS : STR_VAL_HIDE_CATEGORY;
	}
}

/* ------------------------------------------------------------------------ */
/* Menu state (written by the menu thread, read by the draw hook)           */
/* ------------------------------------------------------------------------ */

enum { MODE_LIST, MODE_PROMPT, MODE_ERROR };

static volatile int menu_visible;
static volatile int m_tab, m_sel, m_scroll, m_mode;
static unsigned char m_cur[ENTRY_COUNT];
static unsigned char m_orig[ENTRY_COUNT];
static const char *m_str[STR_COUNT];
static int m_confirm_is_circle;
static int m_valw;                 /* widest value label, pixels */
static int m_typew[T_CAT1 + 1];    /* widest value of each entry type */
static volatile u32 hook_draw_count;

static char prx_path[128];

#define VISIBLE_ROWS 9

/* ------------------------------------------------------------------------ */
/* Small helpers (the plugin links no libc)                                 */
/* ------------------------------------------------------------------------ */

static int lower(int c)
{
	return (c >= 'A' && c <= 'Z') ? c + 32 : c;
}

static int ieq_n(const char *a, const char *b, int n)
{
	int i;

	for (i = 0; i < n; i++)
		if (lower((unsigned char)a[i]) != lower((unsigned char)b[i]))
			return 0;
	return 1;
}

static void str_append(char *dst, int cap, const char *src)
{
	int n = strlen(dst);

	while (*src && n < cap - 1)
		dst[n++] = *src++;
	dst[n] = 0;
}

static void mem_move(char *dst, const char *src, int n)
{
	int i;

	if (dst < src) {
		for (i = 0; i < n; i++)
			dst[i] = src[i];
	} else {
		for (i = n - 1; i >= 0; i--)
			dst[i] = src[i];
	}
}

/* A block of user memory, freed with mem_free. Normally a partition block.
   Epinephrine hands out the block but sceKernelGetBlockHeadAddr returns NULL
   for it, so there each allocation is a VPL of its own instead: allocating
   from it gives the address directly, and deleting it frees everything. */
#define VPL_SLACK 0x100   /* pool bookkeeping */
static int mem_use_vpl;

static void *mem_alloc(SceUID *uid, u32 size)
{
	void *p = NULL;

	if (!mem_use_vpl) {
		*uid = sceKernelAllocPartitionMemory(2, "xmbih_menu", PSP_SMEM_Low,
			size, NULL);
		if (*uid < 0) {
			MLOG("alloc partition failed", 0, *uid, size);
			return NULL;
		}
		p = sceKernelGetBlockHeadAddr(*uid);
		if (p)
			return p;
		MLOG("block head NULL, switching to VPL", 0, *uid, size);
		sceKernelFreePartitionMemory(*uid);
		mem_use_vpl = 1;
	}
	*uid = sceKernelCreateVpl("xmbih_menu", 2, 0, size + VPL_SLACK, NULL);
	if (*uid < 0) {
		MLOG("create VPL failed", 0, *uid, size);
		return NULL;
	}
	if (sceKernelTryAllocateVpl(*uid, size, &p) < 0 || !p) {
		MLOG("allocate VPL failed", 0, *uid, size);
		sceKernelDeleteVpl(*uid);
		*uid = -1;
		return NULL;
	}
	return p;
}

static void mem_free(SceUID *uid)
{
	if (*uid >= 0) {
		if (mem_use_vpl)
			sceKernelDeleteVpl(*uid);
		else
			sceKernelFreePartitionMemory(*uid);
	}
	*uid = -1;
}

/* File I/O into or out of mem_alloc blocks. Defensive: should a virtual
   Memory Stick ever refuse a call with such a block as the buffer, it is
   redone at the same file position through a small stack buffer (stack
   buffers are what minIni uses at boot, so they are known to work), and every
   later call goes that way straight away. Otherwise the direct path is kept.
   This matters most for save_ini, which has already truncated the file. */
#define IO_BOUNCE 512
static int io_direct = 1;

static void io_refused(const char *what, int r)
{
	io_direct = 0;
	MLOG(what, "direct I/O refused, bouncing via stack", r, 0);
	(void)what;
	(void)r;
}

/* Up to n bytes from file position pos into dst; returns the count (0 at
   EOF) or a negative error. */
static int __attribute__((noinline)) io_read_at(SceUID fd, u32 pos, void *dst,
	int n)
{
	char tmp[IO_BOUNCE];
	int done = 0;

	if (io_direct) {
		int r = sceIoRead(fd, dst, n);

		if (r >= 0)
			return r;
		io_refused("read", r);
		sceIoLseek32(fd, pos, PSP_SEEK_SET);
	}
	while (done < n) {
		int want = n - done < IO_BOUNCE ? n - done : IO_BOUNCE;
		int r = sceIoRead(fd, tmp, want);

		if (r < 0)
			return done ? done : r;
		if (r == 0)
			break;
		memcpy((char *)dst + done, tmp, r);
		done += r;
	}
	return done;
}

/* All n bytes of src to fd, written from file position pos; 1 on success. */
static int __attribute__((noinline)) io_write_at(SceUID fd, u32 pos,
	const void *src, int n)
{
	char tmp[IO_BOUNCE];
	int done = 0;

	if (io_direct) {
		int r = sceIoWrite(fd, src, n);

		if (r == n)
			return 1;
		if (r >= 0)
			return 0;
		io_refused("write", r);
		sceIoLseek32(fd, pos, PSP_SEEK_SET);
	}
	while (done < n) {
		int want = n - done < IO_BOUNCE ? n - done : IO_BOUNCE;

		memcpy(tmp, (const char *)src + done, want);
		if (sceIoWrite(fd, tmp, want) != want)
			return 0;
		done += want;
	}
	return 1;
}

/* "ms0:" from "ms0:/SEPLUGINS/xmbih.prx". */
static void device_of(const char *path, char *dev, int cap)
{
	int i;

	for (i = 0; path[i] && path[i] != ':' && i < cap - 2; i++)
		dev[i] = path[i];
	dev[i] = ':';
	dev[i + 1] = 0;
}

/* ------------------------------------------------------------------------ */
/* Registry (system language, confirm button)                               */
/* ------------------------------------------------------------------------ */

static int reg_get_int(const char *dir, const char *name, int def)
{
	struct RegParam reg;
	REGHANDLE h, hd, hk;
	unsigned int type;
	SceSize size;
	int val = def, v;

	memset(&reg, 0, sizeof(reg));
	reg.regtype = 1;
	reg.namelen = strlen("/system");
	reg.unk2 = 1;
	reg.unk3 = 1;
	strcpy(reg.name, "/system");

	if (sceRegOpenRegistry(&reg, 2, &h) < 0)
		return def;
	if (sceRegOpenCategory(h, dir, 2, &hd) >= 0) {
		if (sceRegGetKeyInfo(hd, name, &hk, &type, &size) >= 0 &&
		    sceRegGetKeyValue(hd, hk, &v, 4) >= 0)
			val = v;
		sceRegCloseCategory(hd);
	}
	sceRegCloseRegistry(h);
	return val;
}

/* ------------------------------------------------------------------------ */
/* Font                                                                     */
/* ------------------------------------------------------------------------ */

/* Text is drawn with the PSP's own fonts from flash0:/font, the NewRodin
   typeface the XMB uses. When the menu opens, only the characters its text
   needs are decoded into a small cache, which is freed when it closes. The
   Unifont subset compiled into the plugin draws whatever those fonts lack
   (or everything, if they cannot be read).

   A glyph handle is an index into the Unifont table, or MENU_GLYPH_COUNT +
   an index into the cache. */

#define ROW_H 18	/* text row height */
#define BASE  15	/* baseline, from the top of a row */

typedef struct {
	u16 cp;
	u8 w, h;
	signed char left, top;	/* top = rows above the baseline */
	u8 adv;
	u8 pad;
	u32 off;		/* 4-bit alpha in fg_pix, row-major, low nibble first */
} FwGlyph;

static SceUID fg_mem = -1;
static FwGlyph *fg;
static unsigned char *fg_pix;
static int fg_count;

static const char *utf8_next(const char *s, u32 *cp)
{
	const unsigned char *p = (const unsigned char *)s;
	u32 c = p[0];

	if (c < 0x80) {
		*cp = c;
		return s + 1;
	}
	if ((c & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80) {
		*cp = ((c & 0x1F) << 6) | (p[1] & 0x3F);
		return s + 2;
	}
	if ((c & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 &&
	    (p[2] & 0xC0) == 0x80) {
		*cp = ((c & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
		return s + 3;
	}
	if ((c & 0xF8) == 0xF0 && (p[1] & 0xC0) == 0x80 &&
	    (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80) {
		*cp = '?';
		return s + 4;
	}
	/* Not UTF-8: read the byte as Latin-1, so an override saved by an editor
	   in "ANSI" still shows its accented letters. */
	*cp = c;
	return s + 1;
}

static int glyph_find(u32 cp)
{
	int lo = 0, hi = fg_count - 1;

	while (lo <= hi) {
		int mid = (lo + hi) >> 1;

		if (fg[mid].cp == cp)
			return MENU_GLYPH_COUNT + mid;
		if (fg[mid].cp < cp)
			lo = mid + 1;
		else
			hi = mid - 1;
	}
	lo = 0;
	hi = MENU_GLYPH_COUNT - 1;
	while (lo <= hi) {
		int mid = (lo + hi) >> 1;
		u32 v = menu_glyph_cp[mid];

		if (v == cp)
			return mid;
		if (v < cp)
			lo = mid + 1;
		else
			hi = mid - 1;
	}
	return -1;
}

static int glyph_index(u32 cp)
{
	int g = glyph_find(cp);

	return g >= 0 ? g : glyph_find('?');
}

static int glyph_wide(int g)
{
	return (menu_glyph_wide[g >> 3] >> (g & 7)) & 1;
}

static int glyph_width(int g)
{
	if (g < 0)
		return 0;
	if (g >= MENU_GLYPH_COUNT)
		return fg[g - MENU_GLYPH_COUNT].adv;
	return glyph_wide(g) ? 16 : 8;
}

/* Width of the first len bytes of s (len < 0: up to the NUL). */
static int text_width_n(const char *s, int len)
{
	const char *end = len < 0 ? 0 : s + len;
	int w = 0;
	u32 cp;

	while (*s && (!end || s < end)) {
		s = utf8_next(s, &cp);
		w += glyph_width(glyph_index(cp));
	}
	return w;
}

static int text_width(const char *s)
{
	return text_width_n(s, -1);
}

static int utf8_count_n(const char *s, int len)
{
	const char *end = len < 0 ? 0 : s + len;
	int n = 0;
	u32 cp;

	while (*s && (!end || s < end)) {
		s = utf8_next(s, &cp);
		n++;
	}
	return n;
}

/* Text up to 1px per SQUEEZE_EVERY character gaps too wide for its space
   is drawn slightly tighter instead of being cut short (draw_text_n). */
#define SQUEEZE_EVERY 3

static int __attribute__((unused)) text_fits(const char *s, int maxw)
{
	int over = text_width(s) - maxw;

	return over <= 0 || over * SQUEEZE_EVERY <= utf8_count_n(s, -1) - 1;
}

/* --- Reading flash0 font files ------------------------------------------ */

/* Reads go through a few 4 KB windows per file, so the character map,
   pointer table and glyph data each keep theirs (characters are looked up
   in code point order, so each region is read mostly forward). */
#define FF_WIN  4096
#define FF_WINS 8

typedef struct {
	SceUID fd;
	u32 size;
	u32 tick;
	u32 off[FF_WINS];
	int len[FF_WINS];
	u32 used[FF_WINS];
	unsigned char win[FF_WINS][FF_WIN];
} FFile;

static int ff_byte(FFile *f, u32 off)
{
	u32 base = off & ~(u32)(FF_WIN - 1);
	int i, lru = 0, n;

	if (off >= f->size)
		return -1;
	for (i = 0; i < FF_WINS; i++) {
		if (f->len[i] > 0 && f->off[i] == base) {
			f->used[i] = ++f->tick;
			return off - base < (u32)f->len[i] ? f->win[i][off - base] : -1;
		}
		if (f->used[i] < f->used[lru])
			lru = i;
	}
	sceIoLseek32(f->fd, base, PSP_SEEK_SET);
	/* A read may return less than asked before EOF; keep going. */
	for (n = 0; n < FF_WIN; ) {
		int got = io_read_at(f->fd, base + n, f->win[lru] + n, FF_WIN - n);

		if (got <= 0)
			break;
		n += got;
	}
	f->off[lru] = base;
	f->len[lru] = n;
	f->used[lru] = ++f->tick;
	return off - base < (u32)f->len[lru] ? f->win[lru][off - base] : -1;
}

/* n (<= 32) bits starting at bit pos, least significant first. */
static u32 ff_bits(FFile *f, u32 pos, int n)
{
	u32 v = 0;
	int got = 0;

	while (got < n) {
		int b = ff_byte(f, pos >> 3), sh = pos & 7, take = 8 - sh;

		if (b < 0)
			b = 0;
		if (take > n - got)
			take = n - got;
		v |= ((u32)(b >> sh) & ((1u << take) - 1)) << got;
		got += take;
		pos += take;
	}
	return v;
}

static u32 ff_u32(FFile *f, u32 off)
{
	return ff_bits(f, off * 8, 32);
}

enum { FONT_PGF, FONT_BWFON };

/* jpn0 and kr0 are drawn at the regular size (648, like ltn0); the menu's
   Latin text is ltn8 (448). CJK glyphs are scaled by 448/648 = 56/81 so every
   language comes out at the same size. */
#define SHRINK_NUM 56
#define SHRINK_DEN 81
#define SHRINK_MAX (48 * SHRINK_NUM / SHRINK_DEN + 2)	/* 48px in, at most */

typedef struct {
	FFile f;
	int kind;
	int rev;
	u32 first, last;
	u32 cm_len, cm_bpe, cp_len, cp_bpe;
	u32 cm_off, cp_off, data_off;
	int adv_n;
	int comp_n;
	int shrink;	/* glyphs are scaled by SHRINK_NUM / SHRINK_DEN */
	s32 adv[256];
	u16 comp[16][2];
} Font;

static u32 pgf_table_bytes(u32 n, u32 bpe)
{
	return ((n * bpe + 31) & ~31u) / 8;
}

static int font_open(Font *t, const char *path, int kind)
{
	FFile *f = &t->f;
	u32 p, hsize, dim_n, x_n, y_n, sh_len, sh_bpe, c2_n = 0;
	int i;

	memset(t, 0, sizeof(*t));
	f->fd = sceIoOpen(path, PSP_O_RDONLY, 0);
	if (f->fd < 0)
		return 0;
	/* Size from the directory entry, else sceIoLseek32(SEEK_END). Failing
	   both, read unbounded: ff_byte copes with short reads past the end. */
	{
		SceIoStat st;

		memset(&st, 0, sizeof(st));
		if (sceIoGetstat(path, &st) >= 0 && st.st_size > 0)
			f->size = (u32)st.st_size;
		else {
			int s = sceIoLseek32(f->fd, 0, PSP_SEEK_END);

			f->size = s > 0 ? (u32)s : 0x7FFFFFFF;
		}
	}
	t->kind = kind;
	if (kind == FONT_BWFON)
		return f->size >= 36;

	if (f->size < 0x200 || ff_byte(f, 4) != 'P' || ff_byte(f, 5) != 'G' ||
	    ff_byte(f, 6) != 'F' || ff_byte(f, 7) != '0')
		goto bad;
	hsize = ff_bits(f, 2 * 8, 16);
	t->rev = ff_u32(f, 8);
	t->cm_len = ff_u32(f, 16);
	t->cp_len = ff_u32(f, 20);
	t->cm_bpe = ff_u32(f, 24);
	t->cp_bpe = ff_u32(f, 28);
	t->first = ff_bits(f, 182 * 8, 16);
	t->last = ff_bits(f, 184 * 8, 16);
	dim_n = ff_byte(f, 258);
	x_n = ff_byte(f, 259);
	y_n = ff_byte(f, 260);
	t->adv_n = ff_byte(f, 261);
	sh_len = ff_u32(f, 364);
	sh_bpe = ff_u32(f, 368);
	if (t->cm_bpe < 1 || t->cm_bpe > 32 || t->cp_bpe < 1 || t->cp_bpe > 32 ||
	    sh_bpe > 32 || t->cm_len > 0x10000 || t->cp_len > 0x10000 ||
	    sh_len > 0x10000 || hsize < 0x188 || hsize > 0x400)
		goto bad;
	if (t->rev == 3) {
		t->comp_n = ff_u32(f, 0x188 + 4) & 0xFFFF;
		c2_n = ff_u32(f, 0x188 + 12) & 0xFFFF;
		if (t->comp_n > 16 || c2_n > 0x1000)
			goto bad;
	}

	p = hsize;
	p += 8 * dim_n + 8 * x_n + 8 * y_n;
	for (i = 0; i < t->adv_n; i++)
		t->adv[i] = ff_u32(f, p + i * 8);
	p += 8 * t->adv_n;
	p += pgf_table_bytes(sh_len, sh_bpe);
	for (i = 0; i < t->comp_n; i++) {
		t->comp[i][0] = ff_bits(f, (p + i * 4) * 8, 16);
		t->comp[i][1] = ff_bits(f, (p + i * 4 + 2) * 8, 16);
	}
	p += 4 * t->comp_n + 4 * c2_n;
	t->cm_off = p;
	p += pgf_table_bytes(t->cm_len, t->cm_bpe);
	t->cp_off = p;
	p += pgf_table_bytes(t->cp_len, t->cp_bpe);
	t->data_off = p;
	if (p >= f->size)
		goto bad;
	return 1;

bad:
	sceIoClose(f->fd);
	f->fd = -1;
	return 0;
}

static void font_close(Font *t)
{
	if (t->f.fd >= 0)
		sceIoClose(t->f.fd);
	t->f.fd = -1;
}

/* gb3s1518.bwfon: 16x18 one-bit glyphs, no header, in Unicode order over
   the GBK repertoire plus CJK Extension A. Only the ideograph runs (whose
   positions are certain) are used; the other fonts cover the rest. */
static int bwfon_index(u32 cp)
{
	if (cp >= 0x4E00 && cp <= 0x9FA5)
		return 7326 + (cp - 0x4E00);
	if (cp >= 0x3400 && cp <= 0x4DB5)
		return 744 + (cp - 0x3400);
	return -1;
}

static int pgf_index(Font *t, u32 cp)
{
	u32 i, g;

	if (t->rev == 3) {
		u32 base = 0;
		int k;

		for (k = 0; k < t->comp_n; k++) {
			if (cp >= t->comp[k][0] && cp < (u32)t->comp[k][0] + t->comp[k][1])
				break;
			base += t->comp[k][1];
		}
		if (k == t->comp_n)
			return -1;
		i = base + cp - t->comp[k][0];
	} else {
		if (cp < t->first || cp > t->last)
			return -1;
		i = cp - t->first;
	}
	if (i >= t->cm_len)
		return -1;
	g = ff_bits(&t->f, t->cm_off * 8 + i * t->cm_bpe, t->cm_bpe);
	return g < t->cp_len ? (int)g : -1;
}

/* Metrics of cp's glyph, and the bit position and flags of its bitmap. */
static int font_glyph(Font *t, u32 cp, FwGlyph *g, u32 *bitpos, int *flags)
{
	FFile *f = &t->f;
	u32 pos, a;
	int i, v;

	if (t->kind == FONT_BWFON) {
		i = bwfon_index(cp);
		if (i < 0 || (u32)(i + 1) * 36 > f->size)
			return 0;
		g->w = 16;
		g->h = 18;
		g->left = 0;
		g->top = 15;
		g->adv = t->shrink ? (16 * SHRINK_NUM + SHRINK_DEN / 2) / SHRINK_DEN
			: 16;
		*bitpos = (u32)i * 36 * 8;
		*flags = 0;
		return 1;
	}

	i = pgf_index(t, cp);
	if (i < 0)
		return 0;
	pos = (t->data_off + ff_bits(f, t->cp_off * 8 + i * t->cp_bpe,
		t->cp_bpe) * 4) * 8;
	pos += 14;
	g->w = ff_bits(f, pos, 7);
	g->h = ff_bits(f, pos + 7, 7);
	v = ff_bits(f, pos + 14, 7);
	g->left = v >= 64 ? v - 128 : v;
	v = ff_bits(f, pos + 21, 7);
	g->top = v >= 64 ? v - 128 : v;
	*flags = ff_bits(f, pos + 28, 6);
	pos += 28 + 6 + 7 + 9;
	pos += (*flags & 0x04) ? 8 : 64;	/* dimensions */
	pos += (*flags & 0x08) ? 8 : 64;	/* x bearing */
	pos += (*flags & 0x10) ? 8 : 64;	/* y bearing */
	if (*flags & 0x20) {
		v = ff_bits(f, pos, 8);
		a = v < t->adv_n ? (u32)t->adv[v] : 0;
		pos += 8;
	} else {
		a = ff_bits(f, pos, 32);
		pos += 64;
	}
	if (t->shrink)
		a = a * SHRINK_NUM / SHRINK_DEN;
	a = (a + 32) >> 6;
	g->adv = a > 64 ? 64 : a;
	*bitpos = pos;
	return g->w <= 48 && g->h <= 48;
}

static void put_alpha(unsigned char *dst, int dw, int dh, int x, int y, int a)
{
	int k;

	if (x < 0 || y < 0 || x >= dw || y >= dh)
		return;
	k = y * dw + x;
	if (k & 1) {
		if ((dst[k >> 1] >> 4) < a)
			dst[k >> 1] = (dst[k >> 1] & 0x0F) | (a << 4);
	} else if ((dst[k >> 1] & 0x0F) < a) {
		dst[k >> 1] = (dst[k >> 1] & 0xF0) | a;
	}
}

/* Decode a glyph bitmap into dst (dw x dh, 4-bit alpha) at (ox, oy). */
static void font_decode(Font *t, const FwGlyph *g, u32 pos, int flags,
	unsigned char *dst, int dw, int dh, int ox, int oy, int depth)
{
	FFile *f = &t->f;
	int n = g->w * g->h, i = 0, k;

	if (t->kind == FONT_BWFON) {
		for (i = 0; i < 18; i++) {
			u32 row = ff_bits(f, pos + i * 16, 8) << 8 |
				ff_bits(f, pos + i * 16 + 8, 8);

			for (k = 0; k < 16; k++)
				if (row & (0x8000 >> k))
					put_alpha(dst, dw, dh, ox + k, oy + i, 15);
		}
		return;
	}

	if ((flags & 3) == 3) {
		/* Hangul syllables are up to three jamo glyphs drawn together. */
		for (k = 0; k < 3 && depth == 0; k++) {
			u32 c = ff_bits(f, pos + k * 16, 16), spos;
			FwGlyph sub;
			int sflags;

			if (!c)
				break;
			if (font_glyph(t, c, &sub, &spos, &sflags) && (sflags & 3) != 3)
				font_decode(t, &sub, spos, sflags, dst, dw, dh,
					ox + sub.left - g->left, oy + g->top - sub.top, 1);
		}
		return;
	}

	/* Nibble RLE: 0-7 = repeat the next value n+1 times, 8-15 = 16-n
	   literal values. Rows or columns, as flags say. */
	while (i < n && (pos >> 3) < f->size) {
		int nib = ff_bits(f, pos, 4), cnt, v = 0;

		pos += 4;
		if (nib < 8) {
			v = ff_bits(f, pos, 4);
			pos += 4;
			cnt = nib + 1;
		} else {
			cnt = 16 - nib;
		}
		while (cnt-- > 0 && i < n) {
			int x, y;

			if (nib >= 8) {
				v = ff_bits(f, pos, 4);
				pos += 4;
			}
			if ((flags & 3) == 1) {
				x = i % g->w;
				y = i / g->w;
			} else {
				x = i / g->h;
				y = i % g->h;
			}
			if (v)
				put_alpha(dst, dw, dh, ox + x, oy + y, v);
			i++;
		}
	}
}

#define FW_MAX_CHARS 512
#define FW_MAX_FONTS 3
#define FW_STAGE (40 * 1024)	/* decoded bitmaps; 8-31 KB are needed */

/* Temporary, while the menu opens: one font is open at a time. */
typedef struct {
	Font font;
	u16 cps[FW_MAX_CHARS];
	u8 have[FW_MAX_CHARS];
	FwGlyph g[FW_MAX_CHARS];
	unsigned char big[48 * 48 / 2];		/* a glyph before shrinking */
	u32 acc[SHRINK_MAX * SHRINK_MAX];	/* coverage while shrinking */
	unsigned char pix[FW_STAGE];
} FwWork;

static int floor_div(int a, int b)
{
	return a >= 0 ? a / b : -((-a + b - 1) / b);
}

/* Scale the glyph in w->big (g's size, 4-bit alpha) by SHRINK_NUM/DEN into
   dst by area averaging, and rewrite g's box to match. The box is placed
   relative to the pen position and baseline, so glyphs keep their spacing
   and stay on the line. Returns the bytes used at dst. */
static u32 glyph_shrink(FwWork *w, FwGlyph *g, unsigned char *dst)
{
	/* Positions in 1/SHRINK_DEN of a destination pixel: one source pixel
	   is SHRINK_NUM units wide, one destination pixel SHRINK_DEN. */
	int x0 = g->left * SHRINK_NUM, y0 = -g->top * SHRINK_NUM;
	int dl = floor_div(x0, SHRINK_DEN), dt = floor_div(y0, SHRINK_DEN);
	int dw = floor_div(x0 + g->w * SHRINK_NUM + SHRINK_DEN - 1, SHRINK_DEN) - dl;
	int dh = floor_div(y0 + g->h * SHRINK_NUM + SHRINK_DEN - 1, SHRINK_DEN) - dt;
	int x, y, k;

	if (dw > SHRINK_MAX)
		dw = SHRINK_MAX;
	if (dh > SHRINK_MAX)
		dh = SHRINK_MAX;
	memset(w->acc, 0, sizeof(w->acc));
	for (y = 0; y < g->h; y++) {
		int uy = y0 + y * SHRINK_NUM - dt * SHRINK_DEN;
		int ty = uy / SHRINK_DEN;
		int oy = (ty + 1) * SHRINK_DEN - uy;

		if (oy > SHRINK_NUM)
			oy = SHRINK_NUM;
		for (x = 0; x < g->w; x++) {
			int ux = x0 + x * SHRINK_NUM - dl * SHRINK_DEN;
			int tx = ux / SHRINK_DEN;
			int ox = (tx + 1) * SHRINK_DEN - ux, a;

			k = y * g->w + x;
			a = (k & 1) ? w->big[k >> 1] >> 4 : w->big[k >> 1] & 15;
			if (!a)
				continue;
			if (ox > SHRINK_NUM)
				ox = SHRINK_NUM;
			/* A source pixel overlaps at most 2x2 destination pixels. */
			if (tx < dw && ty < dh)
				w->acc[ty * SHRINK_MAX + tx] += a * ox * oy;
			if (tx + 1 < dw && ty < dh)
				w->acc[ty * SHRINK_MAX + tx + 1] += a * (SHRINK_NUM - ox) * oy;
			if (tx < dw && ty + 1 < dh)
				w->acc[(ty + 1) * SHRINK_MAX + tx] += a * ox * (SHRINK_NUM - oy);
			if (tx + 1 < dw && ty + 1 < dh)
				w->acc[(ty + 1) * SHRINK_MAX + tx + 1] +=
					a * (SHRINK_NUM - ox) * (SHRINK_NUM - oy);
		}
	}
	memset(dst, 0, (dw * dh + 1) / 2);
	for (y = 0; y < dh; y++)
		for (x = 0; x < dw; x++) {
			u32 v = w->acc[y * SHRINK_MAX + x];

			/* The GBK font is 1-bit with 1px strokes; shrunk, a stroke
			   covers well under a pixel and would come out faint. */
			if (w->font.kind == FONT_BWFON)
				v *= 2;
			v = (v + SHRINK_DEN * SHRINK_DEN / 2) / (SHRINK_DEN * SHRINK_DEN);

			if (v)
				put_alpha(dst, dw, dh, x, y, v > 15 ? 15 : v);
		}
	g->w = dw;
	g->h = dh;
	g->left = dl;
	g->top = -dt;
	return (dw * dh + 1) / 2;
}

static void add_cp(FwWork *w, int *n, u32 cp)
{
	int lo = 0, hi = *n - 1, i;

	/* Below 0x20 are the button icons; ◀ ▶ are drawn by the menu itself
	   and stay Unifont so every language gets the same frame. */
	if (cp < 0x20 || cp > 0xFFFF || cp == 0x25C0 || cp == 0x25B6 ||
	    *n >= FW_MAX_CHARS)
		return;
	while (lo <= hi) {
		int mid = (lo + hi) >> 1;

		if (w->cps[mid] == cp)
			return;
		if (w->cps[mid] < cp)
			lo = mid + 1;
		else
			hi = mid - 1;
	}
	for (i = *n; i > lo; i--)
		w->cps[i] = w->cps[i - 1];
	w->cps[lo] = cp;
	(*n)++;
}

static void add_text(FwWork *w, int *n, const char *s)
{
	u32 cp;

	while (*s) {
		s = utf8_next(s, &cp);
		add_cp(w, n, cp);
	}
}

static void fw_unload(void)
{
	fg_count = 0;
	fg = NULL;
	fg_pix = NULL;
	mem_free(&fg_mem);
}

/* Decode every character the menu can show for this language. */
static void fw_load(int lang)
{
	static const char *const ltn_small = "flash0:/font/ltn8.pgf";
	static const char *const jpn = "flash0:/font/jpn0.pgf";
	static const char *const kr = "flash0:/font/kr0.pgf";
	static const char *const gb = "flash0:/font/gb3s1518.bwfon";
	const char *paths[FW_MAX_FONTS] = { ltn_small, 0, 0 };
	int kinds[FW_MAX_FONTS] = { FONT_PGF, FONT_PGF, FONT_PGF };
	SceUID work_mem = -1;
	FwWork *w;
	int n = 0, found = 0, i, j;
	u32 pix = 0;

	fw_unload();

	/* Every language uses the small size of the XMB's Latin font, which
	   keeps long labels on one line, for the characters it has. The rest
	   come, shrunk to match, from the Japanese or Korean font, and Chinese
	   takes its ideographs from the GBK font first. */
	if (lang == 0) {
		paths[1] = jpn;
	} else if (lang == 9) {
		paths[1] = kr;
	} else if (lang == 10 || lang == 11) {
		paths[1] = gb;
		kinds[1] = FONT_BWFON;
		paths[2] = jpn;
	}

	w = mem_alloc(&work_mem, sizeof(FwWork));
	if (!w)
		return;
	for (i = 0; i < STR_COUNT; i++)
		add_text(w, &n, m_str[i]);
	for (i = 0x20; i < 0x7F; i++)
		add_cp(w, &n, i);
	add_text(w, &n, ini_path);
	add_cp(w, &n, 0x2026);
	memset(w->have, 0, sizeof(w->have));
	memset(w->pix, 0, sizeof(w->pix));

	/* Each font in turn fills in what the ones before it lacked. */
	for (j = 0; j < FW_MAX_FONTS; j++) {
		if (!paths[j] || !font_open(&w->font, paths[j], kinds[j]))
			continue;
		w->font.shrink = paths[j] != ltn_small;
		for (i = 0; i < n; i++) {
			FwGlyph *g = &w->g[i];
			u32 pos, size;
			int fl;

			if (w->have[i] ||
			    !font_glyph(&w->font, w->cps[i], g, &pos, &fl))
				continue;
			size = (g->w * g->h + 1) / 2;
			if (w->font.shrink) {
				/* A box can grow by a pixel each way when it is shrunk
				   onto the pixel grid; reserve the larger of the two. */
				u32 sw = g->w * SHRINK_NUM / SHRINK_DEN + 2;
				u32 sh = g->h * SHRINK_NUM / SHRINK_DEN + 2;

				if ((sw * sh + 1) / 2 > size)
					size = (sw * sh + 1) / 2;
			}
			if (pix + size > FW_STAGE)
				continue;
			g->cp = w->cps[i];
			g->off = pix;
			if (w->font.shrink) {
				memset(w->big, 0, (g->w * g->h + 1) / 2);
				font_decode(&w->font, g, pos, fl, w->big, g->w, g->h,
					0, 0, 0);
				size = glyph_shrink(w, g, w->pix + pix);
			} else {
				font_decode(&w->font, g, pos, fl, w->pix + pix, g->w,
					g->h, 0, 0, 0);
			}
			pix += size;
			w->have[i] = 1;
			found++;
		}
		font_close(&w->font);
	}

	/* Keep an exact copy, in code point order. */
	if (found) {
		unsigned char *mem = mem_alloc(&fg_mem,
			found * sizeof(FwGlyph) + pix + 4);

		if (mem) {
			FwGlyph *tab = (FwGlyph *)mem;
			int k = 0;

			for (i = 0; i < n; i++)
				if (w->have[i])
					tab[k++] = w->g[i];
			memcpy(mem + found * sizeof(FwGlyph), w->pix, pix);
			fg = tab;
			fg_pix = mem + found * sizeof(FwGlyph);
			fg_count = found;
		}
	}
	mem_free(&work_mem);
}

/* Whole file (at most max bytes) into a fresh block of *uid, NUL-terminated.
   The file is read straight through until EOF, without trusting a size from
   sceIoLseek32(SEEK_END), and through io_read_at, which works on Epinephrine
   (see there).
   Returns the buffer and *len >= 1; NULL with *len = 0 if the file is missing
   or empty; NULL with *len = -1 on a read error, no memory, or a file larger
   than max. */
static char *read_file(const char *path, SceUID *uid, int max, int *len)
{
	SceUID fd;
	int total = 0, n;
	char *buf;

	*uid = -1;
	*len = 0;
	fd = sceIoOpen(path, PSP_O_RDONLY, 0777);
	if (fd < 0)
		return NULL;
	buf = mem_alloc(uid, max + 1);
	if (!buf) {
		sceIoClose(fd);
		*len = -1;
		return NULL;
	}
	/* Ask for one byte past max so an oversized file is caught. */
	while (total <= max) {
		n = io_read_at(fd, total, buf + total, max + 1 - total);
		if (n < 0) {
			total = -1;
			break;
		}
		if (n == 0)
			break;
		total += n;
	}
	sceIoClose(fd);
	if (total <= 0 || total > max) {
		mem_free(uid);
		*len = total == 0 ? 0 : -1;
		return NULL;
	}
	buf[total] = 0;
	*len = total;
	return buf;
}

/* ------------------------------------------------------------------------ */
/* Language                                                                 */
/* ------------------------------------------------------------------------ */

static SceUID lang_mem = -1;

static int load_lang_file(const char *path)
{
	int size, n;
	char *p;

	p = read_file(path, &lang_mem, 16 * 1024, &size);
	if (!p)
		return 0;
	if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB &&
	    (unsigned char)p[2] == 0xBF)
		p += 3;

	/* One string per line; blank lines are skipped and trailing blanks
	   trimmed, exactly like Game Categories Lite's GetLine(). Lines past the
	   last one keep the built-in English. */
	n = 0;
	while (*p && n < STR_COUNT) {
		char *start = p, *end;

		while (*p && *p != '\r' && *p != '\n')
			p++;
		end = p;
		while (*p == '\r' || *p == '\n')
			*p++ = 0;
		while (end > start && (end[-1] == ' ' || end[-1] == '\t'))
			*--end = 0;
		if (end > start)
			m_str[n++] = start;
	}
	return 1;
}

static int can_draw(const char *t)
{
	u32 cp;

	while (*t) {
		t = utf8_next(t, &cp);
		if (glyph_find(cp) < 0)
			return 0;
	}
	return 1;
}

#define LANG_DIRS 4

/* The folders searched for translation files, best first. */
static void lang_dirs(char dirs[LANG_DIRS][128])
{
	char *slash;
	int i;

	for (i = 0; i < LANG_DIRS; i++)
		dirs[i][0] = 0;

	strcpy(dirs[1], prx_path);
	slash = strrchr(dirs[1], '/');
	if (slash) {
		*slash = 0;
		strcpy(dirs[0], dirs[1]);
		str_append(dirs[0], 128, "/translations");
	} else {
		dirs[1][0] = 0;
	}

	device_of(prx_path[0] ? prx_path : ini_path, dirs[3], 8);
	str_append(dirs[3], 128, "/seplugins");
	strcpy(dirs[2], dirs[3]);
	str_append(dirs[2], 128, "/translations");
}

static void load_language(void)
{
	int lang = reg_get_int("/CONFIG/SYSTEM/XMB", "language", 1);
	char dirs[LANG_DIRS][128], path[160];
	const char *code;
	int i, found = 0;

	if (lang < 0 || lang >= MENU_LANG_COUNT)
		lang = 1;
	code = menu_lang_codes[lang];
	for (i = 0; i < STR_COUNT; i++)
		m_str[i] = menu_str_en + menu_str_en_off[i];

	/* 0 = O confirms (Japan), 1 = X confirms. */
	m_confirm_is_circle =
		reg_get_int("/CONFIG/SYSTEM/XMB", "button_assign", 1) == 0;

	lang_dirs(dirs);
	for (i = 0; i < LANG_DIRS && !found; i++) {
		if (!dirs[i][0])
			continue;
		path[0] = 0;
		str_append(path, sizeof(path), dirs[i]);
		str_append(path, sizeof(path), "/xmbih_");
		str_append(path, sizeof(path), code);
		str_append(path, sizeof(path), ".txt");
		found = load_lang_file(path);
	}

	fw_load(lang);

	/* If flash0's fonts could not be read, a translation the built-in font
	   cannot draw would be a screen of '?': English reads better. (With the
	   fonts, a stray unknown character just shows as '?'.) */
	for (i = 0; i < STR_COUNT && can_draw(m_str[i]); i++)
		;
	if (i < STR_COUNT && !fg_count) {
		for (i = 0; i < STR_COUNT; i++)
			m_str[i] = menu_str_en + menu_str_en_off[i];
		mem_free(&lang_mem);
	}
}

/* ------------------------------------------------------------------------ */
/* Drawing                                                                  */
/* ------------------------------------------------------------------------ */

#define SCR_W 480
#define SCR_H 272

#define BOX_X 8
#define BOX_Y 4
#define BOX_W 464
#define BOX_H 264
#define TEXT_L (BOX_X + 10)
#define TEXT_R (BOX_X + BOX_W - 12)
/* Space between the widest value's ▶ and TEXT_R (the scrollbar is beyond). */
#define LABEL_GAP 11   /* label end to the ◀ of its row's widest value */
/* The selection highlight spans SEL_L..SEL_R-1; labels start TEXT_L - SEL_L
   inside it, and the widest value's ▶ ends the same distance from SEL_R. */
#define SEL_L      (BOX_X + 4)
#define SEL_R      (BOX_X + BOX_W - 12)
#define ARROW_INK_R 6  /* ▶'s rightmost lit column, from its x */
#define ARROW_R_X  (SEL_R - 1 - (TEXT_L - SEL_L) - ARROW_INK_R)

/* Vertical layout, in ROW_H text rows. */
#define Y_TITLE  (BOX_Y + 3)
#define Y_TAB    (Y_TITLE + ROW_H + 1)
#define Y_SEP1   (Y_TAB + ROW_H + 1)
#define Y_LIST   (Y_SEP1 + 2)
#define Y_SEP2   (Y_LIST + VISIBLE_ROWS * ROW_H + 1)
#define Y_PATH   (Y_SEP2 + 2)
#define Y_HELP   (Y_PATH + ROW_H)
#define Y_BTNS   (Y_HELP + ROW_H)

/* 0x00BBGGRR */
#define COL_BG       0x2A1A10
#define COL_BORDER   0xB09070
#define COL_TITLE    0xFFFFFF
#define COL_TEXT     0xE8E8E8
#define COL_DIM      0xA09080
#define COL_TAB      0x60E0FF
#define COL_SEL_BG   0x8A5A30
#define COL_SHOW     0xC8C8C8
#define COL_ON       0x70E070
#define COL_HIDE     0x40B0FF
#define COL_HIDE_CAT 0x6060FF
#define COL_DLG_BG   0x3C2818

typedef struct {
	u32 base;
	int bw;
	int fmt;
} Surf;

static u32 native_color(const Surf *s, u32 rgb)
{
	u32 r = rgb & 0xFF, g = (rgb >> 8) & 0xFF, b = (rgb >> 16) & 0xFF;

	switch (s->fmt) {
		case PSP_DISPLAY_PIXEL_FORMAT_565:
			return (r >> 3) | ((g >> 2) << 5) | ((b >> 3) << 11);
		case PSP_DISPLAY_PIXEL_FORMAT_5551:
			return (r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10) | 0x8000;
		case PSP_DISPLAY_PIXEL_FORMAT_4444:
			return (r >> 4) | ((g >> 4) << 4) | ((b >> 4) << 8) | 0xF000;
		default:
			return 0xFF000000 | rgb;
	}
}

static void fill_rect(const Surf *s, int x, int y, int w, int h, u32 rgb)
{
	u32 c = native_color(s, rgb);
	int i, j;

	if (x < 0) { w += x; x = 0; }
	if (y < 0) { h += y; y = 0; }
	if (x + w > SCR_W) w = SCR_W - x;
	if (y + h > SCR_H) h = SCR_H - y;
	if (w <= 0 || h <= 0)
		return;

	if (s->fmt == PSP_DISPLAY_PIXEL_FORMAT_8888) {
		for (j = 0; j < h; j++) {
			u32 *row = (u32 *)s->base + (y + j) * s->bw + x;
			for (i = 0; i < w; i++)
				row[i] = c;
		}
	} else {
		for (j = 0; j < h; j++) {
			u16 *row = (u16 *)s->base + (y + j) * s->bw + x;
			for (i = 0; i < w; i++)
				row[i] = (u16)c;
		}
	}
}

static void frame_rect(const Surf *s, int x, int y, int w, int h, u32 rgb)
{
	fill_rect(s, x, y, w, 1, rgb);
	fill_rect(s, x, y + h - 1, w, 1, rgb);
	fill_rect(s, x, y, 1, h, rgb);
	fill_rect(s, x + w - 1, y, 1, h, rgb);
}

static void put_px(const Surf *s, int x, int y, u32 c)
{
	if (s->fmt == PSP_DISPLAY_PIXEL_FORMAT_8888)
		((u32 *)s->base)[y * s->bw + x] = c;
	else
		((u16 *)s->base)[y * s->bw + x] = (u16)c;
}

/* Blend rgb over the pixel at (x, y) with alpha a/15. */
static void blend_px(const Surf *s, int x, int y, u32 rgb, int a)
{
	u32 p, r, g, b, fr = rgb & 0xFF, fgc = (rgb >> 8) & 0xFF,
		fb = (rgb >> 16) & 0xFF;

	if (s->fmt == PSP_DISPLAY_PIXEL_FORMAT_8888) {
		p = ((u32 *)s->base)[y * s->bw + x];
		r = p & 0xFF;
		g = (p >> 8) & 0xFF;
		b = (p >> 16) & 0xFF;
	} else {
		p = ((u16 *)s->base)[y * s->bw + x];
		switch (s->fmt) {
			case PSP_DISPLAY_PIXEL_FORMAT_565:
				r = (p & 31) << 3;
				g = ((p >> 5) & 63) << 2;
				b = ((p >> 11) & 31) << 3;
				break;
			case PSP_DISPLAY_PIXEL_FORMAT_5551:
				r = (p & 31) << 3;
				g = ((p >> 5) & 31) << 3;
				b = ((p >> 10) & 31) << 3;
				break;
			default:
				r = (p & 15) << 4;
				g = ((p >> 4) & 15) << 4;
				b = ((p >> 8) & 15) << 4;
				break;
		}
	}
	r = (r * (15 - a) + fr * a) / 15;
	g = (g * (15 - a) + fgc * a) / 15;
	b = (b * (15 - a) + fb * a) / 15;
	put_px(s, x, y, native_color(s, r | (g << 8) | (b << 16)));
}

/* Glyph g with its baseline at y + BASE (y is the top of the text row). */
static void draw_glyph(const Surf *s, int x, int y, int g, u32 rgb, u32 c)
{
	int r, col;

	if (g >= MENU_GLYPH_COUNT) {
		const FwGlyph *fw = &fg[g - MENU_GLYPH_COUNT];
		const unsigned char *pix = fg_pix + fw->off;
		int ox = x + fw->left, oy = y + BASE - fw->top, k = 0;

		for (r = 0; r < fw->h; r++) {
			int py = oy + r;

			for (col = 0; col < fw->w; col++, k++) {
				int px = ox + col;
				int a = (pix[k >> 1] >> ((k & 1) * 4)) & 15;

				if (!a || px < 0 || px >= SCR_W || py < 0 || py >= SCR_H)
					continue;
				if (a == 15)
					put_px(s, px, py, c);
				else
					blend_px(s, px, py, rgb, a);
			}
		}
		return;
	}

	{
		const unsigned char *bits = menu_glyph_bits + menu_glyph_off[g];
		int wide = glyph_wide(g), w = wide ? 16 : 8;

		y += BASE - 14;	/* Unifont's baseline is 14 rows down */
		for (r = 0; r < 16; r++) {
			u32 row = wide ? ((u32)bits[r * 2] << 8) | bits[r * 2 + 1] :
				(u32)bits[r] << 8;
			int py = y + r;

			if (!row || py < 0 || py >= SCR_H)
				continue;
			for (col = 0; col < w; col++) {
				int px = x + col;

				if ((row & (0x8000 >> col)) && px >= 0 && px < SCR_W)
					put_px(s, px, py, c);
			}
		}
	}
}

/* Draw len bytes of s (len < 0: all). With maxw > 0 the text is cut with an
   ellipsis to fit. Returns the x after the last glyph. */
static int draw_text_n(const Surf *s, int x, int y, const char *t, int len,
	u32 rgb, int maxw)
{
	const char *end = len < 0 ? 0 : t + len;
	u32 c = native_color(s, rgb);
	int limit = 0, ell = -1, over = 0, gaps = 0, i = 0;
	u32 cp;

	if (maxw > 0 && (over = text_width_n(t, len) - maxw) > 0) {
		/* A little too long: take 1px out of up to every third gap
		   between characters. Only text longer than that gets "…". */
		gaps = utf8_count_n(t, len) - 1;
		if (over * SQUEEZE_EVERY > gaps) {
			over = 0;
			ell = glyph_index(0x2026);
			limit = x + maxw - glyph_width(ell);
		}
	} else
		over = 0;
	while (*t && (!end || t < end)) {
		int g, w;

		t = utf8_next(t, &cp);
		g = glyph_index(cp);
		if (g < 0)
			continue;
		w = glyph_width(g);
		if (ell >= 0 && x + w > limit)
			break;
		draw_glyph(s, x, y, g, rgb, c);
		x += w;
		/* Spread the over pixels evenly over the gaps. */
		if (over && i < gaps && (i + 1) * over / gaps != i * over / gaps)
			x--;
		i++;
	}
	if (ell >= 0) {
		draw_glyph(s, x, y, ell, rgb, c);
		x += glyph_width(ell);
	}
	return x;
}

static int draw_text(const Surf *s, int x, int y, const char *t, u32 rgb,
	int maxw)
{
	return draw_text_n(s, x, y, t, -1, rgb, maxw);
}

static void draw_text_centered(const Surf *s, int cx, int y, const char *t,
	u32 rgb, int maxw)
{
	int w = text_width(t);

	if (maxw > 0 && w > maxw)
		w = maxw;
	draw_text(s, cx - w / 2, y, t, rgb, maxw);
}

static void int_to_str(int v, char *out)
{
	char tmp[12];
	int n = 0, i = 0;

	if (v < 0)
		v = 0;
	do {
		tmp[n++] = '0' + v % 10;
		v /= 10;
	} while (v && n < (int)sizeof(tmp));
	while (n)
		out[i++] = tmp[--n];
	out[i] = 0;
}

static u32 value_color(int type, int v)
{
	if (type == T_FLAG)
		return v ? COL_ON : COL_DIM;
	if (v == 0)
		return COL_SHOW;
	return v == 2 ? COL_HIDE_CAT : COL_HIDE;
}

/* PSP face-button icons, drawn as bitmaps rather than font glyphs so the
   two match: a 12x12 circle and an 11x11 cross (which looks the same size),
   2px strokes, centered on the capital letters of whichever font is in use
   (icon_top). Passed around as one-byte strings so they can stand in for a
   text label. */
#define ICON_CIRCLE "\x01"
#define ICON_CROSS  "\x02"
#define ICON_W      12

static const unsigned short icon_bits[2][12] = {
	{	/* circle */
		0x0F0, 0x3FC, 0x70E, 0x606, 0xC03, 0xC03,
		0xC03, 0xC03, 0x606, 0x70E, 0x3FC, 0x0F0
	},
	{	/* cross */
		0x603, 0x707, 0x38E, 0x1DC, 0x0F8, 0x070,
		0x0F8, 0x1DC, 0x38E, 0x707, 0x603, 0x000
	},
};

/* Icon row offset that centers it on a capital H (rounding down). */
static int icon_top(void)
{
	int g = glyph_find('H'), cap_top = BASE - 14 + 4, cap_h = 10;

	if (g >= MENU_GLYPH_COUNT) {
		cap_top = BASE - fg[g - MENU_GLYPH_COUNT].top;
		cap_h = fg[g - MENU_GLYPH_COUNT].h;
	}
	return cap_top + (cap_h - 12 + 3) / 2 - 1;
}

static int is_icon(const char *g)
{
	return g[0] == 0x01 || g[0] == 0x02;
}

static int button_width(const char *g)
{
	return is_icon(g) ? ICON_W : text_width(g);
}

static int draw_button(const Surf *s, int x, int y, const char *g, u32 rgb)
{
	const unsigned short *rows;
	u32 c;
	int r, col;

	if (!is_icon(g))
		return draw_text(s, x, y, g, rgb, 0);
	rows = icon_bits[g[0] - 1];
	c = native_color(s, rgb);
	y += icon_top();
	if (g[0] == 0x01)
		y--;   /* the circle sits 1px above the cross */
	for (r = 0; r < 12; r++) {
		int py = y + r;

		if (py < 0 || py >= SCR_H)
			continue;
		for (col = 0; col < ICON_W; col++) {
			int px = x + col;

			if (!(rows[r] & (0x800 >> col)) || px < 0 || px >= SCR_W)
				continue;
			if (s->fmt == PSP_DISPLAY_PIXEL_FORMAT_8888)
				((u32 *)s->base)[py * s->bw + px] = c;
			else
				((u16 *)s->base)[py * s->bw + px] = (u16)c;
		}
	}
	return x + ICON_W;
}

static const char *button_glyph(int confirm)
{
	int circle = confirm ? m_confirm_is_circle : !m_confirm_is_circle;

	return circle ? ICON_CIRCLE : ICON_CROSS;
}

/* "<button> <label>" pairs, centered as one line. A button is an icon or a
   text label such as "START". */
static void draw_button_line(const Surf *s, int cx, int y,
	const char *g1, const char *l1, const char *g2, const char *l2, int maxw)
{
	/* Icons sit closer to their label than a word like START does. */
	int gap = 24, sp1 = is_icon(g1) ? 6 : 8, sp2 = g2 && is_icon(g2) ? 6 : 8;
	int w1 = button_width(g1) + sp1 + text_width(l1);
	int w2 = g2 ? button_width(g2) + sp2 + text_width(l2) : 0;
	int total = w1 + (g2 ? gap + w2 : 0);
	int x;

	if (total > maxw) {
		/* Squeeze the labels rather than overflow the box. */
		int room = maxw - (g2 ? gap : 0);
		int each = g2 ? room / 2 : room;

		x = cx - maxw / 2;
		x = draw_button(s, x, y, g1, COL_TAB) + sp1;
		draw_text(s, x, y, l1, COL_TEXT, each - button_width(g1) - sp1);
		if (g2) {
			x = cx - maxw / 2 + each + gap;
			x = draw_button(s, x, y, g2, COL_TAB) + sp2;
			draw_text(s, x, y, l2, COL_TEXT, each - button_width(g2) - sp2);
		}
		return;
	}
	x = cx - total / 2;
	x = draw_button(s, x, y, g1, COL_TAB) + sp1;
	x = draw_text(s, x, y, l1, COL_TEXT, 0);
	if (g2) {
		x += gap;
		x = draw_button(s, x, y, g2, COL_TAB) + sp2;
		draw_text(s, x, y, l2, COL_TEXT, 0);
	}
}

/* Word-wrap t into at most max lines of maxw pixels. Breaks after a space
   when there is one on the line, otherwise between any two characters (which
   is what CJK text needs). */
static int wrap_text(const char *t, int maxw, const char **starts, int *lens,
	int max)
{
	int n = 0;

	while (*t && n < max) {
		const char *p = t, *brk = 0;
		int w = 0;
		u32 cp;

		while (*p) {
			const char *q = utf8_next(p, &cp);
			int cw = glyph_width(glyph_index(cp));

			if (w + cw > maxw && p > t)
				break;
			w += cw;
			p = q;
			if (cp == ' ')
				brk = p;
		}
		if (*p && brk && brk > t)
			p = brk;
		starts[n] = t;
		lens[n] = p - t;
		while (lens[n] > 0 && t[lens[n] - 1] == ' ')
			lens[n]--;
		n++;
		t = p;
		while (*t == ' ')
			t++;
	}
	return n;
}

static void draw_dialog(const Surf *s, int mode)
{
	const char *starts[6];
	int lens[6];
	int n = 0, i, h, y;
	int dw = 400, dx = (SCR_W - dw) / 2, tw = dw - 24;

	if (mode == MODE_PROMPT) {
		starts[0] = m_str[STR_MSG_SAVED];
		lens[0] = -1;
		n = 1 + wrap_text(m_str[STR_MSG_RESTART], tw, starts + 1, lens + 1, 3);
	} else {
		n = wrap_text(m_str[STR_MSG_SAVE_FAILED], tw, starts, lens, 3);
	}

	h = (n + 2) * ROW_H + 16;
	y = (SCR_H - h) / 2;
	fill_rect(s, dx, y, dw, h, COL_DLG_BG);
	frame_rect(s, dx, y, dw, h, COL_BORDER);
	y += 8;
	for (i = 0; i < n; i++, y += ROW_H) {
		int w = lens[i] < 0 ? text_width(starts[i]) :
			text_width_n(starts[i], lens[i]);

		if (w > tw)
			w = tw;
		draw_text_n(s, SCR_W / 2 - w / 2, y, starts[i], lens[i],
			COL_TITLE, tw);
	}
	y += ROW_H;
	if (mode == MODE_PROMPT)
		draw_button_line(s, SCR_W / 2, y,
			button_glyph(1), m_str[STR_BTN_RESTART_NOW],
			button_glyph(0), m_str[STR_BTN_LATER], tw);
	else
		draw_button_line(s, SCR_W / 2, y,
			button_glyph(1), m_str[STR_BTN_OK], 0, 0, tw);
}

static void draw_menu(u32 top, int bw, int fmt)
{
	Surf surf, *s = &surf;
	int tab = m_tab, sel = m_sel, scroll = m_scroll, mode = m_mode;
	int first, count, i, valx, valw, labw;
	char num[24];

	if (!top || bw < SCR_W || bw > 1024 || fmt < 0 || fmt > 3)
		return;
	if (tab < 0 || tab >= SEC_COUNT)
		return;
	surf.base = top | 0x40000000;   /* uncached alias: no cache writeback */
	surf.bw = bw;
	surf.fmt = fmt;

	first = tab_first[tab];
	count = tab_count[tab];
	if (sel < 0 || sel >= count)
		sel = 0;
	if (scroll < 0 || scroll > sel)
		scroll = 0;

	fill_rect(s, BOX_X, BOX_Y, BOX_W, BOX_H, COL_BG);
	frame_rect(s, BOX_X, BOX_Y, BOX_W, BOX_H, COL_BORDER);

	/* Title */
	draw_text_centered(s, SCR_W / 2, Y_TITLE, m_str[STR_TITLE], COL_TITLE,
		TEXT_R - TEXT_L);

	/* Section bar: "◀ L     Settings (2/9)     R ▶" */
	draw_text(s, TEXT_L, Y_TAB, "\xE2\x97\x80 L", COL_DIM, 0);
	draw_text(s, TEXT_R - text_width("R \xE2\x96\xB6"), Y_TAB,
		"R \xE2\x96\xB6", COL_DIM, 0);
	{
		const char *name = m_str[STR_TAB_GLOBAL + tab];
		int nw, total, maxname = TEXT_R - TEXT_L - 2 * 40;

		num[0] = ' ';
		num[1] = '(';
		int_to_str(tab + 1, num + 2);
		str_append(num, sizeof(num), "/");
		int_to_str(SEC_COUNT, num + strlen(num));
		str_append(num, sizeof(num), ")");
		nw = text_width(name);
		maxname -= text_width(num);
		if (nw > maxname)
			nw = maxname;
		total = nw + text_width(num);
		i = draw_text(s, SCR_W / 2 - total / 2, Y_TAB, name, COL_TAB,
			maxname);
		draw_text(s, i, Y_TAB, num, COL_DIM, 0);
	}
	fill_rect(s, BOX_X + 4, Y_SEP1, BOX_W - 8, 1, COL_BORDER);

	/* Options: label on the left, value centered in a column on the right,
	   framed by ◀ ▶ when selected. The column is as wide as this language's
	   longest value -- the same on every tab -- and sits so that value's ▶
	   ends as far from the highlight's right edge as the labels start from
	   its left edge. A label may run on up to the ◀ of the widest value its
	   own row can show, so rows with short values (Show / Hide) keep long
	   names whole. */
	valw = m_valw;
	valx = ARROW_R_X - 6 - valw;	/* the widest value's ▶ at ARROW_R_X */
	for (i = 0; i < VISIBLE_ROWS; i++) {
		int idx = scroll + i, e, v, y = Y_LIST + i * ROW_H, vw, vx;
		const char *val;

		if (idx >= count)
			break;
		e = first + idx;
		labw = valx + (valw - m_typew[entries[e].type]) / 2 - 14 -
			LABEL_GAP - TEXT_L;
		v = m_cur[e];
		val = m_str[value_string(entries[e].type, v)];
		vw = text_width(val);
		if (vw > valw)
			vw = valw;
		vx = valx + (valw - vw) / 2;
		if (idx == sel) {
			fill_rect(s, SEL_L, y, SEL_R - SEL_L, ROW_H, COL_SEL_BG);
			draw_text(s, vx - 14, y, "\xE2\x97\x80", COL_TAB, 0);
			draw_text(s, vx + vw + 6, y, "\xE2\x96\xB6", COL_TAB, 0);
		}
		draw_text(s, TEXT_L, y, m_str[entries[e].label],
			idx == sel ? COL_TITLE : COL_TEXT, labw);
		draw_text(s, vx, y, val, value_color(entries[e].type, v), valw);
	}

	/* Scrollbar */
	if (count > VISIBLE_ROWS) {
		int tx = BOX_X + BOX_W - 8, ty = Y_LIST, th = VISIBLE_ROWS * ROW_H;
		int bh = th * VISIBLE_ROWS / count;
		int by = ty + (th - bh) * scroll / (count - VISIBLE_ROWS);

		fill_rect(s, tx, ty, 3, th, COL_SEL_BG);
		fill_rect(s, tx, by, 3, bh, COL_BORDER);
	}

	fill_rect(s, BOX_X + 4, Y_SEP2, BOX_W - 8, 1, COL_BORDER);
	draw_text_centered(s, SCR_W / 2, Y_PATH, ini_path, COL_DIM,
		TEXT_R - TEXT_L);
	draw_text_centered(s, SCR_W / 2, Y_HELP, m_str[STR_HELP_NAV], COL_DIM,
		TEXT_R - TEXT_L);
	draw_button_line(s, SCR_W / 2, Y_BTNS,
		"START", m_str[STR_BTN_SAVE_EXIT],
		button_glyph(0), m_str[STR_BTN_CANCEL], TEXT_R - TEXT_L);

	if (mode != MODE_LIST)
		draw_dialog(s, mode);
}

/* ------------------------------------------------------------------------ */
/* Import-stub hooks                                                        */
/* ------------------------------------------------------------------------ */

/* Nonzero from the moment the menu opens until every button is released
   after it closes: the XMB gets an idle pad. */
static volatile int block_input;
/* Set once enough combo buttons are down (L + R by default) and kept until
   every combo button is up again. While set, the XMB -- and any CFW hook on
   the same stub, such as the PRO/ARK/Adrenaline VSH menu's SELECT trigger --
   never sees the combo buttons. */
static volatile int combo_latched;

static int popcount(u32 v)
{
	int n = 0;

	while (v) {
		v &= v - 1;
		n++;
	}
	return n;
}

static int combo_engaged(u32 buttons)
{
	return popcount(buttons & menu_combo) >= combo_arm_count;
}

/* Decide, before the real read, whether this call must bypass the original
   stub: a non-blocking peek updates combo_latched. */
static int must_bypass(void)
{
	SceCtrlData pad;

	if (block_input)
		return 1;
	if (sceCtrlPeekBufferPositive(&pad, 1) > 0) {
		if (combo_engaged(pad.Buttons))
			combo_latched = 1;
		else if (!(pad.Buttons & menu_combo))
			combo_latched = 0;
	}
	return combo_latched;
}

/* While the menu is open the XMB sees no buttons at all -- including HOME,
   NOTE and SCREEN, which the VSH bridge read reports. Volume and status bits
   (HOLD, UMD, Memory Stick, WLAN) still pass. */
#define BLOCK_MASK (PAD_MASK | PSP_CTRL_HOME | PSP_CTRL_NOTE | PSP_CTRL_SCREEN)

static u32 filter_mask(void)
{
	return block_input ? BLOCK_MASK : menu_combo;
}

static void filter_pads(SceCtrlData *pad, int n)
{
	u32 mask = filter_mask();
	int i;

	for (i = 0; i < n; i++) {
		pad[i].Buttons &= ~mask;
		if (block_input) {
			pad[i].Lx = 128;
			pad[i].Ly = 128;
		}
	}
}

/* Negative logic: a 1 bit means "not pressed". */
static void filter_pads_neg(SceCtrlData *pad, int n)
{
	u32 mask = filter_mask();
	int i;

	for (i = 0; i < n; i++) {
		pad[i].Buttons |= mask;
		if (block_input) {
			pad[i].Lx = 128;
			pad[i].Ly = 128;
		}
	}
}

static void filter_latch(SceCtrlLatch *l)
{
	u32 mask = filter_mask();

	l->uiMake &= ~mask;
	l->uiBreak &= ~mask;
	l->uiPress &= ~mask;
	l->uiRelease &= ~mask;
}

typedef int (*CtrlBufFn)(SceCtrlData *, int);
typedef int (*CtrlLatchFn)(SceCtrlLatch *);
typedef int (*SetFrameBufFn)(void *, int, int, int);

/* sceVshBridge's vshCtrlReadBufferPositive is how vsh_module itself reads the
   pad (it also returns HOME/NOTE/volume, which sceCtrl hides from user
   modules) -- PRO's VSH-menu hook sits on that import too. */
int vshCtrlReadBufferPositive(SceCtrlData *pad, int count);

static int vsh_read_direct(SceCtrlData *pad, int count)
{
	int r = vshCtrlReadBufferPositive(pad, count);

	return r >= 0 ? r : sceCtrlReadBufferPositive(pad, count);
}

enum {
	H_READ_POS, H_PEEK_POS, H_READ_NEG, H_PEEK_NEG, H_READ_LATCH,
	H_PEEK_LATCH, H_VSH_READ_POS, H_SET_FB, H_COUNT
};
#define MOD_VSH   0
#define MOD_PAF   1
#define MOD_COUNT 2

/* Copies of the original stubs ("jr ra; syscall n" or "j hook; nop"), one per
   module and function, so the hooks can call through whatever the stub did
   before -- a CFW's own hook included. */
static u32 tramps[MOD_COUNT][H_COUNT][2] __attribute__((aligned(16)));

/* Normally the hook is transparent: it calls the original stub code. While
   the combo is latched or the menu is open it calls the real function
   directly instead and filters the result, so nothing behind the stub (e.g.
   a CFW VSH-menu trigger on SELECT) sees those buttons. */
#define DEFINE_CTRL_BUF_HOOK(name, m, h, direct)                          \
	static int name(SceCtrlData *pad, int count)                          \
	{                                                                     \
		int r;                                                            \
		if (!must_bypass())                                               \
			return ((CtrlBufFn)tramps[m][h])(pad, count);                 \
		r = direct(pad, count);                                           \
		if (r > 0 && pad)                                                 \
			filter_pads(pad, r);                                          \
		return r;                                                         \
	}
#define DEFINE_CTRL_NEG_HOOK(name, m, h, direct)                          \
	static int name(SceCtrlData *pad, int count)                          \
	{                                                                     \
		int r;                                                            \
		if (!must_bypass())                                               \
			return ((CtrlBufFn)tramps[m][h])(pad, count);                 \
		r = direct(pad, count);                                           \
		if (r > 0 && pad)                                                 \
			filter_pads_neg(pad, r);                                      \
		return r;                                                         \
	}
#define DEFINE_CTRL_LATCH_HOOK(name, m, h, direct)                        \
	static int name(SceCtrlLatch *l)                                      \
	{                                                                     \
		int r;                                                            \
		if (!must_bypass())                                               \
			return ((CtrlLatchFn)tramps[m][h])(l);                        \
		r = direct(l);                                                    \
		if (l)                                                            \
			filter_latch(l);                                              \
		return r;                                                         \
	}
#define DEFINE_SET_FB_HOOK(name, m)                                       \
	static int name(void *top, int bw, int fmt, int sync)                 \
	{                                                                     \
		if (menu_visible && top) {                                        \
			draw_menu((u32)top, bw, fmt);                                 \
			hook_draw_count++;                                            \
		}                                                                 \
		return ((SetFrameBufFn)tramps[m][H_SET_FB])(top, bw, fmt, sync);  \
	}

DEFINE_CTRL_BUF_HOOK(vsh_read_pos, MOD_VSH, H_READ_POS, sceCtrlReadBufferPositive)
DEFINE_CTRL_BUF_HOOK(vsh_peek_pos, MOD_VSH, H_PEEK_POS, sceCtrlPeekBufferPositive)
DEFINE_CTRL_NEG_HOOK(vsh_read_neg, MOD_VSH, H_READ_NEG, sceCtrlReadBufferNegative)
DEFINE_CTRL_NEG_HOOK(vsh_peek_neg, MOD_VSH, H_PEEK_NEG, sceCtrlPeekBufferNegative)
DEFINE_CTRL_LATCH_HOOK(vsh_read_latch, MOD_VSH, H_READ_LATCH, sceCtrlReadLatch)
DEFINE_CTRL_LATCH_HOOK(vsh_peek_latch, MOD_VSH, H_PEEK_LATCH, sceCtrlPeekLatch)
DEFINE_CTRL_BUF_HOOK(vsh_vsh_read_pos, MOD_VSH, H_VSH_READ_POS, vsh_read_direct)
DEFINE_SET_FB_HOOK(vsh_set_fb, MOD_VSH)
DEFINE_CTRL_BUF_HOOK(paf_read_pos, MOD_PAF, H_READ_POS, sceCtrlReadBufferPositive)
DEFINE_CTRL_BUF_HOOK(paf_peek_pos, MOD_PAF, H_PEEK_POS, sceCtrlPeekBufferPositive)
DEFINE_CTRL_NEG_HOOK(paf_read_neg, MOD_PAF, H_READ_NEG, sceCtrlReadBufferNegative)
DEFINE_CTRL_NEG_HOOK(paf_peek_neg, MOD_PAF, H_PEEK_NEG, sceCtrlPeekBufferNegative)
DEFINE_CTRL_LATCH_HOOK(paf_read_latch, MOD_PAF, H_READ_LATCH, sceCtrlReadLatch)
DEFINE_CTRL_LATCH_HOOK(paf_peek_latch, MOD_PAF, H_PEEK_LATCH, sceCtrlPeekLatch)
DEFINE_CTRL_BUF_HOOK(paf_vsh_read_pos, MOD_PAF, H_VSH_READ_POS, vsh_read_direct)
DEFINE_SET_FB_HOOK(paf_set_fb, MOD_PAF)

typedef struct {
	const char *lib;
	u32 nid;
} HookDef;

static const HookDef hook_defs[H_COUNT] = {
	[H_READ_POS]     = { "sceCtrl",      0x1F803938 },
	[H_PEEK_POS]     = { "sceCtrl",      0x3A622550 },
	[H_READ_NEG]     = { "sceCtrl",      0x60B81F86 },
	[H_PEEK_NEG]     = { "sceCtrl",      0xC152080A },
	[H_READ_LATCH]   = { "sceCtrl",      0x0B588501 },
	[H_PEEK_LATCH]   = { "sceCtrl",      0xB1D0E5CD },
	[H_VSH_READ_POS] = { "sceVshBridge", 0xC6395C03 },
	[H_SET_FB]       = { "sceDisplay",   0x289D82FE },
};

static void *const hook_funcs[MOD_COUNT][H_COUNT] = {
	{
		[H_READ_POS] = (void *)vsh_read_pos,
		[H_PEEK_POS] = (void *)vsh_peek_pos,
		[H_READ_NEG] = (void *)vsh_read_neg,
		[H_PEEK_NEG] = (void *)vsh_peek_neg,
		[H_READ_LATCH] = (void *)vsh_read_latch,
		[H_PEEK_LATCH] = (void *)vsh_peek_latch,
		[H_VSH_READ_POS] = (void *)vsh_vsh_read_pos,
		[H_SET_FB] = (void *)vsh_set_fb,
	},
	{
		[H_READ_POS] = (void *)paf_read_pos,
		[H_PEEK_POS] = (void *)paf_peek_pos,
		[H_READ_NEG] = (void *)paf_read_neg,
		[H_PEEK_NEG] = (void *)paf_peek_neg,
		[H_READ_LATCH] = (void *)paf_read_latch,
		[H_PEEK_LATCH] = (void *)paf_peek_latch,
		[H_VSH_READ_POS] = (void *)paf_vsh_read_pos,
		[H_SET_FB] = (void *)paf_set_fb,
	},
};

typedef struct {
	u32 addr;
	unsigned char mod, hook;
	unsigned char active;
	u32 saved[2];
} StubSite;

#define MAX_SITES 32
static StubSite sites[MAX_SITES];
static int site_count;
static int sites_resolved;

static volatile u32 mod_stub_top[MOD_COUNT], mod_stub_size[MOD_COUNT];
static volatile u32 vsh_seen_at;
static volatile int vsh_seen;

void menu_note_module(const char *modname, void *stub_top,
	unsigned int stub_size)
{
	int m;

	if (strcmp(modname, "vsh_module") == 0)
		m = MOD_VSH;
	else if (strcmp(modname, "scePaf_Module") == 0)
		m = MOD_PAF;
	else
		return;
	mod_stub_top[m] = (u32)stub_top;
	mod_stub_size[m] = stub_size;
	if (m == MOD_VSH) {
		vsh_seen_at = sceKernelGetSystemTimeLow();
		vsh_seen = 1;
	}
}

static int user_ptr(u32 p)
{
	p &= 0x3FFFFFFF;
	return p >= 0x08800000 && p < 0x0C000000;
}

static void resolve_sites(void)
{
	int m, d;

	site_count = 0;
	for (m = 0; m < MOD_COUNT; m++) {
		u32 p = mod_stub_top[m], end = p + mod_stub_size[m];

		if (!user_ptr(p) || mod_stub_size[m] > 0x10000)
			continue;
		while (p + sizeof(SceLibraryStubTable) <= end) {
			SceLibraryStubTable *t = (SceLibraryStubTable *)p;
			int j;

			if (t->len == 0)
				break;
			p += t->len * 4;
			if (!user_ptr((u32)t->libname) || !user_ptr((u32)t->nidtable) ||
			    !user_ptr((u32)t->stubtable))
				continue;
			for (d = 0; d < H_COUNT; d++) {
				if (strcmp(t->libname, hook_defs[d].lib) != 0)
					continue;
				for (j = 0; j < t->stubcount; j++) {
					if (t->nidtable[j] != hook_defs[d].nid ||
					    site_count >= MAX_SITES)
						continue;
					sites[site_count].addr = (u32)t->stubtable + j * 8;
					sites[site_count].mod = m;
					sites[site_count].hook = d;
					sites[site_count].active = 0;
					site_count++;
				}
			}
		}
	}
	sites_resolved = 1;
}

#define J_INSN(f) (0x08000000 | (((u32)(f) >> 2) & 0x03FFFFFF))

/* Only patch a stub in one of the two forms the loader or a CFW leaves:
   "jr ra; syscall n" or "j target; nop". Both still work when copied to a
   trampoline: a syscall is position independent, and every user module
   lives in the same 256MB region a j can reach. */
static int stub_looks_valid(u32 w0, u32 w1)
{
	if (w0 == 0x03E00008 && (w1 & 0xFC00003F) == 0x0000000C)
		return 1;
	if ((w0 >> 26) == 2 && w1 == 0)
		return 1;
	return 0;
}

#define GROUP_CTRL    1   /* installed once the XMB has settled, kept */
#define GROUP_DISPLAY 2   /* only while the menu is on screen */
#define GROUP_ALL     3

static int site_group(const StubSite *st)
{
	return st->hook == H_SET_FB ? GROUP_DISPLAY : GROUP_CTRL;
}

static void patch_sites(int groups)
{
	int i, changed = 0;

	if (!sites_resolved)
		resolve_sites();

	/* Fill every trampoline before any stub can jump into a hook. */
	for (i = 0; i < site_count; i++) {
		StubSite *st = &sites[i];
		u32 w0, w1;

		if (st->active || !(site_group(st) & groups))
			continue;
		w0 = _lw(st->addr);
		w1 = _lw(st->addr + 4);
		st->saved[0] = w0;
		st->saved[1] = w1;
		if (!stub_looks_valid(w0, w1)) {
			st->saved[0] = 0;   /* marks "leave alone" below */
			continue;
		}
		tramps[st->mod][st->hook][0] = w0;
		tramps[st->mod][st->hook][1] = w1;
		changed = 1;
	}
	if (!changed)
		return;
	ClearCaches();

	for (i = 0; i < site_count; i++) {
		StubSite *st = &sites[i];

		if (st->active || !st->saved[0] || !(site_group(st) & groups))
			continue;
		/* Delay slot first: a half-written stub is then "jr ra; nop", which
		   returns harmlessly, never "j hook; syscall". */
		_sw(0, st->addr + 4);
		_sw(J_INSN(hook_funcs[st->mod][st->hook]), st->addr);
		st->active = 1;
	}
	ClearCaches();
}

static void unpatch_sites(int groups)
{
	int i, changed = 0;

	for (i = 0; i < site_count; i++) {
		StubSite *st = &sites[i];

		if (!st->active || !(site_group(st) & groups))
			continue;
		/* Leave it alone if someone re-hooked the stub after us. */
		if (_lw(st->addr) == J_INSN(hook_funcs[st->mod][st->hook])) {
			_sw(st->saved[0], st->addr);
			_sw(st->saved[1], st->addr + 4);
			changed = 1;
		}
		st->active = 0;
	}
	if (changed)
		ClearCaches();
}

void menu_shutdown(void)
{
	menu_visible = 0;
	block_input = 0;
	unpatch_sites(GROUP_ALL);
}

/* ------------------------------------------------------------------------ */
/* xmbih.ini                                                                */
/* ------------------------------------------------------------------------ */

static int values_dirty(void)
{
	int e;

	for (e = 0; e < ENTRY_COUNT; e++)
		if (m_cur[e] != m_orig[e])
			return 1;
	return 0;
}

static int section_index(const char *name, int len)
{
	int i;

	while (len > 0 && (name[0] == ' ' || name[0] == '\t')) {
		name++;
		len--;
	}
	while (len > 0 && (name[len - 1] == ' ' || name[len - 1] == '\t'))
		len--;
	for (i = 0; i < SEC_COUNT; i++)
		if ((int)strlen(sec_names[i]) == len && ieq_n(name, sec_names[i], len))
			return i;
	/* The PSN header re-saved as Latin-1 (see cfg_psn in main.c). */
	if (len == 19 && ieq_n(name, "PlayStation\xAENetwork", 19))
		return SEC_PSN;
	return -1;
}

static int find_entry(int sec, const char *key, int len)
{
	int e;

	for (e = tab_first[sec]; e < tab_first[sec] + tab_count[sec]; e++)
		if ((int)strlen(entries[e].key) == len &&
		    ieq_n(key, entries[e].key, len))
			return e;
	return -1;
}

/* Read the whole xmbih.ini in one go. Returns the buffer (free with
   mem_free(uid)) and its length in *len; a missing or empty file gives NULL
   with *len = 0, a read error NULL with *len = -1. */
static char *read_ini(SceUID *uid, int *len)
{
	return read_file(ini_path, uid, 64 * 1024, len);
}

static int hex_digit(int c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	c = lower(c);
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	return -1;
}

/* Current values, parsed from one read of the file. Going through cfg()
   cost a file open plus two Memory Stick operations per line for each of
   the 66 keys -- seconds before the menu appeared. This follows the same
   rules main.c gets from minIni: names are case-insensitive, the first
   matching section and the first matching key win, and values are read as
   hex (ini_getlhex). Missing keys read as 0. */
static void load_values(void)
{
	SceUID uid;
	unsigned char got[ENTRY_COUNT], seen[SEC_COUNT];
	int n, i = 0, cur_sec = -1, e;
	char *in;

#ifdef XMBIH_LOG
	{
		/* Raw open/read/seek results, independent of read_file. */
		SceUID fd = sceIoOpen(ini_path, PSP_O_RDONLY, 0777);
		char head[49];
		int r = -1, s = -1, q;

		if (fd >= 0) {
			s = sceIoLseek32(fd, 0, PSP_SEEK_END);
			sceIoLseek32(fd, 0, PSP_SEEK_SET);
			r = sceIoRead(fd, head, 48);
			sceIoClose(fd);
		}
		MLOG("open", ini_path, (int)fd, s);
		if (r > 0) {
			head[r] = 0;
			for (q = 0; q < r; q++)
				if ((unsigned char)head[q] < 0x20 || (unsigned char)head[q] > 0x7E)
					head[q] = '|';
			MLOG("head", head, r, (unsigned char)head[0]);
		} else
			MLOG("head read failed", 0, r, 0);
	}
#endif
	in = read_ini(&uid, &n);
	MLOG("read_ini", 0, n, uid);

	memset(m_cur, 0, sizeof(m_cur));
	memset(got, 0, sizeof(got));
	memset(seen, 0, sizeof(seen));

	while (i < n) {
		int ls = i, ce, q;

		while (i < n && in[i] != '\n')
			i++;
		ce = i;
		if (i < n)
			i++;
		if (ce > ls && in[ce - 1] == '\r')
			ce--;
		q = ls;
		while (q < ce && (in[q] == ' ' || in[q] == '\t'))
			q++;
		if (q >= ce || in[q] == ';' || in[q] == '#')
			continue;

		if (in[q] == '[') {
			int ns = q + 1, ne = ns, sec;

			while (ne < ce && in[ne] != ']')
				ne++;
			sec = section_index(in + ns, ne - ns);
#ifdef XMBIH_LOG
			{
				char nm[40];
				int k = ne - ns < 39 ? ne - ns : 39;

				memcpy(nm, in + ns, k);
				nm[k] = 0;
				MLOG("section", nm, sec, ls);
			}
#endif
			if (sec >= 0 && seen[sec])
				sec = -1;   /* minIni only reads the first one */
			if (sec >= 0)
				seen[sec] = 1;
			cur_sec = sec;
			continue;
		}

		if (cur_sec >= 0) {
			int eq = q, ke, vs, v = 0, d;

			while (eq < ce && in[eq] != '=' && in[eq] != ':')
				eq++;
			if (eq >= ce)
				continue;
			ke = eq;
			while (ke > q && (in[ke - 1] == ' ' || in[ke - 1] == '\t'))
				ke--;
			e = find_entry(cur_sec, in + q, ke - q);
			if (e < 0 || got[e])
				continue;
			got[e] = 1;
			vs = eq + 1;
			while (vs < ce && (in[vs] == ' ' || in[vs] == '\t' || in[vs] == '"'))
				vs++;
			if (vs + 1 < ce && in[vs] == '0' && lower(in[vs + 1]) == 'x')
				vs += 2;
			while (vs < ce && (d = hex_digit((unsigned char)in[vs])) >= 0 &&
			       v < 0x10000) {
				v = v * 16 + d;
				vs++;
			}
			m_cur[e] = v > 255 ? 255 : (unsigned char)v;
		}
	}
	mem_free(&uid);

	for (e = 0; e < ENTRY_COUNT; e++) {
		int max = value_count(entries[e].type) - 1;

		if (m_cur[e] > max)
			m_cur[e] = max;
	}
	memcpy(m_orig, m_cur, sizeof(m_orig));
#ifdef XMBIH_LOG
	{
		int found = 0, nonzero = 0;

		for (e = 0; e < ENTRY_COUNT; e++) {
			found += got[e];
			if (m_cur[e]) {
				nonzero++;
				MLOG("value", entries[e].key, m_cur[e], e);
			}
		}
		MLOG("keys found / nonzero", 0, found, nonzero);
	}
#endif
}

typedef struct {
	char *buf;
	int len, cap, overflow;
} OutBuf;

static void ob_put(OutBuf *o, const char *s, int n)
{
	if (n <= 0)
		return;
	if (o->len + n > o->cap) {
		o->overflow = 1;
		return;
	}
	memcpy(o->buf + o->len, s, n);
	o->len += n;
}

static void ob_puts(OutBuf *o, const char *s)
{
	ob_put(o, s, strlen(s));
}

static void ob_insert(OutBuf *o, int pos, const char *s, int n)
{
	if (n <= 0)
		return;
	if (o->len + n > o->cap) {
		o->overflow = 1;
		return;
	}
	mem_move(o->buf + pos + n, o->buf + pos, o->len - pos);
	memcpy(o->buf + pos, s, n);
	o->len += n;
}

static int entry_line(int e, const char *nl, char *out, int cap)
{
	char d[2];

	d[0] = '0' + m_cur[e];
	d[1] = 0;
	out[0] = 0;
	str_append(out, cap, entries[e].key);
	str_append(out, cap, " = ");
	str_append(out, cap, d);
	str_append(out, cap, nl);
	return strlen(out);
}

/* Insert, at pos, every key of sec the file did not have. */
static void flush_missing(OutBuf *o, int sec, int pos, unsigned char *written,
	const char *nl)
{
	char block[1024], line[64];
	int e, n = 0;

	block[0] = 0;
	for (e = tab_first[sec]; e < tab_first[sec] + tab_count[sec]; e++) {
		if (written[e])
			continue;
		written[e] = 1;
		entry_line(e, nl, line, sizeof(line));
		str_append(block, sizeof(block), line);
	}
	n = strlen(block);
	if (!n)
		return;
	if (pos > 0 && o->buf[pos - 1] != '\n') {
		ob_insert(o, pos, nl, strlen(nl));
		pos += strlen(nl);
	}
	ob_insert(o, pos, block, n);
}

/* Rewrite xmbih.ini in place: only lines whose value changed are touched
   (comments, spacing, key case and unknown keys all survive), missing keys
   are added to their section, and missing sections are appended. */
static int save_ini(void)
{
	SceUID in_uid = -1, out_uid = -1, fd;
	unsigned char written[ENTRY_COUNT];
	unsigned char seen[SEC_COUNT];
	const char *nl = "\r\n";
	char *in = 0;
	OutBuf o;
	int n = 0, i, cur_sec = -1, ins_pos = 0, ok = 0, e, s;
	char dev[8], line[64];

	memset(written, 0, sizeof(written));
	memset(seen, 0, sizeof(seen));

	in = read_ini(&in_uid, &n);
	if (n < 0)
		return 0;

	for (i = 0; i + 1 < n; i++) {
		if (in[i] == '\n') {
			nl = (i > 0 && in[i - 1] == '\r') ? "\r\n" : "\n";
			break;
		}
	}

	o.cap = n + 4096;
	o.len = 0;
	o.overflow = 0;
	o.buf = mem_alloc(&out_uid, o.cap);
	if (!o.buf)
		goto out;

	if (n == 0) {
		ob_puts(&o, "# XMB Item Hider ini file");
		ob_puts(&o, nl);
	}

	i = 0;
	while (i < n) {
		int ls = i, le, ce, q, handled = 0;

		while (i < n && in[i] != '\n')
			i++;
		le = i;
		if (i < n)
			i++;
		ce = le;
		if (ce > ls && in[ce - 1] == '\r')
			ce--;
		q = ls;
		while (q < ce && (in[q] == ' ' || in[q] == '\t'))
			q++;

		if (q < ce && in[q] == '[') {
			int ns = q + 1, ne = ns;

			if (cur_sec >= 0)
				flush_missing(&o, cur_sec, ins_pos, written, nl);
			while (ne < ce && in[ne] != ']')
				ne++;
			cur_sec = section_index(in + ns, ne - ns);
			if (cur_sec >= 0)
				seen[cur_sec] = 1;
			ob_put(&o, in + ls, i - ls);
			ins_pos = o.len;
			continue;
		}

		if (cur_sec >= 0 && q < ce && in[q] != ';' && in[q] != '#') {
			int eq = q;

			while (eq < ce && in[eq] != '=' && in[eq] != ':')
				eq++;
			if (eq < ce) {
				int ke = eq;

				while (ke > q && (in[ke - 1] == ' ' || in[ke - 1] == '\t'))
					ke--;
				e = find_entry(cur_sec, in + q, ke - q);
				if (e >= 0) {
					written[e] = 1;
					if (m_cur[e] != m_orig[e]) {
						int vs = eq + 1, ve;
						char d = '0' + m_cur[e];

						while (vs < ce && (in[vs] == ' ' || in[vs] == '\t'))
							vs++;
						ve = vs;
						while (ve < ce && ((in[ve] >= '0' && in[ve] <= '9') ||
						       (lower(in[ve]) >= 'a' && lower(in[ve]) <= 'z')))
							ve++;
						ob_put(&o, in + ls, vs - ls);
						ob_put(&o, &d, 1);
						ob_put(&o, in + ve, i - ve);
						handled = 1;
					}
				}
			}
		}

		if (!handled)
			ob_put(&o, in + ls, i - ls);
		if (cur_sec >= 0 && q < ce)
			ins_pos = o.len;
	}
	if (cur_sec >= 0)
		flush_missing(&o, cur_sec, ins_pos, written, nl);

	for (s = 0; s < SEC_COUNT; s++) {
		if (seen[s])
			continue;
		if (o.len > 0 && o.buf[o.len - 1] != '\n')
			ob_puts(&o, nl);
		ob_puts(&o, nl);
		ob_puts(&o, "[");
		ob_puts(&o, sec_names[s]);
		ob_puts(&o, "]");
		ob_puts(&o, nl);
		for (e = tab_first[s]; e < tab_first[s] + tab_count[s]; e++) {
			ob_put(&o, line, entry_line(e, nl, line, sizeof(line)));
			written[e] = 1;
		}
	}
	if (o.overflow)
		goto out;

	fd = sceIoOpen(ini_path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
	if (fd < 0)
		goto out;
	ok = io_write_at(fd, 0, o.buf, o.len);
	sceIoClose(fd);
	device_of(ini_path, dev, sizeof(dev));
	sceIoSync(dev, 0);

out:
	mem_free(&out_uid);
	mem_free(&in_uid);
	return ok;
}

/* ------------------------------------------------------------------------ */
/* Menu loop                                                                */
/* ------------------------------------------------------------------------ */

static u32 read_buttons(void)
{
	SceCtrlData pad;

	if (sceCtrlPeekBufferPositive(&pad, 1) <= 0)
		return 0;
	return pad.Buttons & PAD_MASK;
}

static void build_tabs(void)
{
	int e;

	memset(tab_count, 0, sizeof(tab_count));
	for (e = ENTRY_COUNT - 1; e >= 0; e--) {
		tab_first[entries[e].sec] = e;
		tab_count[entries[e].sec]++;
	}
}

static void measure_values(void)
{
	static const int ids[] = {
		STR_VAL_OFF, STR_VAL_ON, STR_VAL_SHOW, STR_VAL_HIDE,
		STR_VAL_HIDE_ITEMS, STR_VAL_HIDE_CATEGORY
	};
	int i, w;

	m_valw = 0;
	for (i = 0; i < ARRAY_SIZE(ids); i++) {
		w = text_width(m_str[ids[i]]);
		if (w > m_valw)
			m_valw = w;
	}
	/* Keep room for the option names whatever a translation does. */
	if (m_valw > 176)
		m_valw = 176;

	for (i = 0; i <= T_CAT1; i++) {
		int v;

		m_typew[i] = 0;
		for (v = 0; v < value_count(i); v++) {
			w = text_width(m_str[value_string(i, v)]);
			if (w > m_typew[i])
				m_typew[i] = w;
		}
		if (m_typew[i] > m_valw)
			m_typew[i] = m_valw;
	}
}

static void run_menu(void)
{
	u32 prev, now, pressed, held_dirs;
	u32 confirm_btn, cancel_btn;
	int repeat = 0, restart = 0, quiet = 0;
	u32 last_hook = hook_draw_count;

	block_input = 1;
	load_values();
	load_language();
	measure_values();
	confirm_btn = m_confirm_is_circle ? PSP_CTRL_CIRCLE : PSP_CTRL_CROSS;
	cancel_btn = m_confirm_is_circle ? PSP_CTRL_CROSS : PSP_CTRL_CIRCLE;

	m_tab = 0;
	m_sel = 0;
	m_scroll = 0;
	m_mode = MODE_LIST;

	patch_sites(GROUP_DISPLAY);
	menu_visible = 1;
	prev = read_buttons();   /* the held combo is not a press */

	while (!xmbih_shutting_down()) {
		int tab = m_tab, sel = m_sel, count;

		sceDisplayWaitVblankStart();

		now = read_buttons();
		pressed = now & ~prev;
		held_dirs = now & (PSP_CTRL_UP | PSP_CTRL_DOWN | PSP_CTRL_LEFT |
			PSP_CTRL_RIGHT);
		if (held_dirs && held_dirs == (prev & held_dirs)) {
			if (++repeat > 20 && (repeat & 3) == 0)
				pressed |= held_dirs;
		} else {
			repeat = 0;
		}
		prev = now;

		if (m_mode == MODE_PROMPT) {
			if (pressed & confirm_btn) {
				restart = 1;
				break;
			}
			if (pressed & cancel_btn)
				break;
		} else if (m_mode == MODE_ERROR) {
			if (pressed & (confirm_btn | cancel_btn))
				m_mode = MODE_LIST;
		} else {
			count = tab_count[tab];
			if (pressed & PSP_CTRL_LTRIGGER) {
				m_scroll = m_sel = 0;
				m_tab = (tab + SEC_COUNT - 1) % SEC_COUNT;
			} else if (pressed & PSP_CTRL_RTRIGGER) {
				m_scroll = m_sel = 0;
				m_tab = (tab + 1) % SEC_COUNT;
			} else if (pressed & PSP_CTRL_UP) {
				sel = (sel + count - 1) % count;
			} else if (pressed & PSP_CTRL_DOWN) {
				sel = (sel + 1) % count;
			} else if (pressed & (PSP_CTRL_LEFT | PSP_CTRL_RIGHT | confirm_btn)) {
				int e = tab_first[tab] + sel;
				int nv = value_count(entries[e].type);

				if (pressed & PSP_CTRL_LEFT)
					m_cur[e] = (m_cur[e] + nv - 1) % nv;
				else
					m_cur[e] = (m_cur[e] + 1) % nv;
			} else if (pressed & PSP_CTRL_START) {
				if (!values_dirty())
					break;
				if (save_ini()) {
					memcpy(m_orig, m_cur, sizeof(m_orig));
					m_mode = MODE_PROMPT;
				} else {
					m_mode = MODE_ERROR;
				}
			} else if (pressed & cancel_btn) {
				break;
			}

			if (m_tab == tab && sel != m_sel) {
				if (sel < m_scroll)
					m_scroll = sel;
				else if (sel >= m_scroll + VISIBLE_ROWS)
					m_scroll = sel - VISIBLE_ROWS + 1;
				m_sel = sel;
			}
		}

		/* Fallback for a CFW/firmware where neither module calls
		   sceDisplaySetFrameBuf through a stub we patched: draw on the
		   displayed buffer right after vblank. */
		if (hook_draw_count != last_hook) {
			last_hook = hook_draw_count;
			quiet = 0;
		} else if (++quiet >= 3) {
			void *top = 0;
			int bw = 0, fmt = 0;

			sceDisplayGetFrameBuf(&top, &bw, &fmt, PSP_DISPLAY_SETBUF_NEXTFRAME);
			draw_menu((u32)top, bw, fmt);
		}
	}

	menu_visible = 0;

	/* Keep the XMB's pad idle until everything is released, so the button
	   that closed the menu does not also act on the XMB. */
	while (!xmbih_shutting_down() && read_buttons())
		sceDisplayWaitVblankStart();
	unpatch_sites(GROUP_DISPLAY);
	combo_latched = 0;
	block_input = 0;

	/* Let any in-flight draw finish before its strings go away. */
	sceKernelDelayThread(50000);
	fw_unload();
	mem_free(&lang_mem);

	if (restart && !xmbih_shutting_down()) {
		sceKernelDelayThread(100000);
		sctrlKernelExitVSH(NULL);
	}
}

void menu_set_prx_path(const char *path)
{
	int i;

	for (i = 0; path && path[i] && i < (int)sizeof(prx_path) - 1; i++)
		prx_path[i] = path[i];
	prx_path[i] = 0;
}

/* MENU_COMBO = L+R+START style list of button names (any of + , space |
   as separators, case-insensitive). Unknown names or fewer than two buttons
   fall back to the default. */
static u32 parse_combo(const char *str)
{
	static const struct { const char *name; u32 bit; } names[] = {
		{ "L", PSP_CTRL_LTRIGGER }, { "LTRIGGER", PSP_CTRL_LTRIGGER },
		{ "R", PSP_CTRL_RTRIGGER }, { "RTRIGGER", PSP_CTRL_RTRIGGER },
		{ "START", PSP_CTRL_START }, { "SELECT", PSP_CTRL_SELECT },
		{ "UP", PSP_CTRL_UP }, { "DOWN", PSP_CTRL_DOWN },
		{ "LEFT", PSP_CTRL_LEFT }, { "RIGHT", PSP_CTRL_RIGHT },
		{ "TRIANGLE", PSP_CTRL_TRIANGLE }, { "CIRCLE", PSP_CTRL_CIRCLE },
		{ "CROSS", PSP_CTRL_CROSS }, { "X", PSP_CTRL_CROSS },
		{ "SQUARE", PSP_CTRL_SQUARE },
	};
	u32 combo = 0;

	while (*str) {
		const char *t;
		int len, i, found = 0;

		while (*str == '+' || *str == ',' || *str == ' ' || *str == '|' ||
		       *str == '\t')
			str++;
		t = str;
		while (*str && *str != '+' && *str != ',' && *str != ' ' &&
		       *str != '|' && *str != '\t')
			str++;
		len = str - t;
		if (!len)
			break;
		for (i = 0; i < ARRAY_SIZE(names); i++) {
			if ((int)strlen(names[i].name) == len &&
			    ieq_n(t, names[i].name, len)) {
				combo |= names[i].bit;
				found = 1;
				break;
			}
		}
		if (!found)
			return DEFAULT_COMBO;
	}
	return popcount(combo) >= 2 ? combo : DEFAULT_COMBO;
}

static void load_combo_config(void)
{
	char buf[64];
	long hold;
	int n;

	ini_gets("Global", "MENU_COMBO", "", buf, sizeof(buf), ini_path);
	menu_combo = buf[0] ? parse_combo(buf) : DEFAULT_COMBO;
	hold = ini_getl("Global", "MENU_HOLD_MS", DEFAULT_HOLD_MS, ini_path);
	if (hold < 0)
		hold = 0;
	if (hold > 10000)
		hold = 10000;
	menu_hold_ms = (int)hold;
	n = popcount(menu_combo) - 1;
	combo_arm_count = n < 2 ? 2 : n;
}

int menu_thread(SceSize args, void *argp)
{
	u32 hold_start = 0;
	int need_release = 0, hooked = 0;

	(void)args;
	(void)argp;
	build_tabs();
	load_combo_config();

	while (!xmbih_shutting_down()) {
		u32 b, now;

		sceKernelDelayThread(20000);
		/* Before the menu's own startup gate: boot presses must be seen from
		   the first frame (see main.c xmbih_boot_dpad_watch). */
		xmbih_boot_dpad_watch();
		/* Wait until vsh_module is up and has had a few seconds to settle
		   (CFW hooks on the same stubs are in place by then, and get chained
		   through the trampolines). */
		now = sceKernelGetSystemTimeLow();
		if (!vsh_seen || now - vsh_seen_at < 4000000)
			continue;
		if (!hooked) {
			patch_sites(GROUP_CTRL);
			hooked = 1;
		}

		b = read_buttons();
		if ((b & menu_combo) != menu_combo) {
			hold_start = 0;
			if (!(b & menu_combo))
				need_release = 0;
			continue;
		}
		/* After the menu closes, the combo must be released before it can
		   open again. */
		if (need_release || !xmbih_menu_allowed())
			continue;
		if (!hold_start) {
			hold_start = now | 1;
			continue;
		}
		if ((int)(now - hold_start) < menu_hold_ms * 1000)
			continue;
		hold_start = 0;
		need_release = 1;
		run_menu();
	}

	menu_shutdown();
	return 0;
}

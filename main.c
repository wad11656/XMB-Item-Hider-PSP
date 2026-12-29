/*
	XMBIH (XrossMediaBar� Item Hider)
	Copyright (C) 2011, Bubbletune
	Copyright (C) 2011, Total_Noob
	Copyright (C) 2008-2011, CompuPhase
	Copyright (C) 2011, Frostegater
	Copyright (C) 2011, codestation
	Copyright (C) 2011, zer01ne
	
	main.c: XMBIH main code
	
	This program is free software: you can redistribute it and/or modify
	it under the terms of the GNU General Public License as published by
	the Free Software Foundation, either version 3 of the License, or
	(at your option) any later version.

	This program is distributed in the hope that it will be useful,
	but WITHOUT ANY WARRANTY; without even the implied warranty of
	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
	GNU General Public License for more details.

	You should have received a copy of the GNU General Public License
	along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

/*
	WARNING: For updating plugin on new core change patch[0] and patch[1].
	Dessasembly vshmain.prx by prxtool (DISASM_w) and stydy ASM code.
*/

#include <pspsdk.h>
#include <pspkernel.h>
#include <pspiofilemgr.h>
#include <pspmscm.h>
#include <psppower.h>
#include <pspusb.h>
#include <pspumd.h>
#include <systemctrl.h>
#include <systemctrl_se.h>
#include <ark.h>
#include <main.h>
#include <pspctrl.h>

/* Set when the user presses any d-pad direction during boot (polled
   directly by boot_focus_thread); stands the boot Memory-Stick park/hold
   down so the user's own navigation is never fought. */
static volatile int boot_user_nav = 0;
/* Count of top categories hidden with "2" (tentative decl; defined once below).
   Declared early so AddVshItemFilter can consult it for the Adrenaline shift. */
static int top_category_hidden_count;
/* Exported (exports.exp, library XmbItemHider): the column Game is displayed
   in this boot, for Game Categories Lite to read from memory instead of
   finding and parsing xmbih.ini itself. -1 until module_start has parsed the
   ini; CL falls back to the ini then. */
int xmbih_game_column = -1;
/* Set at patch time when EPI-XmbControl (Adrenaline's XMB patcher) is present.
   On Adrenaline every AddVshItem is routed through the prologue chokepoint
   (AddVshItemFilter), bypassing the callsite wrappers that normally shift an
   item's column index for hidden categories -- so the filter must do that shift
   itself. On real ARK this stays 0 and the filter leaves normal items alone. */
static int g_adrenaline;
/* Categories Lite must patch vshmain before XMBIH. Record its actual loaded
   text range from the start-module notification so an AddVshItem entry jump
   into that module is recognized as Categories Lite, not mislabeled as
   EPI-XmbControl/Adrenaline. ASLR-safe and independent of CL build offsets. */
static volatile u32 categories_lite_text_addr;
static volatile u32 categories_lite_text_size;
#define CL_ADDVSH_STUB_DELTA 0x39B4
/* Latched only after the AddVshItem owner has been positively identified as
   Categories Lite. START_AT uses this to keep the synchronous UMD add/select
   transaction intact: withholding the UMD row while vshmain continues through
   its select/position/asset stages leaves those stages operating on no row and
   races the later replay (observed as the PRO+CL inserted-UMD boot crash). */
static volatile int categories_lite_hook_active;
/* ARK publishes ARK_CONFIG_MAGIC at its fixed user-memory handoff address.
   This is available before vshmain starts and does not depend on VSH plugin
   order. Non-ARK CFWs do not need START_AT's ARK-item replay ordering. */
static int g_ark_cfw;
/* PRO revisions report 0x1001..0x1003, while the tested 6.61 PRO-C2 reports
   0x1013. LME and Adrenaline report 0x1000. Keep the PRO UMD workaround behind
   this runtime flag so the already-working ARK/LME paths are untouched. */
static int g_pro_cfw;
/* With CL on a non-ARK CFW, one focus worker owns START_AT after the native
   UMD/list transaction has settled. The boot-hide/re-add worker otherwise runs
   concurrently with CFW media startup; PRO crashes while committing UMD rows,
   and LME can fault inside its ISO driver before the UMD row is even added. */
static volatile int cl_focus_only_start_at;
static volatile int cl_focus_only_pending;
/* Inserted-UMD CL boots defer creation of the focus worker until the CFW's
   native UMD select returns. This keeps even its read-only polling out of the
   fragile initial item/media transaction. */
static volatile int cl_defer_boot_focus_for_umd;
/* PRO+CL with an inserted UMD cannot safely let a focus worker mutate the Game
   list while vshmain is committing media rows. Row movement therefore stays
   on vshmain's asset thread; the delayed worker only holds the final column. */
static volatile int pro_sync_umd_start_at;
static volatile int pro_sync_umd_nav_done;
/* Guards the one native row step issued from DiscAssetNeededWrap. That scroll
   may synchronously request another asset, so the nested callback must observe
   state only and never start a second scroll. */
static volatile int pro_sync_umd_row_busy;
static volatile int boot_umd_activity_seen;
static volatile u32 boot_umd_activity_at;
/* When START_AT deliberately suppresses the native UMD focus, the synchronous
   row add has already returned and there is no select/position transaction to
   outwait. Use a shorter debounce while retaining the full quiet interval for
   every unsuppressed media path. */
static volatile int cl_boot_umd_select_suppressed;
/* The deferred focus worker starts only after both the UMD-focus decision and
   CL's Game-column Memory Stick registration have completed. Either event may
   arrive first depending on CFW/load timing. */
static volatile int cl_boot_ms_row_registered;
/* Categories Lite's multi-MS AddVshItem hook returns the row of the first MS
   category. Its synthetic rows do not retain firmware media group 7, so this
   is the authoritative START_AT row when FindMediaRow cannot identify one. */
static volatile int cl_ms_target_row = -1;

static void begin_boot_umd_activity(void)
{
	if (!cl_focus_only_start_at)
		return;
	boot_umd_activity_seen = 1;
	boot_umd_activity_at = sceKernelGetSystemTimeLow();
}

static void note_boot_umd_activity(void)
{
	if (!cl_focus_only_start_at || !boot_umd_activity_seen)
		return;
	boot_umd_activity_at = sceKernelGetSystemTimeLow();
}
#ifdef XMBIH_ISOLATE_NO_BOOT_ASYNC
#define XMBIH_BOOT_ASYNC_ALLOWED 0
#else
#define XMBIH_BOOT_ASYNC_ALLOWED 1
#endif
/* Set by a callsite wrapper immediately before it forwards an item to the real
   AddVshItem, so the prologue filter knows this item was ALREADY shifted+hidden
   by the wrapper and must not re-process it (double-shift/wrong-drop on
   Adrenaline). The filter reads and clears it on entry. */
static int g_from_wrapper;
/* START_AT re-add context (tentative decls; defined with initializers below).
   Declared early so AddVshItemFilter can capture them on Adrenaline, where the
   patch[1] wrapper that normally captures them is bypassed. */
static volatile void *game_a0;
static volatile int game_topitem;
static volatile int game_ctx_captured;

/* xlog is implemented with the rest of the boot trace further down, but
   xmbih_create_thread below already needs it, so declare it (or stub it out)
   here -- ahead of its first use. */
#ifdef XMBIH_LOG
static void xlog(const char *fmt, ...);
#else
#define xlog(...)          do { } while (0)
#endif

static void disarm_pro_sync_umd_start_at(const char *reason)
{
	if (pro_sync_umd_start_at)
		xlog("UMD PRO sync DISARM reason=%s", reason);
	pro_sync_umd_start_at = 0;
	pro_sync_umd_nav_done = 0;
}

#ifdef XMBIH_CHAIN_PROBE
/* Production-timing hook probe: unlike XMBIH_LOG this writes exactly once and
   adds no logging to the item/UMD/focus paths whose timing we are measuring. */
static char chainlog_path[128];

static int chainlog_hex(char *out, u32 value)
{
	static const char digits[] = "0123456789abcdef";
	int i;

	for (i = 7; i >= 0; i--)
		*out++ = digits[(value >> (i * 4)) & 0xF];
	return 8;
}

static void write_chain_probe(u32 real_addvsh, u32 entry0, u32 entry1,
	u32 owner)
{
	char buf[384];
	int n = 0, i;
	SceUID fd;
	u32 cl_base = 0, cl_stub = 0;
	u32 owner_words[8];

	if (!chainlog_path[0] || !owner)
		return;
	for (i = 0; i < 8; i++)
		owner_words[i] = _lw(owner + i * 4);

	/* Fingerprint the AddVshItemPatched entry in the bundled Categories Lite
	   build. The first two instructions carry relocations, so use its stable
	   stack-frame/store sequence. Offsets are trusted only after this signature
	   and the trampoline's return jump both validate. */
	if (owner_words[2] == 0x27BDFFD8 && owner_words[3] == 0xAFB30010 &&
	    owner_words[4] == 0xAFB2000C && owner_words[5] == 0xAFB00004) {
		static const u32 handler_off[] = { 0x46D0, 0x4700 };
		static const u32 stub_off[] = { 0x8084, 0x80B4 };
		u32 return_jump = 0x08000000 |
			(((real_addvsh + 8) & 0x0FFFFFFC) >> 2);
		for (i = 0; i < 2; i++) {
			u32 candidate_base, candidate_stub;
			if (owner < handler_off[i])
				continue;
			candidate_base = owner - handler_off[i];
			candidate_stub = candidate_base + stub_off[i];
			if (_lw(candidate_stub + 8) == return_jump &&
			    _lw(candidate_stub + 12) == 0) {
				cl_base = candidate_base;
				cl_stub = candidate_stub;
				break;
			}
		}
	}

#define CHAIN_TEXT(s) do { \
	const char *p_ = (s); \
	while (*p_) buf[n++] = *p_++; \
} while (0)
#define CHAIN_HEX(v) do { n += chainlog_hex(buf + n, (u32)(v)); } while (0)
	CHAIN_TEXT("XMBIH CHAIN pro-cl-umd-atomic-1 real="); CHAIN_HEX(real_addvsh);
	CHAIN_TEXT(" entry="); CHAIN_HEX(entry0); CHAIN_TEXT(","); CHAIN_HEX(entry1);
	CHAIN_TEXT(" owner="); CHAIN_HEX(owner); CHAIN_TEXT(" code=");
	for (i = 0; i < 8; i++) {
		if (i) buf[n++] = ',';
		CHAIN_HEX(owner_words[i]);
	}
	CHAIN_TEXT(" clbase="); CHAIN_HEX(cl_base);
	CHAIN_TEXT(" clstub="); CHAIN_HEX(cl_stub);
	if (cl_stub) {
		CHAIN_TEXT(" saved="); CHAIN_HEX(_lw(cl_stub));
		buf[n++] = ','; CHAIN_HEX(_lw(cl_stub + 4));
		buf[n++] = ','; CHAIN_HEX(_lw(cl_stub + 8));
		buf[n++] = ','; CHAIN_HEX(_lw(cl_stub + 12));
	}
	buf[n++] = '\n';
#undef CHAIN_HEX
#undef CHAIN_TEXT

	fd = sceIoOpen(chainlog_path,
		PSP_O_WRONLY | PSP_O_CREAT | PSP_O_APPEND, 0777);
	if (fd < 0)
		return;
	sceIoWrite(fd, buf, n);
	sceIoClose(fd);
}
#else
#define write_chain_probe(real, entry0, entry1, owner) do { } while (0)
#endif

/* Thread creation compatible with Adrenaline. On Adrenaline the plugin is loaded
   high in USER space (~0x09ff0000) but these spawns run from a kernel-ish
   context, where attr 0 makes a KERNEL thread and sceKernelCreateThread rejects
   the user entry with ILLEGAL_ADDR (0x800200d3). PSP_THREAD_ATTR_USER makes a
   user thread it accepts. On real PSP attr 0 is the long-established value, so
   keep it there. g_adrenaline is set in PatchVshMain, before any of these spawn. */
static SceUID xmbih_create_thread(const char *name,
	int (*entry)(SceSize, void *), int prio, int stack)
{
	/* Try attr 0 first (the long-established value that works on real PSP). On
	   Adrenaline the plugin is loaded high in USER space but these spawns run
	   from a kernel-ish context, so attr 0 makes a KERNEL thread whose user entry
	   is rejected (ILLEGAL_ADDR, 0x800200d3); retry with PSP_THREAD_ATTR_USER,
	   which it accepts. This works at module_start too (before g_adrenaline is
	   known), so the power/media callback threads come up on Adrenaline as well. */
	SceUID t = sceKernelCreateThread(name, entry, prio, stack, 0, NULL);
	if (t < 0) {
#ifdef XMBIH_LOG
		SceUID first = t;   /* only read by the xlog below */
#endif
		t = sceKernelCreateThread(name, entry, prio, stack,
			0x80000000 /* PSP_THREAD_ATTR_USER */, NULL);
		/* This line is the whole point of the retry: it says whether the USER
		   attr is load-bearing on this CFW, or whether attr 0 was fine all
		   along and a creation failure was never the problem. */
		xlog("thread %s: attr0 FAILED (%x), USER retry -> %x",
			name, (u32)first, (u32)t);
	} else {
		xlog("thread %s: attr0 ok -> %x", name, (u32)t);
	}
	return t;
}
/* True while the boot MS park/settle owns Memory-Stick parking; maybe_jump
   stands down until it clears so its msgshare_ms re-add snaps don't fight the
   boot park or the user's own navigation during the settle. */
static volatile int boot_settling = 0;
/* Latched once the cursor has actually reached Game>Memory Stick. Input is
   never ignored: the shared d-pad gate cancels before or after this point. */
static volatile int boot_ms_established = 0;
/* A physical d-pad press is an unconditional cancellation boundary. Once
   latched, no XMBIH-owned column navigate, row scroll, media settle, replay
   park, or boot/wake correction may run again in this XMB session. It is reset
   only for a genuinely new focus session (module load or wake). */
static volatile int start_at_boot_cancelled = 0;
static volatile int snap_cancelled_by_dpad = 0;
/* LME's Recovery launcher restarts vshmain before presenting a failed-launch
   dialog. That fresh scene has neither of the normal modal markers set yet,
   so START_AT's new-boot workers would move the XMB behind the dialog and
   steal its controls. Recovery leaves a one-shot handoff marker; the next
   XMBIH instance consumes it and blocks all asynchronous focus work for that
   one VSH session. */
static volatile int recovery_return_guard = 0;
/* Set by module_stop. Every worker checks it before touching scene_ctx or any
   vshmain function pointer: those all point INTO vsh_module, which is torn down
   on a VSH reset while our threads are still running. XMBIH never had a
   module_stop and never stopped a single one of its six threads, so on reset
   they kept polling freed memory -- "crash before the VSH even restarted"
   (hardware, PRO 2026-08-30). */
static volatile int g_shutting_down = 0;
/* Set to now + ~250ms whenever WE move the cursor (a park or a navigate we
   issue). The takeover watch below ignores cursor movement inside that window,
   so our own park isn't mistaken for the user's navigation when a direction
   happens to be held as it lands. */
static volatile u32 prog_cursor_move_until = 0;
/* Nonzero while one of our own scrolls is mid-flight: the animated step loops
   can run longer than the trailing window above, and every intermediate row
   they pass through would otherwise look like the user navigating. */
static volatile int prog_cursor_move_busy = 0;
static void note_programmatic_cursor_move(void)
{
	prog_cursor_move_until = sceKernelGetSystemTimeLow() + 250000;
}
#include <kubridge.h>
#include <string.h>
#include <stdarg.h>
#include "minGlue.h"
#include "minIni.h"
#include "menu.h"


PSP_MODULE_INFO("XMBIH", 0x0007, 1, 3);

/* ---- Boot trace (DIAG builds only: `make diag`) --------------------------
   Every line is opened/appended/closed on its own so a hard crash keeps
   everything written so far -- the last line in the file IS the last thing
   that ran. Deliberately NOT using sprintf/vsnprintf: those pull newlib into
   the link, whose Kernel_Library/ThreadManForUser imports the PSP loader
   rejects for a user-mode plugin (see the Makefile), which would make the
   diagnostic build itself unloadable. Hand-rolled %s/%d/%x only. */
#ifdef XMBIH_LOG
/* Stamped into the first line of every log so two DIAG builds can never be
   confused for one another when comparing boots across CFWs. Bump it whenever
   you hand a new .prx to a tester. */
#ifndef XMBIH_BUILD_TAG
#define XMBIH_BUILD_TAG "oldtail-restored"
#endif
static char xlog_path[128];

static int xlog_num(char *out, u32 v, int base, int sgn)
{
	char tmp[16];
	int n = 0, i = 0;

	if (sgn && (int)v < 0) {
		out[i++] = '-';
		v = (u32)(-(int)v);
	}
	do {
		u32 d = v % (u32)base;
		tmp[n++] = (char)(d < 10 ? '0' + d : 'a' + (d - 10));
		v /= (u32)base;
	} while (v && n < (int)sizeof(tmp));
	while (n)
		out[i++] = tmp[--n];
	return i;
}

static void xlog(const char *fmt, ...)
{
	char buf[256];
	va_list ap;
	int n = 0;
	SceUID fd;

	if (!xlog_path[0])
		return;
	va_start(ap, fmt);
	while (*fmt && n < (int)sizeof(buf) - 28) {
		if (*fmt != '%') {
			buf[n++] = *fmt++;
			continue;
		}
		fmt++;
		if (*fmt == 's') {
			const char *s = va_arg(ap, const char *);
			if (!s)
				s = "(null)";
			while (*s && n < (int)sizeof(buf) - 28)
				buf[n++] = *s++;
		} else if (*fmt == 'd') {
			n += xlog_num(buf + n, (u32)va_arg(ap, int), 10, 1);
		} else if (*fmt == 'x') {
			n += xlog_num(buf + n, va_arg(ap, u32), 16, 0);
		} else if (*fmt) {
			buf[n++] = *fmt;
		}
		if (*fmt)
			fmt++;
	}
	va_end(ap);
	/* Milliseconds since power-on, to date each line against the others. */
	buf[n++] = ' ';
	buf[n++] = '@';
	n += xlog_num(buf + n, sceKernelGetSystemTimeLow() / 1000, 10, 0);
	buf[n++] = '\n';

	fd = sceIoOpen(xlog_path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_APPEND, 0777);
	if (fd < 0)
		return;
	sceIoWrite(fd, buf, n);
	sceIoClose(fd);
	/* A UMD fault can reset the VSH immediately after this call. Closing the
	   file is not enough to guarantee the Memory Stick's filesystem cache has
	   reached media, so force only the high-value crash breadcrumbs to disk.
	   Doing this for every boot/item line would distort boot timing badly. */
	if ((n >= 4 && buf[0] == 'U' && buf[1] == 'M' && buf[2] == 'D' &&
	     buf[3] == ' ') ||
	    (n >= 6 && buf[0] == 'F' && buf[1] == 'O' && buf[2] == 'C' &&
	     buf[3] == 'U' && buf[4] == 'S' && buf[5] == ' ') ||
	    (n >= 12 && buf[0] == 'm' && buf[1] == 'e' && buf[2] == 'd' &&
	     buf[3] == 'i' && buf[4] == 'a' && buf[5] == ' ' &&
	     buf[6] == 'r' && buf[7] == 'e' && buf[8] == 'm' &&
	     buf[9] == 'o' && buf[10] == 'v' && buf[11] == 'e')) {
		char dev[5];
		dev[0] = xlog_path[0];
		dev[1] = xlog_path[1];
		dev[2] = xlog_path[2];
		dev[3] = xlog_path[3];
		dev[4] = 0;
		sceIoSync(dev, 0);
	}
}

/* For menu.c (DIAG builds only): one line in the same log. */
void xmbih_menu_log(const char *what, const char *s, int a, int b)
{
	xlog("MENU %s [%s] a=%d b=%x", what, s ? s : "", a, (u32)b);
}

/* ---- Patch-site audit (DIAG builds only) --------------------------------
   Instruments all ~80 vshmain patch sites without editing a single call site,
   by taking over the MAKE_CALL macro for this build.

   Nearly every MAKE_CALL here overwrites an EXISTING JAL in vshmain -- that is
   what a callsite patch is. So a target word that is not a JAL/J means patch[]
   (or a hard-coded 0xNNNNN) does not describe the vshmain actually mapped in
   front of us.

   The exception is an INSTRUCTION-REPLACEMENT patch, which deliberately writes
   a JAL over something else (topcat_count_patch replaces `lw v1,0xA6C(s2)` and
   fills the delay slot with `move a0,s2`). Those sites set
   xlog_patch_expect_nonjal so they are reported as expected rather than raising
   a false alarm -- the 6.61 boot log flagged exactly that one before this
   distinction existed. That is the exact failure mode of a CFW whose sceKernelDevkitVersion()
   does not match the firmware it runs: every offset lands mid-instruction in
   unrelated code, and these writes plant jumps there, so the XMB faults during
   the boot item walk before it ever renders.

   Logging only the ANOMALOUS sites keeps this quiet (and fast -- each xlog line
   is its own open/write/close) when the offset map is right, while __LINE__
   maps any bad site straight back to main.c. Behaviour is deliberately NOT
   changed: this build reports, it does not skip, so the DIAG log describes the
   same boot the release build performs. */
static int xlog_patch_anomalies;
static int xlog_patch_total;
/* Set around a MAKE_CALL that replaces a plain instruction rather than a call. */
static int xlog_patch_expect_nonjal;

static void xlog_patch_site(int line, u32 addr)
{
	u32 w = _lw(addr);

	xlog_patch_total++;
	if ((w >> 26) == 0x03 || (w >> 26) == 0x02)
		return;                      /* JAL / J: what we expect to replace */
	if (xlog_patch_expect_nonjal) {
		xlog("patch main.c:%d addr=%x word=%x (instruction replace, expected)",
			line, addr, w);
		return;
	}
	xlog_patch_anomalies++;
	xlog("BAD PATCH SITE main.c:%d addr=%x word=%x (expected JAL)",
		line, addr, w);
}

/* JAL() itself is not in scope this early (it arrives with a later include),
   so encode the instruction here rather than reordering the includes. */
#undef MAKE_CALL
#define MAKE_CALL(a, f) do { \
	u32 _xa = (u32)(a); \
	xlog_patch_site(__LINE__, _xa); \
	_sw(0x0C000000 | (((u32)(f) >> 2) & 0x03FFFFFF), _xa); \
} while (0)
#endif

static struct {
	volatile unsigned char guard[0x200];
	volatile unsigned char flags[64];
} cfg_store;

#define set cfg_store.flags




/*
 * Hand-rolled libc replacements. Linking against newlib's libc.a on a
 * user-mode plugin pulls in __retarget_lock_*, _ctype_, _sbrk, etc., which
 * cascade into Kernel_Library / ThreadManForUser / sceNetInet imports that
 * the PSP module loader rejects. So we provide the few string helpers we
 * need, and link with -nodefaultlibs (no -lc).
 */
int strcmp(const char *a, const char *b)
{
	while (*a && *a == *b) { a++; b++; }
	return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

char *strcpy(char *d, const char *s)
{
	char *r = d;
	while ((*d++ = *s++)) ;
	return r;
}

unsigned int strlen(const char *s)
{
	const char *p = s;
	while (*p) p++;
	return (unsigned int)(p - s);
}

char *strrchr(const char *s, int c)
{
	const char *last = NULL;
	for (; *s; s++) if (*s == (char)c) last = s;
	if ((char)c == 0) return (char *)s;
	return (char *)last;
}

char *strncpy(char *d, const char *s, unsigned int n)
{
	char *r = d;
	while (n && *s) {
		*d++ = *s++;
		n--;
	}
	while (n) {
		*d++ = 0;
		n--;
	}
	return r;
}

char *strchr(const char *s, int c)
{
	for (; *s; s++) if (*s == (char)c) return (char *)s;
	if ((char)c == 0) return (char *)s;
	return NULL;
}

void *memset(void *dst, int v, unsigned int n)
{
	unsigned char *p = (unsigned char *)dst;
	while (n--) *p++ = (unsigned char)v;
	return dst;
}

void *memcpy(void *dst, const void *src, unsigned int n)
{
	unsigned char *d = (unsigned char *)dst;
	const unsigned char *s = (const unsigned char *)src;
	while (n--) *d++ = *s++;
	return dst;
}

long strtol(const char *s, char **end, int base)
{
	long v = 0;
	int neg = 0;
	while (*s == ' ' || *s == '\t') s++;
	if (*s == '+') s++;
	else if (*s == '-') { neg = 1; s++; }
	if (base == 0) {
		if (*s == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; s += 2; }
		else if (*s == '0') { base = 8; s++; }
		else base = 10;
	} else if (base == 16 && *s == '0' && (s[1] == 'x' || s[1] == 'X')) {
		s += 2;
	}
	while (*s) {
		int d;
		if (*s >= '0' && *s <= '9') d = *s - '0';
		else if (*s >= 'a' && *s <= 'z') d = *s - 'a' + 10;
		else if (*s >= 'A' && *s <= 'Z') d = *s - 'A' + 10;
		else break;
		if (d >= base) break;
		v = v * base + d;
		s++;
	}
	if (end) *end = (char *)s;
	return neg ? -v : v;
}

/* AddVshItem here is *not* the literal real AddVshItem; it's whatever the
   JAL at patch[1] points to right before we overwrite it. On stock firmware
   that's the real function; on ARK-5/ARK-4 it's xmbctrl's wrapper (which
   chain-injects the CFW menu items and then forwards to the real one).
   Wrappers calling this pointer therefore preserve xmbctrl's injection. */
int (* AddVshItem)(void *a0, int topitem, SceVshItem *item);
int (* umdIoOpen)(PspIoDrvFileArg* arg, char* file, int flags, SceMode mode);

/* File-scope replacement for the original GCC-nested-function definition
   of umdIoOpenPatched inside PatchVshMain. The isofs driver retains this
   pointer indefinitely; a nested function's address is a stack-resident
   trampoline that gets clobbered when PatchVshMain returns, which on
   modern psp-gcc + ARK-5 causes the PSP to crash the moment a UMD's
   preview is loaded and isofs calls into us. As a top-level function it
   captures nothing from PatchVshMain (it only references globals), so the
   lift is behaviourally identical except it doesn't crash. */
static int start_at_ms_flag;    /* defined further down (START_AT_MEMORY_STICK) */
#ifdef XMBIH_LOG
/* Bumped from inside the isofs driver path, where file I/O is unsafe. Reported
   from PatchVshMain / the boot worker, which are ordinary contexts. */
static volatile int umd_io_calls;
static volatile int umd_io_blocked;
#endif

static int umdIoOpenPatched(PspIoDrvFileArg* arg, char* file, int flags, SceMode mode)
{
	int blocked, ret;

	/* START_AT_MEMORY_STICK force-hides the UMD Update item: with it enabled,
	   booting (or resetting the VSH) with a UMD inserted while that item is
	   present crashes the XMB, so we block its PARAM.SFO unconditionally here
	   the same way UMD_UPDATE=1 does.

	   All flags are read from the cache parsed at module_start (set[58]=
	   UMD_UPDATE, set[54]=HIDE_ALL, start_at_ms_flag=START_AT_MEMORY_STICK,
	   set[4]=HIDE_ALL_GAME). We deliberately do NOT call cfg() here: this runs
	   inside isofs's IoOpen hook, and re-opening/parsing the ini off the
	   memory stick from within the storage driver path is needless work (the
	   flags are static for the boot) and best avoided in that context. */
	blocked = strcmp(file, "/PSP_GAME/SYSDIR/UPDATE/PARAM.SFO") == 0 &&
		(set[58] || set[54] || start_at_ms_flag || set[4]);
	/* NO LOGGING IN HERE. xlog does sceIoOpen/write/close on ms0:, and this
	   function runs inside isofs's IoOpen callback -- that re-enters the I/O
	   subsystem from within an I/O driver path. DIAG boots repeatedly died
	   between the two xlog calls that used to bracket this branch, with nothing
	   but `if (blocked)` in between, i.e. the fault was in the logging rather
	   than in the code being traced (hardware, PRO 2026-08-30; the same shape
	   as the earlier xlog_focus_state stale-pointer bug).
	   Count instead; the counters are reported from a safe context. */
#ifdef XMBIH_LOG
	umd_io_calls++;
	if (blocked)
		umd_io_blocked++;
#endif
	if (blocked)
		return -1;
	ret = umdIoOpen(arg, file, flags, mode);
	return ret;
}

/* Once we've force-forwarded one xmbctrl trigger, xmbctrl's items_added
   static flips and the CFW menus are injected. Every subsequent trigger
   item can then go through skip() normally, so the user gets to hide them.
   Without this gate we'd force-forward every trigger forever and lose
   the ability to hide them. */
static int xmbctrl_triggered = 0;

/* Prologue-patch trampoline buffer. We attempt to patch the real
   AddVshItem's first two instructions to `j AddVshItemFilter; nop`. If it
   takes effect, every call -- including the xmbctrl wrapper forwarding the
   trigger item to the real function -- routes through our filter so the
   first trigger can ALSO be hidden. If it doesn't take effect (we observed
   this on v1.3fix2-derived code), the only consequence is that one
   trigger item still shows; the rest of the code still works. */
static u32 add_vsh_trampoline[4] __attribute__((section(".data"), aligned(4))) = { 0, 0, 0, 0 };
int skip(SceVshItem *item, int location);  /* forward decl, defined further down */
static int is_ark_custom_item(const char *text);
static int prepare_topitem_for_item(SceVshItem *item, int incoming_topitem,
	int *out_topitem, const char *source);
static int (*TopcatSelectShiftedFunc)(void *ctx, int adjusted_topitem,
	int original_topitem);
static int (*TopcatPositionFunc)(void *obj, int topitem);
static int (*TrackColumnIconKey)(void *atlas, int topitem, const char *icon_key);
static int (*NetworkDispatchFunc)(void *ctx, int a1, int a2, int a3);
static int (*IconGetTex)(void *buf, void *atlas, void *entry);
static int (*EnsureIconEntryFunc)(void *ctx, void *entry);
static int (*FinalizeIconEntryFunc)(void *ctx, void *entry, int topitem, int slot);
/* vshmain disc-preview "is asset N still needed?" check (FUN_00026334): returns
   *(ctx->e70 + slot[N]) != 0 (0 = load it). For ICON0 (asset 2) that slot comes
   up stale-nonzero in the compacted layout, so the refresh skips the real load
   and the static preview stays blank. */
static int (*DiscAssetNeeded)(void *ctx, int asset);
/* vshmain disc-preview asset clearer (FUN_000290b4): clears the per-asset
   state/pointers under ctx->e70 using the same native teardown path the stock
   preview code takes when rebuilding an asset. */
static int (*ClearDiscAsset)(void *ctx, int asset);
/* vshmain's media-item remover (FUN_00023468): removes every item of one
   relocate-group from one column. Every media-clear/eject path funnels through
   it with HARDCODED NATIVE columns (UMD group 2 from cols 3-6, MS group 3 from
   cols 2-5, ...). Under category compaction the items live at shifted columns,
   so those removals miss them and they linger/duplicate. We wrap it to also
   remove from the shifted column. */
static int (*RemoveMediaByRelocate)(void *ctx, int topitem, int group);
/* paf list-view primitives reused from vshmain's UMD-insert cursor jump
   (FUN_00022bd4). All are runtime-resolved import stubs; the native handler
   only ever jumps to msgshare_umd items, so we reuse the same primitives to
   jump the Game cursor to Memory Stick when it (re)appears post-boot --
   resume from sleep re-adds it, physical reinsert too. The column's list
   object is *(*(obj+0x360) + col*4).
   ListSetRowFunc (0x3F378): snap the list to a row (native calls row,row).
   list_scroll_fwd/back (0x3F230/0x3F798): one animated step; scroll speed
   200.0f passed out-of-band in $f12. list_focus (0x3F640): settle/refresh
   the focused entry, speed 0.0f in $f12. ListFocusCheckFunc (0x3FB90):
   native gate before that focus refresh. */
static int (*ListSetRowFunc)(void *list, int row, int row2);
static int (*ListFocusCheckFunc)(void);
/* vshmain's native "navigate top menu to (column, row)" (FUN_0002240C):
   packs the target into ctx+0xF8 and queues the animated transition via a
   paf deferred callback (event 0x70) -- asynchronous, executed on the UI
   thread. This is the same call the disc-insert flow uses to focus the
   disc's column (log-verified: nav a1=4 a2=0 a3=3 t0=5 at boot). */
static void (*NavigateTopMenuFunc)(void *ctx, int topitem, int row);
/* FUN_0002128C: row of the reloc-group block in a column's model (the disc
   row when called with group 2). Used to recompute the disc-focus row after
   column adjustment. */
static int (*FindMediaRowFunc)(void *ctx, int topitem, int group);
/* FindMediaRowFunc media groups (low byte of an item's relocate field): 2 =
   disc/UMD, 7 = Memory Stick game root (msgshare_ms), 8 = System Storage
   (ef0, "msg_em", PSP Go only). */
#define MS_MEDIA_GROUP 7

/* START_AT cold-boot hold: how many boot-slide bounces to catch before handing
   control back. The slide clamps focus to the rightmost visible column once;
   we release right after correcting it so the user's own navigation is never
   fought. */
#define START_AT_HOLD_BOUNCES 1
static u32 list_scroll_fwd_addr;
static u32 list_scroll_back_addr;
static u32 list_focus_addr;
/* paf's PROPER row snap (paf.prx FUN_0010DD1C, export nid 0xAE2B626E, not
   imported by vshmain -- resolved straight off the loaded paf module):
   clamps the row, sets position AND runs the list relayout + refresh. This
   is what the bare 0x3F378 snap was missing -- snapping with it does not
   leave the recycled cells above the viewport (ARK's injected Game items)
   stale. */
static u32 paf_list_setrow_addr = 0;
/* scePaf_Module's text_addr, captured in OnModuleStart (see PatchVshMain). */
static volatile u32 paf_text_addr = 0;
static void maybe_jump_game_cursor_to_ms(SceVshItem *item, int topitem, int row);
static void start_boot_focus_thread_now(const char *source);
static int hide_top_category(int index);
static int UmdGameSelectShiftPatched(void *ctx, int topitem);
static volatile u32 vsh_text_addr = 0;
static volatile u32 vsh_seg1_addr = 0;
static volatile u32 vsh_seg1_size = 0;
static volatile u32 icon_layout_atlas = 0;
static volatile int icon_layout_main_mod = -1;
static volatile int icon_layout_shadow_mod = -1;
static volatile int icon_layout_glow_mod = -1;
static volatile u32 icon_layout_prev2_off;
static volatile u32 icon_layout_prev1_off;


/* Used by AddVshItemFilter below (START_AT_MEMORY_STICK), but the rest of the
   feature's state is defined further down. */
static int count_hidden_top_categories_before(int topitem);  /* defined below */
static int adjust_topitem_for_hidden_categories(int topitem);  /* defined below */
static volatile int boot_hide_for_ms = 0;
static SceVshItem captured_ark[5];
static volatile int captured_ark_count = 0;

/* Lazily notice a CEF that hijacked the AddVshItem prologue AFTER us.
   Epinephrine's EPI-XmbControl does exactly that, and we used to spot it by
   module name -- but kuKernelFindModuleByName does not exist on Adrenaline <=7,
   and importing it made the PRX unloadable there. Nothing is lost: by the time
   the first item is added, EPI's hook is installed and simply readable. We
   wrote `j AddVshItemFilter` into that slot ourselves, so a J pointing anywhere
   ELSE means another patcher took ownership after us. Categories Lite is the
   deliberate exception: its loaded text range is recorded and remains an ARK
   chain partner rather than triggering the Adrenaline behavior.

   A hook that was already present BEFORE our PatchVshMain is not evidence of
   Adrenaline. Categories Lite is required to run first and prologue-hooks this
   same function; we preserve that hook in add_vsh_trampoline and then install
   our own entry hook over it. Misclassifying that normal chain as Adrenaline
   disables START_AT's boot-hide on ARK, which is why START_AT_MEMORY_STICK only
   failed there while Categories Lite was enabled. */
int AddVshItemFilter(void *a0, int topitem, SceVshItem *item);

static u32 addvsh_jump_target(u32 site, u32 instruction)
{
	return ((site + 4) & 0xF0000000) |
	       ((instruction & 0x03FFFFFF) << 2);
}

static int addvsh_target_is_categories_lite(u32 target)
{
	u32 base = categories_lite_text_addr;
	u32 size = categories_lite_text_size;

	return base && size && target >= base && target - base < size;
}

/* Categories Lite preserves the two instructions it replaced in a four-word
   trampoline whose third word jumps back to AddVshItem+8. Find that trampoline
   by its runtime return target rather than by a CL-version-specific offset.
   This shows whether CL covered a stock entry or another CFW hook before XMBIH
   saw the function. */
static int find_categories_lite_addvsh_stub(u32 real_addvsh, u32 *stub_out,
	u32 *saved0_out, u32 *saved1_out)
{
	u32 base = categories_lite_text_addr;
	u32 size = categories_lite_text_size;
	u32 expected = 0x08000000 | (((real_addvsh + 8) & 0x0FFFFFFC) >> 2);
	u32 found = 0;
	int matches = 0;

	if (!base || size < 16)
		return 0;

	for (u32 off = 0; off + 16 <= size; off += 4) {
		u32 addr = base + off;
		if (_lw(addr + 8) == expected && _lw(addr + 12) == 0) {
			found = addr;
			matches++;
		}
	}

	if (matches == 1) {
		*stub_out = found;
		*saved0_out = _lw(found);
		*saved1_out = _lw(found + 4);
	}
	return matches;
}

/* GC Lite can finish loading before XMBIH registers its start-module watcher,
   leaving the recorded module range empty even though CL owns AddVshItem.
   Recognize its handler by the relocation-independent entry signature. Known
   layouts additionally reveal CL's saved prologue; handler recognition itself
   deliberately does NOT depend on exact offsets, so rebuilding CL cannot turn
   it into an Adrenaline/CEF owner and select the wrong UMD routing path. */
static int inspect_categories_lite_hook(u32 real_addvsh, u32 target,
	u32 *stub_out, u32 *saved0_out, u32 *saved1_out, int *matches_out)
{
	/* Both known CL builds place the saved-prologue stub at this stable delta
	   from AddVshItemPatched (46d0->8084 and 4700->80b4). Deriving the stub by
	   that delta avoids inventing an ambiguous module base: either old offset
	   pair validates the same runtime stub, so the previous fallback could log
	   a base shifted by 0x30 even though the chain itself was correct. */
	u32 return_jump;
	int matches;

	*stub_out = 0;
	*saved0_out = 0;
	*saved1_out = 0;
	*matches_out = 0;

	if (addvsh_target_is_categories_lite(target)) {
		matches = find_categories_lite_addvsh_stub(real_addvsh,
			stub_out, saved0_out, saved1_out);
		*matches_out = matches;
		return 1;
	}

	/* The first two handler words are relocated at load time; the frame setup
	   and saved-register sequence below match the bundled PRX exactly. */
	if (_lw(target + 8) != 0x27BDFFD8 ||
	    _lw(target + 12) != 0xAFB30010 ||
	    _lw(target + 16) != 0xAFB2000C ||
	    _lw(target + 20) != 0xAFB00004) {
		/* FALLBACK -- do not fail closed on an exact-opcode match.

		   That signature is Categories Lite's COMPILED prologue: its stack
		   frame size and saved-register offsets. Any CL rebuild that changes
		   AddVshItemPatched's frame invalidates it. Hardware, PRO 2026-08-30:
		   a CL rebuild moved the frame from -40 to -80 (27bdffb0/afb30038/
		   afb20034/afb0002c), detection failed, and XMBIH fell through to a
		   path it had never run -- first mistaking PRO for Adrenaline, then
		   crashing the XMB once that was gated off.

		   On a POSITIVELY identified native CFW, Adrenaline is impossible, so a
		   hooked prologue whose owner opens like an ordinary compiled C
		   function (`addiu sp,sp,-N`) is Categories Lite. This reads nothing we
		   have not already read, and it survives CL rebuilds. Off native CFW the
		   strict signature still governs, so Adrenaline/Epinephrine detection is
		   unchanged. */
		u32 w = _lw(target + 8);

		if ((g_pro_cfw || g_ark_cfw) &&
		    (w & 0xFFFF0000) == 0x27BD0000 && (w & 0x8000)) {
			xlog("CL detected by frame-shape fallback: target=%x w=%x "
				"(exact signature stale -- update it)", target, w);
			/* Stub search still runs below; it just may not resolve. */
		} else {
			return 0;
		}
	}

	return_jump = 0x08000000 |
		(((real_addvsh + 8) & 0x0FFFFFFC) >> 2);
	{
		/* Find CL's saved-prologue trampoline by its STRUCTURE, not by a fixed
		   delta from the handler. The trampoline always ends `j real+8; nop` --
		   that is how the hook returns -- so scanning forward from the handler
		   for that pair locates it whatever CL's layout is.

		   CL_ADDVSH_STUB_DELTA is tried first as a fast path, but it must not be
		   the only route: it is a build-specific offset (0x39B4 for the bundled
		   PRX) and today's CL is 0x3A28, so the fixed probe missed and left
		   matches=0. That is worse than not detecting CL at all -- XMBIH then
		   believes it understands a chain it has not resolved and patches the
		   prologue blind, which crashed the XMB during the boot item walk on PRO
		   (2026-08-30). The scan stays inside CL's own module: the stub sits a
		   few KB past the handler, well within .text. */
		u32 candidate_stub = target + CL_ADDVSH_STUB_DELTA;
		u32 off;

		if (_lw(candidate_stub + 8) == return_jump &&
		    _lw(candidate_stub + 12) == 0) {
			*stub_out = candidate_stub;
			*saved0_out = _lw(candidate_stub);
			*saved1_out = _lw(candidate_stub + 4);
			*matches_out = 1;
		} else {
			for (off = 0; off <= 0x8000; off += 4) {
				u32 cand = target + off;
				if (_lw(cand + 8) == return_jump &&
				    _lw(cand + 12) == 0) {
					*stub_out = cand;
					*saved0_out = _lw(cand);
					*saved1_out = _lw(cand + 4);
					*matches_out = 1;
					xlog("CL stub found by scan at +%x "
						"(fixed delta %x stale)",
						off, (u32)CL_ADDVSH_STUB_DELTA);
					break;
				}
			}
		}
	}

	/* The signature is sufficient to classify the top-level owner as CL even
	   when a future rebuild moves the optional saved-prologue trampoline. */
	return 1;
}

static void refresh_adrenaline_detection(void)
{
	u32 w0, target;

	if (g_adrenaline || !vsh_text_addr)
		return;
	w0 = _lw(vsh_text_addr + patch[0]);
	if ((w0 >> 26) != 0x02)          /* not a J: nobody else owns the prologue */
		return;
	target = addvsh_jump_target(vsh_text_addr + patch[0], w0);
	if (target == (u32)AddVshItemFilter || addvsh_target_is_categories_lite(target))
		return;
	g_adrenaline = 1;
}

int AddVshItemFilter(void *a0, int topitem, SceVshItem *item)
{
	int adjusted_topitem = topitem;
	/* CL may rewrite this same item in place (msgshare_ms -> gc4/gcv_*), so
	   remember its original identity before forwarding through the chain. */
	int was_memory_stick = item &&
		(!strcmp(item->text, "msgshare_ms") ||
		 (categories_lite_hook_active && !strcmp(item->text, "gc4")));

	refresh_adrenaline_detection();
	/* Was this item forwarded by a callsite wrapper (already shifted+hidden)?
	   Read and clear before anything else so it never leaks to the next add. */
	int from_wrapper = g_from_wrapper;
	g_from_wrapper = 0;

	/* Adrenaline: the patch[1] wrapper (AddVshItemPatched) that normally captures
	   the START_AT re-add context is bypassed here, so capture it in the filter.
	   Without this, game_ctx_captured stays 0, the worker thread's re-add is
	   skipped, and the boot-hidden Game items (Game Sharing / Saved Data / UMD)
	   never come back. Use the NATIVE topitem -- the re-add re-enters this filter,
	   which applies the hidden-category shift. */
	if (g_adrenaline && boot_hide_for_ms && !game_ctx_captured && item &&
	    (!strcmp(item->text, "msgtop_game_gamedl") ||
	     !strcmp(item->text, "msgtop_game_savedata") ||
	     !strcmp(item->text, "msgshare_umd"))) {
		game_a0 = a0;
		game_topitem = topitem;
		game_ctx_captured = 1;
	}


	/* Adrenaline: EPI-XmbControl funnels every AddVshItem through this prologue,
	   bypassing the callsite wrappers that normally shift a normal item's column
	   for hidden categories. Items therefore arrive with NATIVE topitems and
	   would land in the wrong (uncompacted) column -- Game(5)->PSN slot, Network
	   (6)/PSN(7) off the end. Apply the hidden-category shift here. ARK items are
	   handled by the is_ark block below; MS re-add items keep their own path. */
	if (!from_wrapper && g_adrenaline && top_category_hidden_count > 0 && item &&
	    !is_ark_custom_item(item->text)) {
		/* Drop every item belonging to a fully-hidden ("2") category. Their
		   per-category wrapper (which would skip() them with the right location)
		   is bypassed on Adrenaline, and this filter's skip(item,0) can't match
		   the location-specific Memory-Stick/System-Storage rules -- so without
		   this, a hidden category's MS/SysStorage items leak into the adjacent
		   compacted column (e.g. Music's Memory Stick showing under Video). */
		if (hide_top_category(topitem)) {
			return 0;
		}
		adjusted_topitem = adjust_topitem_for_hidden_categories(topitem);
	}

#ifdef XMBIH_LOG
	/* First items only: the topitem each one is FORWARDED with is the column
	   index the XMB (and therefore Categories Lite's get_item_location) will
	   see. Compare the Game items' adj= value against CL's xmbih_game_topitem. */
	{
		static int nlog;
		if (nlog < 48 && item) {
			nlog++;
			xlog("add[%d]: t=%d adj=%d adr=%d fw=%d %s", nlog, topitem,
				adjusted_topitem, g_adrenaline, from_wrapper, item->text);
		}
	}
#endif

	/* NO YIELD HERE. There used to be a sceKernelDelayThread(15000) on this
	   line -- a per-add "race mitigation" so our re-add/scroll could not run
	   ahead of vshmain's list rebuild during Settings/USB transitions.

	   It caused an intermittent XMB crash on PRO: 15ms of sleep on EVERY item
	   add, inside vshmain's own build walk, hands the CPU to other threads at a
	   point vshmain does not expect. The failure was localised here by pairing
	   each add[N] log with an exit[N] log -- the crash boots showed add[N] with
	   no exit[N], i.e. the fault was inside this filter, on the Game-column
	   Memory Stick add, while the trampoline was chained into Categories Lite
	   and the real AddVshItem (which does disc I/O). Removing the sleep survived
	   a dozen-plus fake-region changes and VSH resets with a UMD inserted, where
	   the same test crashed within ~4 cycles before (hardware, PRO 2026-08-30).

	   If the Settings/USB re-add race this was protecting against ever returns,
	   the fix must NOT be a sleep inside vshmain's item walk -- gate the re-add
	   on observable list state instead. */

	if (!strcmp(item->text, "msgshare_umd")) {
		xlog("UMD filter enter a0=%x native=%d adj=%d wrapper=%d adr=%d boot_hide=%d",
			(u32)a0, topitem, adjusted_topitem, from_wrapper, g_adrenaline,
			boot_hide_for_ms);
	}

	/* Items reaching us here either came from xmbctrl forwarding (the
	   trigger item, or its CFW item insertions) or any other caller of
	   the real AddVshItem. Apply the user's hide rules and forward via
	   the trampoline if allowed. Location 0 is the default; the
	   trigger items and CFW item names don't depend on location, so
	   that's fine.
	   Do NOT compact ordinary items here: on ARK this filter sits behind
	   our higher-level wrapper, so normal items reaching this point have
	   already had their topitem adjusted once. Re-adjusting them shifts
	   Game->Video, Video->Music, etc. Only the ARK-injected CFW items need
	   remapping at this layer because they bypass the wrapper. */
	if (is_ark_custom_item(item->text)) {
		if (!prepare_topitem_for_item(item, topitem, &adjusted_topitem, "filter"))
			return 0;

		/* START_AT_MEMORY_STICK: when an ARK CFW item is being rerouted into
		   Game (whether because Extras is hidden or MOVE_ARK_EXTRAS is on),
		   its adjusted_topitem equals Game's displayed index and it would steal
		   the boot cursor. In that case hide + capture it; the worker thread
		   re-adds it at the TOP of Game (before Game Sharing) after the cursor
		   settles on MS. When the item stays in Extras, adjusted_topitem !=
		   Game, so we leave it alone. */
		if (boot_hide_for_ms &&
		    adjusted_topitem == adjust_topitem_for_hidden_categories(5)) {
			int k, dup = 0;
			for (k = 0; k < captured_ark_count; k++)
				if (!strcmp(captured_ark[k].text, item->text)) { dup = 1; break; }
			if (!dup && captured_ark_count < 5) {
				memcpy(&captured_ark[captured_ark_count], item, sizeof(SceVshItem));
				captured_ark_count++;
			}
			return 0;
		}
	}

	/* Location for the hide check. On Adrenaline the media items arrive here
	   directly (EPI routes them, from_wrapper==0) carrying their NATIVE topitem,
	   and EPI's injected System-Storage item ("msg_em") arrives the same way --
	   so derive the per-category location (Photo=1..Game=4) from the topitem.
	   Without this, msgshare_ms / msg_em are skip-checked at location 0, where
	   the MEMORY_STICK/SYSTEM_STORAGE rules can't match: MEMORY_STICK never hid
	   the Memory Stick item and SYSTEM_STORAGE never hid System Storage. On ARK
	   these items are hidden at the callsite wrapper (or forwarded with
	   from_wrapper==1), so location 0 stays correct there. */
	int skip_loc = 0;
	if (g_adrenaline && !from_wrapper && topitem >= 2 && topitem <= 5 && item &&
	    (!strcmp(item->text, "msgshare_ms") || !strcmp(item->text, "msg_em")))
		skip_loc = topitem - 1;
	if(skip(item, skip_loc)) {
		int (*trampoline)(void *, int, SceVshItem *) =
			(int(*)(void *, int, SceVshItem *))add_vsh_trampoline;
		/* The real AddVshItem (0x22648 on 6.60) returns the row the item
		   landed on -- the native UMD-insert jump consumes it the same way.
		   Every add funnels through this filter, so this is the one spot
		   that reliably sees Memory Stick (re)appear in the Game column. */
			int row = trampoline(a0, adjusted_topitem, item);
			if (cl_focus_only_start_at && was_memory_stick && row >= 0 &&
			    adjusted_topitem == adjust_topitem_for_hidden_categories(5)) {
				cl_ms_target_row = row;
				cl_boot_ms_row_registered = 1;
				xlog("FOCUS CL Memory Stick captured col=%d row=%d",
					adjusted_topitem, row);
				if (cl_boot_umd_select_suppressed &&
				    cl_defer_boot_focus_for_umd)
					start_boot_focus_thread_now("cl-ms-row");
			}
			if (!strcmp(item->text, "msgshare_umd"))
			xlog("UMD filter real AddVshItem returned row=%d", row);
		maybe_jump_game_cursor_to_ms(item, adjusted_topitem, row);
#ifdef XMBIH_LOG
			/* Pairs with add[N]. If the log shows add[N] with no exit[N],
			   the fault is INSIDE this filter; if exit[N] is present and the
			   log stops after it, we returned cleanly and vshmain (or another
			   thread) faulted. Nothing distinguished those two until now. */
			{
				static int xn;
				if (xn < 48) {
					xn++;
					xlog("exit[%d]: col=%d row=%d %s", xn,
						adjusted_topitem, row,
						item ? item->text : "(null)");
				}
			}
#endif
		if (!strcmp(item->text, "msgshare_umd"))
			xlog("UMD filter exit row=%d", row);
		return row;
	}
	return 0;
}
u32 topcat_count_patch;

/* START_AT_MEMORY_STICK=1 in xmbih.ini: hide the fixed Game items that precede
   Memory Stick (Game Sharing, Saved Data Utility, and the UMD disc when
   present) during the boot pass so the XMB cursor lands on Memory Stick.
   A worker thread keeps copies of the hidden items and the add-context
   (container + Game topitem) that vshmain used; once the XMB has finished
   loading and placed the cursor, it re-adds the copies by calling AddVshItem
   directly -- incrementally, the way a real disc/card insert adds an item --
   so the Game row isn't re-scanned/rebuilt and there's no blink.

   "XMB finished loading" is detected by watching the scene object's current
   top-category field (obj+0x338): it reaches the Game column's index
   (start_ms_game_index, computed below) once the XMB settles, just after the
   cursor is placed. We poll for that instead of guessing a delay, so the
   re-add lands at the right moment regardless of boot speed. */
static int start_at_ms_flag = 0;
/* The Game column's displayed top-category index, i.e. the value obj+0x338
   reaches when Game is focused (= our "XMB ready" signal). Game's native
   index is 5, but hiding any category BEFORE Game (Photo/Music/Video/etc.)
   shifts it left, so this is computed at module_start as 5 minus the hidden
   pre-Game categories -- the same shift categories_lite applies. */
static int start_ms_game_index = 5;
static volatile int ms_thread_started = 0;
/* Bounded retry count for the lazy skip()-context spawn of start_at_ms_thread
   (see its call site): creation is only latched as done once it SUCCEEDS. */
static volatile int ms_thread_attempts = 0;
/* Scene context, captured in the count hook so the worker thread can reach
   the scene object (`*(ctx+0xA6C)`) and poll its "XMB ready" field. */
static volatile u32 scene_ctx = 0;
/* Heap-free copies of the fixed Game items we hide at boot -- Game Sharing,
   Saved Data Utility, and the UMD disc when present (shallow memcpy; their
   context/subtitle pointers reference vshmain's persistent data, same as
   ARK-5's item injection). Re-added directly by the worker thread, via
   AddVshItem, once the XMB is ready. */
static SceVshItem captured_gamedl;
static SceVshItem captured_savedata;
static SceVshItem captured_savedata_ef;    /* PSP Go: System Storage (ef0) Saved Data Utility */
static SceVshItem captured_umd;            /* inserted UMD disc (msgshare_umd) */
static volatile int gamedl_captured = 0;
static volatile int savedata_captured = 0;
static volatile int savedata_ef_captured = 0;
static volatile int umd_captured = 0;
/* captured_ark[] / captured_ark_count moved up (used by AddVshItemFilter). When
   ARK CFW items are rerouted into Game, they land ahead of Memory Stick and
   would otherwise steal the boot cursor, so START_AT hides + captures them too
   and re-adds them at the top of Game once the cursor is placed. */
/* Add-context captured during the boot walk: the container (a0) and Game
   topitem that vshmain passed when adding the fixed items. Reused to re-add
   the captured copies directly (incremental, like a real disc/card insert),
   so we avoid the "media changed" re-scan that causes a visible blink.
   Relies on this container outliving the boot walk -- it does: it's the
   long-lived Game-column list vshmain also adds to on a real disc insert. */
static volatile void *game_a0 = 0;
static volatile int game_topitem = 0;
static volatile int game_ctx_captured = 0;
static volatile void *boot_umd_a0 = 0;
static volatile int boot_umd_topitem = 0;
static volatile int boot_umd_defer_active = 0;
static volatile int boot_umd_defer_captured = 0;
static volatile int boot_umd_defer_thread_started = 0;
static int top_category_hidden_count;
static u32 top_category_runtime_obj;
static SceUID power_callback_uid = -1;
static SceUID power_callback_thread_uid = -1;
static SceUID media_watch_thread_uid = -1;
static SceUID umd_callback_uid = -1;
static SceUID ms_callback_uid = -1;
static volatile int suppress_next_game_ms_add = 0;
static volatile int suppress_next_leading_ms_add = 0;
static volatile int seen_leading_video_umd = 0;
static volatile int suppress_next_game_umd_adds = 0;
static volatile int seen_game_umd_items = 0;
static volatile u32 suppress_umd_adds_until = 0;
static volatile int last_ms_inserted_state = -2;
static volatile int last_usb_state = -1;
/* Wake park (START_AT_MEMORY_STICK): the Memory Stick row cannot be found
   by walking vshmain's item lists -- with Categories Lite the visible MS
   entry is CL's own item ("gcN"/Uncategorized), and the media plugins add
   their cells straight into the paf widget without a vshmain-side node,
   so no vshmain structure maps display rows completely. Instead use the
   invariant the boot park gives us for free: once the boot replay has
   settled, the cursor IS on Memory Stick, so its display row can simply
   be sampled (ms_boot_row). The post-resume worker scrolls back to that
   row after the wake re-adds settle -- the column converges to the same
   boot layout, so the row is the same. */
static volatile int ms_boot_row = -1;
static volatile int wake_park_thread_running = 0;
/* While nonzero, the disc-focus navigate is redirected to Game>Memory Stick
   during the active boot/wake owner window. The nominal deadlines are longer,
   but each owner clears the window when it exits and a d-pad press clears it
   immediately, so no unmonitored late redirect remains armed. */
static volatile u32 ms_park_redirect_until = 0;
/* Latched once the user deliberately navigates to another column during the
   disc-focus redirect window: after that, later disc re-registrations must NOT
   yank the cursor back to Game (reset when the window is re-armed at boot/wake). */
static volatile int user_left_game_during_redirect = 0;

/* Central gate for every XMBIH-owned cursor move. Peek (never consume) the
   controller, latch on the PRESS itself, and keep the latch permanent for this
   focus session. Waiting to see cursor movement was wrong: a pending snap could
   win the race before the next movement sample and yank the cursor back. */
#define DPAD_MASK (PSP_CTRL_UP | PSP_CTRL_DOWN | PSP_CTRL_LEFT | PSP_CTRL_RIGHT)

static void latch_dpad_cancel(const char *where, u32 buttons)
{
	snap_cancelled_by_dpad = 1;
	start_at_boot_cancelled = 1;
	boot_user_nav = 1;
	cl_focus_only_pending = 0;
	user_left_game_during_redirect = 1;
	ms_park_redirect_until = 0;
	disarm_pro_sync_umd_start_at("dpad");
	xlog("FOCUS dpad CANCEL all pending snaps at %s buttons=%x", where,
		buttons);
}

static int cancel_pending_snaps_on_dpad(const char *where)
{
	SceCtrlData pad;

	if (snap_cancelled_by_dpad)
		return 1;
	if (sceCtrlPeekBufferPositive(&pad, 1) <= 0 ||
	    !(pad.Buttons & DPAD_MASK))
		return 0;

	latch_dpad_cancel(where, pad.Buttons);
	return 1;
}

static void reset_snap_dpad_cancel_for_wake(void)
{
	snap_cancelled_by_dpad = 0;
	start_at_boot_cancelled = 0;
	boot_user_nav = 0;
	user_left_game_during_redirect = 0;
}

static int wake_park_thread(SceSize args, void *argp);
/* Boot category focus: with categories hidden left of Game, the stock boot
   slide targets native Game=5 resolved against the compacted layout and
   lands clamped on the rightmost visible category; when a disc is present
   the disc-focus (FUN_0002240C) also fires and the two RACE -- boot ends on
   whichever ran last (both observed on hardware). This thread re-asserts
   Game via the same native navigate call after the race settles. Runs
   whenever categories are compacted, regardless of START_AT_MEMORY_STICK
   (stock boots into Game; this just restores that). */
static volatile int boot_focus_thread_started = 0;
static volatile int boot_focus_thread_running = 0;

/* Boot d-pad watch. cancel_pending_snaps_on_dpad only sees a direction that is
   HELD at the moment some snap worker happens to sample the pad, and no worker
   samples anything until it starts. With a UMD inserted (and Categories Lite)
   the boot worker isn't started until the disc's media build settles, which
   can be many seconds in: the user can walk to Settings and open a submenu in
   that time, every press unseen, and the late snap then yanks the XMB to
   Game>Memory Stick behind the open submenu -- leaving it drawn, dead, over a
   live XMB (hardware, 2026-12-13).

   The menu thread polls this every ~20ms from module_start, so a press latches
   the cancel the moment it happens, worker or no worker. It watches only boot:
   the window closes once the boot focus worker has run and finished, or after
   BOOT_DPAD_WATCH_US, so post-boot features (disc/MS re-insert parking) keep
   their own press handling.

   The window also keeps the boot UMD select suppressed after a cancel (see
   boot_umd_select_suppressed): a cancel disarms the boot owner, and
   that used to re-enable the native UMD select mid-boot -- the crash the
   suppression exists for. */
#define BOOT_DPAD_WATCH_US 60000000
static volatile int boot_dpad_watch = 0;
static u32 boot_dpad_watch_from;

void xmbih_boot_dpad_watch(void)
{
	SceCtrlData pad;

	if (!boot_dpad_watch)
		return;
	if ((boot_focus_thread_started && !boot_focus_thread_running) ||
	    sceKernelGetSystemTimeLow() - boot_dpad_watch_from > BOOT_DPAD_WATCH_US) {
		boot_dpad_watch = 0;
		return;
	}
	if (snap_cancelled_by_dpad)
		return;
	if (sceCtrlPeekBufferPositive(&pad, 1) > 0 && (pad.Buttons & DPAD_MASK))
		latch_dpad_cancel("boot-dpad-watch", pad.Buttons);
}

/* Set while refresh_current_game_top_after_replay makes its own deliberate
   select call, which boot_umd_select_suppressed must let through. */
static volatile int refresh_select_running = 0;

/* Boot-time suppression of the native UMD select, on top of the CL boot
   owner's own (UmdGameSelectShiftPatched). The select returning 1 while the
   boot rows are still settling and then spinning through the position
   callsites is the crash; START_AT never wants the disc focused at boot
   anyway. Returns why it is suppressed, or 0 to let it through.

   1. Non-ARK, after a d-pad cancel: the cancel clears cl_focus_only_pending,
      which used to let the very next select through mid-boot -- every time
      once the boot watch latched any press. Kept suppressed for the rest of
      the boot window.
   2. ARK, while START_AT's boot workers run (boot_settling: the re-add worker;
      boot_focus_thread_running: the focus worker). A disc present at boot is
      withheld by boot-hide and comes back through the refresh select, which
      returns 0. A disc that registers just AFTER boot-hide lifts doesn't: it
      lands in Game while the withheld rows are being re-added around Memory
      Stick, its native select returns 1, and the XMB crashes (ARK-4, no
      Categories Lite, hardware 2026-12-18: the one crashing boot out of five
      was the one whose select returned 1). A disc inserted after the workers
      finish selects natively, as before. */
static const char *boot_umd_select_suppressed(void)
{
	if (cl_focus_only_start_at && snap_cancelled_by_dpad && boot_dpad_watch)
		return "boot cancelled by dpad";
	if (g_ark_cfw && start_at_ms_flag && !refresh_select_running &&
	    (boot_settling || boot_focus_thread_running))
		return "START_AT boot rows still settling";
	return 0;
}
static int boot_focus_thread(SceSize args, void *argp);

static int path_is_dir(const char *path);
static int current_umd_is_video(void);
static int preferred_umd_location(const char *text);

static int media_duplicate_risk_active(void)
{
	if (!scene_ctx)
		return 0;

	return hide_top_category(1) ||
	       hide_top_category(2) ||
	       hide_top_category(3) ||
	       hide_top_category(4);
}

static void arm_media_readd_suppression(volatile u32 *until, u32 duration_us)
{
	if (!media_duplicate_risk_active())
		return;

	*until = sceKernelGetSystemTimeLow() + duration_us;
}

static void arm_game_ms_readd_suppression(void)
{
	if (!media_duplicate_risk_active() || !scene_ctx)
		return;

	suppress_next_game_ms_add = 1;
}

static int first_visible_media_location_after_settings(void)
{
	if (!hide_top_category(1))
		return 0;
	if (!hide_top_category(2))
		return 1;
	if (!hide_top_category(3))
		return 2;
	if (!hide_top_category(4))
		return 3;

	return 4;
}

/* Display index (adjusted topitem) of the first visible top category to the
   right of Settings, DISREGARDING Extras. The compaction only ever desyncs
   vshmain's native UMD dedup for this leftmost media column, so it is the only
   column whose UMD adds we suppress. Photo(2)/Music(3)/Video(4) are checked in
   order; if all are hidden the first media column is Game(5). Extras(1) is
   skipped because a UMD never lands there. */
static int first_visible_media_topitem(void)
{
	int native = 5;                          /* Game, if Photo/Music/Video hidden */

	if (!hide_top_category(2))
		native = 2;                      /* Photo */
	else if (!hide_top_category(3))
		native = 3;                      /* Music */
	else if (!hide_top_category(4))
		native = 4;                      /* Video */

	return adjust_topitem_for_hidden_categories(native);
}

static int leading_ms_duplicate_risk_active(void)
{
	int location;

	if (!scene_ctx || !hide_top_category(1))
		return 0;

	location = first_visible_media_location_after_settings();
	return location >= 1 && location <= 3;
}

static void arm_leading_ms_readd_suppression(void)
{
	int location;

	if (!leading_ms_duplicate_risk_active())
		return;

	location = first_visible_media_location_after_settings();
	suppress_next_leading_ms_add = location;
}

static int leading_umd_duplicate_risk_active(void)
{
	return hide_top_category(1) &&
	       first_visible_media_location_after_settings() == 3;
}

static int should_suppress_umd_select_route(int topitem)
{
	int preferred = preferred_umd_location("msgshare_umd");

	if (preferred == 3)
		return leading_umd_duplicate_risk_active() && topitem == 5;

	if (preferred == 4)
		return hide_top_category(4) && topitem == 4;

	return 0;
}

static void reset_leading_umd_seen(void)
{
	if (!seen_leading_video_umd)
		return;

	seen_leading_video_umd = 0;
}

static int game_umd_item_mask(const char *text, int location)
{
	int base = 0;

	if (!strcmp(text, "msgshare_umd"))
		base = 1;
	else if (!strcmp(text, "msg_system_update") ||
		 !strcmp(text, "msgtop_sysconf_update"))
		base = 4;

	if (!base)
		return 0;

	return location == 3 ? base : (base << 1);
}

static int preferred_umd_location(const char *text)
{
	if (strcmp(text, "msgshare_umd"))
		return 4;

	/* Route by disc type. A movie's ONLY add path is the Video/Movie one --
	   vshmain issues no Game add for a movie -- so even when the Video column
	   is hidden the movie must stay on the Video path (preferred 3). When Video
	   is hidden, adjust(4) (Video) and adjust(5) (Game) resolve to the same
	   compacted index, so allowing that video-add lands the movie in Game (it
	   "collapses" in). Returning 4 here -- as a blanket "Video hidden => Game"
	   rule did -- instead suppressed the movie's only add path (loc 3 != 4) and
	   the entry vanished entirely. A game disc uses the Game path (4). */
	switch (current_umd_is_video()) {
	case 1:
		return 3;
	case 0:
		return 4;
	default:
		/* Disc type momentarily unavailable (drive spinning up). When Video is
		   hidden, fall back to the Game route so a single path is still chosen. */
		return hide_top_category(4) ? 4 : 0;
	}
}

static int current_umd_is_video(void)
{
	pspUmdInfo info;
	int medium, info_ret;

	medium = sceUmdCheckMedium();
	if (medium <= 0) {
		xlog("UMD classify: no medium (%d)", medium);
		return -1;
	}

	memset(&info, 0, sizeof(info));
	info.size = sizeof(info);

	info_ret = sceUmdGetDiscInfo(&info);
	if (info_ret >= 0) {
		xlog("UMD classify: info ret=%x type=%x video=%d", (u32)info_ret,
			info.type, (info.type & PSP_UMD_TYPE_VIDEO) != 0);
		return (info.type & PSP_UMD_TYPE_VIDEO) != 0;
	}

	if (path_is_dir("disc0:/UMD_VIDEO")) {
		xlog("UMD classify: info ret=%x fallback UMD_VIDEO", (u32)info_ret);
		return 1;
	}
	if (path_is_dir("disc0:/PSP_GAME")) {
		xlog("UMD classify: info ret=%x fallback PSP_GAME", (u32)info_ret);
		return 0;
	}

	xlog("UMD classify: info ret=%x no layout, default game", (u32)info_ret);
	return 0;
}

static void reset_game_umd_seen(void)
{
	if (!seen_game_umd_items)
		return;

	seen_game_umd_items = 0;
}

static void arm_game_umd_readd_suppression(int count)
{
	if (!media_duplicate_risk_active() || !scene_ctx || count <= 0)
		return;

	if (suppress_next_game_umd_adds < count)
		suppress_next_game_umd_adds = count;
}

static int maybe_suppress_media_readd(SceVshItem *item, int location, int topitem)
{
	(void)item;
	(void)location;
	(void)topitem;
	/* Media de-dupe removed for both UMD and Memory Stick: shift-aware removal
	   (RemoveMediaShiftWrap) now clears the stale entry on eject across the
	   native and compacted columns, so re-inserting re-adds it cleanly with no
	   duplicate. The old suppression only blocked the re-add from coming back. */
	return 0;
}

static void mark_boot_umd_replay_seen(int topitem)
{
	/* Only the first visible media column (right of Settings, skipping Extras)
	   is deduped, so the replay only needs to mark that column as seen -- both
	   the Video-path (bit 1) and Game-path (bit 2) bits, so any later walk add
	   landing there is suppressed. */
	if (topitem != first_visible_media_topitem())
		return;

	seen_game_umd_items |= game_umd_item_mask("msgshare_umd", 3) |
	                       game_umd_item_mask("msgshare_umd", 4);
}

/* The boot replay re-adds the captured UMD via AddVshItem directly, which
   bypasses maybe_suppress_media_readd(). If the normal boot walk already added
   the deduped first-media-column entry (its per-column seen-bit is set),
   replaying would duplicate it. */
static int boot_umd_already_present(void)
{
	return (seen_game_umd_items &
	        (game_umd_item_mask("msgshare_umd", 3) |
	         game_umd_item_mask("msgshare_umd", 4))) != 0;
}

static int should_preserve_network_topitem(int incoming_topitem, int adjusted_topitem,
	SceVshItem *item)
{
	(void)incoming_topitem;
	(void)adjusted_topitem;
	(void)item;

	/* DISABLED. Preserving the original Network topitem (6) made AddVshItem add
	   the items at a column that no longer exists once pre-Game categories are
	   compacted away: with N categories hidden, the visible layout only has
	   (8 - N) columns (valid indices 0..7-N), so the native Network index lands
	   out of range and vshmain silently drops every Network item -- Network
	   appears empty. An item must be added at its in-range, adjusted topitem to
	   render at all, so the column position cannot be used to keep the "native
	   resource path". Any icon fix has to keep the adjusted topitem and address
	   the atlas separately (e.g. remap each item's image keys, or the tail-entry
	   preserve in PatchTopCategories). */
	return 0;
}

/* The item-add wrappers must pass the compacted topitem into AddVshItem or the
   shifted Network column is dropped as out-of-range. Later in vshmain, though,
   the icon tracker at 0x2edbc still special-cases Network by its native slot 6
   to queue the column's icon keys for loading. When Network shifts left, that
   helper sees the adjusted slot (4/3/...) and skips the queueing work, leaving
   the descriptors' loaded-texture pointer at 0. Remap only that helper's
   topitem back to native Network so the existing preload path still runs. */
static int TrackColumnIconKeyPatched(void *ctx, int topitem, const char *icon_key)
{
	int native_network_topitem;
	int tracked_topitem = topitem;
	int ret;

	if (!hide_top_category(6)) {
		native_network_topitem = 6;
		if (count_hidden_top_categories_before(native_network_topitem) > 0 &&
		    topitem == adjust_topitem_for_hidden_categories(native_network_topitem)) {
			tracked_topitem = native_network_topitem;
		}
	}


	ret = TrackColumnIconKey(ctx, tracked_topitem, icon_key);

	return ret;
}

#ifdef XMBIH_LOG
/* Edge latch for xmb_interactive's e74 block, so the hot poll loop logs the
   transition rather than every sample (see its use). */
static int e74_block_logged;
/* Snapshot the two foreground/error discriminators and the cursor-moving
   workers. LME's Recovery launcher may return through a different teardown
   path than a normal failed EBOOT, so capture the raw state before deciding
   whether START_AT is allowed to touch focus. */
static void xlog_focus_state(const char *tag, u32 event)
{
	u32 ctx = scene_ctx;
	u32 obj = ctx ? *(u32 *)(ctx + 0xA6C) : 0;
	u32 fg14c, e2c, e74, e78;
	int col;

	/* SNAPSHOT EVERYTHING BEFORE THE FIRST WRITE.

	   This used to read `obj` here, emit the event line, and only then
	   dereference `obj + 0x338` for the second line. Every xlog is a separate
	   sceIoOpen/write/close to the Memory Stick -- milliseconds -- so that put
	   a multi-millisecond gap between capturing the column object and
	   dereferencing it. vshmain rebuilds that object while the UMD's items load
	   onto the XMB, which is precisely the window under investigation: the
	   pointer goes stale mid-probe and the DEREFERENCE IN THE PROBE faults.

	   That is consistent with how the hardware logs terminate -- on the event
	   line of a pair, with its obj= partner missing, meaning the crash happened
	   between the two writes rather than in the code being traced.

	   Reading it all up front closes the window: the probe now dereferences
	   nothing after it has started writing. */
	fg14c = ctx ? *(u32 *)(ctx + 0x14C) : 0;
	e2c   = ctx ? *(u32 *)(ctx + 0xE2C) : 0;
	e74   = ctx ? *(unsigned char *)(ctx + 0xE74) : 0;
	e78   = ctx ? *(u32 *)(ctx + 0xE78) : 0;
	col   = obj ? *(int *)(obj + 0x338) : -1;

	xlog("FOCUS %s event=%x ctx=%x fg14c=%x e2c=%x e74=%x e78=%x",
		tag, event, ctx, fg14c, e2c, e74, e78);
	xlog("FOCUS %s obj=%x col=%d msrow=%d wake=%d bootsettle=%d cancel=%d",
		tag, obj, col, ms_boot_row,
		wake_park_thread_running, boot_settling, start_at_boot_cancelled);
}
#else
#define xlog_focus_state(tag, event) do { } while (0)
#endif

static int power_callback(int unknown, int powerInfo, void *arg)
{
	(void)arg;
	xlog("FOCUS power callback unknown=%x info=%x arg=%x", (u32)unknown,
		(u32)powerInfo, (u32)arg);
	xlog_focus_state("power-in", (u32)powerInfo);
	sceKernelDelayThread(15000);   /* race mitigation */
	xlog_focus_state("power-post-delay", (u32)powerInfo);

	if (powerInfo & (PSP_POWER_CB_RESUMING | PSP_POWER_CB_RESUME_COMPLETE)) {
		/* The PRO synchronous helper is cold-boot-only. Wake has its own
		   identity-based park worker; retaining the boot flag lets later UMD
		   artwork callbacks misfire START_AT again. */
		disarm_pro_sync_umd_start_at("resume");
		/* Do NOT reset_game_umd_seen() on resume. A sleep/wake keeps the
		   existing UMD entry in its column (the disc never changed), but vshmain
		   re-walks the add path on resume. Clearing the seen-mask let those
		   re-adds through, duplicating the entry that survived the sleep. Leave
		   the mask set so maybe_suppress_media_readd() swallows the resume
		   re-walk -- the same way the Memory Stick path relies on
		   suppress_next_game_ms_add persisting across resume. A genuine disc
		   change still clears the mask via reset_game_umd_seen() in
		   umd_callback(). */
		arm_leading_ms_readd_suppression();
		arm_game_ms_readd_suppression();
		arm_media_readd_suppression(&suppress_umd_adds_until, 3000000);
		if (sceUmdCheckMedium() > 0)
			arm_game_umd_readd_suppression(2);
	}
	/* Don't yank the cursor to Game>Memory Stick on wake while a submenu /
	   context menu is open -- that strands the overlay (the user can't dismiss
	   it). scene_ctx+0x14C's bit 0 is vshmain's "bare XMB is the foreground"
	   flag: SET (…0001) while resting on a plain column, CLEAR (…0000) while a
	   submenu, context menu, Settings sub-page, or applet is up (hardware-diffed
	   awake AND at wake; it reverts on close -- unlike the 0xE2C counter, and it
	   covers more than the narrower 0x128 submenu flag). Skip the wake park
	   while an overlay is up; a normal wake parks as usual. NOTE: ARK CFW's own
	   custom menus (e.g. its Update menu) are NOT vshmain overlays and don't
	   clear this bit, so they're not covered here. */
	if (powerInfo & PSP_POWER_CB_RESUME_COMPLETE) {
		xlog("FOCUS wake gate start_ms=%d running=%d foreground=%d",
			start_at_ms_flag, wake_park_thread_running,
			!(scene_ctx && !(*(u32 *)((char *)scene_ctx + 0x14C) & 1)));
	}
#ifdef XMBIH_LOG
	if ((powerInfo & PSP_POWER_CB_RESUME_COMPLETE) &&
	    !(!recovery_return_guard && start_at_ms_flag && !wake_park_thread_running &&
	      !(scene_ctx && !(*(u32 *)((char *)scene_ctx + 0x14C) & 1))))
		xlog("FOCUS wake worker skipped");
#endif
	if (powerInfo & PSP_POWER_CB_RESUME_COMPLETE)
	if ((powerInfo & PSP_POWER_CB_RESUME_COMPLETE) && !recovery_return_guard &&
	    start_at_ms_flag &&
	    !wake_park_thread_running &&
	    !(scene_ctx && !(*(u32 *)((char *)scene_ctx + 0x14C) & 1))) {
		SceUID tid = xmbih_create_thread("xmbih_wakepark",
			wake_park_thread, 0x18, 0x1000);
		xlog("FOCUS wake worker create -> %x", (u32)tid);
		/* A resume is a fresh entry into the XMB. Re-arm once here; the first
		   physical direction press on wake latches cancellation again. */
		reset_snap_dpad_cancel_for_wake();
		/* Same disc-present gate as the boot window: only a disc that is
		   in the drive AT WAKE has its re-registrations redirected; a
		   disc inserted after a disc-less wake jumps natively. */
		if (sceUmdCheckMedium() > 0) {
			ms_park_redirect_until =
				sceKernelGetSystemTimeLow() + 15000000;
		}
		if (tid >= 0) {
			wake_park_thread_running = 1;
			sceKernelStartThread(tid, 0, NULL);
		}
	}

	return 0;
}

static int umd_callback(int unknown, int event, void *arg)
{
	xlog("UMD callback unknown=%x event=%x arg=%x medium=%d",
		(u32)unknown, (u32)event, (u32)arg, sceUmdCheckMedium());

	if (event & (PSP_UMD_NOT_PRESENT | PSP_UMD_CHANGED)) {
		reset_leading_umd_seen();
		reset_game_umd_seen();
		arm_media_readd_suppression(&suppress_umd_adds_until, 3000000);
		arm_game_umd_readd_suppression(2);
	}

	return 0;
}

static int ms_callback(int unknown, int event, void *arg)
{
	sceKernelDelayThread(15000);   /* race mitigation */
	(void)unknown;
	(void)arg;

	if (event == MS_CB_EVENT_EJECTED) {
		arm_leading_ms_readd_suppression();
		arm_game_ms_readd_suppression();
	}
	else if (event == MS_CB_EVENT_INSERTED) {
		arm_leading_ms_readd_suppression();
		arm_game_ms_readd_suppression();
	}

	return 0;
}

static int media_watch_thread(SceSize args, void *argp)
{
	(void)args;
	(void)argp;

	while (!g_shutting_down) {
		int inserted = MScmIsMediumInserted();
		int usb_state = sceUsbGetState();
		int usb_drop = (last_usb_state != 0x221 && usb_state == 0x221);
		int usb_rise = (last_usb_state == 0x221 && usb_state != 0x221);
		if (inserted != last_ms_inserted_state || usb_state != last_usb_state) {
		}

		if (last_ms_inserted_state >= -1 && inserted != last_ms_inserted_state) {
			if (inserted <= 0) {
				arm_leading_ms_readd_suppression();
				arm_game_ms_readd_suppression();
			}
			else {
				arm_leading_ms_readd_suppression();
				arm_game_ms_readd_suppression();
			}
		}
		else if (scene_ctx && inserted > 0 && usb_drop) {
			arm_leading_ms_readd_suppression();
			arm_game_ms_readd_suppression();
		}
		else if (scene_ctx && inserted > 0 && usb_rise) {
			arm_leading_ms_readd_suppression();
			arm_game_ms_readd_suppression();
		}

		last_ms_inserted_state = inserted;
		last_usb_state = usb_state;
		sceKernelDelayThreadCB(200000);
	}

	return 0;
}

static int power_callback_thread(SceSize args, void *argp)
{
	int slot;

	(void)args;
	(void)argp;

	power_callback_uid = sceKernelCreateCallback("xmbih_power", power_callback, NULL);
	xlog("callback create power -> %x", (u32)power_callback_uid);
	if (power_callback_uid < 0) {
		return 0;
	}

	slot = scePowerRegisterCallback(-1, power_callback_uid);
	xlog("callback register power -> %x", (u32)slot);
	if (slot < 0)
		return 0;

	umd_callback_uid = sceKernelCreateCallback("xmbih_umd", umd_callback, NULL);
	xlog("callback create UMD -> %x", (u32)umd_callback_uid);
	if (umd_callback_uid >= 0) {
		int ret = sceUmdRegisterUMDCallBack(umd_callback_uid);
		xlog("callback register UMD -> %x", (u32)ret);
		(void)ret;
	}

	ms_callback_uid = sceKernelCreateCallback("xmbih_ms", ms_callback, NULL);
	xlog("callback create MS -> %x", (u32)ms_callback_uid);
	if (ms_callback_uid >= 0) {
		int ret = MScmRegisterMSInsertEjectCallback(ms_callback_uid);
		xlog("callback register MS -> %x", (u32)ret);
		(void)ret;
	}

	while (1)
		sceKernelSleepThreadCB();

	return 0;
}

static void start_power_callbacks(void)
{
	if (power_callback_thread_uid >= 0)
		return;

	power_callback_thread_uid = xmbih_create_thread(
		"xmbih_powercb", power_callback_thread, 0x11, 0x1000);
	if (power_callback_thread_uid < 0) {
		return;
	}

	sceKernelStartThread(power_callback_thread_uid, 0, NULL);

	if (media_watch_thread_uid >= 0)
		return;

	media_watch_thread_uid = xmbih_create_thread(
		"xmbih_mediawatch", media_watch_thread, 0x10, 0x1000);
	if (media_watch_thread_uid < 0) {
		return;
	}

	sceKernelStartThread(media_watch_thread_uid, 0, NULL);
}

static int should_defer_boot_umd_add(void)
{
	if (start_at_ms_flag)
		return 0;

	if (hide_top_category(4))
		return 0;

	return hide_top_category(1) ||
	       hide_top_category(2) ||
	       hide_top_category(3);
}

static int boot_umd_readd_thread(SceSize args, void *argp)
{
	int i;

	(void)args;
	(void)argp;

	/* Narrow experiment: only delay the initial boot/VSH-reset UMD add while
	   the compacted top-category layout settles, then replay the exact item
	   through the normal AddVshItem path. */
	for (i = 0; i < 40; i++) {
		u32 obj = 0;

		if (scene_ctx)
			obj = *(u32 *)(scene_ctx + 0xA6C);
		if (obj && *(int *)(obj + 0x334) > 0)
			break;

		sceKernelDelayThread(25000);
	}

	sceKernelDelayThread(500000);

	xlog("UMD defer worker ready captured=%d a0=%x top=%d already=%d",
		boot_umd_defer_captured, (u32)boot_umd_a0, boot_umd_topitem,
		boot_umd_already_present());
	boot_umd_defer_active = 0;
	if (boot_umd_defer_captured && boot_umd_a0) {
		if (boot_umd_already_present()) {
			xlog("UMD defer replay skipped: already present");
		} else {
			mark_boot_umd_replay_seen(boot_umd_topitem);
			xlog("UMD defer replay calling AddVshItem a0=%x top=%d next=%x",
				(u32)boot_umd_a0, boot_umd_topitem, (u32)AddVshItem);
			{
				int ret = AddVshItem((void *)boot_umd_a0, boot_umd_topitem,
					&captured_umd);
				xlog("UMD defer replay returned %d", ret);
				(void)ret;
			}
		}
	}

	return 0;
}

static int maybe_defer_boot_umd_add(void *a0, int topitem, SceVshItem *item)
{
	SceUID tid;

	if (!boot_umd_defer_active || boot_umd_defer_captured)
		return 0;

	if (strcmp(item->text, "msgshare_umd"))
		return 0;

	memcpy(&captured_umd, item, sizeof(SceVshItem));
	boot_umd_a0 = a0;
	boot_umd_topitem = topitem;
	boot_umd_defer_captured = 1;
	xlog("UMD defer captured a0=%x top=%d text=%s", (u32)a0, topitem,
		item->text);

	if (!boot_umd_defer_thread_started) {
		boot_umd_defer_thread_started = 1;
		tid = xmbih_create_thread("xmbih_boot_umd",
			boot_umd_readd_thread, 0x18, 0x1000);
		xlog("UMD defer worker create -> %x", (u32)tid);
		if (tid >= 0)
			sceKernelStartThread(tid, 0, NULL);
	}

	return 1;
}

static int path_is_dir(const char *path)
{
	SceUID fd;

	fd = sceIoDopen(path);
	if (fd < 0)
		return 0;

	sceIoDclose(fd);
	return 1;
}

static int maybe_disable_start_at_ms_from_disc_layout(SceVshItem *item, int location)
{
	(void)item;
	(void)location;
	/* An inserted UMD (movie or game) must NOT disable START_AT_MEMORY_STICK or
	   disturb the ARK item ordering -- it only disables the UMD Update entry,
	   which is handled separately. So park-on-Memory-Stick stays active
	   regardless of the disc0 layout. (Previously a pure movie disc cleared the
	   flag here, which is what broke ARK ordering + start_ms with a disc in.) */
	return 0;
}

static void maybe_disable_start_at_ms_for_movie_boot(SceVshItem *item, int location,
	int topitem)
{
	(void)item;
	(void)location;
	(void)topitem;
	/* Keep START_AT_MEMORY_STICK active even when a movie UMD is present and
	   routes into the Movie column. The movie entry still lands in Movie (handled
	   elsewhere); start_ms must not be cleared, or ARK ordering + the MS park
	   target break whenever a disc is inserted. */
}

static int xmb_interactive(void);

static void refresh_current_game_top_after_replay(void)
{
	u32 obj = 0;

	if (!scene_ctx)
		return;

	obj = *(u32 *)(scene_ctx + 0xA6C);
	if (!obj)
		return;

	if (*(int *)(obj + 0x338) != game_topitem)
		return;

	/* Don't run the select if we're returning from a crashed game (ctx+0xE74
	   set, error dialog up) -- it would resume the XMB behind the dialog.
	   Same guard as xmb_interactive(), inlined (defined later). */
	if (!xmb_interactive()) {
		xlog_focus_state("refresh-select-blocked", 0);
		return;
	}

	xlog_focus_state("refresh-select-call", 0);
	refresh_select_running = 1;
	UmdGameSelectShiftPatched((void *)scene_ctx, 5);
	refresh_select_running = 0;
}

/* The paf scroll/settle functions take their speed as a float in $f12, out of
   band from the integer args (mtc1 at the native callsites). Loading $f12
   right before the call is safe here: no float code in between for GCC to
   schedule against, and volatile asm keeps its order relative to calls. */
static void set_f12(u32 bits)
{
	asm volatile("mtc1 %0, $f12" : : "r"(bits));
}

/* True when it is safe for our async ops (navigate / scroll / select) to
   touch the XMB. The one case where it is NOT is right after a game crashes
   back to the XMB: a bad EBOOT ("The game could not be started (8002013C)")
   leaves an error dialog up and re-runs our START_AT boot machinery, whose
   navigate/select would resume the XMB behind the still-open modal and hand
   it input (circle stops closing the dialog).

   Discriminator: ctx+0xE74 is vshmain's game-launch-context byte -- set to 1
   by the game-launch teardown (FUN_00020368 / FUN_0001D518, which also wipe
   the media columns and stash the launcher id at 0xe78). After a crash-back
   it is still 1 while the dialog is up; on a genuine cold boot or a normal
   sleep/wake it is 0. (Hardware-confirmed: the vanilla config, where no
   START_AT machinery runs, has no bug; and the XMB render refcount
   DAT_00006198 was ruled out -- it reads 1 in both states.) So: act only
   when NOT returning from a game. */
static int xmb_interactive(void)
{
	if (g_shutting_down)
		return 0;
	if (recovery_return_guard) {
		xlog("FOCUS interactive blocked: Recovery return guard");
		return 0;
	}
	if (!scene_ctx) {
		xlog("FOCUS interactive blocked: no scene");
		return 0;
	}

	if (*(unsigned char *)((char *)scene_ctx + 0xE74)) {
		/* TRANSITION-ONLY. This predicate is polled continuously by the boot
		   focus worker, and each dump is TWO Memory Stick writes. Logging it
		   every poll floods the log AND materially changes boot timing -- which
		   is exactly how a timing-sensitive fault can appear to move between
		   LME and PRO from one build to the next, with the instrument, not the
		   firmware, deciding who loses the race. Report the edge, then stay
		   quiet until the state actually changes. */
#ifdef XMBIH_LOG
		if (!e74_block_logged) {
			e74_block_logged = 1;
			xlog_focus_state("interactive-blocked-e74", 0);
		}
#endif
		return 0;
	}
#ifdef XMBIH_LOG
	if (e74_block_logged) {
		e74_block_logged = 0;
		xlog_focus_state("interactive-unblocked", 0);
	}
#endif
	return 1;
}

/* The Game column index becomes visible before vshmain has necessarily
   finished its initial media/item build. Re-adding boot-hidden items or
   queuing navigation in that gap races the UMD add/select path; diagnostic
   filesystem traffic happened to stretch the gap enough to hide the crash.
   Treat the scene as boot-ready only after it is populated and the launch/media
   build byte has remained clear for a short debounce window. */
static int wait_for_xmb_boot_build_ready(int poll_dpad)
{
	int i, stable = 0;

	for (i = 0; i < 400; i++) {       /* ~10s cap, 250ms stable required */
		u32 obj = scene_ctx ? *(u32 *)(scene_ctx + 0xA6C) : 0;
		if (poll_dpad)
			cancel_pending_snaps_on_dpad("build-ready-wait");

		if (obj && *(int *)(obj + 0x334) > 0 && xmb_interactive()) {
			if (++stable >= 10)
				return 1;
		} else {
			stable = 0;
		}
		sceKernelDelayThread(25000);
	}

	return 0;
}

/* PRO can clear the general scene-build byte before its inserted-UMD path has
   committed the disc row. With CL chained, touching the Game list in that gap
   is the remaining crash. The UMD wrappers timestamp their own returns, so the
   focus worker can wait for a quiet interval without inspecting a half-built
   list. A bounded timeout still permits damaged/unusual discs to boot. */
static void wait_for_inserted_umd_row_settle(void)
{
	int i;
	u32 quiet_us = cl_boot_umd_select_suppressed ? 500000 : 1500000;

	if (!cl_focus_only_start_at || sceUmdCheckMedium() <= 0)
		return;
	for (i = 0; i < 200; i++) {             /* 10s cap */
		if (cancel_pending_snaps_on_dpad("umd-quiet-wait"))
			return;
		if (boot_umd_activity_seen &&
		    (int)(sceKernelGetSystemTimeLow() - boot_umd_activity_at) >=
			(int)quiet_us)
			return;
		sceKernelDelayThread(50000);
	}
}

static int boot_start_at_target_row(int game_disp)
{
	int row = FindMediaRowFunc ?
		FindMediaRowFunc((void *)scene_ctx, game_disp, MS_MEDIA_GROUP) : -1;

	if (row < 0 && cl_focus_only_start_at)
		row = cl_ms_target_row;
	if (row < 0)
		row = ms_boot_row;
	if (row >= 0 && cl_focus_only_start_at)
		ms_boot_row = row;
	return row;
}

/* When set, scroll_game_col_to_row moves row-by-row via the native single-step
   animation instead of the bulk paf snap. The snap bulk-relayouts the list and
   skips vshmain's per-row focus update, so a preview bound to the row we leave
   (Game>Resume Game's screenshot) is stranded as a ghost and the icons never
   get their render pass. Stepping fires the same focus update a d-pad press
   does, tearing the old preview down and rendering as it goes. Used by the wake
   park (small moves); boot / re-add keep the snap. */
static int scroll_step_only = 0;

/* Scroll the Game column's paf list to a row, mirroring the native
   UMD-insert jump (FUN_00022bd4): snap when 2+ rows away, animate the last
   step at the native 200.0f speed, settle the focused entry when Game is
   the current column. dispcol is Game's DISPLAYED index. */
static void scroll_game_col_to_row(int dispcol, int row)
{
	u32 obj, arr, list;
	int cur, i;
	if (cancel_pending_snaps_on_dpad("scroll-enter"))
		return;
	xlog("FOCUS scroll enter col=%d target=%d", dispcol, row);
	xlog_focus_state("scroll-enter", (u32)row);

	/* Race mitigation: this walks and pokes the live per-column list via paf.
	   If it runs while vshmain is rebuilding that list (e.g. entering Bluetooth
	   device settings, USB-mode exit), it can touch half-built state and crash.
	   Small yields here let the rebuild settle first -- confirmed on hardware
	   (the crash only reproduces without them). */
	sceKernelDelayThread(15000);
	if (cancel_pending_snaps_on_dpad("scroll-delay-1"))
		return;
	if (row < 0 || row > 31)
		return;
	if (!scene_ctx || !ListSetRowFunc || !TopcatPositionFunc)
		return;
	if (!xmb_interactive()) {
		xlog("FOCUS scroll blocked: not interactive");
		return;          /* dialog up / XMB suspended: don't touch it */
	}

	obj = *(u32 *)(scene_ctx + 0xA6C);
	if (!obj)
		return;
	arr = *(u32 *)(obj + 0x360);
	if (!arr)
		return;
	list = *(u32 *)(arr + dispcol * 4);
	if (!list)
		return;
	sceKernelDelayThread(15000);   /* race mitigation (see top of function) */
	if (cancel_pending_snaps_on_dpad("scroll-delay-2"))
		return;

	cur = TopcatPositionFunc((void *)obj, dispcol);
	xlog("FOCUS scroll resolved col=%d cur=%d target=%d", dispcol, cur, row);
	sceKernelDelayThread(15000);   /* race mitigation (see top of function) */
	if (cancel_pending_snaps_on_dpad("scroll-delay-3"))
		return;
	if (cur == row)
		return;          /* already parked; keep re-checks free */
	/* Mark the move as OURS so the boot takeover watch doesn't read it as the
	   user navigating (held across the animation, re-marked after it). */
	prog_cursor_move_busy++;
	note_programmatic_cursor_move();
	{
		/* Multi-row moves SNAP via paf's set-row-with-relayout (see
		   paf_list_setrow_addr): unlike the bare 0x3F378 snap that left
		   ARK's cells stale, this one relays the list natively -- no
		   dpad-walk feel. Adjacent moves keep the native single-step
		   animation. The step loops below double as verification and
		   fallback: if the snap landed, they no-op. */
		if (!cancel_pending_snaps_on_dpad("scroll-snap") &&
		    !scroll_step_only && paf_list_setrow_addr &&
		    (cur - row < -1 || cur - row > 1))
			((void (*)(void *, int))paf_list_setrow_addr)(
				(void *)list, row);
		for (i = 0; i < 24; i++) {
			if (cancel_pending_snaps_on_dpad("scroll-forward"))
				break;
			if (TopcatPositionFunc((void *)obj, dispcol) >= row)
				break;
			set_f12(0x43480000);   /* 200.0f, native scroll speed */
			((int (*)(void *, int))list_scroll_fwd_addr)((void *)list, 0);
		}
		for (i = 0; i < 24; i++) {
			if (cancel_pending_snaps_on_dpad("scroll-back"))
				break;
			if (TopcatPositionFunc((void *)obj, dispcol) <= row)
				break;
			set_f12(0x43480000);
			((int (*)(void *, int))list_scroll_back_addr)((void *)list, 0);
		}
	}

	if (prog_cursor_move_busy > 0)
		prog_cursor_move_busy--;
	note_programmatic_cursor_move();
	if (snap_cancelled_by_dpad)
		return;

	if (*(int *)(obj + 0x338) == dispcol &&
	    ListFocusCheckFunc && ListFocusCheckFunc()) {
		set_f12(0);            /* 0.0f: settle instantly */
		((int (*)(void *))list_focus_addr)((void *)list);
	}
}

/* Read the SceVshItem sitting at display row `row` of top column `col` by
   walking vshmain's own per-column item list -- the same structure the real
   AddVshItem (0x22648) walks: sentinel pointer at ctx + col*0xC + 0xE88, nodes
   linked at +4, node's SceVshItem at +8. Every pointer is range-checked to PSP
   user RAM before deref, so a wrong base/index just yields NULL (caller falls
   back to the snap) rather than risking a wake-time crash. */
static SceVshItem *game_row_item_at(int col, int row)
{
	u32 sent, node;
	int i;

	if (!scene_ctx || col < 0 || row < 0)
		return 0;
	/* sentinel NODE (per AddVshItem @0x22660); first real node is sent->next
	   (+4); node's SceVshItem at +8; list is circular (ends back at sent). */
	/* VALID_PTR: aligned and, ignoring the cached/uncached mirror bits
	   (& 0x1FFFFFFF), inside PSP user RAM. Upper bound is 0x0C800000 -- the
	   Go/2000/3000 have 64MB (real sentinels land at ~0x0A00xxxx), so the old
	   32MB cap of 0x0A000000 wrongly rejected them. Accepts 0x088. (cached)
	   and 0x488. (uncached). */
#define VALID_PTR(p) (((p) & 3) == 0 && ((p) & 0x1FFFFFFF) >= 0x08000000 \
	&& ((p) & 0x1FFFFFFF) < 0x0C800000)
	sent = *(u32 *)(scene_ctx + (u32)col * 0xC + 0xE88);
	if (!VALID_PTR(sent))
		return 0;
	node = *(u32 *)(sent + 4);
	for (i = 0; i <= row && i < 64; i++) {
		if (!VALID_PTR(node))
			return 0;
		if (node == sent)   /* wrapped past the last item: row out of range */
			return 0;
		if (i == row) {
			u32 item = *(u32 *)(node + 8);
			if (!VALID_PTR(item))
				return 0;
			return (SceVshItem *)item;
		}
		node = *(u32 *)(node + 4);
	}
	return 0;
#undef VALID_PTR
}

/* Is the Game-column item at `row` the suspended-game "Resume Game" entry?
   Its text id isn't in vshmain's strings and it persists across sleep (never
   re-added), so we read it live off the list and match the id. A miss just
   returns 0. */
static int game_row_is_resume(int col, int row)
{
	SceVshItem *it = game_row_item_at(col, row);

	if (!it)
		return 0;
	/* Confirmed on hw: the suspended-game "Resume Game" entry is
	   msg_game_hibernation (id 30, relocate low byte 0x06). */
	if (!strcmp(it->text, "msg_game_hibernation"))
		return 1;
	return 0;
}

/* Is the Game-column item at `row` a Memory Stick entry, by identity? The
   media group (relocate low byte) is 7 for BOTH a plain msgshare_ms item and
   Categories Lite's named gcv MS category. Reads the item live off the list --
   no dependency on FindMediaRowFunc, which lags the wake media load on some Go
   units and returns "not found" while a group-7 MS is still registering. */
static int game_row_is_ms(int col, int row)
{
	SceVshItem *it = game_row_item_at(col, row);
	return it && (it->relocate & 0xFF) == MS_MEDIA_GROUP;
}

/* Walk the Game column top-to-bottom and return the row of the FIRST (topmost)
   Memory Stick item (media group 7), or -1 if none is registered yet. This is
   our own group-7 lookup, used in preference to FindMediaRowFunc because the
   latter is unreliable on the Go wake (returns -1 for a stretch even though a
   gcv/msgshare_ms group-7 entry is present in the list). */
static int find_ms_row_by_walk(int col, int count)
{
	int r;
	if (count > 32)
		count = 32;
	for (r = 0; r < count; r++)
		if (game_row_is_ms(col, r))
			return r;
	return -1;
}


/* START_AT_MEMORY_STICK: park the Game cursor back on Memory Stick whenever
   the msgshare_ms item (re)appears in the Game column after boot. Sleep/wake
   ejects the MS/UMD entries and re-adds them on resume, which left the cursor
   wherever it was; a physical MS reinsert behaves the same. Mirrors the
   native UMD-insert jump (FUN_00022bd4): AddVshItem already returned the row
   the item landed on, so snap the paf list there when it's 2+ rows away,
   animate the last step at the native 200.0f speed, and settle the focused
   entry when Game is the current column. When another column is current, the
   reposition happens in the background, same as the boot-time park. Runs on
   vshmain's own thread (called from the AddVshItem funnel), the same context
   the native handler uses. Boot-walk adds are excluded: boot_hide_for_ms is
   still set then, and the boot path parks the cursor by hiding the items
   before Memory Stick instead. */
static void maybe_jump_game_cursor_to_ms(SceVshItem *item, int topitem, int row)
{
	if (recovery_return_guard || !start_at_ms_flag || boot_hide_for_ms ||
	    cl_focus_only_pending ||
	    cancel_pending_snaps_on_dpad("ms-readd-enter"))
		return;
	if (strcmp(item->text, "msgshare_ms"))
		return;
	xlog("FOCUS ms-readd enter col=%d added_row=%d", topitem, row);
	xlog_focus_state("ms-readd-enter", (u32)row);
	sceKernelDelayThread(15000);   /* race mitigation: let the re-add settle */
	if (cancel_pending_snaps_on_dpad("ms-readd-delay"))
		return;

	/* A genuine MS (re)insert landing in GAME's displayed column: park on
	   the boot-sampled Memory Stick row (see ms_boot_row above). */
	if (topitem != adjust_topitem_for_hidden_categories(5)) {
		xlog("FOCUS ms-readd skip: non-game col=%d", topitem);
		return;
	}

	/* During the wake window the wake worker owns Memory-Stick parking: it waits
	   for the shifting column to settle, then snaps once by identity. A
	   concurrent maybe_jump snap by ROW NUMBER lands on whatever transiently
	   occupies that row (System Storage, Resume Game) and fights the worker --
	   so stand down while it runs. maybe_jump still handles physical MS
	   reinserts when the worker isn't active. */
	if (wake_park_thread_running) {
		xlog("FOCUS ms-readd skip: wake worker owns park");
		return;
	}

	/* The boot MS park/settle (start_at_ms_thread) owns Memory-Stick parking
	   during boot; stand down until it's done so re-adds during the settle
	   don't yank the cursor (or fight the user's navigation) back to MS.
	   maybe_jump resumes afterward for post-boot physical MS reinserts. */
	if (boot_settling) {
		xlog("FOCUS ms-readd skip: boot worker owns park");
		return;
	}

	/* The user took control of navigation during boot, so the boot snap was
	   cancelled -- the media re-adds that trail the boot must not sneak the
	   cursor back onto Memory Stick either. Cleared on wake, which re-enables
	   parking for that fresh entry into the XMB (and for physical reinserts
	   after it). */
	if (start_at_boot_cancelled) {
		xlog("FOCUS ms-readd skip: boot cancelled");
		return;
	}

	/* Don't scroll off an open overlay/preview (e.g. Game>Resume Game restored
	   on wake): the MS re-add fires while the cursor is still on Resume Game,
	   and scrolling away leaves its preview stranded as a ghost. 0x14C bit0
	   clear = something is up -- leave the cursor put. (Boot is unaffected:
	   boot_hide_for_ms is still set then and returned above.) */
	if (scene_ctx && !(*(u32 *)((char *)scene_ctx + 0x14C) & 1)) {
		xlog_focus_state("ms-readd-blocked-overlay", 0);
		return;
	}

	{
		/* Park onto Memory Stick by IDENTITY (group 7 = msgshare_ms just
		   added), not the stale boot row number: during boot/settle the row
		   shifts, so a fixed row lands on whatever now sits there. */
		int msr = FindMediaRowFunc ?
			FindMediaRowFunc((void *)scene_ctx, topitem, MS_MEDIA_GROUP) : -1;
		if (msr < 0)
			msr = ms_boot_row;
		if (msr >= 0) {
			xlog("FOCUS ms-readd scroll col=%d target=%d", topitem, msr);
			scroll_game_col_to_row(topitem, msr);
		}
	}
}

/* Post-resume worker: park the cursor on the boot-sampled Memory Stick row
   in stages, so the cursor is already sitting there by the time the entry
   visibly loads back in (~3s) instead of trailing it. First park right
   after resume (the cells persist across sleep, so the row is valid even
   before the icon renders); re-checks bracket the media re-add window
   (~1.6s) and the visible load-in, correcting any shift they caused. A
   re-park only fires when the cursor is off-target, so an untouched cursor
   costs nothing. Any d-pad press permanently cancels the remaining wake
   window before another correction can run. */
static int wake_park_thread(SceSize args, void *argp)
{
	int dispcol, tick, wake_on_resume, prev_count, settle, ms_stable = 0;
	(void)args; (void)argp;

	dispcol = adjust_topitem_for_hidden_categories(5);
	wake_on_resume = -1;   /* probe once at tick 0, then cache */
	prev_count = -1;       /* wait for the column to stop shifting before acting */
	settle = 0;            /* consecutive ticks with an unchanged cell count */
	xlog_focus_state("wake-worker-start", 0);


	/* Poll HARD and fast (~30Hz for ~6s) so the down-snap lands within a
	   frame or two of the Go's wake re-registration dropping the cursor one
	   row above Memory Stick -- at the old 4Hz the cursor sat visibly on the
	   entry above MS for a quarter-second before we corrected it. We bail the
	   instant the user touches the d-pad (stand-down below) or once we've
	   landed on MS, so the tight loop never fights real navigation. */
	for (tick = 0; tick < 200; tick++) {
		u32 obj, arr, list;
		int cur, count;

		sceKernelDelayThread(30000);
		if (cancel_pending_snaps_on_dpad("wake-worker"))
			break;
		/* A canceled cold-boot snap may never initialize ms_boot_row. Do not
		   abort wake: CL's captured category row or the live group-7 walk can
		   still resolve the target for this fresh focus session. */
		if (!scene_ctx || !TopcatPositionFunc)
			break;
		obj = *(u32 *)(scene_ctx + 0xA6C);
		if (!obj)
			continue;
		arr = *(u32 *)(obj + 0x360);
		if (!arr)
			continue;
		list = *(u32 *)(arr + dispcol * 4);
		if (!list)
			continue;

		count = *(int *)(list + 0x330);
		cur = TopcatPositionFunc((void *)obj, dispcol);

		/* Pre-stage at the bottom while the media cells are still coming
		   back: the visible Memory Stick cell arrives LAST (~5s after
		   resume, vshmain's own mount/scan pipeline -- measured identical
		   with and without Categories Lite). Waiting at row 3 and then
		   animating up to it made the cursor visibly trail the entry;
		   riding the bottom row instead means each insertion is followed
		   within one tick, and the final hop onto Memory Stick lands
		   within a frame of its appearance. */
		{
			int on_game = (*(int *)(obj + 0x338) == dispcol);
			/* An overlay/preview came up after resume (e.g. Game>Resume Game's
			   hover preview restoring a beat after RESUME_COMPLETE, which the
			   spawn gate couldn't see yet): stand down so we never scroll off
			   it and strand a ghost. Bit0 set = bare XMB, clear = overlay. */
			if (!(*(u32 *)((char *)scene_ctx + 0x14C) & 1)) {
				xlog_focus_state("wake-worker-blocked-overlay", (u32)tick);
				break;
			}

			/* Probe "woke on Resume Game" on the EARLIEST on-Game tick -- the
			   true woke position -- BEFORE the MS-loading early-continues below.
			   Otherwise, on a CL Go where tick 0 bails waiting for Memory Stick,
			   detection slips to a later tick by which the media re-registration
			   has dragged the cursor onto Resume Game, and we misfire the bounce
			   even though the user woke elsewhere. */
			if (on_game && wake_on_resume < 0)
				wake_on_resume = game_row_is_resume(dispcol, cur);

			/* The user is navigating -- stand down. Once a physical d-pad
			   direction is pressed, the wake park has done its job (or the user
			   is deliberately leaving Game>Memory Stick), and continuing to snap
			   would yank them back for the rest of the ~6s window. On a Go wake
			   there's no disc-focus redirect and this is the only poller, so a
			   direct read is safe. */
			if (cancel_pending_snaps_on_dpad("wake-worker-park"))
				break;

			/* Aim at Memory Stick's row (live group-7 lookup, else the
			   boot-sampled row). Only act once that row actually EXISTS in the
			   loaded column (count has grown past it): previously we rode the
			   bottom row (count-1) while MS was still loading, which snapped the
			   cursor onto each transient bottom item and read as a slow
			   step-down. Instead wait, then do a single snap onto Memory Stick
			   the moment it appears. */
			/* Locate the topmost Memory Stick row by IDENTITY (our own
			   group-7 walk), preferring it over FindMediaRowFunc, which lags
			   the Go wake media load and returns -1 while a group-7 MS is still
			   registering -- that stale window is what dropped us onto the
			   ms_boot_row fallback and, ultimately, Resume Game. */
			int walk = find_ms_row_by_walk(dispcol, count);
			int fmr = FindMediaRowFunc ? FindMediaRowFunc((void *)scene_ctx,
					dispcol, MS_MEDIA_GROUP) : -1;
			int live = (walk >= 0) ? walk : fmr;
			/* CL synthetic rows do not retain media group 7. Prefer CL's
			   authoritative captured row over a stale boot cursor sample; the
			   category can shift during wake re-registration. */
			int fallback = (categories_lite_hook_active &&
				cl_ms_target_row >= 0) ? cl_ms_target_row : ms_boot_row;
			int aim = (live >= 0) ? live : fallback;
			int target, target_is_ms;

			/* Wait for the column to STOP shifting before snapping. On a Go
			   wake the list grows over several ticks and Memory Stick's row
			   climbs with it (live 4->5, count 4->5->6); snapping on every tick
			   chased that row down step-by-step -- and the instant paf snap,
			   fired mid-rebuild, kept failing and falling back to the animated
			   single-step, so the cursor visibly SCROLLED several rows instead
			   of jumping. Hold until the count is stable (unchanged 2 ticks),
			   then do ONE clean snap to the settled row. Fast 30ms polling keeps
			   this to ~60ms past the media settling. */
			if (count != prev_count) {
				prev_count = count;
				settle = 0;
				continue;
			}
			if (++settle < 2)
				continue;

			if (live >= 0) {
				/* Memory Stick located by identity (group 7): the settled row. */
				target = aim;
				target_is_ms = 1;
			} else if (fallback >= 0 && count > fallback && settle >= 20) {
				/* No group-7 MS anywhere after ~0.6s: CL category or genuine
				   group-8-only layout. Use the preserved identity-derived row. */
				target = fallback;
				target_is_ms = 0;
				if (settle == 20)
					xlog("FOCUS wake fallback target cl=%d boot=%d chosen=%d count=%d",
						cl_ms_target_row, ms_boot_row, target, count);
			} else {
				continue;         /* keep waiting for group-7 MS to register */
			}
			ms_boot_row = target;

			/* Detect Resume Game FIRST (once, on the Game column), so the
			   landed/snap logic below never misfires on it while the live MS-row
			   lookup is momentarily unstable on a non-CL Go (it briefly returns
			   Resume Game's own row). */
			/* Landed on Memory Stick -> done. Never treat Resume Game as landed:
			   target can transiently equal the stale ms_boot_row (a boot-time
			   row number that, with a suspended game present on wake, now points
			   at Resume Game), so cur==target could otherwise break the loop
			   sitting on Resume Game and never finish the hop to Memory Stick. */
			/* Landed only when the cursor is on a CONFIRMED Memory Stick row
			   (group 7 by identity, re-checked live). This is what stops the
			   premature landing: if the row we snapped to later shifts onto
			   Resume Game / another item as the list finishes registering, the
			   identity check fails and we keep correcting instead of exiting on
			   a stale row. The group-8-only fallback can't prove MS by identity,
			   so there it settles for "not Resume Game". */
			if (on_game && wake_on_resume <= 0 && target >= 0 && cur == target &&
			    (target_is_ms ? game_row_is_ms(dispcol, cur)
					  : !game_row_is_resume(dispcol, cur))) {
				/* On Memory Stick -- but the media may still be shuffling with
				   the count unchanged, so this exact row can later flip to
				   Resume Game. Require it to HOLD for ~0.3s before exiting; if
				   the shuffle knocks the cursor off MS meanwhile, the reset
				   below fires and we re-snap. */
				if (++ms_stable >= 50) {   /* ~1.5s: outlast the late re-registration wave */
					break;
				}
				continue;         /* on MS, still settling -- keep watching */
			}
			ms_stable = 0;            /* off MS -- restart the settle timer */

			/* Slept on another column? Once Memory Stick is ready, PRE-POSITION
			   the Game column's cursor onto it in the background first, THEN
			   bring the Game column into view -- so the visible column slide
			   already shows the cursor on Memory Stick, instead of landing on
			   Game and then snapping down to it. (paf lets us set a non-current
			   column's row; the focus-settle inside scroll_game_col_to_row is
			   skipped while Game isn't current, which is fine -- we only need
			   the row set before the reveal.) */
			if (!on_game) {
				if (target >= 0 && !game_row_is_resume(dispcol, target) &&
				    NavigateTopMenuFunc && xmb_interactive()) {
					xlog("FOCUS wake background park col=%d target=%d tick=%d",
						dispcol, target, tick);
					scroll_game_col_to_row(dispcol, target);
					if (cancel_pending_snaps_on_dpad("wake-background-navigate"))
						break;
					xlog("FOCUS wake navigate Game col=%d target=%d tick=%d",
						dispcol, target, tick);
					NavigateTopMenuFunc((void *)scene_ctx, dispcol, target);
				}
				continue;
			}

			/* If the resting cursor is on Game>Resume Game, a snap would strand
			   its preview as a ghost. Inject a REAL d-pad DOWN (through paf's
			   input path) to step off it -- exactly what a physical press does:
			   tears the preview down, no crash. Only tap once, then fall through
			   to the normal snap to finish parking on Memory Stick (the cursor
			   is now off Resume Game, so the snap strands nothing). */
			/* Woke on Game>Resume Game. Walk the cursor to Memory Stick with
			   REAL d-pad taps through paf's input path -- NOT scroll_game_col_
			   to_row, whose paf poke races paf's own tap-driven navigation and
			   crashes (confirmed: the injected tap moves the cursor cleanly, but
			   a scroll on the very next tick collides). One ~60ms tap per tick
			   (below XMB auto-repeat) moves one row and clears the preview;
			   repeat until we reach the target, then hand back to the normal
			   path. MS is below Resume Game, so this is DOWN, but handle both. */
			if (wake_on_resume > 0) {
				/* Woke on Game>Resume Game. The cursor is glued to the
				   hibernation item; there's no input loop during the wake settle
				   to move it, and a paf snap strands its preview as a ghost.
				   Use the BOOT mechanism: a real column ENTRY navigate syncs the
				   selection, tears down the old preview, AND re-renders the
				   carousel (reloading icons). Do the whole bounce ATOMICALLY
				   here -- leave Game, wait until we've actually left, then
				   re-enter at Memory Stick -- so the normal snap never
				   interleaves and races the carousel re-render (which skipped a
				   cell and left one icon blank). The slide is near-instant via
				   the NavigateTopMenuFunc speed patch at init. */
				int other = (dispcol > 0) ? dispcol - 1 : dispcol + 1;
				/* Re-enter at `target`: the column has settled (stability gate
				   above), so the live group-7 lookup now resolves Memory Stick
				   correctly -- never System Storage (group 8) or Resume Game. */
				int r = (target >= 0) ? target : 0;
				u32 o = *(u32 *)(scene_ctx + 0xA6C);
				int w;
				if (o && NavigateTopMenuFunc && xmb_interactive()) {
					if (cancel_pending_snaps_on_dpad("wake-resume-leave"))
						break;
					xlog("FOCUS wake resume-bounce leave=%d return=%d row=%d tick=%d",
						other, dispcol, r, tick);
					NavigateTopMenuFunc((void *)scene_ctx, other, 0);
					for (w = 0; w < 80; w++) {   /* until we've left Game */
						sceKernelDelayThread(10000);
						if (cancel_pending_snaps_on_dpad("wake-resume-left-wait"))
							break;
						if (*(int *)(o + 0x338) != dispcol)
							break;
					}
					if (snap_cancelled_by_dpad)
						break;
					NavigateTopMenuFunc((void *)scene_ctx, dispcol, r);
					for (w = 0; w < 80; w++) {   /* until we're back on Game */
						sceKernelDelayThread(10000);
						if (cancel_pending_snaps_on_dpad("wake-resume-return-wait"))
							break;
						if (*(int *)(o + 0x338) == dispcol)
							break;
					}
					if (snap_cancelled_by_dpad)
						break;
					sceKernelDelayThread(120000);   /* let the carousel render */
				}
				wake_on_resume = 0;
				continue;
			}

			/* On Game, not yet on Memory Stick: snap toward it -- but NEVER onto
			   Resume Game. target is only trustworthy as Memory Stick once the
			   live group-7 lookup resolves; until then the ms_boot_row fallback
			   (or a momentarily-unstable live lookup) can point at Resume Game.
			   Skipping the snap in that case keeps the cursor put and lets the
			   next tick snap it STRAIGHT to Memory Stick the instant its real
			   row appears -- no Resume Game detour. */
			if (target >= 0 && cur != target &&
			    !game_row_is_resume(dispcol, target)) {
				xlog("FOCUS wake foreground scroll col=%d cur=%d target=%d tick=%d",
					dispcol, cur, target, tick);
				scroll_game_col_to_row(dispcol, target);
			}
		}
	}

	wake_park_thread_running = 0;
	ms_park_redirect_until = 0;
	xlog_focus_state("wake-worker-end", (u32)tick);
	return 0;
}

/* The disc-focus dispatcher (FUN_0002220C) decodes the media flags into a
   HARDCODED NATIVE column (5/4/3) and navigates there -- under compaction
   paf clamps that to the rightmost visible category, which is the "boots
   into Network" / hop-to-Network behavior (hardware-confirmed: 0x222FC is
   the ONLY caller of the navigate API). Wrap that callsite: adjust the
   column and recompute the disc row in the ADJUSTED column's model (the
   native row was computed against the wrong, displayed-indexed list).
   With START_AT_MEMORY_STICK, park on Memory Stick instead of the disc. */
/* Disc-focus landing fix: the navigate anchors to the ITEM occupying the
   target row at execution time -- but the disc cell lands (and, for movie
   discs, re-registers up to 3x, each cycle re-inserting the cell) around
   the same moment, so the cursor ends up anchored on Memory Stick one row
   BELOW the disc (hardware log: nav row=0 passed, t0=1 landed). Wait out
   the registration churn, then if the user is still in that column and not
   on the disc row, step onto the disc. */
static volatile int disc_settle_running = 0;
static volatile int disc_settle_col = -1;
static volatile u32 disc_settle_until = 0;

static int disc_focus_settle_thread(SceSize args, void *argp)
{
	int col, row, cur;
	u32 obj;
	(void)args; (void)argp;

	/* Poll fast and correct IMMEDIATELY whenever the anchoring drags the
	   cursor off the disc row, instead of one correction after the full
	   deadline (the old way left a visible ~2s pause on Memory Stick).
	   Pre-insert the disc row holds Memory Stick, so cur==row and nothing
	   fires; the moment the cell lands and shifts the cursor down, the
	   next 100ms tick steps it back up -- through every re-registration
	   in the churn. Only acts while the target column stays focused. */
	while ((int)(disc_settle_until - sceKernelGetSystemTimeLow()) > 0) {
		sceKernelDelayThread(50000);
		/* The user is navigating -- relinquish. Once any d-pad direction is
		   pressed the disc-focus settle has served its purpose (or the user is
		   deliberately moving off the disc), so stop re-snapping to the UMD row
		   for the rest of the ~1.8s window -- otherwise they can't navigate off
		   Game>UMD for a couple seconds after it appears. */
		if (snap_cancelled_by_dpad ||
		    ((!boot_focus_thread_running && !wake_park_thread_running) &&
		     cancel_pending_snaps_on_dpad("disc-settle")))
			break;
		col = disc_settle_col;
		if (!scene_ctx || col < 0 || !FindMediaRowFunc || !TopcatPositionFunc)
			continue;
		obj = *(u32 *)(scene_ctx + 0xA6C);
		if (!obj || *(int *)(obj + 0x338) != col)
			continue;
		row = FindMediaRowFunc((void *)scene_ctx, col, 2);
		cur = TopcatPositionFunc((void *)obj, col);
		if (row >= 0 && row != cur) {
			scroll_game_col_to_row(col, row);
		}
	}

	disc_settle_running = 0;
	return 0;
}

static void arm_disc_focus_settle(int col)
{
	if (!XMBIH_BOOT_ASYNC_ALLOWED ||
	    cancel_pending_snaps_on_dpad("disc-settle-arm"))
		return;
	disc_settle_col = col;
	disc_settle_until = sceKernelGetSystemTimeLow() + 1800000;
	if (!disc_settle_running) {
		SceUID tid = xmbih_create_thread("xmbih_discsettle",
			disc_focus_settle_thread, 0x18, 0x1000);
		if (tid >= 0) {
			disc_settle_running = 1;
			sceKernelStartThread(tid, 0, NULL);
		}
	}
}

/* Move the already-built PRO Game list by one native d-pad step. Asset callbacks
   may call it on vshmain's thread; boots whose cached UMD assets skip those
   callbacks call it from the focus worker only after the UMD quiet interval.
   Do not settle/focus the list here: that can recurse into asset rendering. */
static int pro_sync_umd_row_step(void *ctx, int game_disp, int target)
{
	u32 obj, arr, list;
	int cur, after;

	if (pro_sync_umd_row_busy || target < 0 || target > 31 ||
	    !ctx || !TopcatPositionFunc ||
	    !list_scroll_fwd_addr || !list_scroll_back_addr ||
	    !xmb_interactive() ||
	    cancel_pending_snaps_on_dpad("pro-row-enter"))
		return 0;
	obj = *(u32 *)((u32)ctx + 0xA6C);
	if (!obj || *(int *)(obj + 0x338) != game_disp)
		return 0;
	arr = *(u32 *)(obj + 0x360);
	if (!arr)
		return 0;
	list = *(u32 *)(arr + game_disp * 4);
	if (!list)
		return 0;
	cur = TopcatPositionFunc((void *)obj, game_disp);
	if (cur < 0 || cur == target)
		return cur == target;

	pro_sync_umd_row_busy = 1;
	prog_cursor_move_busy++;
	note_programmatic_cursor_move();
	xlog("UMD PRO sync row step col=%d current=%d target=%d dir=%s",
		game_disp, cur, target, cur < target ? "forward" : "back");
	if (cancel_pending_snaps_on_dpad("pro-row-step")) {
		if (prog_cursor_move_busy > 0)
			prog_cursor_move_busy--;
		pro_sync_umd_row_busy = 0;
		return 0;
	}
	set_f12(0x43480000);               /* 200.0f: native d-pad speed */
	if (cur < target)
		((int (*)(void *, int))list_scroll_fwd_addr)((void *)list, 0);
	else
		((int (*)(void *, int))list_scroll_back_addr)((void *)list, 0);
	after = TopcatPositionFunc((void *)obj, game_disp);
	xlog("UMD PRO sync row step returned current=%d target=%d", after,
		target);
	if (prog_cursor_move_busy > 0)
		prog_cursor_move_busy--;
	note_programmatic_cursor_move();
	pro_sync_umd_row_busy = 0;
	if (after == target)
		boot_ms_established = 1;
	if (after == target && !boot_focus_thread_running)
		disarm_pro_sync_umd_start_at("asset-row-complete");
	return after == target;
}

/* PRO+CL START_AT is split across two safe contexts. The UMD asset callbacks
   perform the vertical row step on vshmain's own thread. The delayed boot-focus
   worker only reasserts the Game column after the media transaction has gone
   quiet; it never mutates this list directly. */
static int try_pro_sync_umd_start_at(void *ctx, const char *source)
{
	int game_disp, group_row, msr;

	if (!pro_sync_umd_start_at || start_at_boot_cancelled ||
	    cancel_pending_snaps_on_dpad("pro-sync") ||
	    !ctx || !NavigateTopMenuFunc)
		return 0;
	if (pro_sync_umd_nav_done) {
		static int last_col = -99, last_row = -99;
		u32 obj = ctx ? *(u32 *)((u32)ctx + 0xA6C) : 0;
		int col = obj ? *(int *)(obj + 0x338) : -1;
		int cur = (obj && TopcatPositionFunc) ?
			TopcatPositionFunc((void *)obj,
				adjust_topitem_for_hidden_categories(5)) : -1;
		if (col != last_col || cur != last_row) {
			xlog("UMD PRO sync observed source=%s col=%d current_game_row=%d target=%d",
				source, col, cur, ms_boot_row);
			last_col = col;
			last_row = cur;
		}
		if (!pro_sync_umd_row_busy && col ==
		    adjust_topitem_for_hidden_categories(5) && cur != ms_boot_row)
			pro_sync_umd_row_step(ctx,
				adjust_topitem_for_hidden_categories(5), ms_boot_row);
		else if (col == adjust_topitem_for_hidden_categories(5) &&
			 cur == ms_boot_row && !boot_focus_thread_running)
			disarm_pro_sync_umd_start_at("asset-already-complete");
		return 1;
	}
	if (!xmb_interactive()) {
		xlog("UMD PRO sync source=%s waiting for interactive XMB", source);
		return 0;
	}

	game_disp = adjust_topitem_for_hidden_categories(5);
	group_row = FindMediaRowFunc ?
		FindMediaRowFunc(ctx, game_disp, MS_MEDIA_GROUP) : -1;
	msr = group_row;
	if (msr < 0)
		msr = cl_ms_target_row;
	if (msr < 0)
		msr = ms_boot_row;
	xlog("UMD PRO sync target source=%s game_col=%d group7=%d cl_row=%d ms_boot=%d chosen=%d",
		source, game_disp, group_row, cl_ms_target_row, ms_boot_row, msr);
	if (msr < 0)
		return 0;

	ms_boot_row = msr;
	pro_sync_umd_nav_done = 1;
	if (cancel_pending_snaps_on_dpad("pro-sync-navigate"))
		return 0;
	xlog("UMD PRO sync navigate calling source=%s ctx=%x col=%d row=%d fn=%x",
		source, (u32)ctx, game_disp, msr, (u32)NavigateTopMenuFunc);
	note_programmatic_cursor_move();
	NavigateTopMenuFunc(ctx, game_disp, msr);
	xlog("UMD PRO sync navigate returned source=%s", source);
	note_programmatic_cursor_move();
	cl_focus_only_pending = 0;
	return 1;
}

static void NavigateTopMenuAdjusted(void *ctx, int topitem, int row)
{
	int adj = adjust_topitem_for_hidden_categories(topitem);
	int game_disp = adjust_topitem_for_hidden_categories(5);
	int live = xmb_interactive();
	int pending_start_at_snap = start_at_ms_flag &&
		(pro_sync_umd_start_at ||
		 (int)(ms_park_redirect_until - sceKernelGetSystemTimeLow()) > 0);
	int dpad_cancelled = cancel_pending_snaps_on_dpad("umd-navigate-enter");

	xlog("UMD nav enter ctx=%x native_col=%d adj=%d row=%d live=%d start_ms=%d pro_sync=%d cl_row=%d ms_boot=%d cancelled=%d",
		(u32)ctx, topitem, adj, row, live, start_at_ms_flag,
		pro_sync_umd_start_at, cl_ms_target_row, ms_boot_row,
		start_at_boot_cancelled);

	/* If this native UMD navigate fires, it is an ideal synchronous trigger.
	   Some PRO boots skip it, so DiscAssetNeededWrap below is the guaranteed
	   fallback after the media build. */
	if (try_pro_sync_umd_start_at(ctx, "navigate"))
		return;
	/* This callsite is the late boot/disc snap. If START_AT owned it and the
	   user pressed a direction first, suppress it outright; forwarding it would
	   merely replace our cancelled snap with the firmware's pending snap. */
	if (dpad_cancelled && pending_start_at_snap) {
		xlog("UMD nav suppressed: dpad cancelled pending START_AT snap");
		return;
	}

	/* Our START_AT redirect and the async settle only make sense when the
	   XMB is the interactive foreground. If a dialog is up (bad-EBOOT
	   crash-back re-registers media, re-running this synchronous path),
	   skip our additions and just mirror the native adjusted navigate. */
	/* start_at_boot_cancelled: the user already took control of navigation
	   during boot, so the disc's re-focus is left to behave natively rather
	   than being redirected back to Game>Memory Stick. */
	if (live && start_at_ms_flag && adj != game_disp && !start_at_boot_cancelled &&
	    (int)(ms_park_redirect_until - sceKernelGetSystemTimeLow()) > 0) {
		/* This window redirects the disc's async re-focus back to Game>MS.
		   The disc's own re-registration navigate carries no button press; a
		   user pressing Left/Right to another column holds a direction as it
		   fires. Latch that deliberate move: once the user has left Game, a
		   LATER disc re-registration (movie discs re-register up to 3x, each
		   several seconds apart) must NOT yank them back off the column they
		   chose (fixes: Right into PSN snapping back to Game seconds later).
		   Until the user leaves, keep redirecting the disc focus to MS. */
		if (cancel_pending_snaps_on_dpad("umd-redirect"))
			user_left_game_during_redirect = 1;
		if (!user_left_game_during_redirect) {
			xlog("UMD nav redirect -> Game col=%d row=%d", game_disp,
				ms_boot_row >= 0 ? ms_boot_row : 0);
			note_programmatic_cursor_move();
			NavigateTopMenuFunc(ctx, game_disp,
				ms_boot_row >= 0 ? ms_boot_row : 0);
			xlog("UMD nav redirect returned");
			note_boot_umd_activity();
			note_programmatic_cursor_move();
			return;
		}
	}
	/* Only re-assert the disc row for MOVIE UMDs. Movie discs re-register up to
	   3x, and that churn is what drops the cursor one row below the disc onto
	   Memory Stick -- the mis-land this thread was written to correct (Video>
	   UMD). A game UMD registers once and lands cleanly on Game>UMD, so arming
	   the settle there only produced spurious snapbacks that fought the user. */
	if (live && current_umd_is_video() > 0)
		arm_disc_focus_settle(adj);

	if (adj != topitem) {
		int r2 = -1;

		if (start_at_ms_flag && adj == adjust_topitem_for_hidden_categories(5) &&
		    ms_boot_row >= 0)
			r2 = ms_boot_row;
		else if (FindMediaRowFunc)
			r2 = FindMediaRowFunc(ctx, adj, 2);
		if (r2 >= 0)
			row = r2;
	} else if (start_at_ms_flag && topitem == 5 && ms_boot_row >= 0) {
		row = ms_boot_row;
	}

	/* Native/boot-slide navigates route through here too: mark them so the
	   boot takeover watch doesn't credit their cursor movement to a d-pad
	   direction the user happens to be holding as they fire. */
	if (pending_start_at_snap &&
	    cancel_pending_snaps_on_dpad("umd-navigate-call")) {
		xlog("UMD nav suppressed at call: dpad cancelled pending START_AT snap");
		return;
	}
	note_programmatic_cursor_move();
	xlog("UMD nav calling native ctx=%x col=%d row=%d fn=%x", (u32)ctx,
		adj, row, (u32)NavigateTopMenuFunc);
	NavigateTopMenuFunc(ctx, adj, row);
	xlog("UMD nav native returned");
	note_boot_umd_activity();
	note_programmatic_cursor_move();
}

/* Boot's central poll point. A press itself cancels immediately; waiting for a
   cursor delta allowed one queued correction to snap back before cancellation
   was noticed. */
static void boot_watch_user_takeover(void)
{
	cancel_pending_snaps_on_dpad("boot-watch");
}

/* See the declaration comment. Waits out the boot slide / disc-focus race,
   then re-asserts Game via the native navigate until it sticks (the queued
   transition can itself lose one more race). Stops as soon as Game is seen
   focused; gives up after ~4s so a user deliberately navigating away isn't
   fought forever. */
static int boot_focus_thread(SceSize args, void *argp)
{
	u32 obj = 0;
	int i, game_disp, row, cur_col;
	(void)args; (void)argp;
	/* When launched from the final CL row registration, give the synchronous
	   AddVshItem chain time to return before inspecting scene state. Poll only
	   the controller during this handoff so every d-pad press still cancels. */
	if (cl_defer_boot_focus_for_umd) {
		for (i = 0; i < 5; i++) {
			sceKernelDelayThread(10000);
			if (cancel_pending_snaps_on_dpad("cl-focus-handoff")) {
				boot_focus_thread_running = 0;
				return 0;
			}
		}
	}
	xlog_focus_state("boot-focus-start", 0);

	for (i = 0; i < 400; i++) {        /* wait for the scene, ~10s cap */
		if (cancel_pending_snaps_on_dpad("boot-scene-wait")) {
			cl_focus_only_pending = 0;
			ms_park_redirect_until = 0;
			boot_focus_thread_running = 0;
			disarm_pro_sync_umd_start_at("boot-cancelled");
			return 0;
		}
		if (scene_ctx) {
			obj = *(u32 *)(scene_ctx + 0xA6C);
			if (obj && *(int *)(obj + 0x334) > 0)
				break;
		}
		sceKernelDelayThread(25000);
	}
	if (!wait_for_xmb_boot_build_ready(1)) {
		xlog("FOCUS boot worker: XMB build-ready timeout");
		cl_focus_only_pending = 0;
		ms_park_redirect_until = 0;
		boot_focus_thread_running = 0;
		disarm_pro_sync_umd_start_at("boot-build-timeout");
		return 0;
	}
	if (snap_cancelled_by_dpad) {
		cl_focus_only_pending = 0;
		ms_park_redirect_until = 0;
		boot_focus_thread_running = 0;
		disarm_pro_sync_umd_start_at("boot-cancelled");
		return 0;
	}
	wait_for_inserted_umd_row_settle();
	if (snap_cancelled_by_dpad) {
		cl_focus_only_pending = 0;
		ms_park_redirect_until = 0;
		boot_focus_thread_running = 0;
		disarm_pro_sync_umd_start_at("boot-cancelled");
		return 0;
	}
	/* PREEMPTIVE PLACEMENT -- put the cursor on target NOW, before the settle.

	   vshmain's boot slide clamps focus to the rightmost visible column, which
	   is Network whenever a category left of Game is hidden. Correcting that
	   only after the 1.2s settle below is a race against first paint: a real PSP
	   boots slowly enough that the correction lands before the XMB renders,
	   while Adrenaline on Vita hardware renders well inside 1.2s -- so the user
	   watches it start on Network and shift to Game>Memory Stick. Placing the
	   cursor here makes that invisible on both, and is why the symptom looked
	   intermittent: it was a race, not a logic error.

	   This does NOT replace the settle/poll loop below. The boot slide fires
	   LATE and will bounce focus away after this; that loop still catches the
	   bounce and re-asserts exactly as it did before. This is an additional
	   early placement, not a change to the bounce handling -- and `navigated`
	   stays 0, so the loop still performs its own initial placement as well.

	   The row is already correct without us when START_AT is on (the boot-hide
	   makes Memory Stick row 0); this is purely about the column. */
	if (scene_ctx &&
	    !(!start_at_ms_flag && sceUmdCheckMedium() > 0 &&
	      current_umd_is_video() > 0)) {
		int pre_disp = adjust_topitem_for_hidden_categories(5);
		int pre_row;

		if (start_at_ms_flag) {
			pre_row = boot_start_at_target_row(pre_disp);
		} else {
			pre_row = (obj && TopcatPositionFunc) ?
				TopcatPositionFunc((void *)obj, pre_disp) : -1;
			if (pre_row < 0)
				pre_row = 0;
		}
		xlog("boot_focus: preemptive nav col=%d row=%d (cur_col=%d)",
			pre_disp, pre_row, obj ? *(int *)(obj + 0x338) : -1);
		/* With CL's native list intact, NavigateTopMenuFunc does not reliably
		   honor its row argument on either PRO or LME. The media transaction is
		   quiet now, so park the Game list first; entering Game then reveals
		   Memory Stick already selected. The full PAF helper relayouts multi-row
		   moves atomically and is safe here because the media build has settled. */
		if (cl_focus_only_start_at && pre_row >= 0 &&
		    !cancel_pending_snaps_on_dpad("cl-preposition")) {
			xlog("FOCUS CL pre-position Game col=%d row=%d", pre_disp,
				pre_row);
			scroll_game_col_to_row(pre_disp, pre_row);
		}
		if (pre_row >= 0 && NavigateTopMenuFunc && xmb_interactive() &&
		    !cancel_pending_snaps_on_dpad("boot-preemptive")) {
			xlog("FOCUS boot preemptive navigate col=%d row=%d", pre_disp,
				pre_row);
			note_programmatic_cursor_move();
			NavigateTopMenuFunc((void *)scene_ctx, pre_disp, pre_row);
			note_programmatic_cursor_move();
		}
	}

	/* Let the boot begin to settle, watching the pad/cursor through the wait
	   instead of sleeping blind -- the user can already take control here, well
	   before the main poll loop starts, and that takeover has to cancel what we
	   were going to do. Runs with START_AT off too: this thread also owns the
	   plain snap-to-Game whenever a category left of Game is hidden, and that
	   snap must be just as interruptible as the Memory-Stick park. */
	/* PRO's row has already been committed in the background, so it needs only
	   one input/cursor sample before entering the late-slide watchdog. Other
	   CFW paths retain the historical 1.2-second settle unchanged. */
	for (i = 0; i < (pro_sync_umd_start_at ? 1 : 20); i++) {
		boot_watch_user_takeover();
		sceKernelDelayThread(60000);
	}
	if (start_at_boot_cancelled) {
		cl_focus_only_pending = 0;
		ms_park_redirect_until = 0;
		boot_focus_thread_running = 0;
		disarm_pro_sync_umd_start_at("boot-cancelled");
		return 0;
	}

	/* Exception (user spec): a movie UMD with START_AT_MEMORY_STICK off
	   keeps the native behavior -- boot lands on Video>UMD. Everything
	   else boots into Game (at Memory Stick with the flag, or at the Game
	   column's natural cursor row without it). */
	if (!start_at_ms_flag && sceUmdCheckMedium() > 0 &&
	    current_umd_is_video() > 0) {
		boot_focus_thread_running = 0;
		disarm_pro_sync_umd_start_at("movie-native-focus");
		return 0;
	}

	/* Hold Game only while boot remains untouched. The firmware slide can run
	   late, so this window catches it; the central d-pad gate terminates the
	   window on the press itself, before any possible reassertion. */
	{
		int total_visible = 8 - top_category_hidden_count;
		int slide_target = (total_visible > 5) ? 5 : total_visible - 1;
		int navigated = 0;
		/* Non-START_AT: one preemptive navigate, then a SHORT 3s fuse -- the
		   genuine bounce arrives within ~1.5s and user presses come later.
		   START_AT: the boot slide clamps focus to the rightmost visible
		   column (Network) and can fire LATE -- Categories Lite's index cache
		   delayed it to ~4s after our preemptive navigate on a PSP Go, past
		   the old 3s fuse, leaving the cursor on Network. So poll a longer,
		   faster window, but RELEASE as soon as the slide's bounce is caught
		   instead of holding the whole window and fighting the user. A "bounce"
		   is a departure to the clamp/disc target AFTER Game has settled --
		   distinct from the initial placement, and from a user pressing away
		   toward some other column. The slide bounces once; the user's own
		   presses come after and are left alone. */
		/* Both modes poll at 60ms now. Non-START_AT used to tick at 250ms,
		   which was fine when nothing read the pad -- but the takeover watch
		   runs here too, and a quick d-pad tap could fall entirely between two
		   quarter-second samples and never cancel the snap. Iteration counts
		   are scaled to keep the same wall-clock windows (~8s / ~3s). */
		int cap = start_at_ms_flag ? 133 : 50;
		int poll = 60000;
		int on_game = 0;                   /* Game has settled at least once */
		int bounces = 0;                   /* slide bounces corrected */
		/* This is the single controller poller during boot. Every press latches
		   cancellation globally and this loop exits immediately. */

		for (i = 0; i < cap; i++) {         /* START_AT ~8s @60ms, else ~3s @250ms */
			int video_disp = -1;

			if (!scene_ctx || !NavigateTopMenuFunc || hide_top_category(5))
				break;
			obj = *(u32 *)(scene_ctx + 0xA6C);
			if (!obj)
				break;
			game_disp = adjust_topitem_for_hidden_categories(5);

			/* A press alone is sufficient. Do not wait for the cursor to move and
			   do not retain any boot-slide exception after input. */
			boot_watch_user_takeover();
			if (start_at_boot_cancelled)
				break;
			if (game_disp == slide_target && !start_at_ms_flag)
				break;             /* slide already lands on Game */
			/* START_AT: the boot-time jump-to-video-disc does NOT pass
			   through the wrapped navigate callsite (hardware log: focus
			   reached Video with no `umd focus nav` line), so catch that
			   departure here too. */
			if (start_at_ms_flag && !hide_top_category(4))
				video_disp = adjust_topitem_for_hidden_categories(4);
			cur_col = *(int *)(obj + 0x338);
			/* Latch "Game>Memory Stick established" once it is truly selected. */
			if (start_at_ms_flag && cur_col == game_disp && FindMediaRowFunc &&
			    TopcatPositionFunc) {
					int msr = boot_start_at_target_row(game_disp);
				int cr = TopcatPositionFunc((void *)obj, game_disp);
				if (msr >= 0 && cr == msr) {
					boot_ms_established = 1;
				}
			}
			if (cur_col == game_disp) {
				/* The focus-only CL path has no second row worker. Once the UMD
				   transaction is settled, keep this single worker responsible for
				   placing Game on Memory Stick as well as holding the Game column. */
				if (start_at_ms_flag && cl_focus_only_start_at &&
				    FindMediaRowFunc && TopcatPositionFunc) {
					int msr = boot_start_at_target_row(game_disp);
					int cr = TopcatPositionFunc((void *)obj, game_disp);
					if (msr >= 0) {
						ms_boot_row = msr;
						if (cr != msr && xmb_interactive()) {
							if (pro_sync_umd_start_at)
								pro_sync_umd_row_step((void *)scene_ctx,
									game_disp, msr);
							else
								scroll_game_col_to_row(game_disp, msr);
						}
					}
				}
				on_game = 1;
				/* Row-hold (keeping the cursor on Memory Stick within Game) is
				   done by start_at_ms_thread. boot_focus only holds the COLUMN
				   here -- it must run its full window to catch the LATE boot
				   slide to the rightmost column (Network), so no early exit. */
			} else if (xmb_interactive()) {
				int done = navigated;   /* second nav = bounce fix */
				/* With START_AT the whole point is to always start on
				   Memory Stick, so re-assert Game from ANY column during
				   the window -- a Video UMD's disc-focus + slide can land
				   on Network (col 4, hardware log), which the narrow
				   slide_target/video_disp conditions missed. Without
				   START_AT keep the conservative one-shot: only correct
				   the slide's own clamp-target bounce so a user moving
				   elsewhere isn't fought. */
				/* Correct ONLY the boot slide -- a departure to the slide's
				   clamp target (rightmost visible) or the disc column -- plus the
				   one-time initial placement. Do NOT blanket-correct every
				   departure for START_AT: that fought the user's own moves to
				   other columns (hardware: navigating to col 3 while slide_tgt=5
				   got yanked back). The slide always clamps to slide_target, so
				   this still catches it and lands on Game>MS. */
				/* The video_disp catch is for the programmatic START_AT
				   disc-focus jump to Video, which ALWAYS happens before the user
				   touches the d-pad. Once a real press is registered
				   (boot_user_nav), a cursor sitting on video_disp is the user
				   having pressed LEFT off Game>MS onto Video -- NOT the disc focus
				   -- so do not yank them back. This was the cold-boot LEFT
				   bounceback with categories left of Game hidden (Video's displayed
				   column lands exactly on video_disp). */
				/* Adrenaline: the boot cursor drifts to an INTERMEDIATE column
				   right of Game (not the exact slide_target), which the narrow
				   slide_target/video_disp checks miss, so it took ~8s to reach
				   Game. Blanket-assert Game from ANY column until the user presses
				   -- safe here because a press now releases this watchdog
				   immediately (see the boot_user_nav break above). This makes the
				   snap onto Game>Memory Stick near-instant even with Network/PSN
				   still visible to the right. */
				int should = !navigated ||
					g_adrenaline ||
					(cur_col == slide_target &&
					 game_disp != slide_target) ||
					(video_disp >= 0 && cur_col == video_disp);

				if (should) {
					/* Count only a settled departure to the slide's clamp
					   (or the disc target): that's the boot slide, not a
					   user press toward some other column. */
					if (on_game && (cur_col == slide_target ||
							cur_col == video_disp))
						bounces++;
					/* START_AT: re-assert onto Memory Stick BY IDENTITY
					   (group 7), never the boot cursor -- which sits on
					   Resume Game until MS loads, so the old ms_boot_row/
					   cursor fallback pulled the cursor onto Resume Game.
					   Fall back to the boot-sampled row (the CL MS-category
					   case). If MS isn't known yet, SKIP the re-assert rather
					   than yank onto Resume Game. */
					if (start_at_ms_flag) {
						row = boot_start_at_target_row(game_disp);
					} else {
						row = TopcatPositionFunc ?
							TopcatPositionFunc((void *)obj,
								game_disp) : -1;
						if (row < 0)
							row = 0;
					}
					if (row >= 0) {
						if (cancel_pending_snaps_on_dpad("boot-loop-navigate"))
							break;
						xlog("FOCUS boot loop navigate from=%d to=%d row=%d i=%d",
							cur_col, game_disp, row, i);
						note_programmatic_cursor_move();
						NavigateTopMenuFunc((void *)scene_ctx,
							game_disp, row);
						note_programmatic_cursor_move();
						navigated = 1;
						on_game = 0;
						if (done && !start_at_ms_flag)
							break;
					}
				}
			}
			/* START_AT: once the boot slide's bounce is corrected, hand
			   control back so the user's own navigation isn't fought. (The
			   user-navigated release at the top of the loop is the robust one --
			   `bounces` can never trip when the slide clamps to Game itself.) */
			if (start_at_ms_flag && bounces >= START_AT_HOLD_BOUNCES)
				break;
			sceKernelDelayThread(poll);
		}
	}

	cl_focus_only_pending = 0;
	ms_park_redirect_until = 0;
	boot_focus_thread_running = 0;
	disarm_pro_sync_umd_start_at("boot-complete");
	xlog_focus_state("boot-focus-end", 0);
	return 0;
}

/* CL+START_AT with an inserted UMD must not create this worker during the
   initial item walk. Even before it moves anything, its polling competes with
   the CFW/CL media transaction at the exact load-order-sensitive point where
   PRO has crashed. The UMD select/asset wrappers start it after their native
   synchronous work returns. Boots without a UMD still start it from skip(). */
static void start_boot_focus_thread_now(const char *source)
{
	SceUID tid;

	if (!XMBIH_BOOT_ASYNC_ALLOWED || recovery_return_guard ||
	    boot_focus_thread_started ||
	    !(count_hidden_top_categories_before(5) > 0 || start_at_ms_flag))
		return;
	if (cancel_pending_snaps_on_dpad("boot-worker-start"))
		return;

	/* running before started: the boot d-pad watch reads "started && !running"
	   as "worker finished" and closes its window on it. */
	boot_focus_thread_running = 1;
	boot_focus_thread_started = 1;
	tid = xmbih_create_thread("xmbih_boot_focus",
		boot_focus_thread, 0x18, 0x1000);
	xlog("FOCUS boot worker create source=%s -> %x", source, (u32)tid);
	if (tid >= 0) {
		sceKernelStartThread(tid, 0, NULL);
	} else {
		boot_focus_thread_started = 0;
		boot_focus_thread_running = 0;
		cl_focus_only_pending = 0;
	}
}

static int start_at_ms_thread(SceSize args, void *argp)
{
	u32 obj;
	int i;
	(void)args; (void)argp;

	/* This thread owns Memory-Stick parking through the whole boot settle;
	   keep maybe_jump out of the way until we're done (cleared at the end). */
	boot_settling = 1;
	xlog_focus_state("readd-worker-start", 0);


	/* Wait for the XMB-ready signal: the scene's current top-category field
	   (obj+0x338) reaches the Game column's displayed index when Game is
	   focused, which happens just after the cursor is placed -- so re-adding
	   here keeps the cursor on Memory Stick. start_ms_game_index accounts for
	   any hidden pre-Game categories (Game is 5 only if none are hidden).
	   Poll until then, with a ~10s safety cap so a signal that never matches
	   (unexpected layout/firmware) can't spin forever or leave the items
	   hidden -- on timeout we re-add anyway; the cursor is long placed by
	   then, so it still stays on Memory Stick. */
	for (i = 0; i < 400; i++) {        /* 400 * 25ms = ~10s cap */
		if (!boot_focus_thread_running)
			cancel_pending_snaps_on_dpad("readd-scene-wait");
		if (!boot_hide_for_ms)
			break;
		/* The user navigated away before Game was ever focused: that signal
		   will never arrive, so stop waiting and re-add the hidden items now
		   rather than leaving the Game column short for the full 10s cap. */
		if (start_at_boot_cancelled)
			break;
		if (scene_ctx) {
			obj = *(u32 *)(scene_ctx + 0xA6C);
			if (obj && *(int *)(obj + 0x338) == start_ms_game_index)
				break;
		}
		sceKernelDelayThread(25000);   /* 25ms */
	}

	/* The column can report Game before its UMD/media construction has left the
	   critical section. Never mutate that list until the build flag has stayed
	   clear long enough to rule out the transient clear/re-set window. */
	if (!wait_for_xmb_boot_build_ready(!boot_focus_thread_running))
		xlog("readd worker: XMB build-ready timeout; using legacy fallback");

	/* Stop hiding, then re-add the saved copies directly -- incrementally,
	   the way a real disc/card insert adds an item -- using the container +
	   topitem captured during boot. No "media changed" re-scan, so the Game
	   row isn't rebuilt and there's no blink. (The calls route through our
	   filter via the prologue patch; boot_hide_for_ms is now clear so they
	   pass through and get added.) */
	/* Hand-off point. ms_row 0 with the cursor already on it means the boot-hide
	   did its job and nothing had to move; anything else means the landing came
	   from a park and was therefore visible. */
#ifdef XMBIH_LOG
	{
		u32 o = scene_ctx ? *(u32 *)(scene_ctx + 0xA6C) : 0;
		int gc = adjust_topitem_for_hidden_categories(5);
		xlog("boot-hide lifted: col=%d ms_row=%d cur_row=%d captured(ark=%d umd=%d gamedl=%d sd=%d)",
			o ? *(int *)(o + 0x338) : -1,
			(scene_ctx && FindMediaRowFunc) ?
				FindMediaRowFunc((void *)scene_ctx, gc, MS_MEDIA_GROUP) : -1,
			(o && TopcatPositionFunc) ?
				TopcatPositionFunc((void *)o, *(int *)(o + 0x338)) : -1,
			captured_ark_count, umd_captured, gamedl_captured,
			savedata_captured);
	}
#endif
	boot_hide_for_ms = 0;
	if (game_ctx_captured) {
		int k;
		/* Re-add the relocated ARK CFW items FIRST so they land at the TOP of
		   Game (before Game Sharing); the fixed Game items go in after them.
		   All deferred to here, after the cursor is placed, so it stays on MS. */
		for (k = 0; k < captured_ark_count; k++)
			AddVshItem((void *)game_a0, game_topitem, &captured_ark[k]);
		if (umd_captured) {
			AddVshItem((void *)game_a0, game_topitem, &captured_umd);
			refresh_current_game_top_after_replay();
		}
		if (gamedl_captured)
			AddVshItem((void *)game_a0, game_topitem, &captured_gamedl);
		if (savedata_captured)
			AddVshItem((void *)game_a0, game_topitem, &captured_savedata);
		if (savedata_ef_captured)
			AddVshItem((void *)game_a0, game_topitem, &captured_savedata_ef);
	}

	/* Record Memory Stick's display row -- the wake/reinsert park target.
	   Ask vshmain for the row by media group (MS_MEDIA_GROUP) rather than
	   sampling the cursor: on a PSP Go the Game column also carries a System
	   Storage (ef0, "msg_em") entry one row BELOW Memory Stick, and the boot
	   cursor can end up riding THAT one, so a cursor sample caught the wrong
	   row and every re-park then bounced to System Storage. FindMediaRowFunc
	   returns Memory Stick's row by identity (group 7 = msgshare_ms; group 8
	   = System Storage). Fall back to the old cursor sample only if the media
	   lookup is unavailable. */
	/* Settle window: instead of a blind wait, watch for the cursor to land on
	   Memory Stick naturally (the boot-hide usually leaves it there on non-Go)
	   and latch "established" the instant it does -- BEFORE the park below runs
	   and before an early user press can move the cursor. Otherwise the late
	   park overrides that press (hardware log: cursor reaches MS at ~t27, user
	   presses Up at ~t33 onto UMD, park still fires at ~t40 and drags back).
	   If MS never comes up under the cursor (e.g. a Go with System Storage
	   sitting under it, or a CL layout with no group-7 item), we fall through
	   with established still 0 and the park does its normal job. */
	if (scene_ctx && FindMediaRowFunc && TopcatPositionFunc) {
		int gcol0 = adjust_topitem_for_hidden_categories(5);
		int w;
		for (w = 0; w < 28; w++) {          /* ~0.85s @ 30ms */
			if (!boot_focus_thread_running)
				cancel_pending_snaps_on_dpad("readd-ms-settle");
			if (start_at_boot_cancelled)
				break;
			u32 obj0 = *(u32 *)(scene_ctx + 0xA6C);
			int msr0 = FindMediaRowFunc((void *)scene_ctx, gcol0,
				MS_MEDIA_GROUP);
			int cr0 = obj0 ? TopcatPositionFunc((void *)obj0, gcol0) : -1;
			if (msr0 >= 0 && cr0 == msr0) {
				ms_boot_row = msr0;
				boot_ms_established = 1;
				break;
			}
			sceKernelDelayThread(30000);
		}
	} else {
		sceKernelDelayThread(800000);
	}
	if (scene_ctx) {
		int gcol = adjust_topitem_for_hidden_categories(5);
		int ms_row = -1, i;

		/* POLL for Memory Stick instead of sampling once: on a Go with many
		   Game items (ARK Extras + both storages) msgshare_ms can arrive well
		   after the fixed delay, and the old single sample then fell back to the
		   boot cursor -- which sits on Resume Game -- and parked there forever
		   (group 7 never loaded in time). Wait for group 7 to appear; but a CL
		   layout has NO group-7 item (MS is a category), so bail as soon as the
		   boot cursor is off Resume Game (CL suppression already left it on the
		   MS category). */
		for (i = 0; i < 45; i++) {          /* ~4.5s cap after the 0.8s settle */
			if (!boot_focus_thread_running)
				cancel_pending_snaps_on_dpad("readd-ms-find");
			if (start_at_boot_cancelled)
				break;
			ms_row = FindMediaRowFunc ?
				FindMediaRowFunc((void *)scene_ctx, gcol, MS_MEDIA_GROUP) : -1;
			if (ms_row >= 0)
				break;
			obj = *(u32 *)(scene_ctx + 0xA6C);
			{
				int cr = (obj && TopcatPositionFunc) ?
					TopcatPositionFunc((void *)obj, gcol) : -1;
				if (cr >= 0 && !game_row_is_resume(gcol, cr))
					break;
			}
			sceKernelDelayThread(100000);
		}

		if (ms_row >= 0) {
			ms_boot_row = ms_row;
			/* Actively park onto Memory Stick. The boot cursor rode up to
			   whatever sat at row 0 (System Storage / Resume Game on a Go), so
			   it isn't on MS yet -- move it there now, but only while untouched.
			   A d-pad press cancels this park; there is no early-input exception. */
			/* Only park if the cursor hasn't already reached MS. Once
			   boot_ms_established is set (boot_focus latches it the moment
			   the cursor is on Game>MS, or we set it right below), the park's
			   job is done -- firing it again would override the user's own
			   navigation (their d-pad press can land before boot_focus's
			   coarse poll notices, so we must not rely on boot_user_nav here). */
			/* start_at_boot_cancelled: a d-pad press occurred before we got
			   here -- the user is driving now, so never park. */
			if (!boot_ms_established && !start_at_boot_cancelled) {
				scroll_game_col_to_row(gcol, ms_row);
				boot_ms_established = 1;
			}
		} else {
			obj = *(u32 *)(scene_ctx + 0xA6C);
			if (obj && TopcatPositionFunc)
				ms_boot_row = TopcatPositionFunc((void *)obj, gcol);
		}

		/* HOLD Memory Stick through the media re-registration settle. A beat
		   after the initial park the msgshare_ms cell re-registers and the
		   cursor drops onto an adjacent item (System Storage below MS, Resume
		   Game above). Re-park to MS by identity (group 7) on any drift, and
		   keep running until the column count has stopped changing (settle
		   done) AND the cursor is on MS -- don't exit on brief early stability,
		   the drift comes seconds in. */
		if (ms_row >= 0) {
			int prevc = -1, stable = 0, j;
			/* When NO categories left of Game are hidden, the XMB's native
			   snap-to-UMD fires a beat after boot and would steal focus from
			   Game>MS onto Game>UMD. In that layout the user wants Memory Stick
			   to win, so for a short window we also treat the UMD item as a
			   drift target and re-snap off it while untouched. Any d-pad press
			   terminates this hold.
			   When categories left of Game ARE hidden, keep_ms is 0 and the
			   loop keeps its normal pushback-preventing behavior (Up to UMD is
			   respected, only System Storage drift is corrected). */
			int keep_ms = (count_hidden_top_categories_before(5) == 0);
			int ms_win = keep_ms ? 40 : 0;   /* ~4s of MS-wins hold in config A */
			for (j = 0; j < 100; j++) {   /* ~10s cap */
				u32 ar, ls;
				int cnt, msr, c;
				if (!boot_focus_thread_running)
					cancel_pending_snaps_on_dpad("readd-ms-hold");
				/* Stop holding MS the instant the user navigates (once Game>MS is
				   established). A d-pad press ALWAYS short-circuits the hold -- it
				   no longer waits out the config-A MS-wins window, which was
				   snapping the cursor back to Game>MS for ~4s after the user tried
				   to move. The passive MS-wins hold (countering the native UMD snap
				   when the user is NOT pressing) is preserved by the j<ms_win gate
				   on the UMD re-snap and the natural-exit test below. */
				if (boot_user_nav && boot_ms_established)
					break;
				/* The user took control before the snap ever landed: the
				   hold (including its force-park branch below, which runs
				   precisely while MS is NOT established) must not run at all. */
				if (start_at_boot_cancelled)
					break;
				obj = *(u32 *)(scene_ctx + 0xA6C);
				ar = obj ? *(u32 *)(obj + 0x360) : 0;
				ls = ar ? *(u32 *)(ar + gcol * 4) : 0;
				cnt = ls ? *(int *)(ls + 0x330) : -1;
				msr = FindMediaRowFunc ?
					FindMediaRowFunc((void *)scene_ctx, gcol,
						MS_MEDIA_GROUP) : -1;
				c = (obj && TopcatPositionFunc) ?
					TopcatPositionFunc((void *)obj, gcol) : -1;
				/* Before the slide settles, force Memory Stick only while untouched.
				   After settle, re-park ONLY on a known drift target (System
				   Storage below MS on a Go; plus UMD in config A during the
				   MS-wins window). Up/Down to other Game items is the user
				   navigating and is left alone. */
				if (msr >= 0 && c >= 0 && c != msr) {
					int force = !boot_ms_established;
					SceVshItem *it = force ? (SceVshItem *)0 :
						game_row_item_at(gcol, c);
					/* Drift target = the System Storage block below MS. On a Go
					   with internal storage that block is a whole media group
					   (group 8): the "msg_em" root AND its game entries (gcw_*,
					   text = the game id, not "msg_em"). Match by GROUP so drift
					   onto a System-Storage game is corrected too, not just the
					   root -- otherwise the boot cursor lands on the first
					   System-Storage game and stays there. */
					if (force || (it && (((u32)it->relocate & 0xFF) == 8 ||
					    !strcmp(it->text, "msg_em") ||
					    (keep_ms && !boot_user_nav && j < ms_win &&
					     !strcmp(it->text, "msgshare_umd"))))) {
						ms_boot_row = msr;
						scroll_game_col_to_row(gcol, msr);
					}
				}
				if (cnt != prevc) {
					prevc = cnt;
					stable = 0;
				} else {
					stable++;
				}
				if (stable >= 15 && msr >= 0 && c == msr && j >= ms_win)
					break;                    /* ~1.5s settled + on MS */
				sceKernelDelayThread(100000);
			}
		}

		/* Cover the tail of the media re-registration even if the loop above
		   exited early (user navigated), then hand control to maybe_jump for
		   post-boot physical MS reinserts. */
		sceKernelDelayThread(5000000);
	}
	boot_settling = 0;
	xlog_focus_state("readd-worker-end", 0);
	return 0;
}

STMOD_HANDLER previous;

char *global_category = "Global";
char *settings_category = "Settings";
char *extras_category = "Extras";
char *photo_category = "Photo";
char *music_category = "Music";
char *video_category = "Video";
char *game_category = "Game";
char *network_category = "Network";
/* UTF-8 ® (0xC2 0xAE) -- matches the [PlayStation®Network] header in the
   shipped ini. The old value used a lone Latin-1 0xAE, which is a DIFFERENT
   byte length, so minIni's section match (which checks name length first)
   never found the section and every PSN item flag read as 0 -- nothing could
   be hidden. See cfg_psn() for the Latin-1 fallback. */
char *playstation_network_category = "PlayStation\xC2\xAENetwork";

typedef struct
{
	char icon_id[4];
	char focus_id[4];
	char unk_id[4];
	char text[0x18];
} XmbTopCategory;

static const char *top_category_names[8] = {
	"msgshare_settings",
	"msgtop_extras",
	"msgtop_photo",
	"msgtop_music",
	"msgtop_video",
	"msgshare_game",
	"msgtop_network",
	"msg_psn"
};

void ClearCaches()
{
	sceKernelDcacheWritebackAll();
	sceKernelIcacheInvalidateAll();
}

int cfg(char *category, char *fmt)
{
	return ini_getlhex(category, fmt, 0, ini_path);
}

/* Read a [PlayStation®Network] key. The ® in that section header is
   byte-fragile: the shipped ini is UTF-8 (0xC2 0xAE) but a text editor can
   re-save it Latin-1 (0xAE). Try the UTF-8 header first; if the section isn't
   found (distinguished by a -1 default), fall back to the Latin-1 header. Both
   ASCII sibling sections match fine -- only this one carries a non-ASCII char. */
int cfg_psn(char *fmt)
{
	int v = ini_getlhex(playstation_network_category, fmt, -1, ini_path);
	if (v < 0)
		v = ini_getlhex("PlayStation\xAENetwork", fmt, 0, ini_path);
	return v;
}

static int text_field_matches(const char *field, const char *name, int size)
{
	int i;

	for (i = 0; i < size; i++) {
		if (field[i] != name[i])
			return 0;
		if (name[i] == 0)
			return 1;
	}

	return 0;
}

static XmbTopCategory *find_top_category_table(u32 text_addr)
{
	char *base = (char *)text_addr;
	int limit = 0x56000 - (8 * (int)sizeof(XmbTopCategory));
	int i, j;

	for (i = 0; i < limit; i++) {
		XmbTopCategory *table = (XmbTopCategory *)(base + i);

		if (!text_field_matches(table[0].text, top_category_names[0], sizeof(table[0].text)))
			continue;

		for (j = 1; j < 8; j++) {
			if (!text_field_matches(table[j].text, top_category_names[j], sizeof(table[j].text)))
				break;
		}

		if (j == 8)
			return table;
	}

	return NULL;
}

/*
 * Extras/ARK handling:
 *   HIDE_ALL_EXTRAS = 2 is clamped to 1 by the plugin. Fully removing the
 *   Extras top category is only supported through the safe fake-region path.
 *
 *   MOVE_ARK_EXTRAS = 1 reuses the old split-routing logic, but does NOT hide
 *   Extras or its non-ARK items: Custom Firmware Settings + Plugins Manager go
 *   to PSP Settings, while the remaining ARK items go to Game.
 *
 * On a fake VSH region that already drops Extras (Latin America/Hong Kong/
 * Taiwan/Russia/China/Debug I), ARK itself moves the CFW items to Game and
 * the category list keeps its full layout, so XMBIH must NOT also count-patch
 * Extras (that would double-hide and desync the Game-item paths). We still
 * detect the region so ARK items can be routed by name independent of how
 * Extras became hidden.
 */
#define FAKE_REGION_LATIN_AMERICA  6
#define FAKE_REGION_HONGKONG       8
#define FAKE_REGION_TAIWAN         9
#define FAKE_REGION_RUSSIA       10
#define FAKE_REGION_CHINA        11
#define FAKE_REGION_DEBUG_TYPE_I 12
#define SE_CONFIG_EX_NID     0x8E426F09

typedef SEConfig *(*GetSEConfigExFunc)(SEConfig *config, int size);

static int fake_region_loaded = 0;
static int fake_region_hides_extras = 0;

static int fake_region_value_hides_extras(int vshregion)
{
	/* Regions known to drop the Extras column (kept in sync with
	   game-categories-lite). */
	return vshregion == FAKE_REGION_LATIN_AMERICA ||
	       vshregion == FAKE_REGION_HONGKONG ||
	       vshregion == FAKE_REGION_TAIWAN ||
	       vshregion == FAKE_REGION_RUSSIA ||
	       vshregion == FAKE_REGION_CHINA ||
	       vshregion == FAKE_REGION_DEBUG_TYPE_I;
}

static int extras_hidden_by_region(void)
{
	if (!fake_region_loaded) {
		GetSEConfigExFunc get_se_config_ex;

		fake_region_loaded = 1;
		/* Call sctrlSEGetConfigEx directly rather than resolving it through
		   sctrlHENFindFunction: Adrenaline <=7 exports sctrlSEGetConfigEx but
		   NOT sctrlHENFindFunction, so importing the resolver made the whole
		   PRX unloadable there (see the import audit in OnModuleStart). */
		get_se_config_ex = (GetSEConfigExFunc)sctrlSEGetConfigEx;
		if (get_se_config_ex) {
			/* Oversized buffer: PRO's real SEConfig is not the 36-byte layout
			   this header declares, and we must not overflow. */
			static u32 cfgbuf[64];
			unsigned char *b = (unsigned char *)cfgbuf;
			int ret;

			memset(cfgbuf, 0, sizeof(cfgbuf));
			ret = (int)(long)get_se_config_ex((SEConfig *)cfgbuf,
				sizeof(SEConfig));

			/* SUCCESS IS ret == 0. The header types this as returning
			   SEConfig*, so the old test `if (get_se_config_ex(...))` treated
			   success as failure and never looked at the region -- which is why
			   extras_hidden read 0 on every boot regardless of the region set.
			   Measured on PRO 2026-08-30: sizes 36..80 all returned 0 with the
			   struct populated, size 128 returned -2 (0xfffffffe). */
			if (ret == 0) {
				/* vshregion sits at BYTE OFFSET 14, not the 16 this header's
				   struct computes. Same hardware capture, with Debug I set:
				   `bytes 8-23: 0 0 0 0 0 0 12 0 ...` -- 12 is
				   FAKE_REGION_DEBUG_TYPE_I at offset 14, while offset 16 read 0.
				   Both candidates are logged so a region TOGGLE confirms which
				   one actually tracks it rather than us trusting one sample. */
				/* Byte 14 was located on PRO. ARK reports 0 there with a
				   region set, so dump a window and let the toggle show where
				   ARK actually keeps it. */
				xlog("SEConfig ok: off14=%d off16=%d", b[14], b[16]);
				xlog("SEConfig b0-15:  %d %d %d %d %d %d %d %d "
					"%d %d %d %d %d %d %d %d",
					b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7],
					b[8],b[9],b[10],b[11],b[12],b[13],b[14],b[15]);
				xlog("SEConfig b16-31: %d %d %d %d %d %d %d %d "
					"%d %d %d %d %d %d %d %d",
					b[16],b[17],b[18],b[19],b[20],b[21],b[22],b[23],
					b[24],b[25],b[26],b[27],b[28],b[29],b[30],b[31]);
				fake_region_hides_extras =
					fake_region_value_hides_extras(b[14]);
			} else {
				xlog("SEConfig FAILED ret=%x", (u32)ret);
			}
		}
	}

	return fake_region_hides_extras;
}

/* set[57]==1: relocate ARK's Extras items without hiding the Extras column. */
static int move_extra_items_mode(void)
{
	return set[57];
}

/* Extras column is gone this boot only when the active fake VSH region hides
   it. MOVE_ARK_EXTRAS does not hide it; it only changes where ARK's own
   injected items land. */
static int extras_is_hidden(void)
{
	return extras_hidden_by_region();
}

static int top_category_requested_hidden(int index)
{
	if (set[54] == 2) {
		switch (index) {
			case 0:
			case 1:
			case 2:
			case 3:
			case 4:
			case 5:
			case 6:
			case 7:
				return 1;
			default:
				return 0;
		}
	}

	switch (index) {
		case 1:
			/* Extras is NOT counted. HIDE_ALL_EXTRAS=2 is downgraded to 1 in
			   module_start, and a fake-region hide is deliberately not counted
			   either: tried on 2026-08-30 on the theory that leaving Extras
			   empty inside the runtime column count caused the PRO crash, and
			   DISPROVEN -- with it counted, hidden=4 gave used columns 0,1,2,3
			   against a count of 4 (contiguous, no hole) and the XMB still
			   crashed. Categories Lite must match this (vshitem.c
			   load_xmbih_shift): neither side counts Extras. */
			return 0;
		case 2:
			return set[2] == 2;
		case 3:
			return set[3] == 2;
		case 4:
			return set[56] == 2;
		case 5:
			return set[4] == 2;
		case 6:
			return set[5] == 2;
		case 7:
			return set[6] == 2;
	}

	return 0;
}

static int hide_top_category(int index)
{
	return top_category_requested_hidden(index);
}

/* HIDE_ALL_SETTINGS=2: Settings stays a column but is drawn blank (no icon,
   no label) and all its items are hidden. Not a hidden category: it is not
   counted, and nothing after it shifts. HIDE_ALL=2 already blanks it. */
static int settings_blanked(void)
{
	return set[0] == 2 && set[54] != 2;
}


static int get_top_category_hidden_count(void)
{
	int count = 0;
	int i;

	for (i = 0; i < 8; i++) {
		if (top_category_requested_hidden(i))
			count++;
	}

	return count;
}

static int AdjustTopCategoryCountAndGetCount(void *ctx)
{
	u32 obj;
	int count;
	int new_count;

	scene_ctx = (u32)ctx;   /* expose scene context to the START_AT_MEMORY_STICK thread */

	obj = *(u32 *)((char *)ctx + 0xA6C);
	if (!obj)
		return 0;

	count = *(int *)(obj + 0x334);
	/* The live native column count, which is the ONE input a fake VSH region is
	   expected to change (Extras removed -> 7 instead of 8) while the topitem
	   indices reaching AddVshItem stay native. Log the first few so a
	   region-hidden vs region-visible boot can be compared directly. */
#ifdef XMBIH_LOG
	{
		static int n;
		if (n < 4) {
			n++;
			xlog("topcat count: live=%d hidden=%d -> new=%d (game_disp=%d)",
				count, top_category_hidden_count,
				count - top_category_hidden_count,
				adjust_topitem_for_hidden_categories(5));
		}
	}
#endif
	if (top_category_hidden_count <= 0)
		return count;


	new_count = count - top_category_hidden_count;
	if (new_count < 1)
		new_count = 1;

	if (count > new_count) {
		if (hide_top_category(0))
			return count;

		*(int *)(obj + 0x334) = new_count;
		return new_count;
	}

	return count;
}

static void PatchTopCategories(u32 text_addr)
{
	u32 *meta0;
	u32 *meta1;
	u32 *meta2;
	XmbTopCategory *table;
	u32 filtered_meta0[8];
	u32 filtered_meta1[8];
	u32 filtered_meta2[8];
	XmbTopCategory filtered[8];
	int i;
	int out = 0;
	int changed = 0;

	if (top_category_hidden_count <= 0 && !settings_blanked()) {
		return;
	}

	table = find_top_category_table(text_addr);
	if (!table) {
		return;
	}

	/* HIDE_ALL_SETTINGS=2: Settings can't be removed (see the count trim), so
	   blank its icon and label in place. The column stays -- navigable, empty,
	   invisible -- and nothing shifts. Settings is never compacted away, so
	   the blanked entry is carried to slot 0 by the filter below. */
	if (settings_blanked())
		memset(&table[0], 0, sizeof(table[0]));

	if (top_category_hidden_count <= 0) {
		return;
	}

	/* Compact the XmbTopCategory icon/text table AND the three parallel
	   u32[8] arrays sitting immediately before it (wad11656's
	   "meta0/meta1/meta2"). These hold per-category state that vshmain
	   reads alongside the visual table when it builds each column, so they
	   must stay in lock-step with the table -- otherwise every column from
	   the hidden index onward shows one category's label/items wrapped
	   around the previous category's behaviour, which is the "everything
	   after the hidden category is broken" bug.

	   Preserve the original tail-slot meta data instead of zeroing it.
	   vshmain still performs some hardcoded lookups by original category
	   index, so those backing arrays need valid data in their original
	   slots.

	   Preserve the table tail too. Network/UMD-related firmware paths still
	   appear to resolve some per-category visual state by the original
	   pre-compaction index; leaving the original entries in the unused tail
	   is safer than blanking them. The runtime count patch trims the visible
	   category count separately, so these tail entries are not rendered. */

	meta0 = (u32 *)((char *)table - (8 * sizeof(u32) * 3));
	meta1 = (u32 *)((char *)table - (8 * sizeof(u32) * 2));
	meta2 = (u32 *)((char *)table - (8 * sizeof(u32) * 1));

	for (i = 0; i < 8; i++) {
		int hide = hide_top_category(i);
		if (hide) {
			changed = 1;
			continue;
		}

		filtered_meta0[out] = meta0[i];
		filtered_meta1[out] = meta1[i];
		filtered_meta2[out] = meta2[i];
		memcpy(&filtered[out], &table[i], sizeof(filtered[out]));
		out++;
	}

	if (!changed) {
		return;
	}

	/* Fill the unused tail slots [out..8).

	   Normally we preserve each original entry at its physical slot so
	   vshmain's hardcoded per-original-index lookups (notably network=6,
	   PSN=7) still resolve from the tail.

	   But when EXACTLY ONE category is hidden the visible range runs all the
	   way through slot 6, so PSN (original index 7) is compacted into slot 6
	   AND this tail-fill would copy the original PSN into slot 7 -- a verbatim
	   duplicate. vshmain then walks the slot-7 PSN as a phantom 8th category
	   (the doubled "psn state"), which crashes the boot. There is only one
	   tail slot in that case, so we cannot preserve both network(6) and PSN(7)
	   anyway; drop the hidden category's original into the tail instead so no
	   visible category is duplicated. (>=2 hidden keeps the original behaviour:
	   it has >=2 tail slots and never duplicates a visible category.) */
	/* Fill the unused tail slots [out..8).

	   Each original entry stays at its OWN physical slot. That deliberately
	   leaves a visible category duplicated in the tail when its original index
	   is >= out -- and that duplicate is LOAD-BEARING, not an oversight:
	   vshmain does hardcoded per-original-index lookups, and its media remover
	   is called with the hardcoded NATIVE column. With Game compacted to
	   displayed 4, `remove(native 5)` only finds Game's media because slot 5
	   still holds Game's original entry.

	   Rewriting this to place hidden originals instead (2026-08-30) broke that:
	   `remove(5)` returned 0, which forced the shifted-column removal to carry
	   the whole job, which then collided with a visible category's native slot
	   and crashed the XMB on ARK-5. Restored after the old fill was confirmed
	   clean on ARK-5 across UMD swap, UMD hover, and fake-region changes.

	   The count==1 case is the one exception, and it has its own reason: the
	   visible range then runs through slot 6, so PSN (original 7) compacts into
	   6 AND this fill would copy the original PSN into 7 -- a verbatim duplicate
	   of a VISIBLE category, which vshmain walks as a phantom 8th category and
	   crashes the boot. There is only one tail slot in that case, so drop the
	   hidden category's original there instead. */
	if (top_category_hidden_count == 1) {
		for (i = 0; i < 8 && out < 8; i++) {
			if (!hide_top_category(i))
				continue;
			filtered_meta0[out] = meta0[i];
			filtered_meta1[out] = meta1[i];
			filtered_meta2[out] = meta2[i];
			memcpy(&filtered[out], &table[i], sizeof(filtered[out]));
			out++;
		}
	} else {
		/* HIDE_ALL=2 is the exception: every slot is in the tail, and the
		   count trim never fires (Settings is among the hidden, see
		   AdjustTopCategoryCountAndGetCount), so copying the originals back
		   would redraw all eight columns unchanged -- HIDE_ALL=2 looked exactly
		   like 1 from 4390a4a on. Blank the visible table there, as 5ae4977
		   did, and keep the meta arrays for the original-index lookups. */
		int blank = set[54] == 2;

		while (out < 8) {
			filtered_meta0[out] = meta0[out];
			filtered_meta1[out] = meta1[out];
			filtered_meta2[out] = meta2[out];
			if (blank)
				memset(&filtered[out], 0, sizeof(filtered[out]));
			else
				memcpy(&filtered[out], &table[out], sizeof(filtered[out]));
			out++;
		}
	}

	memcpy(meta0, filtered_meta0, sizeof(filtered_meta0));
	memcpy(meta1, filtered_meta1, sizeof(filtered_meta1));
	memcpy(meta2, filtered_meta2, sizeof(filtered_meta2));
	memcpy(table, filtered, sizeof(filtered));
}

int skip(SceVshItem *item, int location)
{
	int idnm(char *name)
	{
		return strcmp(item->text, name);
	}


	/* Single-hide boot stabilizer. With the count==1 layout the initial XMB
	   item walk overruns vshmain's asynchronous icon/texture loading and faults
	   before the XMB appears. A brief yield per item throttles the walk so the
	   async loads drain -- count==1 only, and only for the first ~200 items (the
	   boot walk), so navigation and all other layouts are untouched. */
	{
		static volatile int boot_throttle_n;
		if (top_category_hidden_count == 1 && boot_throttle_n < 200) {
			boot_throttle_n++;
			sceKernelDelayThread(4000);
		}
	}

	/* While the inserted-UMD path owns deferred startup, sample input from the
	   synchronous item walk so a d-pad press still permanently cancels the
	   later focus worker even though that worker does not exist yet. */
	if (cl_defer_boot_focus_for_umd && cl_focus_only_pending &&
	    !boot_focus_thread_started)
		cancel_pending_snaps_on_dpad("deferred-item-walk");

	/* START_AT_MEMORY_STICK: lazily spawn the show-savedata thread the first time
	   skip() runs. skip() is called from vshmain's AddVshItem walk, i.e.
	   from vshmain's runtime context -- the same context the (working)
	   scene-dump thread was created from. Creating it from OnModuleStart
	   (much earlier) produced a thread that never ran. */
	/* On Adrenaline this item-walk context rejects a KERNEL-attr
	   sceKernelCreateThread (0x800200d3), so on Adrenaline 8/Epinephrine the
	   thread is created from PatchVshMain instead. Only use the lazy skip()
	   spawn off Adrenaline -- but "off Adrenaline" is what g_adrenaline means
	   only on 8+. On Adrenaline <=7 g_adrenaline is 0 (v7 ships no xmbctrl, so
	   nothing hijacks the AddVshItem prologue and the probe correctly reports
	   0), so THIS is the path v7 takes, and it must work there too.

	   Hence xmbih_create_thread rather than a bare sceKernelCreateThread: attr 0
	   makes a KERNEL thread, and the plugin's entry is a USER address on
	   Adrenaline (~0x09ff0000), so creation fails with ILLEGAL_ADDR and the
	   helper's PSP_THREAD_ATTR_USER retry is what gets it accepted. Attr 0 is
	   still tried first, so the real-PSP path is byte-for-byte unchanged.

	   This is why START_AT_MEMORY_STICK was inconsistent on a v7 cold boot but
	   reliable on wake: wake parks from wake_park_thread, which already used the
	   helper (as does boot_focus_thread -- which is why the column still snapped
	   to Game sometimes while the Memory-Stick park never happened), whereas the
	   owner of the boot re-add/park/hold could never be created at all.

	   Latch ms_thread_started only on SUCCESS, so a transient failure is retried
	   on a later skip() instead of silently disabling START_AT for the whole
	   boot. Bounded, so a permanently-failing create cannot spin on every one of
	   the hundreds of item adds. */
	if (XMBIH_BOOT_ASYNC_ALLOWED && !cl_focus_only_start_at &&
	    !recovery_return_guard &&
	    !g_adrenaline && start_at_ms_flag &&
	    !ms_thread_started &&
	    ms_thread_attempts < 8) {
		SceUID tid;
		ms_thread_attempts++;
		tid = xmbih_create_thread("xmbih_show_savedata",
			start_at_ms_thread, 0x18, 0x1000);
		xlog("readd thread (lazy skip ctx) attempt %d -> %x",
			ms_thread_attempts, (u32)tid);
		if (tid >= 0) {
			ms_thread_started = 1;
			sceKernelStartThread(tid, 0, NULL);
		}
	}

	/* Boot-into-Game (see boot_focus_thread): spawned from the same vshmain
	   runtime context as the thread above, for the same reason. Needed only
	   when (a) categories LEFT of Game are hidden -- the boot slide then
	   clamps right of Game unless Network/PSN are hidden too, which the
	   thread's slide-target check handles -- or (b) START_AT_MEMORY_STICK
	   is set (assert Game>MS over the boot-time jump-to-video-disc). All
	   other configs boot into Game natively. */
#ifdef XMBIH_LOG
	{
		static int decision_logged;
		if (!decision_logged &&
		    (count_hidden_top_categories_before(5) > 0 || start_at_ms_flag)) {
			decision_logged = 1;
			xlog("FOCUS boot worker decision async_allowed=%d recovery=%d pro_sync=%d hidden_before_game=%d start_ms=%d already_started=%d",
				XMBIH_BOOT_ASYNC_ALLOWED, recovery_return_guard,
				pro_sync_umd_start_at,
				count_hidden_top_categories_before(5), start_at_ms_flag,
				boot_focus_thread_started);
		}
	}
#endif
	if (!(cl_defer_boot_focus_for_umd && cl_focus_only_pending))
		start_boot_focus_thread_now("item-walk");

	/* START_AT_MEMORY_STICK boot-hide. During the boot pass, force-hide the fixed
	   Game items that precede Memory Stick (Game Sharing, Saved Data Utility,
	   and -- when a disc is inserted -- the UMD item) so the cursor lands on
	   MS. We capture a copy of each first; once the XMB is ready the post-boot
	   thread clears boot_hide_for_ms and re-adds them directly via AddVshItem
	   (see start_at_ms_thread). */
	/* A movie UMD whose Movie column is still visible belongs in Movie, so it
	   must NOT enter the START_AT_MEMORY_STICK boot-hide (which would hide it and
	   re-add it into Game). Only boot-hide the UMD when Game is its real home: a
	   game UMD, or a movie UMD with the Movie category hidden. */
	/* On Adrenaline, do NOT boot-hide any Game items. The boot-hide exists only
	   to make Memory Stick the default landing, but the active START_AT park
	   (boot_focus + scroll-to-MS) already lands the cursor there. Hiding + re-
	   adding here would (a) collapse EPI's two Saved Data Utility entries into two
	   System-Storage ones and (b) re-add Game Sharing AFTER the savedata,
	   inverting the native order. Letting everything pass through keeps EPI's
	   correct items and native ordering; the park still snaps to Memory Stick. */
	if (!g_adrenaline && boot_hide_for_ms &&
	    (!idnm("msgtop_game_savedata") || !idnm("msgtop_game_gamedl") ||
	     (!categories_lite_hook_active && !idnm("msgshare_umd") &&
	      !(current_umd_is_video() > 0 && !hide_top_category(4))))) {
		if (maybe_disable_start_at_ms_from_disc_layout(item, location))
			return 1;
		if (!idnm("msgtop_game_gamedl") && !gamedl_captured) {
			memcpy(&captured_gamedl, item, sizeof(SceVshItem));
			gamedl_captured = 1;
		}
		if (!idnm("msgtop_game_savedata")) {
			/* A PSP Go has TWO Saved Data Utility entries: Memory Stick
			   (location 5) and System Storage / ef0 (location 6). Capture
			   each into its own slot so both are re-added -- otherwise the
			   single latch dropped the ef0 one and it vanished. */
			if (location == 6) {
				if (!savedata_ef_captured) {
					memcpy(&captured_savedata_ef, item, sizeof(SceVshItem));
					savedata_ef_captured = 1;
				}
			} else if (!savedata_captured) {
				memcpy(&captured_savedata, item, sizeof(SceVshItem));
				savedata_captured = 1;
			}
		}
		if (!categories_lite_hook_active && !idnm("msgshare_umd") &&
		    !umd_captured) {
			memcpy(&captured_umd, item, sizeof(SceVshItem));
			umd_captured = 1;
		}
		/* The decisive line for "does the cursor land on Memory Stick, or move
		   there afterwards". Each of these is a Game item being withheld during
		   the boot walk so MS ends up row 0 and the cursor lands on it with no
		   visible movement (the ARK/real-PSP behaviour). No boot-hide lines in
		   the log means this path never ran and the landing is being done by a
		   visible park instead. */
		xlog("boot-hide: withholding %s (loc=%d)", item->text, location);
		return 0;
	}

	if (!idnm("msg_signup") || !idnm("msg_ps_store") || !idnm("msg_information_board")) {
	}

	if (!idnm("msg_game_hibernation")) {
	}

	if((!(
	((devkit >= FW(0x620) ? !idnm("msg_system_update") : !idnm("msgtop_sysconf_update")) && (set[7] || set[0])) ||
	(!idnm("msgtop_sysconf_usb") && (set[8] || set[0])) ||
	(!idnm("msgtop_sysconf_video") && (set[9] || set[0])) ||
	(!idnm("msgtop_sysconf_photo") && (set[10] || set[0])) ||
	(!idnm("msgtop_sysconf_console") && (set[11] || set[0])) ||
	(!idnm("msgtop_sysconf_theme") && (set[12] || set[0])) ||
	(!idnm("msgtop_sysconf_date") && (set[13] || set[0])) ||
	(!idnm("msgtop_sysconf_powersave") && (set[14] || set[0])) ||
	(!idnm("msg_bt_device_settings") && (set[15] || set[0])) ||
	(!idnm("msg_display_setting") && (set[16] || set[0])) ||
	(!idnm("msgtop_sysconf_sound") && (set[17] || set[0])) ||
	(!idnm("msgtop_sysconf_security") && (set[18] || set[0])) ||
	(!idnm("msgtop_sysconf_rss") && (set[19] || set[0])) ||
	(!idnm("msgtop_sysconf_network") && (set[20] || set[0])) ||
	(!idnm("msg_1seg") && (set[21] || set[1])) ||
	(!idnm("msg_tdmb") && (set[22] || set[1])) ||
	(!idnm("msg_bookreader") && (set[23] || set[1])) ||
	(!idnm("msg_digitalcomics") && (set[24] || set[1])) ||
	(!idnm("msg_music_unlimited") && (set[25] || set[3])) ||
	(!idnm("msg_xradar_portable") && (set[26] || set[1])) ||
	(!idnm("msgtop_camera") && (set[27] || set[2])) ||
	(!idnm("msgshare_ms") && (set[28] || set[2]) && location == 1) ||
	(!idnm("msg_em") && (set[29] || set[2]) && location == 1) ||
	(!idnm("msg_sensme_channels") && (set[30] || set[3])) ||
	(!idnm("msgshare_ms") && (set[31] || set[3]) && location == 2) ||
	(!idnm("msg_em") && (set[32] || set[3]) && location == 2) ||
	(!idnm("msgshare_ms") && (set[33] || set[56]) && location == 3) ||
	(!idnm("msg_em") && (set[34] || set[56]) && location == 3) ||
	(!idnm("msgtop_game_gamedl") && (set[35] || set[4])) ||
	(!idnm("msgtop_game_savedata") && (set[36] || set[4]) && (psp_model == 4 ? location == 5 : location == 0)) ||
	(!idnm("msgtop_game_savedata") && (set[37] || set[4]) && psp_model == 4 && location == 6) ||
	(!idnm("msg_game_hibernation") && (set[38] || set[4])) ||
	(!idnm("msgshare_ms") && (set[39] || set[4]) && location == 4) ||
	(!idnm("msg_em") && (set[40] || set[4]) && location == 4) ||
	(!idnm("msg_onlinemanual") && (set[41] || set[5])) ||
	(!idnm("msgtop_network_lftv") && (set[42] || set[5])) ||
	(!idnm("msg_skype") && (set[43] || set[5])) ||
	(!idnm("msg_ps3_connection") && (set[44] || set[5])) ||
	(!idnm("msg_internetradio") && (set[45] || set[5])) ||
	(!idnm("msgtop_network_rss") && (set[46] || set[5])) ||
	(!idnm("msgtop_network_browser") && (set[47] || set[5])) ||
	(!idnm("msg_internet_search") && (set[48] || set[5])) ||
	(!idnm("msg_psspot") && (set[49] || set[5])) ||
	(!idnm("msg_gomessenger") && (set[50] || set[5])) ||
	((!idnm("msg_signup") || !idnm("msg_account_manage")) && (set[51] || set[6])) ||
	(!idnm("msg_ps_store") && (set[52] || set[6])) ||
	(!idnm("msg_information_board") && (set[53] || set[6]))
	)) && !set[54])
		return 1;
		
	return 0;
}

static int keep_item(int loc, SceVshItem *item)
{
	return skip(item, loc);
}

static int count_hidden_top_categories_before(int topitem)
{
	int shift = 0;
	int i;

	for (i = 0; i < topitem && i < 8; i++) {
		if (hide_top_category(i))
			shift++;
	}

	return shift;
}

static int adjust_topitem_for_hidden_categories(int topitem)
{
	topitem -= count_hidden_top_categories_before(topitem);
	if (topitem < 0)
		topitem = 0;

	return topitem;
}

static int need_network_icon_prime(void)
{
	/* The lazy prime is required in three known layouts:
	   1. Network shifts left because something before it is hidden.
	   2. PSN is the only hidden top category. Network stays at slot 6 there,
	      but Remote Play still comes up blank until the column is scrolled.
	   3. Network itself is hidden: Settings > Theme Settings comes up blank
	      until it is scrolled off screen and back. Same symptom, same cure --
	      the prime only ever loads an icon the XMB is about to draw blank. */
	if (hide_top_category(6))
		return 1;

	if (count_hidden_top_categories_before(6) > 0)
		return 1;

	return top_category_hidden_count == 1 && hide_top_category(7);
}

static int is_ark_custom_item(const char *text)
{
	return !strcmp(text, "xmbmsgtop_sysconf_configuration") ||
		!strcmp(text, "xmbmsgtop_sysconf_plugins") ||
		!strcmp(text, "xmbmsgtop_custom_launcher") ||
		!strcmp(text, "xmbmsgtop_custom_app") ||
		!strcmp(text, "xmbmsgtop_150_reboot");
}

/* Per-item hide flags for ARK's injected CFW menu items (ini [Extras]).
   The text keys are identical on ARK-4 and ARK-5, so one mapping covers both.
     CUSTOM_FIRMWARE_SETTINGS -> xmbmsgtop_sysconf_configuration (set[59])
     PLUGINS_MANAGER          -> xmbmsgtop_sysconf_plugins       (set[60])
     CUSTOM_LAUNCHER          -> xmbmsgtop_custom_launcher       (set[61])
   Returns nonzero when the user has set that item to 1 (hide). */
static int is_ark_item_hidden(const char *text)
{
	/* HIDE_ALL_EXTRAS is defined as the exact equivalent of setting every
	   [Extras] key to 1, so it must take ARK's injected CFW items with it.
	   Without this only the five stock Sony entries above were dropped and the
	   Extras column survived populated purely by CFW items -- the opposite of
	   what the setting says. set[1] is read here rather than OR'd per item so
	   it also covers xmbmsgtop_custom_app and xmbmsgtop_150_reboot, which have
	   no [Extras] key of their own; this function is only ever reached for
	   is_ark_custom_item() names, so the column ends up genuinely empty.

	   =1 and =2 behave identically: module_start clamps 2 to 1 before any of
	   this runs, and neither value counts Extras as a hidden top category
	   (see top_category_requested_hidden case 1).

	   Like a per-item 1, this beats MOVE_ARK_EXTRAS -- a hidden item is removed,
	   never relocated -- which is what "everything marked 1" means. */
	if (set[1])
		return 1;

	if (!strcmp(text, "xmbmsgtop_sysconf_configuration"))
		return set[59];
	if (!strcmp(text, "xmbmsgtop_sysconf_plugins"))
		return set[60];
	if (!strcmp(text, "xmbmsgtop_custom_launcher"))
		return set[61];
	return 0;
}

static int is_game_resume_item(const char *text)
{
	return !strcmp(text, "msg_game_hibernation");
}

static int remap_ark_topitem(const char *text, int incoming_topitem, int *out_topitem);
static int is_settings_bound_ark_item(const char *text);

/* Rewrite the 3 XMB icon-layer keys. They resolve against a per-column atlas,
   so an item moved to a new column needs keys that exist there. */
static void reloc_set_icon(SceVshItem *item, const char *img, const char *sh,
	const char *gl)
{
	strcpy(item->image, img);
	strcpy(item->image_shadow, sh);
	strcpy(item->image_glow, gl);
}

/* MOVE_ARK_EXTRAS sends CFW Settings + Plugins into the Settings column, whose
   atlas differs from the Network/PSN one ARK's templates use -- repoint to
   Settings keys so they don't render as garbage. (System gear / Theme; derived
   on 6.61.) */
static void reloc_fix_settings_icon(SceVshItem *item)
{
	if (!strcmp(item->text, "xmbmsgtop_sysconf_configuration"))
		reloc_set_icon(item, "BX", "CL", "CZ");
	else if (!strcmp(item->text, "xmbmsgtop_sysconf_plugins"))
		reloc_set_icon(item, "BY", "CM", "DA");
}

static int prepare_topitem_for_item(SceVshItem *item, int incoming_topitem,
	int *out_topitem, const char *source)
{
	if (is_ark_custom_item(item->text)) {
		/* User hid this CFW item (ini [Extras]): drop it outright. This takes
		   priority over MOVE_ARK_EXTRAS -- a hidden item is never relocated,
		   just removed -- and, because we return before the boot-hide capture
		   in the filter, it's never re-added by the START_AT worker either. */
		if (is_ark_item_hidden(item->text))
			return 0;

		if (!remap_ark_topitem(item->text, incoming_topitem, out_topitem)) {
			return 0;
		}

		/* When these two items move into Settings, fix their icon keys for
		   that column's atlas. */
		if (move_extra_items_mode() && is_settings_bound_ark_item(item->text))
			reloc_fix_settings_icon(item);

		return 1;
		}

	*out_topitem = adjust_topitem_for_hidden_categories(incoming_topitem);

	if (is_game_resume_item(item->text)) {
	}

	return 1;
}

/* The two "settings-like" CFW items that MOVE_ARK_EXTRAS sends to PSP Settings. */
static int is_settings_bound_ark_item(const char *text)
{
	return !strcmp(text, "xmbmsgtop_sysconf_configuration") ||
	       !strcmp(text, "xmbmsgtop_sysconf_plugins");
}

static int remap_ark_topitem(const char *text, int incoming_topitem, int *out_topitem)
{
	/*
	 * Decide where an ARK CFW item lands. Routing is by item NAME and is
	 * checked in priority order so it works regardless of HOW (or whether)
	 * Extras is hidden -- which matters for the Russia workaround, where the
	 * region hides Extras and ARK injects the items into Game (topitem 5):
	 *
	 *  1. MOVE_ARK_EXTRAS: CFW Settings + Plugins -> PSP Settings
	 *  2. MOVE_ARK_EXTRAS: Launcher/app/reboot -> Game
	 *  3. Extras still visible, and MOVE_ARK_EXTRAS is off, and Extras-path
	 *     injection -> keep in Extras
	 *  4. destination category not visible -> drop
	 */
	if (move_extra_items_mode() && is_settings_bound_ark_item(text)) {
		if (!hide_top_category(0)) {
			/* Once moved they are Settings items, so HIDE_ALL_SETTINGS (1 or
			   2) hides them with the rest. Dropped like a per-item hide;
			   MOVE_ARK_EXTRAS=0 keeps them in Extras instead. */
			if (set[0])
				return 0;
			*out_topitem = adjust_topitem_for_hidden_categories(0);
			return 1;
		}
		/* Settings column hidden too -> fall through to Game. */
	}

	if (move_extra_items_mode()) {
		if (!hide_top_category(5)) {
			*out_topitem = adjust_topitem_for_hidden_categories(5);
			return 1;
		}
		return 0;
	}

	if (!extras_is_hidden() && incoming_topitem == 1) {
		*out_topitem = adjust_topitem_for_hidden_categories(1);
		return 1;
	}

	if (!hide_top_category(5)) {
		int base_topitem = incoming_topitem < 5 ? 5 : incoming_topitem;
		*out_topitem = adjust_topitem_for_hidden_categories(base_topitem);
		return 1;
	}

	return 0;
}

/* xmbctrl injects its CFW menu items the first time it sees one of these
   text keys ("items_added" static flag in xmbctrl flips on first match).
   If our wrapper hides any of them via skip(), xmbctrl never gets the
   item, the flag stays 0, and the CFW menus never appear. To keep them
   visible we force-forward trigger items regardless of the user's hide
   flag. The user can no longer hide GAME_SHARING / SAVED_DATA_UTILITY_MS
   / DIGITAL_COMICS / 1SEG / T-DMB / JP_BOOKREADER / X-RADAR_PORTABLE on
   ARK-5 -- that's the tradeoff. */
static int is_xmbctrl_trigger(const char *text)
{
	return  !strcmp(text, "msgtop_game_gamedl")  ||
	        !strcmp(text, "msgtop_game_savedata") ||
	        !strcmp(text, "msg_digitalcomics")    ||
	        !strcmp(text, "msg_bookreader")       ||
	        !strcmp(text, "msg_1seg")             ||
	        !strcmp(text, "msg_xradar_portable")  ||
	        !strcmp(text, "msg_tdmb");
}

int AddVshItemPatched(void *a0, int topitem, SceVshItem *item)
{
	int incoming_topitem = topitem;
	int add_topitem;


	{
		int adjusted_topitem;

		if (!prepare_topitem_for_item(item, topitem, &adjusted_topitem, "wrapper"))
			return 0;

		topitem = adjusted_topitem;
	}

	maybe_disable_start_at_ms_for_movie_boot(item, 0, topitem);
	add_topitem = should_preserve_network_topitem(incoming_topitem, topitem, item) ?
		incoming_topitem : topitem;
	if (add_topitem != topitem) {
	}

	/* START_AT_MEMORY_STICK: capture the container + Game topitem the first time we
	   see one of the items we're hiding, so the worker thread can re-add the
	   saved copies into the same place later without a re-scan.
	   NOTE: this is the location-0 (phat/slim) path. On a PSP Go, Saved Data
	   is walked via a separate call site (AddVshItemPatchedGameSavedataMs/Ef),
	   so its native context isn't captured here and it'd be re-added with Game
	   Sharing's context -- untested on Go. */
	if (boot_hide_for_ms && !game_ctx_captured &&
	    (!strcmp(item->text, "msgtop_game_gamedl") ||
	     !strcmp(item->text, "msgtop_game_savedata") ||
	     !strcmp(item->text, "msgshare_umd"))) {
		game_a0 = a0;
		game_topitem = topitem;
		game_ctx_captured = 1;
	}

	/* Force-forward only the FIRST xmbctrl trigger we see -- that flips
	   xmbctrl's items_added flag, so the CFW menu items get injected.
	   Subsequent triggers fall through to keep_item (skip()) so the user
	   can hide them. The prologue patch above, if it takes effect, also
	   filters this first trigger's forward so even it gets hidden. */
	int force_trigger = is_xmbctrl_trigger(item->text) && !xmbctrl_triggered;
	if(force_trigger) xmbctrl_triggered = 1;
	if(force_trigger || keep_item(0, item))
		{ g_from_wrapper = 1; return AddVshItem(a0, add_topitem, item); }

	return 0;
}

int AddVshItemPatchedPhoto(void *a0, int topitem, SceVshItem *item)
{
	int native = topitem;
	topitem = adjust_topitem_for_hidden_categories(topitem);
	maybe_disable_start_at_ms_for_movie_boot(item, 1, topitem);
	if (maybe_suppress_media_readd(item, 1, topitem))
		return 0;
	/* Adrenaline: forward with the NATIVE topitem so EPI-XmbControl's System-Storage
	   injector (keyed on topitem 2/3/4/5) fires for the right category. Do NOT hide
	   here: EPI only injects System Storage when msgshare_ms passes through, so
	   hiding msgshare_ms at the wrapper would make MEMORY_STICK hide System Storage
	   too. The filter (from_wrapper=0) applies MEMORY_STICK/SYSTEM_STORAGE hiding by
	   deriving the location from the native topitem, and shifts both this item and
	   EPI's injected EF item into the compacted column. */
	if (g_adrenaline)
		return AddVshItem(a0, native, item);
	int force_trigger = is_xmbctrl_trigger(item->text) && !xmbctrl_triggered;
	if(force_trigger) xmbctrl_triggered = 1;
	if(force_trigger || keep_item(1, item)) {
		g_from_wrapper = 1;
		return AddVshItem(a0, topitem, item);
	}

	return 0;
}

int AddVshItemPatchedMusic(void *a0, int topitem, SceVshItem *item)
{
	int native = topitem;
	topitem = adjust_topitem_for_hidden_categories(topitem);
	maybe_disable_start_at_ms_for_movie_boot(item, 2, topitem);
	if (maybe_suppress_media_readd(item, 2, topitem))
		return 0;
	if (g_adrenaline)   /* always forward; filter hides (see Photo wrapper) */
		return AddVshItem(a0, native, item);
	int force_trigger = is_xmbctrl_trigger(item->text) && !xmbctrl_triggered;
	if(force_trigger) xmbctrl_triggered = 1;
	if(force_trigger || keep_item(2, item)) {
		g_from_wrapper = 1;
		return AddVshItem(a0, topitem, item);
	}

	return 0;
}

int AddVshItemPatchedVideo(void *a0, int topitem, SceVshItem *item)
{
	int native = topitem;
	topitem = adjust_topitem_for_hidden_categories(topitem);
	maybe_disable_start_at_ms_for_movie_boot(item, 3, topitem);
	if (maybe_suppress_media_readd(item, 3, topitem))
		return 0;
	if (g_adrenaline)   /* always forward; filter hides (see Photo wrapper) */
		return AddVshItem(a0, native, item);
	int force_trigger = is_xmbctrl_trigger(item->text) && !xmbctrl_triggered;
	if(force_trigger) xmbctrl_triggered = 1;
	if(force_trigger || keep_item(3, item)) {
		g_from_wrapper = 1;
		return AddVshItem(a0, topitem, item);
	}

	return 0;
}

int AddVshItemPatchedGame(void *a0, int topitem, SceVshItem *item)
{
	int native = topitem;
	topitem = adjust_topitem_for_hidden_categories(topitem);
	maybe_disable_start_at_ms_for_movie_boot(item, 4, topitem);
	if (maybe_suppress_media_readd(item, 4, topitem))
		return 0;
	if (g_adrenaline)   /* always forward; filter hides (see Photo wrapper) */
		return AddVshItem(a0, native, item);
	int force_trigger = is_xmbctrl_trigger(item->text) && !xmbctrl_triggered;
	if(force_trigger) xmbctrl_triggered = 1;
	if(force_trigger || keep_item(4, item)) {
		g_from_wrapper = 1;
		return AddVshItem(a0, topitem, item);
	}

	return 0;
}

int AddVshItemPatchedGameSavedataMs(void *a0, int topitem, SceVshItem *item)
{
	topitem = adjust_topitem_for_hidden_categories(topitem);
	maybe_disable_start_at_ms_for_movie_boot(item, 5, topitem);
	if (maybe_suppress_media_readd(item, 5, topitem))
		return 0;
	int force_trigger = is_xmbctrl_trigger(item->text) && !xmbctrl_triggered;
	if(force_trigger) xmbctrl_triggered = 1;
	if(force_trigger || keep_item(5, item))
		{ g_from_wrapper = 1; return AddVshItem(a0, topitem, item); }

	return 0;
}

int AddVshItemPatchedGameSavedataEf(void *a0, int topitem, SceVshItem *item)
{
	topitem = adjust_topitem_for_hidden_categories(topitem);
	maybe_disable_start_at_ms_for_movie_boot(item, 6, topitem);
	if (maybe_suppress_media_readd(item, 6, topitem))
		return 0;
	int force_trigger = is_xmbctrl_trigger(item->text) && !xmbctrl_triggered;
	if(force_trigger) xmbctrl_triggered = 1;
	if(force_trigger || keep_item(6, item))
		{ g_from_wrapper = 1; return AddVshItem(a0, topitem, item); }

	return 0;
}

/* The trimmed top-category wrappers above do not cover vshmain's dedicated UMD
   preview add/select helpers, so when categories left of Game are hidden with
   mode 2 those paths still use the original untrimmed indices. Patch the 6.60
   UMD-specific callsites too so physical Game/Movie UMD entries shift left in
   lock-step with the visible top-category layout. */
static int UmdVideoAddPatchedRet(void *a0, int topitem, SceVshItem *item)
{
	int adjusted_topitem = adjust_topitem_for_hidden_categories(topitem);
	int ret;
	xlog("UMD video add enter a0=%x native=%d adj=%d item=%x text=%s",
		(u32)a0, topitem, adjusted_topitem, (u32)item,
		item ? item->text : "(null)");

	if (maybe_defer_boot_umd_add(a0, adjusted_topitem, item)) {
		xlog("UMD video add deferred");
		return 0;
	}
	if (maybe_suppress_media_readd(item, 3, adjusted_topitem)) {
		xlog("UMD video add suppressed");
		return 0;
	}

	g_from_wrapper = 1;
	xlog("UMD video add calling next=%x", (u32)AddVshItem);
	ret = AddVshItem(a0, adjusted_topitem, item);
	begin_boot_umd_activity();
	xlog("UMD video add returned %d", ret);
	return ret;
}

static int UmdGameAddPatchedRet(void *a0, int topitem, SceVshItem *item)
{
	int adjusted_topitem = adjust_topitem_for_hidden_categories(topitem);
	int ret;
	xlog("UMD game add enter a0=%x native=%d adj=%d item=%x text=%s",
		(u32)a0, topitem, adjusted_topitem, (u32)item,
		item ? item->text : "(null)");

	if (maybe_defer_boot_umd_add(a0, adjusted_topitem, item)) {
		xlog("UMD game add deferred");
		return 0;
	}
	if (maybe_suppress_media_readd(item, 4, adjusted_topitem)) {
		xlog("UMD game add suppressed");
		return 0;
	}

	g_from_wrapper = 1;
	xlog("UMD game add calling next=%x", (u32)AddVshItem);
	ret = AddVshItem(a0, adjusted_topitem, item);
	begin_boot_umd_activity();
	xlog("UMD game add returned %d", ret);
	return ret;
}

static int UmdVideoSelectShiftPatched(void *ctx, int topitem)
{
	int adj = adjust_topitem_for_hidden_categories(topitem);
	int ret;
	const char *why;
	if (cl_focus_only_start_at && cl_focus_only_pending &&
	    !cancel_pending_snaps_on_dpad("cl-video-select")) {
		xlog("UMD video select suppressed for CL START_AT ctx=%x native=%d",
			(u32)ctx, topitem);
		cl_boot_umd_select_suppressed = 1;
		note_boot_umd_activity();
		if (cl_boot_ms_row_registered)
			start_boot_focus_thread_now("cl-video-select+ms");
		else
			xlog("FOCUS boot worker waiting for CL MS row after video select");
		return 0;
	}
	why = boot_umd_select_suppressed();
	if (why) {
		xlog("UMD video select suppressed: %s ctx=%x native=%d", why,
			(u32)ctx, topitem);
		note_boot_umd_activity();
		return 0;
	}
	xlog("UMD video select enter ctx=%x native=%d adj=%d fn=%x",
		(u32)ctx, topitem, adj, (u32)TopcatSelectShiftedFunc);
	ret = TopcatSelectShiftedFunc(ctx, adj, topitem);
	note_boot_umd_activity();
	if (cl_defer_boot_focus_for_umd)
		start_boot_focus_thread_now("video-select-return");
	xlog("UMD video select returned %d", ret);
	return ret;
}

static int UmdGameSelectShiftPatched(void *ctx, int topitem)
{
	const char *why;

	/* Both LME and PRO can return 1 from the native Game-UMD select and then
	   spin through the position callsites below while CL's synthetic rows are
	   still settling. The return is timing-dependent (PRO has produced both 0
	   and 1 on hardware), so firmware identity is not a safe discriminator.
	   START_AT does not want UMD focus anyway: while the one-shot CL boot owner
	   is pending, leave the UMD row registered but skip only this native focus
	   request. Normal post-boot insertion is restored when the owner disarms. */
	if (cl_focus_only_start_at && cl_focus_only_pending &&
	    !cancel_pending_snaps_on_dpad("cl-game-select")) {
		xlog("UMD game select suppressed for CL START_AT ctx=%x native=%d",
			(u32)ctx, topitem);
		cl_boot_umd_select_suppressed = 1;
		note_boot_umd_activity();
		if (cl_boot_ms_row_registered)
			start_boot_focus_thread_now("cl-game-select+ms");
		else
			xlog("FOCUS boot worker waiting for CL MS row after game select");
		return 0;
	}
	why = boot_umd_select_suppressed();
	if (why) {
		xlog("UMD game select suppressed: %s ctx=%x native=%d", why,
			(u32)ctx, topitem);
		note_boot_umd_activity();
		return 0;
	}
	if (should_suppress_umd_select_route(topitem)) {
		xlog("UMD game select suppressed ctx=%x native=%d", (u32)ctx, topitem);
		note_boot_umd_activity();
		if (cl_defer_boot_focus_for_umd)
			start_boot_focus_thread_now("game-select-layout-suppress");
		return 0;
	}
	{
		int adj = adjust_topitem_for_hidden_categories(topitem);
		int ret;
		xlog("UMD game select enter ctx=%x native=%d adj=%d fn=%x",
			(u32)ctx, topitem, adj, (u32)TopcatSelectShiftedFunc);
		ret = TopcatSelectShiftedFunc(ctx, adj, topitem);
		note_boot_umd_activity();
		if (cl_defer_boot_focus_for_umd)
			start_boot_focus_thread_now("game-select-return");
		xlog("UMD game select returned %d", ret);
		return ret;
	}
}

static int UmdTopcatPositionShiftPatched(void *obj, int topitem)
{
	static int log_calls;
	static int last_ret = -999;
	int adjusted_topitem = adjust_topitem_for_hidden_categories(topitem);
	int ret;

	ret = TopcatPositionFunc(obj, adjusted_topitem);
	/* This is a hot animation/polling callsite. Logging and fsyncing every read
	   can itself prevent the animation from settling, so retain only the first
	   few samples and subsequent state changes. A position read is passive and
	   must not extend the UMD-mutation quiet timer. */
	if (log_calls < 8 || ret != last_ret)
		xlog("UMD position sample=%d obj=%x native=%d adj=%d ret=%d fn=%x",
			log_calls, (u32)obj, topitem, adjusted_topitem, ret,
			(u32)TopcatPositionFunc);
	log_calls++;
	last_ret = ret;
	return ret;
}

/* FIX: force ICON0 (asset 2) to report "needs loading" in the compacted layout
   so the disc-preview refresh actually attempts the real load instead of
   skipping it on a stale state slot. Re-fires each refresh until it sticks. */
static int DiscAssetNeededWrap(void *ctx, int asset)
{
	int ret;
#ifdef XMBIH_LOG
	/* RATE-LIMITED. This wrap runs PER FRAME while a category is hidden (the
	   clear+reload churn the blank-ICON0 workaround depends on), and every xlog
	   is a Memory Stick write. Logging it unthrottled buries the log and slows
	   the very path being traced. First few only. */
	static int asset_log_n;
	int log_this = (asset_log_n < 12);
	if (log_this) {
		asset_log_n++;
		xlog("UMD asset enter ctx=%x asset=%d fn=%x", (u32)ctx, asset,
			(u32)DiscAssetNeeded);
	}
#endif
	ret = DiscAssetNeeded(ctx, asset);
#ifdef XMBIH_LOG
	if (log_this)
		xlog("UMD asset original returned %d", ret);
#endif
	if (cl_defer_boot_focus_for_umd &&
	    (!cl_boot_umd_select_suppressed || cl_boot_ms_row_registered))
		start_boot_focus_thread_now("disc-asset");
	/* Guaranteed PRO synchronous START_AT trigger: these callbacks begin only
	   after the UMD and Categories Lite rows have both finished registering. */
	try_pro_sync_umd_start_at(ctx, "asset");
	if (asset == 2 && top_category_hidden_count > 0 && ret != 0) {
		if (ClearDiscAsset) {
#ifdef XMBIH_LOG
			if (log_this)
				xlog("UMD asset clearing ctx=%x asset=%d fn=%x",
					(u32)ctx, asset, (u32)ClearDiscAsset);
#endif
			ClearDiscAsset(ctx, asset);
		}
		note_boot_umd_activity();
		return 0;
	}
	note_boot_umd_activity();
	return ret;
}

/* Wrap vshmain's media remover so a compacted layout also clears the shifted
   column. The callers pass hardcoded NATIVE columns; the item actually sits at
   adjust_topitem_for_hidden_categories(native), so remove there too. Catches
   every removal path (full clear, per-eject UMD/MS) since they all funnel here.
   Runs on vshmain's own thread (same context as the native removal). */
#ifndef XMBIH_ISOLATE_NO_MEDIA_REMOVE
static int RemoveMediaShiftWrap(void *ctx, int topitem, int group)
{
	int ret;
	xlog("media remove enter ctx=%x native=%d group=%d fn=%x", (u32)ctx,
		topitem, group, (u32)RemoveMediaByRelocate);
	ret = RemoveMediaByRelocate(ctx, topitem, group);
	xlog("media remove native returned %d", ret);
	if (ctx && top_category_hidden_count > 0) {
		int adj = adjust_topitem_for_hidden_categories(topitem);
		/* Strike the shifted column too. `adj` is a displayed index handed to a
		   function whose callers pass native ones, which looks wrong -- but it is
		   required: after compaction the item lives at the displayed index, and
		   vshmain's own remover, called with the hardcoded native column, finds
		   the item only because the tail fill below leaves each original entry at
		   its own slot. Skipping this call on a "collision" with a visible
		   category was tried 2026-08-30 and caused Game>Memory Stick to duplicate
		   on every wake-from-sleep and USB exit: the native removal returned 0
		   and nothing else struck the item. */
		if (adj != topitem) {
			int r2;
			xlog("media remove shifted calling adj=%d group=%d", adj, group);
			r2 = RemoveMediaByRelocate(ctx, adj, group);
			xlog("media remove shifted returned %d", r2);
			if (r2 > 0)
				ret += r2;
		}
	}
	return ret;
}
#endif


static int NetworkDispatchPatched(void *ctx, int a1, int a2, int a3)
{
	int t0_arg;
	int mapped_a3 = a3;
	int adjusted_network_topitem;
	int ret;

	asm volatile("move %0, $t0" : "=r"(t0_arg));

	adjusted_network_topitem = adjust_topitem_for_hidden_categories(6);

	if (!hide_top_category(6) &&
	    count_hidden_top_categories_before(6) > 0 &&
	    a3 == adjusted_network_topitem) {
		mapped_a3 = 6;
	}

	/* Single-hide: PSN's visible column equals Network's native index 6, so the
	   stock handler FUN_0002df34 (hardcoded: param_4==6 -> Network table, and if
	   param_2/a1==6 -> the col-6 network scroll FUN_0002ddbc) would treat the PSN
	   column and a PSN-resting cursor as Network -- running the network scroll on
	   PSN's stale state and freezing during navigation. Remap PSN's visible
	   position to its native index 7 (which FUN_0002df34 ignores) in both the
	   cursor (a1) and target (a3) so the network block is skipped for PSN. */
	if (top_category_hidden_count == 1) {
		int psn_visible = adjust_topitem_for_hidden_categories(7);

		if (a3 == psn_visible)
			mapped_a3 = 7;
		if (a1 == psn_visible)
			a1 = 7;
	}

	/* jalr into vshmain clobbers every caller-saved register. Declare them ALL
	   (esp. $ra -- the return address -- and $t/$a/$v1/$at) so the compiler does
	   not keep a live value in any of them across this block. The previous list
	   ("memory" only) let the compiler cache values in caller-saved regs that the
	   call destroyed, wedging vshmain on the theme-rebuild path at count>0. Inputs
	   are forced into callee-saved regs, which the call preserves. $v0 is NOT
	   clobbered: it carries the return we immediately capture into %0. */
	asm volatile(
		"move $a0, %1\n"
		"move $a1, %2\n"
		"move $a2, %3\n"
		"move $a3, %4\n"
		"move $t0, %5\n"
		"jalr %6\n"
		"nop\n"
		"move %0, $v0\n"
		: "=r"(ret)
		: "r"(ctx), "r"(a1), "r"(a2), "r"(mapped_a3), "r"(t0_arg),
		  "r"(NetworkDispatchFunc)
		: "memory", "at", "v1", "a0", "a1", "a2", "a3",
		  "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7", "t8", "t9",
		  "ra");

	return ret;
}


static int IconGetTexWrap(void *buf, void *atlas, void *entry)
{
	u32 off = (u32)entry - (u32)atlas;
	u32 entry_addr = (u32)entry;
	void *record = 0;
	u32 mod;
	int loaded = *(int *)((char *)entry + 0x18);


	/* Learn the icon plane layout from the live atlas. The visible-icon priming
	   below depends on the icon_layout_* globals populated here, so this runs
	   unconditionally -- without it the network category icons stay invisible. */
	if (loaded == 0) {
		if (icon_layout_atlas != (u32)atlas) {
			icon_layout_atlas = (u32)atlas;
			icon_layout_main_mod = -1;
			icon_layout_shadow_mod = -1;
			icon_layout_glow_mod = -1;
			icon_layout_prev2_off = 0;
			icon_layout_prev1_off = 0;
		}
		if (icon_layout_prev1_off == off - 0x1C &&
		    icon_layout_prev2_off == off - 0x38 &&
		    icon_layout_main_mod < 0) {
			icon_layout_main_mod = icon_layout_prev2_off % 0x58;
			icon_layout_shadow_mod = icon_layout_prev1_off % 0x58;
			icon_layout_glow_mod = off % 0x58;
		}
		icon_layout_prev2_off = icon_layout_prev1_off;
		icon_layout_prev1_off = off;
	}

	/* The visible icon resolver receives one 0x1C plane block (main/shadow/glow)
	   from a larger 0x58 icon record. Learn that plane layout directly from the
	   live atlas, then lazily ask the stock ensure helper to load the containing
	   record whenever the renderer hits a blank entry. This avoids depending on
	   the wrong global base pointer that the earlier attempt used. */
	if (vsh_text_addr &&
	    EnsureIconEntryFunc &&
	    need_network_icon_prime() &&
	    *(int *)((char *)entry + 0x18) == 0 &&
	    icon_layout_atlas == (u32)atlas &&
	    icon_layout_main_mod >= 0) {
		mod = off % 0x58;
		if (mod == (u32)icon_layout_main_mod)
			record = (void *)(entry_addr - 0x04);
		else if (mod == (u32)icon_layout_shadow_mod)
			record = (void *)(entry_addr - 0x20);
		else if (mod == (u32)icon_layout_glow_mod)
			record = (void *)(entry_addr - 0x3C);

		if (record) {
			EnsureIconEntryFunc(atlas, record);
		}
	}

	return IconGetTex(buf, atlas, entry);
}


/* True if `insn` transfers control, i.e. has a delay slot. Used to decide
   whether the two words we relocate out of the AddVshItem prologue can safely
   be followed by our trampoline's `j back+8`: a jump landing in another
   jump's delay slot is architecturally undefined on MIPS, which is how a
   foreign lui/jr-style hook turns our prologue patch into a boot crash. */
static int mips_is_branch(u32 insn)
{
	u32 op = insn >> 26;

	if (op == 0x02 || op == 0x03)            /* J, JAL */
		return 1;
	if (op == 0x01)                          /* REGIMM: BLTZ/BGEZ/BLTZAL/... */
		return 1;
	if (op >= 0x04 && op <= 0x07)            /* BEQ/BNE/BLEZ/BGTZ */
		return 1;
	if (op >= 0x14 && op <= 0x17)            /* BEQL/BNEL/BLEZL/BGTZL */
		return 1;
	if (op == 0x00) {                        /* SPECIAL */
		u32 funct = insn & 0x3F;
		if (funct == 0x08 || funct == 0x09)  /* JR, JALR */
			return 1;
	}
	if ((op == 0x10 || op == 0x11 || op == 0x12) &&
	    ((insn >> 21) & 0x1F) == 0x08)       /* BC0/BC1/BC2 cond. branches */
		return 1;
	return 0;
}

void PatchVshMain(u32 text_addr)
{
	int prologue_relocatable;
	int adrenaline_present = 0;
	int categories_lite_hook = 0;
	int categories_lite_matches = 0;
	u32 preexisting_hook_target = 0;
	u32 categories_lite_stub = 0;
	u32 categories_lite_saved0 = 0;
	u32 categories_lite_saved1 = 0;
	/* Adrenaline (PSP-emu on PS Vita) ships a CEF whose XMB patcher HIJACKs the
	   AddVshItem prologue at text_addr+0x22648 -- the SAME address our Layer-2
	   prologue patch targets (patch[0]). On real ARK, xmbctrl patches the
	   CALLSITE instead, so the two coexist; on Adrenaline both own the prologue
	   and g_adrenaline switches us to the chokepoint-only behavior that keeps
	   them from colliding.

	   Detect that by MODULE NAME for a CEF that patches AFTER us (nothing is
	   observable in memory yet at this point), and by the PROLOGUE ITSELF for
	   one that patches BEFORE us. Either detector firing is enough.

	   "EPI-XmbControl" is Epinephrine's module (Adrenaline 8+, confirmed against
	   cef/core/xmbctrl/src/main.c on isage/Adrenaline master). Adrenaline <=7
	   has NO xmbctrl in its tree at all -- so g_adrenaline=0 there is CORRECT,
	   and the name list needs no v7 entry. Do NOT add Total_Noob's standalone
	   "XMBControl"/xmbctrl plugin here either: on real ARK that one patches
	   CALLSITES and must keep the real-PSP path. */
	/* Detector two: read the prologue. A CEF that patched BEFORE us has already
	   planted a J/JAL there, which no stock vshmain has. Categories Lite plants
	   the same kind of hook on ARK, so a target inside its recorded module range
	   is explicitly excluded; every other pre-existing owner still selects the
	   CEF behavior.

	   Then decide whether our own prologue patch is SAFE to install. We relocate
	   words [0] and [1] into add_vsh_trampoline and append `j real+8`. That is
	   fine for a stock prologue, and fine for a plain `j handler` + nop hook
	   (the clone just tail-jumps into that handler, which runs the real prologue
	   from its own trampoline). It is NOT fine when word [1] is itself a control
	   transfer -- the classic `lui at,hi / jr at / nop` hook -- because our
	   appended `j` then sits in that jr's delay slot: undefined, and it faults
	   during the boot item walk before the XMB ever renders. In that case skip
	   Layer 2 entirely and run on the callsite wrappers alone. Losing item
	   compaction beats not booting. */
	{
		u32 real_addvsh = text_addr + patch[0];
		u32 w0 = _lw(real_addvsh);
		u32 w1 = _lw(real_addvsh + 4);
		u32 op0 = w0 >> 26;
		int hooked = (op0 == 0x02 || op0 == 0x03);
		/* A function entry. Every 6.x vshmain AddVshItem opens by making its
		   stack frame -- `addiu sp,sp,-N` (6.60: 27bdffc0, verified against
		   flash0's vshmain at 0x22648). */
		int entry = ((w0 & 0xFFFF0000) == 0x27BD0000) && (w0 & 0x8000);

		/* VALIDATE THE OFFSET MAP BEFORE WRITING ANYTHING. patch[] is selected
		   from sceKernelDevkitVersion(), which is a claim about the FIRMWARE --
		   not proof about the vshmain actually mapped in front of us. A CEF that
		   reports one version while running another firmware's vshmain (or any
		   build we have no table for) sends every text_addr+0xNNNN into the
		   middle of unrelated code, and MAKE_CALL then plants jumps there: the
		   XMB faults during the boot item walk, before it ever renders.
		   So: if patch[0] is neither a function entry nor an existing hook, the
		   map is wrong for this vshmain -- bail out and patch NOTHING. The
		   plugin does nothing instead of bricking the boot, which is the correct
		   failure mode and is what makes adding LME/PRO/future CEFs safe to try:
		   a wrong table degrades to inert rather than to a crash. */
		xlog("PatchVshMain: text=%x prologue w0=%x w1=%x entry=%d hooked=%d",
			text_addr, w0, w1, entry, hooked);

		if (!entry && !hooked) {
			xlog("OFFSET MAP MISMATCH -> patching nothing");
			return;
		}

		if (hooked) {
			preexisting_hook_target = addvsh_jump_target(real_addvsh, w0);
			write_chain_probe(real_addvsh, w0, w1,
				preexisting_hook_target);
			categories_lite_hook = inspect_categories_lite_hook(real_addvsh,
				preexisting_hook_target, &categories_lite_stub,
				&categories_lite_saved0, &categories_lite_saved1,
				&categories_lite_matches);
			if (!categories_lite_hook) {
				/* An unrecognised prologue owner is NOT proof of Adrenaline.
				   We already identify the CFW positively at module_start
				   (g_ark_cfw from the ARK config magic, g_pro_cfw from the HEN
				   version), and on any of those the answer is simply "no".

				   This inference used to fire whenever inspect_categories_lite_hook
				   failed -- and that check is a hardcoded signature of Categories
				   Lite's COMPILED prologue (frame setup + saved-register offsets).
				   Any CL rebuild that changes that function's stack frame breaks
				   the match, and XMBIH then decides a native CFW is Adrenaline and
				   switches the whole item/focus path over. Hardware, PRO 2026-08-30:
				   a CL rebuild moved its frame from -40 to -80, giving
				   `g_adrenaline=1 cl_hook=0` on PRO and killing
				   START_AT_MEMORY_STICK. Gate on the CFW we actually detected, so
				   a stale signature degrades to "unknown owner" instead of
				   "wrong firmware". */
				if (!g_pro_cfw && !g_ark_cfw)
					adrenaline_present = 1;
				else
					xlog("unrecognised prologue owner on native CFW "
						"(ark=%d pro=%d) -> NOT Adrenaline",
						g_ark_cfw, g_pro_cfw);
			} else if (categories_lite_matches == 1 &&
			           ((categories_lite_saved0 >> 26) == 0x02 ||
			            (categories_lite_saved0 >> 26) == 0x03)) {
				/* CL covered another prologue hook. Preserve the CEF-style
				   routing that underlying owner requires. */
				adrenaline_present = 1;
			}
		}

#ifdef XMBIH_LOG
		if (categories_lite_hook) {
			u32 cl_underlying = 0;

			if (categories_lite_matches == 1 &&
			    (categories_lite_saved0 >> 26) >= 0x02 &&
			    (categories_lite_saved0 >> 26) <= 0x03)
				cl_underlying = addvsh_jump_target(categories_lite_stub,
					categories_lite_saved0);
			xlog("CL chain: matches=%d stub=%x saved0=%x saved1=%x underlying=%x",
				categories_lite_matches, categories_lite_stub,
				categories_lite_saved0, categories_lite_saved1,
				cl_underlying);
		}
#endif
		prologue_relocatable = !mips_is_branch(w1);
	}

	categories_lite_hook_active = categories_lite_hook;
	{
		int umd_medium = sceUmdCheckMedium();
		pro_sync_umd_start_at = categories_lite_hook_active &&
			start_at_ms_flag && g_pro_cfw && umd_medium > 0;
		xlog("UMD PRO sync decision: cl=%d start_ms=%d pro=%d medium=%d enabled=%d",
			categories_lite_hook_active, start_at_ms_flag, g_pro_cfw,
			umd_medium, pro_sync_umd_start_at);
	}
	/* NOT gated on Categories Lite. The fault this mode avoids is the NATIVE
	   Game-UMD select spinning through the position callsites (see
	   UmdGameSelectShiftPatched) -- which, as the comment there says, is
	   timing-dependent on both LME and PRO and has nothing to do with CL. CL
	   presence was simply the condition under which it was first reproduced;
	   gating on it fixed the CL path and left the CL-off path running the exact
	   code that crashes. Hardware, 2026-08-28: xmbih.prx works with CL ON and
	   crashes with CL OFF, same binary, same firmware, a category left of Game
	   hidden and a UMD inserted -- the CL-off path never armed the suppression.
	   The real condition is "START_AT is going to move focus anyway", so ask
	   that instead. (The cl_ prefixes below are historical names.) */
	cl_focus_only_start_at = start_at_ms_flag && !g_ark_cfw;
	cl_defer_boot_focus_for_umd = cl_focus_only_start_at &&
		sceUmdCheckMedium() > 0;
	if (cl_focus_only_start_at) {
		/* On non-ARK CFW, do not withhold or asynchronously replay Game rows.
		   The single focus worker waits for the native media transaction and then
		   performs START_AT without racing the CFW's UMD/ISO startup. */
		boot_hide_for_ms = 0;
		cl_focus_only_pending = 1;
	}
	xlog("START_AT mode: cl=%d ark=%d pro=%d focus_only=%d defer_umd=%d boot_hide=%d",
		categories_lite_hook_active, g_ark_cfw, g_pro_cfw,
		cl_focus_only_start_at, cl_defer_boot_focus_for_umd,
		boot_hide_for_ms);
	g_adrenaline = adrenaline_present;
	xlog("cfw probe: g_adrenaline=%d cl_hook=%d pro_sync_umd=%d owner=%x cl_base=%x cl_size=%x reloc=%d",
		g_adrenaline, categories_lite_hook, pro_sync_umd_start_at,
		preexisting_hook_target,
		categories_lite_text_addr, categories_lite_text_size,
		prologue_relocatable);


	vsh_text_addr = text_addr;

	/* Capture whatever the patch[1] JAL currently points at -- the real
	   AddVshItem on stock firmware, or xmbctrl's wrapper on ARK-5/ARK-4
	   (because OnModuleStart has already chained to `previous` before us,
	   so xmbctrl has finished patching). All our wrappers call this
	   pointer, so xmbctrl's CFW item injection stays in the chain. */
	{
		u32 site = text_addr + patch[1];
		u32 jal  = _lw(site);
		AddVshItem = (void *)(((jal & 0x03FFFFFF) << 2) | (site & 0xF0000000));
	}


	/* Prologue-patch the real AddVshItem (Layer 2). Filters xmbctrl's
	   forwarded trigger item so even the first trigger is hideable.
	   Applied on Adrenaline too: EPI-XmbControl HIJACKs this same prologue but
	   does so AFTER us, capturing our jump into its trampoline, so the two chain
	   (EPI wrapper -> our filter -> real) rather than collide. Skipping it broke
	   item column-compaction, so it must run. */
	xmbctrl_triggered = 0;
	if (prologue_relocatable) {
		u32 real_addvsh = text_addr + patch[0];
		add_vsh_trampoline[0] = _lw(real_addvsh);
		add_vsh_trampoline[1] = _lw(real_addvsh + 4);
		add_vsh_trampoline[2] = 0x08000000 | (((real_addvsh + 8) >> 2) & 0x03FFFFFF);
		add_vsh_trampoline[3] = 0;

		_sw(0x08000000 | (((u32)AddVshItemFilter >> 2) & 0x03FFFFFF), real_addvsh);
		_sw(0, real_addvsh + 4);
	}

	/* Permanently items */
	xlog("prologue patch %s; patching callsite patch1",
		prologue_relocatable ? "applied" : "SKIPPED");
	MAKE_CALL(text_addr + patch[1], AddVshItemPatched);

	if (topcat_count_patch) {
		/* Instruction replacement, not a callsite: this overwrites
		   `lw v1,0xA6C(s2)` and puts `move a0,s2` in the delay slot. Tell the
		   DIAG audit so it does not report the non-JAL target as a bad site. */
#ifdef XMBIH_LOG
		xlog_patch_expect_nonjal = 1;
#endif
		MAKE_CALL(text_addr + topcat_count_patch, AdjustTopCategoryCountAndGetCount);
#ifdef XMBIH_LOG
		xlog_patch_expect_nonjal = 0;
#endif
		_sw(0x02402021, text_addr + topcat_count_patch + 4);
	}

	/* 6.60 and 6.61 share one vshmain offset map (see the switch in
	   module_start): everything below was measured on 6.61. */
	if (devkit == FW(0x660) || devkit == FW(0x661)) {
		xlog("entering 660/661 block (paf_text=%x start_at_ms=%d)",
			paf_text_addr, start_at_ms_flag);
		TopcatSelectShiftedFunc = (int (*)(void *, int, int))(text_addr + 0x22998);
		TopcatPositionFunc = (int (*)(void *, int))(text_addr + 0x3F4E0);
		/* paf list primitives for the post-boot park-on-Memory-Stick jump
		   (see maybe_jump_game_cursor_to_ms). Same import-stub block as
		   TopcatPositionFunc, resolved by the loader at runtime. */
		ListSetRowFunc = (int (*)(void *, int, int))(text_addr + 0x3F378);
		ListFocusCheckFunc = (int (*)(void))(text_addr + 0x3FB90);
		list_scroll_fwd_addr = text_addr + 0x3F230;
		list_scroll_back_addr = text_addr + 0x3F798;
		list_focus_addr = text_addr + 0x3F640;
		NavigateTopMenuFunc = (void (*)(void *, int, int))(text_addr + 0x2240C);
		FindMediaRowFunc = (int (*)(void *, int, int))(text_addr + 0x2128C);
		xlog("UMD funcs select=%x position=%x navigate=%x findrow=%x",
			(u32)TopcatSelectShiftedFunc, (u32)TopcatPositionFunc,
			(u32)NavigateTopMenuFunc, (u32)FindMediaRowFunc);
		if (start_at_ms_flag) {
			/* Speed up NavigateTopMenuFunc's column-slide animation so the wake
			   resume re-entry bounce (see wake_park) is near-instant. 0x22478 is
			   `lui at,0x4284` (66.0f) feeding $f12 to the transition (0x3F6C0) --
			   this is the animation DURATION (bigger = slower; 2000.0f never
			   completed in the wake window). LOWER it to ~8.0f. Only programmatic
			   navigates use 0x2240C (the user's left/right go through paf
			   directly), so normal XMB feel is unchanged. */
			_sw(0x3C014100, text_addr + 0x22478);   /* lui at,0x4100 (8.0f) */
			sceKernelDcacheWritebackAll();
			sceKernelIcacheInvalidateAll();
		}
		/* Disc-focus column fix: the only 0x2240C caller (see
		   NavigateTopMenuAdjusted). */
		MAKE_CALL(text_addr + 0x222FC, NavigateTopMenuAdjusted);
		/* NOTE: adjusting the FUN_0002128C row-lookup callsites inside
		   FUN_0002220C (0x22254/0x22310/0x22338) made the compacted
		   disc-focus dispatch survive, but broke the UMD video ICON0
		   preview -- 0x2128C is apparently stateful beyond the row
		   lookup (native-col keyed disc/preview state). REVERTED; the
		   compacted disc-focus stays non-dispatching (its historical
		   behavior), covered by the boot watchdog / wake park instead. */
		/* Resolve paf's set-row-with-relayout for clean snaps (see the
		   declaration). paf is 6.60's scePaf_Module, loaded before vshmain --
		   so OnModuleStart has already handed us its text_addr and we do not
		   need kuKernelFindModuleByName (absent on Adrenaline <=7, where
		   importing it made the whole PRX unloadable). If paf started before
		   our own module registered its handler, paf_text_addr stays 0 and the
		   snap falls back to the native single-step animation, which every
		   scroll_game_col_to_row caller already handles. */
		if (paf_text_addr)
			paf_list_setrow_addr = paf_text_addr + 0x10DD1C;

		/* Boot window for the START_AT disc-focus redirect -- armed only
		   when a disc is ALREADY in the drive: with an empty tray, any
		   later disc focus is a genuine hot-insert and must jump to the
		   disc natively no matter how early it happens (hardware-hit:
		   inserting a movie disc 17s after boot got mis-redirected). */
		if (start_at_ms_flag && sceUmdCheckMedium() > 0) {
			ms_park_redirect_until =
				sceKernelGetSystemTimeLow() + 45000000;
			user_left_game_during_redirect = 0;
		}
		TrackColumnIconKey = (int (*)(void *, int, const char *))(text_addr + 0x2EDBC);
		NetworkDispatchFunc = (int (*)(void *, int, int, int))(text_addr + 0x2DF34);
		EnsureIconEntryFunc = (int (*)(void *, void *))(text_addr + 0x2EA7C);
		FinalizeIconEntryFunc = (int (*)(void *, void *, int, int))(text_addr + 0x2EBE4);
		MAKE_CALL(text_addr + 0x22C7C, UmdVideoAddPatchedRet);
		MAKE_CALL(text_addr + 0x22C8C, UmdVideoSelectShiftPatched);
		MAKE_CALL(text_addr + 0x22CDC, UmdVideoAddPatchedRet);
		MAKE_CALL(text_addr + 0x22CEC, UmdVideoSelectShiftPatched);
		MAKE_CALL(text_addr + 0x22D5C, UmdGameAddPatchedRet);
		MAKE_CALL(text_addr + 0x22DA4, UmdGameSelectShiftPatched);
		MAKE_CALL(text_addr + 0x22EC0, UmdGameAddPatchedRet);
		MAKE_CALL(text_addr + 0x22ED0, UmdGameSelectShiftPatched);
		MAKE_CALL(text_addr + 0x22DF0, UmdTopcatPositionShiftPatched);
		MAKE_CALL(text_addr + 0x22E0C, UmdTopcatPositionShiftPatched);
		MAKE_CALL(text_addr + 0x22E28, UmdTopcatPositionShiftPatched);
		MAKE_CALL(text_addr + 0x22E60, UmdTopcatPositionShiftPatched);
		MAKE_CALL(text_addr + 0x22F28, UmdTopcatPositionShiftPatched);
		MAKE_CALL(text_addr + 0x22F44, UmdTopcatPositionShiftPatched);
		MAKE_CALL(text_addr + 0x22F60, UmdTopcatPositionShiftPatched);
		MAKE_CALL(text_addr + 0x22F98, UmdTopcatPositionShiftPatched);
		MAKE_CALL(text_addr + 0x23028, UmdTopcatPositionShiftPatched);
		MAKE_CALL(text_addr + 0x23048, UmdTopcatPositionShiftPatched);
		MAKE_CALL(text_addr + 0x23064, UmdTopcatPositionShiftPatched);
		MAKE_CALL(text_addr + 0x230A0, UmdTopcatPositionShiftPatched);
		MAKE_CALL(text_addr + 0x23138, UmdTopcatPositionShiftPatched);
		MAKE_CALL(text_addr + 0x23154, UmdTopcatPositionShiftPatched);
		MAKE_CALL(text_addr + 0x23170, UmdTopcatPositionShiftPatched);
		MAKE_CALL(text_addr + 0x231A8, UmdTopcatPositionShiftPatched);
		MAKE_CALL(text_addr + 0x2261C, TrackColumnIconKeyPatched);

		/* Both Network-only preload loops are hardcoded to a 5-slot window.
		   When left-side category compaction shifts Network, the active early
		   loop starts at the queue tail and only Browser/Search ever get
		   textures. Move both the slot counter and the queue pointer back to
		   the queue head. Network resolves 7 usable entries on this firmware
		   (indices 252,253,255,256,257,258,259), so extend the loader window
		   to 7 now that it starts from the correct head.

		   Gate on count>0: Network is only ever shifted (and thus needs this
		   re-head + widening) when a category before it is hidden. At count==0
		   Network sits at its stock slot and the stock 5-window loads correctly.
		   Applying the widened 7-window at count==0 while PSN items are HIDDEN
		   (msg_signup/msg_ps_store removed from the queue) walks the loader past
		   the now-shortened queue into garbage during a theme rebuild -- the
		   count==0 theme-change crash. Leaving the stock window there avoids it. */
		/* CRASH-ISOLATION TEST (count>0 theme-change): widening fully disabled to
		   confirm this widened network icon-finalize loop (FUN_0002cc9c) is what
		   over-walks a half-built network queue during a theme rebuild. Restore to
		   `top_category_hidden_count > 0` once confirmed. */
		if (0) {
		_sw(0x00609021, text_addr + 0x2CE30);  /* move   s2, v1 */
		_sw(0x24100000, text_addr + 0x2CE40);  /* addiu  s0, zr, 0 */
		_sw(0x00A03821, text_addr + 0x2CE78);  /* move   a3, a1 */
		_sw(0x2A220007, text_addr + 0x2CE94);  /* slti  v0, s1, 7 */
		}
		/* THE single-hide crash: FUN_0002cc9c (this same hardcoded col-6 network
		   icon-finalize loop, called right after the 0x208xx column renderer) is
		   what actually freezes the boot. With network hidden AND exactly one
		   category hidden, the runtime count is 7 so the loop treats column 6 as
		   active, but Network is the hidden category -- its icon queue is
		   stale/empty and the widened (above) window walks it into a wild
		   FinalizeIconEntry. The loop's only exit is `beqz bound, 0x2cea8` at
		   0x2CE58; force it unconditional (`b 0x2cea8`) so the loop is skipped
		   entirely. This applies to ANY single hide (count==1): whether Network
		   is the hidden category (no column to draw) or merely shifted (photo/
		   music/video hidden), the network icon queue (text+0x7320/0x7330/0x7344)
		   comes up as garbage in the count==7 layout, so walking it crashes
		   either way. Multi-hide (count<=6) keeps the stock conditional branch. */
		/* FUN_0002e2bc's category-6 (network) icon-finalize block: widen its
		   window to 7 from the queue head so a visible-but-shifted Network
		   resolves all its icons. Gated on count>0 for the same reason as the
		   FUN_0002cc9c widening above: at count==0 the stock window is correct
		   and the widened one over-walks a PSN-shortened queue on theme rebuild. */
		/* CRASH-ISOLATION TEST: disabled alongside the FUN_0002cc9c widening. */
		if (0) {
		_sw(0x00608821, text_addr + 0x2E854);  /* move   s1, v1 */
		_sw(0x24100000, text_addr + 0x2E858);  /* addiu  s0, zr, 0 */
		_sw(0x00A03821, text_addr + 0x2E89C);  /* move   a3, a1 */
		_sw(0x2A820007, text_addr + 0x2E8B4);  /* slti  v0, s4, 7 */
		}
		/* Single-hide (count==1): the network icon queue is garbage in the
		   count==7 layout, so skip BOTH hardcoded col-6 network finalize loops
		   that would walk it -- FUN_0002cc9c (boot crash) at 0x2CE58 and the
		   analogous FUN_0002e2bc loop (reached on navigation) at 0x2E878 -- by
		   forcing each loop's bound-check branch to its exit unconditionally. */
		if (top_category_hidden_count == 1) {
			_sw(0x10000013, text_addr + 0x2CE58);  /* b 0x2cea8 (FUN_0002cc9c) */
			_sw(0x10000013, text_addr + 0x2E878);  /* b 0x2e8c8 (FUN_0002e2bc) */
		}
		/* Only hook the network dispatcher when categories are actually hidden:
		   both of NetworkDispatchPatched's remap branches require a hidden
		   category, so at count==0 it's a pure passthrough whose hand-written
		   asm trampoline (undeclared clobbers + cross-module jalr) wedges
		   vshmain right after it returns during a theme rebuild -- the crash
		   confirmed by the heartbeat freezing on mark=NET-ret. Leaving the stock
		   jal in place at count==0 is exactly the passthrough behaviour, minus
		   the crash. */
		if (top_category_hidden_count > 0)
			MAKE_CALL(text_addr + 0x16538, NetworkDispatchPatched);
		/* Make media-item removal compaction-aware: wrap every call site of the
		   remover (FUN_00023468) so it also clears the shifted column. */
		RemoveMediaByRelocate = (int (*)(void *, int, int))(text_addr + 0x23468);
#ifndef XMBIH_ISOLATE_NO_MEDIA_REMOVE
		MAKE_CALL(text_addr + 0x203c8, RemoveMediaShiftWrap);
		MAKE_CALL(text_addr + 0x203d8, RemoveMediaShiftWrap);
		MAKE_CALL(text_addr + 0x203e8, RemoveMediaShiftWrap);
		MAKE_CALL(text_addr + 0x203f8, RemoveMediaShiftWrap);
		MAKE_CALL(text_addr + 0x20408, RemoveMediaShiftWrap);
		MAKE_CALL(text_addr + 0x20418, RemoveMediaShiftWrap);
		MAKE_CALL(text_addr + 0x20428, RemoveMediaShiftWrap);
		MAKE_CALL(text_addr + 0x20438, RemoveMediaShiftWrap);
		MAKE_CALL(text_addr + 0x20448, RemoveMediaShiftWrap);
		MAKE_CALL(text_addr + 0x205d4, RemoveMediaShiftWrap);
		MAKE_CALL(text_addr + 0x205e4, RemoveMediaShiftWrap);
		MAKE_CALL(text_addr + 0x205f4, RemoveMediaShiftWrap);
		MAKE_CALL(text_addr + 0x20604, RemoveMediaShiftWrap);
		MAKE_CALL(text_addr + 0x20614, RemoveMediaShiftWrap);
		MAKE_CALL(text_addr + 0x23680, RemoveMediaShiftWrap);
		MAKE_CALL(text_addr + 0x23690, RemoveMediaShiftWrap);
		MAKE_CALL(text_addr + 0x236a0, RemoveMediaShiftWrap);
		MAKE_CALL(text_addr + 0x24138, RemoveMediaShiftWrap);
		MAKE_CALL(text_addr + 0x24148, RemoveMediaShiftWrap);
		MAKE_CALL(text_addr + 0x24158, RemoveMediaShiftWrap);
		MAKE_CALL(text_addr + 0x24168, RemoveMediaShiftWrap);
		MAKE_CALL(text_addr + 0x24178, RemoveMediaShiftWrap);
		MAKE_CALL(text_addr + 0x2a3e8, RemoveMediaShiftWrap);
		MAKE_CALL(text_addr + 0x2a3f8, RemoveMediaShiftWrap);
		MAKE_CALL(text_addr + 0x2a408, RemoveMediaShiftWrap);
		MAKE_CALL(text_addr + 0x2a418, RemoveMediaShiftWrap);
		MAKE_CALL(text_addr + 0x2a428, RemoveMediaShiftWrap);
		MAKE_CALL(text_addr + 0x2ae4c, RemoveMediaShiftWrap);
#endif
		/* FIX: wrap the disc-preview "asset needed?" check at all 12 sites to
		   force the ICON0 load when categories are hidden. */
		DiscAssetNeeded = (int (*)(void *, int))(text_addr + 0x26334);
		ClearDiscAsset = (int (*)(void *, int))(text_addr + 0x290B4);
		xlog("UMD funcs remove=%x asset=%x clear_asset=%x",
			(u32)RemoveMediaByRelocate, (u32)DiscAssetNeeded,
			(u32)ClearDiscAsset);
		MAKE_CALL(text_addr + 0x1aae0, DiscAssetNeededWrap);
		MAKE_CALL(text_addr + 0x1ab34, DiscAssetNeededWrap);
		MAKE_CALL(text_addr + 0x1ac84, DiscAssetNeededWrap);
		MAKE_CALL(text_addr + 0x1acc0, DiscAssetNeededWrap);
		MAKE_CALL(text_addr + 0x1ad64, DiscAssetNeededWrap);
		MAKE_CALL(text_addr + 0x1adbc, DiscAssetNeededWrap);
		MAKE_CALL(text_addr + 0x1ae18, DiscAssetNeededWrap);
		MAKE_CALL(text_addr + 0x1ae74, DiscAssetNeededWrap);
		MAKE_CALL(text_addr + 0x1aeac, DiscAssetNeededWrap);
		MAKE_CALL(text_addr + 0x1aee4, DiscAssetNeededWrap);
		MAKE_CALL(text_addr + 0x1af1c, DiscAssetNeededWrap);
		MAKE_CALL(text_addr + 0x1af54, DiscAssetNeededWrap);
		IconGetTex = (int (*)(void *, void *, void *))(text_addr + 0x2D7D4);
		MAKE_CALL(text_addr + 0x2D8A0, IconGetTexWrap);

	}

	/* Photo Memory Stick */
	MAKE_CALL(text_addr + patch[2], AddVshItemPatchedPhoto);

	/* Music Memory Stick */
	MAKE_CALL(text_addr + patch[3], AddVshItemPatchedMusic);

	/* Video Memory Stick */
	MAKE_CALL(text_addr + patch[4], AddVshItemPatchedVideo);

	/* Game Memory Stick */
	MAKE_CALL(text_addr + patch[5], AddVshItemPatchedGame);

	if(psp_model == 4)
	{
		/* Go Game Extra Flash (ef) SaveData */
		MAKE_CALL(text_addr + patch[6], AddVshItemPatchedGameSavedataMs);

		/* Go Photo Extra Flash (ef) */
		MAKE_CALL(text_addr + patch[7], AddVshItemPatchedPhoto);

		/* Go Music Extra Flash (ef) */
		MAKE_CALL(text_addr + patch[8], AddVshItemPatchedMusic);

		/* Go Video Extra Flash (ef) */
		MAKE_CALL(text_addr + patch[9], AddVshItemPatchedVideo);

		/* Go Game Extra Flash (ef)*/
		MAKE_CALL(text_addr + patch[10], AddVshItemPatchedGame);

		/* Go Game Memory Stick SaveData */
		MAKE_CALL(text_addr + patch[11], AddVshItemPatchedGameSavedataEf);

		/* Go Game Resume Game */
		MAKE_CALL(text_addr + patch[12], AddVshItemPatched);
	}
	else
	{
		/* Hide UMD Update Icon (from UVMR by TN).
		   umdIoOpenPatched is defined at file scope (see top of file); the
		   original nested-function form crashed on modern psp-gcc because
		   the function pointer was a stack-resident trampoline that the
		   isofs driver kept calling after PatchVshMain's frame went away.

		   NULL-guard the driver: on Adrenaline (PSP-emu on PS Vita, no physical
		   UMD drive) the "isofs" driver is not registered, so sctrlHENFindDriver
		   returns NULL and the old unconditional deref crashed the whole XMB at
		   boot. The UMD-Update-icon hide is meaningless without a UMD drive, so
		   simply skip it when the driver is absent. */
		PspIoDrv* umddrv;

		xlog("calling sctrlHENFindDriver(isofs)");
		umddrv = sctrlHENFindDriver("isofs");
		xlog("isofs drv=%x funcs=%x", (u32)umddrv,
			umddrv ? (u32)umddrv->funcs : 0);
		if (umddrv && umddrv->funcs) {
			/* NEVER re-hook a driver we already own. isofs is a KERNEL driver:
			   it survives a VSH reset, and its IoOpen still points at our
			   umdIoOpenPatched from the previous VSH session. PatchVshMain runs
			   again on every vsh_module start, so the naive save-then-replace
			   below captured OUR OWN function as `umdIoOpen` and then called it
			   -- unbounded self-recursion on the first /UMD_DATA.BIN open, which
			   is the very first thing the XMB reads from a disc.

			   That is why this only ever bit on a Reset VSH (Recovery, and
			   therefore a fake-region change, is one) with a UMD inserted, and
			   never on a cold boot: cold boot leaves the genuine isofs IoOpen in
			   place. It needs the plugin to reload at the same address to alias,
			   which the constant `next=88108934` across boots shows it does.
			   Hardware: PRO 2026-08-30. */
			if (umddrv->funcs->IoOpen == umdIoOpenPatched) {
				xlog("isofs already hooked by a previous VSH session "
					"-- keeping saved next=%x, not re-hooking",
					(u32)umdIoOpen);
			} else {
				umdIoOpen = umddrv->funcs->IoOpen;
				umddrv->funcs->IoOpen = umdIoOpenPatched;
				xlog("isofs hooked: saved next=%x", (u32)umdIoOpen);
			}
		}
	}

	xlog("callsite patches done: %d sites, %d anomalous",
		xlog_patch_total, xlog_patch_anomalies);

	xlog("PatchTopCategories: entering");
	PatchTopCategories(text_addr);
	xlog("PatchTopCategories: done (%d sites, %d anomalous)",
		xlog_patch_total, xlog_patch_anomalies);

	ClearCaches();
	xlog("caches cleared; PatchVshMain complete");

	/* Adrenaline: the lazy skip()-context spawn of the START_AT re-add thread is
	   rejected there (sceKernelCreateThread -> 0x800200d3). Create it here, from
	   the module-start-handler context, which Adrenaline accepts. The thread
	   polls scene_ctx (set later during the item walk) with a ~10s timeout, so
	   creating it early is fine -- it just waits for the boot to progress. */
	/* Adrenaline: create the START_AT re-add worker here. The lazy skip()-context
	   spawn is rejected on Adrenaline: attr 0 defaults to a KERNEL thread, but the
	   plugin's entry is a USER address (loaded ~0x09ff0000), so createthread
	   returns ILLEGAL_ADDR. PSP_THREAD_ATTR_USER (0x80000000) creates a user
	   thread Adrenaline accepts. The thread polls scene_ctx (set during the item
	   walk) with a timeout, so creating it early here is fine. */
	if (XMBIH_BOOT_ASYNC_ALLOWED && !cl_focus_only_start_at &&
	    !recovery_return_guard &&
	    g_adrenaline && start_at_ms_flag &&
	    !ms_thread_started) {
		SceUID tid;
		ms_thread_started = 1;
		tid = xmbih_create_thread("xmbih_readd", start_at_ms_thread,
			0x18, 0x1000);
		xlog("readd thread create -> %x", (u32)tid);
		if (tid >= 0)
			sceKernelStartThread(tid, 0, NULL);
	}

	xlog("PatchVshMain: RETURNING to vsh_module start (umd io calls=%d blocked=%d)",
		umd_io_calls, umd_io_blocked);
}

static void write_recovery_return_marker(void);

/* USE_PLUGIN = 0: nothing is patched, but the start-module handler is still
   registered so the on-screen menu can find vsh_module's import stubs -- the
   menu is how a user turns the plugin back on without a PC. */
static int g_plugin_inert = 0;

int OnModuleStart(SceModule2 *mod)
{
	/* Chain to `previous` FIRST. ARK-5's xmbctrl registers later than
	   us (it's loaded by VSHControl's StartModuleHandler right as
	   vsh_module is starting), so without this our PatchVshMain would
	   run before xmbctrl had hooked the JAL sites and our captured
	   `next` pointers would be the original AddVshItem rather than
	   xmbctrl's wrapper -- the CFW menu injection would still get
	   skipped. */
	int ret = previous ? previous(mod) : 0;

	char *modname = mod->modname;
	u32 text_addr = mod->text_addr;

	menu_note_module(modname, mod->stub_top, mod->stub_size);
	if (g_plugin_inert)
		return ret;

	xlog("mod: %s text=%x", modname, text_addr);
	if(strcmp(modname, "Game_Categories_Light") == 0) {
		categories_lite_text_addr = text_addr;
		categories_lite_text_size = mod->text_size;
		xlog("Categories Lite range: base=%x size=%x end=%x",
			categories_lite_text_addr, categories_lite_text_size,
			categories_lite_text_addr + categories_lite_text_size);
	}
	if(strcmp(modname, "Recovery") == 0) {
		xlog("FOCUS Recovery module seen; arm return handoff");
		/* LME kills the old VSH without calling module_stop, so persist the
		   one-shot handoff immediately while Recovery is known to be active. */
		write_recovery_return_marker();
	}

	/* Capture paf's load address as it starts, so we never have to look a
	   module up by name (see PatchVshMain: kuKernelFindModuleByName does not
	   exist on Adrenaline <=7). paf starts before vsh_module, so this is set
	   by the time PatchVshMain reads it. */
	if(strcmp(modname, "scePaf_Module") == 0)
		paf_text_addr = text_addr;

	if(strcmp(modname, "vsh_module") == 0) {
		vsh_seg1_addr = mod->segmentaddr[1];
		vsh_seg1_size = mod->segmentsize[1];
		PatchVshMain(text_addr);
	}

	return ret;
}

/* Publish the resolved Game column for Categories Lite (xmbih.state, beside
   xmbih.ini). CL previously re-derived this by reading xmbih.ini itself and
   applying the shift only if its start-module handler happened to witness a
   module named "XMBIH" starting -- two independent guesses that must agree with
   what XMBIH actually did. They didn't: on Adrenaline <=7 XMBIH's module_start
   returned -1 (devkit 6.61 missing from the offset table) yet CL still saw the
   module load, shifted Game to 4, and looked for a column XMBIH had never moved.
   The file is written ONLY once XMBIH is certain it will patch, and REMOVED on
   every inert path, so "no file" unambiguously means "no shift" -- CL cannot
   desync from us again. Written in module_start, which the boot log confirms
   completes before vsh_module starts and therefore before CL's first
   get_item_location(). */
static char state_path[128];

static void set_state_path(void)
{
	int n;

	strcpy(state_path, ini_path);
	n = strlen(state_path);
	if (n >= 4)
		strcpy(state_path + n - 4, ".state");
}

static void clear_xmbih_state(void)
{
	set_state_path();
	sceIoRemove(state_path);
}


/* One-shot Recovery -> restarted-VSH handoff. The marker is written only when
   LME's Recovery module starts, then consumed and removed by the very next
   XMBIH instance. Do not compare system time across the restart: LME resets
   sceKernelGetSystemTimeLow() while replacing the VSH.

   The Recovery module starts for TWO unrelated reasons, and only one of them
   must suppress START_AT:

     (a) a failed game launch -- LME restarts vshmain and then puts its error
         dialog on the fresh scene, where none of the in-session modal markers
         (ctx+0xE74 &c.) are set yet, so xmb_interactive() cannot see it. Our
         boot workers would drive the XMB behind that dialog and eat its input.

     (b) the user opened the Recovery MENU from the VSH menu and exited it,
         which also restarts vshmain -- but lands on an ordinary XMB with no
         dialog. Blocking here is pure loss: it is exactly the FAKE REGION
         workflow (region lives in Recovery > Configuration), so every region
         change silently killed START_AT_MEMORY_STICK for that boot.

   The old marker could not tell them apart and assumed (a). Record the cause
   in the marker instead: at the moment Recovery starts, the OUTGOING session's
   ctx+0xE74 is still 1 when a game launch is in flight (the launch teardown
   sets it) and 0 when the user is just sitting in the XMB. Guard only for (a)
   -- and for an unreadable/unknown state, which stays conservative. */
#define RECOVERY_RETURN_MAGIC 0x584D4252u  /* "XMBR" */
/* data[2] of the marker. Ordered so 0 (an old 8-byte marker, or a short read)
   means "unknown" and still guards. */
#define RECOVERY_CAUSE_UNKNOWN     0
#define RECOVERY_CAUSE_GAME_LAUNCH 1
#define RECOVERY_CAUSE_IDLE_XMB    2
static char recovery_return_path[128];

/* Why is Recovery starting? Sampled in the outgoing VSH session, where the
   game-launch context byte is still valid. */
static u32 recovery_return_cause(void)
{
	u32 ctx = scene_ctx;

	if (!ctx)
		return RECOVERY_CAUSE_UNKNOWN;
	return *(unsigned char *)((char *)ctx + 0xE74) ?
		RECOVERY_CAUSE_GAME_LAUNCH : RECOVERY_CAUSE_IDLE_XMB;
}

static void set_recovery_return_path(void)
{
	int n;

	strcpy(recovery_return_path, ini_path);
	n = strlen(recovery_return_path);
	if (n >= 4)
		strcpy(recovery_return_path + n - 4, ".rtn");
}

static void write_recovery_return_marker(void)
{
	u32 data[4];
	SceUID fd;
	char dev[5];
	u32 ctx = scene_ctx;

	set_recovery_return_path();
	data[0] = RECOVERY_RETURN_MAGIC;
	data[1] = sceKernelGetSystemTimeLow();
	data[2] = recovery_return_cause();
	/* Diagnostic only: the raw scene bytes the cause was derived from, so a
	   device log says why a Recovery return did or did not guard. */
	data[3] = ctx ? *(u32 *)((char *)ctx + 0x14C) : 0;
	fd = sceIoOpen(recovery_return_path,
		PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
	if (fd < 0) {
		xlog("FOCUS Recovery handoff write failed=%x", (u32)fd);
		return;
	}
	sceIoWrite(fd, data, sizeof(data));
	sceIoClose(fd);
	/* The next VSH starts immediately; force the tiny marker through the MS
	   filesystem cache before this module disappears. */
	dev[0] = recovery_return_path[0];
	dev[1] = recovery_return_path[1];
	dev[2] = recovery_return_path[2];
	dev[3] = recovery_return_path[3];
	dev[4] = 0;
	sceIoSync(dev, 0);
	xlog("FOCUS Recovery handoff written stamp=%x cause=%d ctx=%x fg14c=%x",
		data[1], (int)data[2], ctx, data[3]);
}

static int consume_recovery_return_marker(void)
{
	u32 data[4];
	SceUID fd;
	int got, removed;
	u32 cause;

	set_recovery_return_path();
	memset(data, 0, sizeof(data));
	fd = sceIoOpen(recovery_return_path, PSP_O_RDONLY, 0);
	if (fd < 0)
		return 0;
	got = sceIoRead(fd, data, sizeof(data));
	sceIoClose(fd);
	removed = sceIoRemove(recovery_return_path); /* one-shot even if malformed */
	if (removed < 0) {
		/* A marker that cannot be deleted would guard EVERY later boot, which
		   looks exactly like "START_AT stayed broken across VSH resets". Blank
		   it instead: a zero-length/zeroed file fails the magic check below. */
		SceUID z = sceIoOpen(recovery_return_path,
			PSP_O_WRONLY | PSP_O_TRUNC, 0777);
		if (z >= 0)
			sceIoClose(z);
		xlog("FOCUS Recovery handoff remove failed=%x (blanked=%d)",
			(u32)removed, (int)(z >= 0));
	}
	if (got < (int)(2 * sizeof(u32)) || data[0] != RECOVERY_RETURN_MAGIC)
		return 0;
	/* Pre-cause markers are 8 bytes; data[] was zeroed, so they read as
	   RECOVERY_CAUSE_UNKNOWN and still guard. */
	cause = data[2];
	xlog("FOCUS Recovery handoff consumed stamp=%x cause=%d fg14c=%x (one-shot)",
		data[1], (int)cause, data[3]);
	if (cause == RECOVERY_CAUSE_IDLE_XMB) {
		xlog("FOCUS Recovery return guard SKIPPED: menu return, no launch in flight");
		return 0;
	}
	return 1;
}

/* XMBIH had no module_stop. On a VSH reset PRO tears vsh_module down while our
   workers are mid-poll on scene_ctx and on vshmain function pointers, which is a
   use-after-free by construction. Signal them, give them a moment to unwind, and
   release the callbacks.

   This is best-effort on purpose: the comment on the Recovery handoff notes that
   LME kills the old VSH WITHOUT calling module_stop, so the g_shutting_down
   checks in the workers are the real protection and this is the clean path when
   the CFW does give us one. */
int module_stop(SceSize args, void *argp)
{
	(void)args; (void)argp;

	g_shutting_down = 1;
	xlog("module_stop: shutting down workers");
	/* Put vsh_module's/paf's import stubs back before vsh_module goes away. */
	menu_shutdown();

	/* Let the poll loops observe the flag and return. They sleep in tens of
	   milliseconds, so this covers a full iteration of the slowest. */
	sceKernelDelayThread(300000);

	if (power_callback_uid >= 0) {
		scePowerUnregisterCallback(0);
		sceKernelDeleteCallback(power_callback_uid);
		power_callback_uid = -1;
	}

	xlog("module_stop: done");
	return 0;
}

/* Used by menu.c: may the settings menu open right now? Not while a game is
   launching (the same ctx+0xE74 byte xmb_interactive() checks) or the module
   is going away. */
int xmbih_menu_allowed(void)
{
	if (g_shutting_down)
		return 0;
	if (scene_ctx && *(unsigned char *)((char *)scene_ctx + 0xE74))
		return 0;
	return 1;
}

int xmbih_shutting_down(void)
{
	return g_shutting_down;
}

static int ini_file_exists(const char *path)
{
	SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);

	if (fd < 0)
		return 0;
	sceIoClose(fd);
	return 1;
}

/* xmbih.ini lives next to xmbih.prx; if there is none there, use
   <device>:/SEPLUGINS/xmbih.ini on the device the prx was loaded from. When
   neither exists the prx-adjacent path is kept, so the on-screen menu creates
   the file there. */
static void resolve_ini_path(const char *prx_path)
{
	char alt[32];
	char *slash;
	int i;

	for (i = 0; prx_path[i] && i < (int)sizeof(ini_path) - 10; i++)
		ini_path[i] = prx_path[i];
	ini_path[i] = 0;
	slash = strrchr(ini_path, '/');
	if (slash)
		slash[1] = 0;
	strcpy(ini_path + strlen(ini_path), "xmbih.ini");

	if (ini_file_exists(ini_path))
		return;

	for (i = 0; prx_path[i] && prx_path[i] != ':' && i < 8; i++)
		alt[i] = prx_path[i];
	if (prx_path[i] != ':')
		return;
	alt[i] = 0;
	strcpy(alt + i, ":/SEPLUGINS/xmbih.ini");
	if (ini_file_exists(alt))
		strcpy(ini_path, alt);
}

int module_start(SceSize args, void *argp)
{
	/* Make ini Path */
	resolve_ini_path(argp);
	menu_set_prx_path(argp);

#ifdef XMBIH_CHAIN_PROBE
	strcpy(chainlog_path, ini_path);
	strcpy(chainlog_path + strlen(chainlog_path) - 4, ".chn");
#endif
#ifdef XMBIH_LOG
	/* Log beside the ini, so it lands on ms0: or ef0: automatically. Keep
	   previous boot sessions: a crash-induced reboot must not erase the final
	   breadcrumbs from the boot that failed. Delete the log manually when a
	   fresh capture is wanted. If it never exists, module_start never ran. */
	strcpy(xlog_path, ini_path);
	strcpy(xlog_path + strlen(xlog_path) - 4, ".txt");
#endif
	xlog("=== XMBIH DIAG " XMBIH_BUILD_TAG " ===");
	xlog("module_start: entered, argp=%s", (const char *)argp);
	recovery_return_guard = consume_recovery_return_marker();
	if (recovery_return_guard) {
		start_at_boot_cancelled = 1;
		xlog("FOCUS Recovery return guard ACTIVE for this VSH session");
	}
#ifdef XMBIH_LOG
	/* Prove the ini is where we think it is and is readable. If open<0 the
	   whole config silently defaults to 0 -- which looks exactly like "the
	   plugin ignores my settings", and desyncs Categories Lite, which reads
	   the same file itself and WILL see the hides we missed. */
	{
		SceUID f = sceIoOpen(ini_path, PSP_O_RDONLY, 0);
		xlog("ini path=%s open=%d", ini_path, (int)f);
		if (f >= 0) {
			char head[64];
			int got = sceIoRead(f, head, sizeof(head) - 1);
			sceIoClose(f);
			if (got > 0) {
				int q;
				head[got] = 0;
				for (q = 0; q < got; q++)
					if (head[q] == '\r' || head[q] == '\n')
						head[q] = '|';
				xlog("ini first bytes: %s", head);
			} else {
				xlog("ini read returned %d", got);
			}
		}
	}
#endif

	/* The xmbih.state handshake is gone: Categories Lite detects our patch by
	   reading vshmain directly again (vshitem.c xmbih_is_active), which needs no
	   file and cannot depend on which VSH plugin loads first. Delete any marker
	   left behind by the version that did publish one, so it stops showing up on
	   the Memory Stick. Harmless when there is nothing to remove. */
	clear_xmbih_state();

	devkit = sceKernelDevkitVersion();
	xlog("devkit=%x (660=%x 661=%x)", devkit, FW(0x660), FW(0x661));
	psp_model = kuKernelGetModel();
	xlog("model=%d", psp_model);
	g_ark_cfw = (*(volatile u32 *)ARK_CONFIG == ARK_CONFIG_MAGIC);
	{
		int hen_version = sctrlHENGetVersion();
		g_pro_cfw = !g_ark_cfw &&
			((hen_version >= 0x00001001 && hen_version <= 0x00001003) ||
			 hen_version == 0x00001013);
		xlog("CFW runtime: ark=%d pro=%d hen=%x", g_ark_cfw,
			g_pro_cfw, hen_version);
	}

	/* Resolve the fake VSH region NOW instead of letting remap_ark_topitem
	   trigger it lazily during the vsh item walk. The call is unchanged and its
	   result is cached (fake_region_loaded), so the later use is just a flag
	   read -- but on Adrenaline <=7 sctrlSEGetConfigEx faults when it is first
	   entered from inside the item build, taking the XMB down before it renders.
	   game-categories-lite hit exactly this and fixed it the same way (vshitem.c
	   gc_prime_xmbih_detection). A safe no-op everywhere the lazy call already
	   worked. The two lines around it bracket the call: a log that stops after
	   "priming" pins the fault on sctrlSEGetConfigEx itself. */
	xlog("priming fake-region: calling sctrlSEGetConfigEx");
	xlog("fake-region primed: extras_hidden=%d", extras_hidden_by_region());

	start_power_callbacks();
	xlog("power callbacks started");

	/* Global */
	set[0] = cfg(global_category, "HIDE_ALL_SETTINGS");
	set[1] = cfg(global_category, "HIDE_ALL_EXTRAS");
	if (set[1] == 2) {
		set[1] = 1;
	}
	set[2] = cfg(global_category, "HIDE_ALL_PHOTO");
	set[3] = cfg(global_category, "HIDE_ALL_MUSIC");
	set[4] = cfg(global_category, "HIDE_ALL_GAME");
	set[5] = cfg(global_category, "HIDE_ALL_NETWORK");
	set[6] = cfg(global_category, "HIDE_ALL_PSN");	
	set[56] = cfg(global_category, "HIDE_ALL_VIDEO");
	set[54] = cfg(global_category, "HIDE_ALL");
	set[55] = cfg(global_category, "USE_PLUGIN");
	set[57] = cfg(global_category, "MOVE_ARK_EXTRAS");
	start_at_ms_flag = cfg(global_category, "START_AT_MEMORY_STICK");
	if (start_at_ms_flag) {
		/* START_AT_MEMORY_STICK stays active regardless of an inserted UMD
		   (movie or game). A disc only disables the UMD Update entry, not the
		   Memory-Stick park target or the ARK item ordering. */
		boot_hide_for_ms =
			(recovery_return_guard || !XMBIH_BOOT_ASYNC_ALLOWED) ? 0 : 1;
		/* Game's displayed index = 5 minus any hidden pre-Game categories,
		   so the XMB-ready signal matches regardless of what's hidden. */
		start_ms_game_index = adjust_topitem_for_hidden_categories(5);

	}
	boot_umd_defer_active = should_defer_boot_umd_add() && sceUmdCheckMedium() > 0;
	boot_umd_defer_captured = 0;
	boot_umd_defer_thread_started = 0;
	boot_umd_a0 = 0;
	boot_umd_topitem = 0;

	/* Settings */
	set[7] = cfg(settings_category, "SYSTEM_UPDATE");
	set[8] = cfg(settings_category, "USB");
	set[9] = cfg(settings_category, "VIDEO");
	set[10] = cfg(settings_category, "PHOTO");
	set[11] = cfg(settings_category, "SYSTEM");
	set[12] = cfg(settings_category, "THEME");
	set[13] = cfg(settings_category, "DATE");
	set[14] = cfg(settings_category, "POWERSAVE");
	set[15] = cfg(settings_category, "BLUETOOTH");
	set[16] = cfg(settings_category, "DISPLAY");
	set[17] = cfg(settings_category, "SOUND");
	set[18] = cfg(settings_category, "SECURITY");
	set[19] = cfg(settings_category, "RSS");
	set[20] = cfg(settings_category, "NETWORK");

	/* Extras */
	set[21] = cfg(extras_category, "1SEG");
	set[22] = cfg(extras_category, "T-DMB");
	set[23] = cfg(extras_category, "JP_BOOKREADER");
	set[24] = cfg(extras_category, "DIGITAL_COMICS");
	set[26] = cfg(extras_category, "X-RADAR_PORTABLE");
	/* ARK-4/ARK-5 CFW menu items (same text keys on both). Set to 1 to hide;
	   a hidden item is never relocated by MOVE_ARK_EXTRAS. */
	set[59] = cfg(extras_category, "CUSTOM_FIRMWARE_SETTINGS");
	set[60] = cfg(extras_category, "PLUGINS_MANAGER");
	set[61] = cfg(extras_category, "CUSTOM_LAUNCHER");

	/* Photo */
	set[27] = cfg(photo_category, "CAMERA");
	set[28] = cfg(photo_category, "MEMORY_STICK");
	set[29] = cfg(photo_category, "SYSTEM_STORAGE");

	/* Music */
	set[25] = cfg(music_category, "MUSIC_UNLIMITED");
	set[30] = cfg(music_category, "SENSME_CHANNELS");
	set[31] = cfg(music_category, "MEMORY_STICK");
	set[32] = cfg(music_category, "SYSTEM_STORAGE");

	/* Video */
	set[33] = cfg(video_category, "MEMORY_STICK");
	set[34] = cfg(video_category, "SYSTEM_STORAGE");

	/* Game */
	set[35] = cfg(game_category, "GAME_SHARING");
	set[58] = cfg(game_category, "UMD_UPDATE");
	set[36] = cfg(game_category, "SAVED_DATA_UTILITY_MS");
	set[37] = cfg(game_category, "SAVED_DATA_UTILITY_EF");
	set[38] = cfg(game_category, "RESUME_GAME");
	set[39] = cfg(game_category, "MEMORY_STICK");
	set[40] = cfg(game_category, "SYSTEM_STORAGE");

	/* Network */
	set[41] = cfg(network_category, "ONLINE_MANUAL");
	set[42] = cfg(network_category, "LOCATION_FREE_PLAYER");
	set[43] = cfg(network_category, "SKYPE");
	set[44] = cfg(network_category, "REMOTE_PLAY");
	set[45] = cfg(network_category, "INTERNET_RADIO");
	set[46] = cfg(network_category, "RSS_CHANNEL");
	set[47] = cfg(network_category, "INTERNET_BROWSER");
	set[48] = cfg(network_category, "INTERNET_SEARCH");
	set[49] = cfg(network_category, "PLAYSTATION_SPOT");
	set[50] = cfg(network_category, "GO_MESSENGER");

	/* PlayStation�Network */
	set[51] = cfg_psn("SIGN_UP_OR_ACCOUNT_MANAGEMENT");
	set[52] = cfg_psn("PLAYSTATION_STORE");
	set[53] = cfg_psn("INFORMATION_BOARD");

	/** 
	* Offsets for patches (for update use prxtool)
	* @ patch[0] - AddVshItem
	* @ patch[1] - AddVshItemPatched
	*/

	switch(devkit)
	{
		case FW(0x500):
		case FW(0x502):
		case FW(0x503):
			/* Frostegater */
			patch[0] = 0x1C468; 
			patch[1] = 0x1AF40;
			patch[2] = 0x1D878;
			patch[3] = 0x1D958;
			patch[4] = 0x1DA38;
			patch[5] = 0x1DB18;
			break;
				
		case FW(0x550):
			/* Frostegater */
			patch[0] = 0x1D35C;
			patch[1] = 0x1BD24;
			patch[2] = 0x1E67C;
			patch[3] = 0x1E75C;
			patch[4] = 0x1E83C;
			patch[5] = 0x1E91C;
			break;

		case FW(0x620):
			/* Total_Noob */
			patch[0] = 0x21E18;
			patch[1] = 0x206F8;
			/* Frostegater */
			patch[2] = 0x231E8;
			patch[3] = 0x232C8;
			patch[4] = 0x233A8;
			patch[5] = 0x2348C;
			patch[6] = 0x235EC;
			patch[7] = 0x29944;
			patch[8] = 0x29954;
			patch[9] = 0x29964;
			patch[10] = 0x29978;
			patch[11] = 0x29988;
			patch[12] = 0x2A4A8;
			break;

		case FW(0x635):
		case FW(0x636):
		case FW(0x637):
		case FW(0x638):		
		case FW(0x639):
			/* Total_Noob */
			patch[0] = 0x22608;
			patch[1] = 0x20EBC;
			/* Frostegater */
			patch[2] = 0x239D8;
			patch[3] = 0x23AB8;
			patch[4] = 0x23B98;
			patch[5] = 0x23C7C;
			patch[6] = 0x23DDC;
			patch[7] = 0x2A1B4;
			patch[8] = 0x2A1C4;
			patch[9] = 0x2A1D4;
			patch[10] = 0x2A1E8;
			patch[11] = 0x2A1F8;
			patch[12] = 0x2AD18;
			break;

		case FW(0x661):
		case FW(0x660):
			/* These offsets were derived from a 6.61 vshmain -- "Flash0
			   decrypted/vsh/etc/version.txt" in this repo reads
			   `release:6.61 ... 0x06060110`, and 0x22648 disassembles there to
			   AddVshItem's `addiu sp,sp,-64` prologue. They were only ever
			   labelled 660 because ARK-4/ARK-5 SPOOF sceKernelDevkitVersion()
			   to 6.60 while running 6.61 firmware, so 661 never reached this
			   switch. Adrenaline reports the true 0x06060110 and fell through
			   to `default: return -1` -- the plugin never started at all
			   (hardware log: "UNSUPPORTED devkit=6060110"). Same vshmain, same
			   offsets, so 661 shares the 660 case. */
			/* codestation */
			patch[0] = 0x22648;
			patch[1] = 0x20EFC;
			topcat_count_patch = 0x20890;
			/* Frostegater */
			patch[2] = 0x23A44;
			patch[3] = 0x23B24;
			patch[4] = 0x23C04;
			patch[5] = 0x23CE8;
			patch[6] = 0x23E48;
			patch[7] = 0x2A240;
			patch[8] = 0x2A250;
			patch[9] = 0x2A260;
			patch[10] = 0x2A274;
			patch[11] = 0x2A284;
			patch[12] = 0x2ADA4;
			break;
			
		default:
			xlog("UNSUPPORTED devkit=%x -> module_start returns -1", devkit);
			return -1;
	}
	xlog("offsets ok: patch0=%x patch1=%x topcat=%x",
		patch[0], patch[1], topcat_count_patch);

	top_category_hidden_count = get_top_category_hidden_count();
	top_category_runtime_obj = 0;
	/* USE_PLUGIN=0 patches nothing, so Game stays at its native column. */
	xmbih_game_column = set[55] ? adjust_topitem_for_hidden_categories(5) : 5;

	/* Open the boot d-pad watch only when a boot snap can happen at all (the
	   same conditions start_boot_focus_thread_now starts its worker under). */
	boot_dpad_watch_from = sceKernelGetSystemTimeLow();
	boot_dpad_watch = set[55] && XMBIH_BOOT_ASYNC_ALLOWED &&
		!recovery_return_guard &&
		(start_at_ms_flag || count_hidden_top_categories_before(5) > 0);

	/* The decisive line: what XMBIH actually parsed, and the Game column index
	   it derived. Categories Lite computes the same number independently from
	   the same file (vshitem.c load_xmbih_shift); if game_disp here is not what
	   CL landed on, that disagreement IS the "CL stopped working" bug. */
	xlog("ini parsed: use_plugin=%d start_at_ms=%d hide_all=%d",
		set[55], start_at_ms_flag, set[54]);
	xlog("ini hides: extras=%d photo=%d music=%d video=%d game=%d net=%d psn=%d",
		set[1], set[2], set[3], set[56], set[4], set[5], set[6]);
	xlog("hidden_count=%d -> game_disp=%d (CL must agree)",
		top_category_hidden_count, adjust_topitem_for_hidden_categories(5));

	/* On-screen settings menu (L + R + START). Runs whether or not the plugin
	   is enabled, so USE_PLUGIN can be switched back on from the XMB. */
	{
		SceUID tid = xmbih_create_thread("xmbih_menu", menu_thread,
			0x12, 0x2000);
		xlog("menu thread create -> %x", (u32)tid);
		if (tid >= 0)
			sceKernelStartThread(tid, 0, NULL);
	}

	if (!set[55]) {
		xlog("USE_PLUGIN=0 -> inert, no vshmain patching (menu only)");
		g_plugin_inert = 1;
		previous = sctrlHENSetStartModuleHandler(OnModuleStart);
		return 0;
	}

	xlog("registering start-module handler");
	previous = sctrlHENSetStartModuleHandler(OnModuleStart);
	xlog("handler registered, game_topitem=%d",
		adjust_topitem_for_hidden_categories(5));


	return 0;
}

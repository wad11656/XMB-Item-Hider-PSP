TARGET = xmbih
# exports.o is generated from exports.exp (build_prx.mak's %.c: %.exp rule).
# build_prx.mak has no PRX_EXPORTS support, so it must be listed here.
OBJS = main.o minIni.o menu.o exports.o

MININI_DEFINES = -DNDEBUG -DINI_READONLY -DINI_FILETYPE=SceUID -DPORTABLE_STRNICMP -DINI_NOFLOAT

CFLAGS = -Os -G0 -Wall -std=gnu99 -fshort-wchar -fno-pic -mno-check-zero-division $(MININI_DEFINES) -DKPRINTF_ENABLED -DCONFIG_6xx=1 $(EXTRA_DEFINES)
CXXFLAGS = $(CFLAGS) -fno-exceptions -fno-rtti
ASFLAGS = $(CFLAGS)

BUILD_PRX = 1
PSP_FW_VERSION = 660

INCDIR = include
LIBDIR = lib

# -nodefaultlibs prevents psp-gcc's default specs from auto-linking newlib's
# libc (which drags in __sinit, __retarget_lock_*, _ctype_, etc., causing
# Kernel_Library / ThreadManForUser / sceNetInet imports that the PSP module
# loader rejects for a user-mode plugin).
# -Wl,-T,discard.ld supplements the SDK's linker script with /DISCARD/ entries
# for sections modern binutils emits that the PSP loader can't handle
# (.MIPS.abiflags assigns itself an LMA that collides with .text).
LDFLAGS = -nodefaultlibs -Wl,-T,discard.ld

LIBS = -Llib -lpspsystemctrl_user -lpspkubridge -lpspvshctrl -lpspsystemctrl_kernel -lpspumd -lpspdisplay -lpspreg -lpspvshbridge -lpsppower -lpspusb -lpspctrl -lpspuser -lpspmodinfo -lgcc

PSPSDK = $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build_prx.mak

menu.o: menu.c menu.h menu_data.h

# Regenerate menu_data.h (built-in English + fallback font) after editing
# lang/xmbih_en.txt; it also checks every translation's line count.
# Needs python3; fetches GNU Unifont into tools/cache/ on first use. The
# header is committed, so a normal build does not need python.
.PHONY: menu-data
menu-data:
	python3 tools/gen_menu_data.py

# Drop a copy of the built PRX into release/ so it's the single canonical
# location for the ready-to-flash binary (and the one .prx that's tracked
# in git per .gitignore's `!release/*.prx` rule).
all: install-release
.PHONY: install-release
install-release: $(TARGET).prx
	@mkdir -p release
	cp -f $(TARGET).prx release/$(TARGET).prx

# Boot-trace build. Writes xmbih.txt next to xmbih.ini, one fsync'd line per
# stage, so a crash leaves the last thing that ran as the final line.
# Builds under a DIFFERENT target name and cleans on both sides, so it can
# never race or clobber the canonical release/xmbih.prx.
.PHONY: diag
diag:
	$(MAKE) clean
	$(MAKE) TARGET=xmbih-DIAG EXTRA_DEFINES=-DXMBIH_LOG=1
	$(MAKE) clean
	@echo "built xmbih-DIAG.prx (rename to xmbih.prx on the device)"

# Single-write hook-chain probe. Its runtime behavior otherwise matches the
# production build, so timing-sensitive boot failures are not hidden by the
# full diagnostic's per-item and per-UMD filesystem traffic.
.PHONY: chain-probe
chain-probe:
	$(MAKE) clean
	$(MAKE) TARGET=xmbih-CHAIN EXTRA_DEFINES=-DXMBIH_CHAIN_PROBE=1
	$(MAKE) clean
	@echo "built xmbih-CHAIN.prx (rename to xmbih.prx on the device)"

# Production-timing isolation builds for the PRO+Categories-Lite inserted-UMD
# crash. Neither writes a diagnostic log. Test NO-BOOT-ASYNC first; if it still
# crashes, test NO-MEDIA-REMOVE to isolate the synchronous shifted-removal path.
.PHONY: isolate-no-boot-async isolate-no-media-remove
isolate-no-boot-async:
	$(MAKE) clean
	$(MAKE) TARGET=xmbih-ISO-NO-BOOT-ASYNC EXTRA_DEFINES=-DXMBIH_ISOLATE_NO_BOOT_ASYNC=1
	$(MAKE) clean
	@echo "built xmbih-ISO-NO-BOOT-ASYNC.prx (rename to xmbih.prx on the device)"

isolate-no-media-remove:
	$(MAKE) clean
	$(MAKE) TARGET=xmbih-ISO-NO-MEDIA-REMOVE EXTRA_DEFINES=-DXMBIH_ISOLATE_NO_MEDIA_REMOVE=1
	$(MAKE) clean
	@echo "built xmbih-ISO-NO-MEDIA-REMOVE.prx (rename to xmbih.prx on the device)"

# No-log production-timing candidate: on non-ARK CFW with Categories Lite,
# START_AT uses a settled focus owner and native row movement (no item replay).
.PHONY: pro-start-candidate
pro-start-candidate:
	$(MAKE) clean
	$(MAKE) TARGET=xmbih-PRO-START
	$(MAKE) clean
	@echo "built xmbih-PRO-START.prx (rename to xmbih.prx on the device)"

# Full crash-preserving trace of the PRO synchronous UMD candidate. Human-
# readable output is xmbih.txt beside xmbih.ini.
.PHONY: pro-sync-umd-log
pro-sync-umd-log:
	$(MAKE) clean
	$(MAKE) TARGET=xmbih-PRO-SYNC-UMD-LOG EXTRA_DEFINES=-DXMBIH_LOG=1
	$(MAKE) clean
	@echo "built xmbih-PRO-SYNC-UMD-LOG.prx; writes xmbih.txt"

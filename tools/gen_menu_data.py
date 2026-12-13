#!/usr/bin/env python3
"""Generate menu_data.h for the XMBIH on-screen settings menu.

Inputs:
  lang/xmbih_<code>.txt  one UTF-8 string per line, in STRING_IDS order
                         (blank lines are skipped, same as Game Categories
                         Lite). On the PSP they go in a "translations"
                         folder next to xmbih.prx.
  GNU Unifont .hex               16px bitmap glyphs (GPLv2+ with font
                                 exception / OFL)

Output: menu_data.h, compiled into the prx: the string-ID enum, the English
strings (used when no translation file can be read) and a fallback font:
printable ASCII, Latin-1, Latin Extended-A, Cyrillic and a few UI symbols.
The menu normally draws text with the PSP's own fonts from flash0:/font, so
the other languages need no glyphs here; every translation file is still
checked for the right number of lines.

Usage: python3 tools/gen_menu_data.py [--unifont PATH]
The default Unifont path is tools/cache/unifont.hex; it is downloaded there if
missing.
"""

import argparse
import gzip
import os
import sys
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
UNIFONT_URL = ("https://unifoundry.com/pub/unifont/unifont-16.0.04/"
               "font-builds/unifont-16.0.04.hex.gz")

# PSP system language order (registry /CONFIG/SYSTEM/XMB language), using the
# same file codes as Game Categories Lite: ch1 = Traditional, ch2 = Simplified.
LANGS = ["ja", "en", "fr", "es", "de", "it", "nl", "pt", "ru", "ko", "ch1", "ch2"]

STRING_IDS = """
TITLE
TAB_GLOBAL TAB_SETTINGS TAB_EXTRAS TAB_PHOTO TAB_MUSIC TAB_VIDEO TAB_GAME
TAB_NETWORK TAB_PSN
VAL_OFF VAL_ON VAL_SHOW VAL_HIDE VAL_HIDE_ITEMS VAL_HIDE_CATEGORY
G_USE_PLUGIN G_MOVE_ARK_EXTRAS G_START_AT_MS G_HIDE_ALL
S_SYSTEM_UPDATE S_USB S_VIDEO S_PHOTO S_SYSTEM S_THEME S_DATE S_POWERSAVE
S_BLUETOOTH S_DISPLAY S_SOUND S_SECURITY S_RSS S_NETWORK
E_1SEG E_TDMB E_BOOKREADER E_DIGITAL_COMICS E_XRADAR E_CFW_SETTINGS
E_PLUGINS_MANAGER E_CUSTOM_LAUNCHER
P_CAMERA MEMORY_STICK SYSTEM_STORAGE
M_MUSIC_UNLIMITED M_SENSME
GM_GAME_SHARING GM_UMD_UPDATE GM_SAVEDATA_MS GM_SAVEDATA_EF GM_RESUME_GAME
N_ONLINE_MANUAL N_LOCATIONFREE N_SKYPE N_REMOTE_PLAY N_INTERNET_RADIO
N_RSS_CHANNEL N_BROWSER N_SEARCH N_PSSPOT N_GO_MESSENGER
PSN_ACCOUNT PSN_STORE PSN_INFO_BOARD
HELP_NAV BTN_SAVE_EXIT BTN_CANCEL
MSG_SAVED MSG_RESTART BTN_RESTART_NOW BTN_LATER MSG_SAVE_FAILED BTN_OK
""".split()

# Glyphs drawn by the menu code itself (arrows, PSP face buttons, ellipsis).
UI_SYMBOLS = "◀▶▲▼←↑→↓✕○△□…·™®"

BASE_RANGES = [
    (0x20, 0x7E),     # ASCII
    (0xA0, 0xFF),     # Latin-1 Supplement
    (0x100, 0x17F),   # Latin Extended-A
    (0x400, 0x45F),   # Cyrillic
]


def read_lang(path):
    with open(path, "rb") as f:
        data = f.read()
    if data.startswith(b"\xef\xbb\xbf"):
        data = data[3:]
    lines = [ln.strip(" \t") for ln in data.decode("utf-8").splitlines()]
    return [ln for ln in lines if ln]


def load_unifont(path):
    if not os.path.exists(path):
        os.makedirs(os.path.dirname(path), exist_ok=True)
        print("downloading", UNIFONT_URL, file=sys.stderr)
        with urllib.request.urlopen(UNIFONT_URL) as r:
            raw = gzip.decompress(r.read())
        with open(path, "wb") as f:
            f.write(raw)
    glyphs = {}
    with open(path, "r", encoding="ascii") as f:
        for line in f:
            cp, _, bits = line.strip().partition(":")
            if cp and bits:
                glyphs[int(cp, 16)] = bytes.fromhex(bits)
    return glyphs


def c_string(s):
    """UTF-8 C string literal using octal escapes for non-ASCII bytes (a hex
    escape would swallow a following hex-digit character)."""
    out = []
    for b in s.encode("utf-8"):
        if b in (0x22, 0x5C):
            out.append("\\" + chr(b))
        elif 0x20 <= b < 0x7F:
            out.append(chr(b))
        else:
            out.append("\\%03o" % b)
    return '"' + "".join(out) + '"'


def glyph_bits(font, cp):
    g = font[cp]
    if len(g) not in (16, 32):
        sys.exit("unexpected glyph size for U+%04X" % cp)
    return g


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--unifont", default=os.path.join(ROOT, "tools", "cache", "unifont.hex"))
    args = ap.parse_args()

    tr_dir = os.path.join(ROOT, "lang")
    out_h = os.path.join(ROOT, "menu_data.h")

    n = len(STRING_IDS)
    tables = {}
    for code in LANGS:
        path = os.path.join(tr_dir, "xmbih_%s.txt" % code)
        lines = read_lang(path)
        if len(lines) != n:
            sys.exit("%s: expected %d strings, found %d" % (path, n, len(lines)))
        tables[code] = lines
    english = tables["en"]

    font = load_unifont(args.unifont)

    # Base glyphs, compiled in. Unassigned Latin/Cyrillic slots are simply
    # absent from Unifont; anything the UI or English actually uses must exist.
    must = set(ord(c) for c in UI_SYMBOLS)
    for s in english:
        must.update(ord(c) for c in s)
    base = set(must)
    for lo, hi in BASE_RANGES:
        base.update(range(lo, hi + 1))
    missing = sorted(cp for cp in must if cp > 0xFFFF or cp not in font)
    if missing:
        sys.exit("no Unifont glyph for: " + " ".join("U+%04X" % cp for cp in missing))
    base_cps = sorted(cp for cp in base if cp in font)

    bits = bytearray()
    offs = []
    wide = []
    for cp in base_cps:
        g = glyph_bits(font, cp)
        offs.append(len(bits))
        wide.append(len(g) == 32)
        bits += g

    blob = bytearray()
    str_offs = []
    for s in english:
        str_offs.append(len(blob))
        blob += s.encode("utf-8") + b"\0"

    o = []
    o.append("/* GENERATED by tools/gen_menu_data.py from lang/xmbih_en.txt and")
    o.append("   GNU Unifont (http://unifoundry.com, GPLv2+ with font embedding exception).")
    o.append("   Do not edit by hand: edit lang/xmbih_en.txt and run")
    o.append("   `make menu-data`. */")
    o.append("#ifndef MENU_DATA_H")
    o.append("#define MENU_DATA_H")
    o.append("")
    o.append("enum {")
    for i, sid in enumerate(STRING_IDS):
        o.append("\tSTR_%s = %d," % (sid, i))
    o.append("\tSTR_COUNT = %d" % n)
    o.append("};")
    o.append("")
    o.append("/* System language order (registry /CONFIG/SYSTEM/XMB language). */")
    o.append("#define MENU_LANG_COUNT %d" % len(LANGS))
    o.append("static const char *const menu_lang_codes[MENU_LANG_COUNT] = {")
    o.append("\t" + ", ".join('"%s"' % c for c in LANGS))
    o.append("};")
    o.append("")
    o.append("/* Built-in English, NUL-separated: used when no translation file loads. */")
    o.append("static const char menu_str_en[] =")
    for s in english:
        o.append("\t" + c_string(s) + ' "\\0"')
    o.append("\t;")
    o.append("")
    o.append("static const unsigned short menu_str_en_off[STR_COUNT] = {")
    for i in range(0, len(str_offs), 12):
        o.append("\t" + ", ".join(str(v) for v in str_offs[i:i + 12]) + ",")
    o.append("};")
    o.append("")
    o.append("/* Base glyphs: sorted code points, byte offset into menu_glyph_bits, and a")
    o.append("   wide flag (16x16, 2 bytes per row) vs narrow (8x16, 1 byte per row).")
    o.append("   Rows are MSB-first. Other text uses the PSP's flash0 fonts. */")
    o.append("#define MENU_GLYPH_COUNT %d" % len(base_cps))
    o.append("static const unsigned short menu_glyph_cp[MENU_GLYPH_COUNT] = {")
    for i in range(0, len(base_cps), 12):
        o.append("\t" + ", ".join("0x%04X" % c for c in base_cps[i:i + 12]) + ",")
    o.append("};")
    off_type = "unsigned short" if len(bits) <= 0xFFFF else "unsigned int"
    o.append("static const %s menu_glyph_off[MENU_GLYPH_COUNT] = {" % off_type)
    for i in range(0, len(offs), 12):
        o.append("\t" + ", ".join(str(v) for v in offs[i:i + 12]) + ",")
    o.append("};")
    wb = bytearray((len(base_cps) + 7) // 8)
    for i, w in enumerate(wide):
        if w:
            wb[i >> 3] |= 1 << (i & 7)
    o.append("static const unsigned char menu_glyph_wide[%d] = {" % len(wb))
    for i in range(0, len(wb), 16):
        o.append("\t" + ", ".join("0x%02X" % v for v in wb[i:i + 16]) + ",")
    o.append("};")
    o.append("static const unsigned char menu_glyph_bits[%d] = {" % len(bits))
    for i in range(0, len(bits), 16):
        o.append("\t" + ", ".join("0x%02X" % v for v in bits[i:i + 16]) + ",")
    o.append("};")
    o.append("")
    o.append("#endif")

    with open(out_h, "w", encoding="ascii", newline="\n") as f:
        f.write("\n".join(o) + "\n")

    print("menu_data.h: %d English strings (%d bytes), %d glyphs (%d bytes)" % (
        n, len(blob), len(base_cps), len(bits)))


if __name__ == "__main__":
    main()

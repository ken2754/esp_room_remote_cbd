#!/usr/bin/env python3
"""
Generate 4bpp anti-aliased Japanese bitmap font pack (jp_fonts.bin)
for esp_room_remote_cbd's dedicated 4MB 'fonts' flash partition (ES3C40P 320x480 IPS).

Uses Noto Sans CJK JP (Regular & Bold) via Pillow FreeType rasterization:
  - jp_16_reg  : 16px Regular (UI subtitles, settings, keyboard, badges)
  - jp_20_reg  : 20px Regular (artist names, favorites, buttons, dialogs)
  - jp_26_bold : 26px Bold    (now-playing track titles, screen headers)

Binary format ("EPDF" v2, little-endian, 4-byte aligned):
  Header (8 bytes):
    magic[4]      = "EPDF"
    version       = uint16 (2)
    font_count    = uint16 (3)
  Font entry table (36 bytes each):
    name[16]      (null-padded ASCII, e.g. "jp_20_reg")
    line_height   (uint8)
    base_line     (uint8, distance from bottom of line_height up to baseline)
    bpp           (uint8, 4)
    reserved      (uint8, 0)
    glyph_count   (uint32)
    glyphs_offset (uint32, from file start, 4-byte aligned)
    bitmap_offset (uint32, from file start, 4-byte aligned)
    bitmap_size   (uint32)
  Glyph table (sorted by codepoint ascending, 16 bytes each):
    codepoint     (uint32)
    bitmap_offset (uint32, relative to font's bitmap_offset)
    box_w         (uint8)
    box_h         (uint8)
    ofs_x         (int8, LVGL horizontal offset from cursor)
    ofs_y         (int8, LVGL vertical offset UPWARDS from baseline to box bottom)
    adv_w         (uint8, advance width in pixels)
    stride        (uint8, bytes per row = (box_w + 1) // 2)
    reserved[2]   (uint8[2])
  Bitmap payload:
    4bpp packed MSB-first per row (high nibble = even x, low nibble = odd x),
    row-aligned to byte boundary (stride bytes per row).
"""

import argparse
import os
import struct
import sys
from PIL import ImageFont

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = os.path.abspath(os.path.join(SCRIPT_DIR, ".."))
DEFAULT_OUT = os.path.join(REPO_ROOT, "main", "jp_fonts.bin")

DEFAULT_REG_FONT = "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc"
DEFAULT_BOLD_FONT = "/usr/share/fonts/opentype/noto/NotoSansCJK-Bold.ttc"
MAX_PARTITION_BYTES = 4 * 1024 * 1024  # 4MB 'fonts' partition

# Common UTF-8 Japanese aliases so variant codepoints always render cleanly
UNICODE_ALIASES = {
    0xFF5E: 0x301C,  # FULLWIDTH TILDE -> WAVE DASH
    0xFF0D: 0x2212,  # FULLWIDTH HYPHEN-MINUS -> MINUS SIGN
    0x2014: 0x2015,  # EM DASH -> HORIZONTAL BAR
    0x2013: 0x2010,  # EN DASH -> HYPHEN
    0x2225: 0x2016,  # PARALLEL TO -> DOUBLE VERTICAL LINE
    0xFFE0: 0x00A2,  # FULLWIDTH CENT SIGN
    0xFFE1: 0x00A3,  # FULLWIDTH POUND SIGN
    0xFFE2: 0x00AC,  # FULLWIDTH NOT SIGN
}


def collect_codepoints(include_jis_level2: bool = True):
    """Collect ASCII, Latin-1, halfwidth/fullwidth, Kana, JIS X 0208 L1 (+ optional L2) Kanji, symbols."""
    cps = set()

    # Printable ASCII (0x20..0x7E)
    for c in range(0x20, 0x7F):
        cps.add(c)

    # Latin-1 Supplement printable (0xA0..0xFF: accented European artist/track names)
    for c in range(0xA0, 0x100):
        cps.add(c)

    # Common typography, music & UI symbols (NOTE: intentionally exclude PUA 0xF000+ for LV_SYMBOL_*)
    extra = [
        0x2010, 0x2013, 0x2014, 0x2015,  # Hyphens / dashes
        0x2018, 0x2019, 0x201C, 0x201D,  # Curly quotes
        0x2022,  # Bullet
        0x2026,  # Horizontal ellipsis
        0x203B,  # Reference mark
        0x2190, 0x2191, 0x2192, 0x2193,  # Arrows
        0x2212,  # Minus sign
        0x25B6, 0x25BC, 0x25BE,  # Play / dropdown triangles
        0x2605, 0x2606,  # Stars
        0x266A, 0x266B,  # Musical notes
        0x26A1,  # High voltage / plug symbol
        0x2713, 0x2714, 0x2715, 0x2717,  # Checkmarks & cross
        0x3000,  # Ideographic space
        0xFF5E,  # Fullwidth tilde
    ]
    cps.update(extra)

    # Halfwidth Katakana & punctuation (U+FF61..U+FF9F)
    for c in range(0xFF61, 0xFFA0):
        cps.add(c)

    # Fullwidth ASCII & punctuation (U+FF01..U+FF5E)
    for c in range(0xFF01, 0xFF5F):
        cps.add(c)

    # JIS X 0208 via EUC-JP:
    #   Ku 1..8   (b1 0xA1..0xA8): Symbols, Digits, Latin, Hiragana, Katakana, Greek, Cyrillic, Box
    #   Ku 16..47 (b1 0xB0..0xCF): JIS Level 1 Kanji (2,965 chars)
    #   Ku 48..84 (b1 0xD0..0xF4): JIS Level 2 Kanji (3,390 chars)
    b1_max = 0xFF if include_jis_level2 else 0xD0
    for b1 in range(0xA1, b1_max):
        for b2 in range(0xA1, 0xFF):
            try:
                ch = bytes([b1, b2]).decode("euc_jp")
                if len(ch) == 1:
                    cps.add(ord(ch))
            except UnicodeDecodeError:
                pass

    # CP932 common extensions (NEC special chars, Roman numerals, circled numbers)
    for lead in (0x87,):
        for trail in range(0x40, 0x9F):
            if trail == 0x7F:
                continue
            try:
                ch = bytes([lead, trail]).decode("cp932")
                if len(ch) == 1:
                    cps.add(ord(ch))
            except UnicodeDecodeError:
                pass

    # Strictly exclude Private Use Area (U+E000..U+F8FF) so LVGL falls back to Montserrat LV_SYMBOL_*
    cps = {cp for cp in cps if not (0xE000 <= cp <= 0xF8FF)}
    return sorted(cps)


def rasterize_font_4bpp(font_path: str, pixel_size: int, codepoints, ttc_index: int = 0):
    """Rasterize glyphs at pixel_size into tight-cropped 4bpp anti-aliased bitmaps."""
    font = ImageFont.truetype(font_path, pixel_size, index=ttc_index)
    _, raw_descent = font.getmetrics()
    # Keep CJK line height natural and compact while avoiding clipping
    base_line = max(2, min(64, int(raw_descent)))
    line_height = max(pixel_size + base_line, 1)

    glyphs = []
    packed_bytes = bytearray()

    for cp in codepoints:
        ch = chr(cp)
        try:
            mask, (off_x, off_y) = font.getmask2(ch, mode="L", anchor="ls")
            adv_f = font.getlength(ch)
        except Exception:
            if cp in UNICODE_ALIASES:
                alt = chr(UNICODE_ALIASES[cp])
                mask, (off_x, off_y) = font.getmask2(alt, mode="L", anchor="ls")
                adv_f = font.getlength(alt)
            else:
                continue

        adv_w = max(1, min(255, int(round(adv_f))))
        w, h = mask.size

        if w <= 0 or h <= 0:
            # Whitespace glyph (e.g., U+0020 space, U+3000 ideographic space)
            glyphs.append((cp, 0, 0, 0, 0, 0, adv_w, 0))
            continue

        raw = bytes(mask)
        # Quantize 8-bit alpha -> 4-bit (0..15) and find tight non-zero bbox
        min_x, max_x = w, -1
        min_y, max_y = h, -1
        qrows = []
        for ry in range(h):
            base = ry * w
            row_q = [(raw[base + rx] * 15 + 127) // 255 for rx in range(w)]
            qrows.append(row_q)
            for rx, v in enumerate(row_q):
                if v:
                    if rx < min_x:
                        min_x = rx
                    if rx > max_x:
                        max_x = rx
                    if ry < min_y:
                        min_y = ry
                    if ry > max_y:
                        max_y = ry

        if max_x < min_x or max_y < min_y:
            glyphs.append((cp, 0, 0, 0, 0, 0, adv_w, 0))
            continue

        gw = min(255, max_x - min_x + 1)
        gh = min(255, max_y - min_y + 1)
        trim_off_x = off_x + min_x
        trim_off_y = off_y + min_y

        # LVGL ofs_y is distance UPWARDS from baseline to the bottom of the glyph box
        lv_ofs_x = max(-128, min(127, trim_off_x))
        lv_ofs_y = max(-128, min(127, -(trim_off_y + gh)))

        stride = (gw + 1) // 2
        bm_offset = len(packed_bytes)

        for py in range(min_y, min_y + gh):
            row_q = qrows[py]
            for bx in range(stride):
                px0 = min_x + bx * 2
                hi = row_q[px0] & 0x0F
                if bx * 2 + 1 < gw:
                    lo = row_q[px0 + 1] & 0x0F
                else:
                    lo = 0
                packed_bytes.append((hi << 4) | lo)

        glyphs.append((cp, bm_offset, gw, gh, lv_ofs_x, lv_ofs_y, adv_w, stride))

    return {
        "line_height": min(255, line_height),
        "base_line": min(255, base_line),
        "bpp": 4,
        "glyphs": glyphs,
        "bitmap": bytes(packed_bytes),
    }


def align4(n: int) -> int:
    return (n + 3) & ~3


def write_epdf_v2(rendered, out_path: str):
    header_size = 8
    entry_size = 36
    cursor = align4(header_size + entry_size * len(rendered))

    entries_bin = bytearray()
    payload_bin = bytearray()
    payload_pad = cursor - (header_size + entry_size * len(rendered))

    for name, data in rendered:
        glyphs = data["glyphs"]
        bitmap = data["bitmap"]

        glyphs_offset = cursor
        glyphs_bytes = bytearray()
        for cp, boff, gw, gh, xoff, yoff, adv_w, stride in glyphs:
            glyphs_bytes += struct.pack("<IIBBbbBB2x", cp, boff, gw, gh, xoff, yoff, adv_w, stride)
        cursor = align4(glyphs_offset + len(glyphs_bytes))
        pad_g = cursor - (glyphs_offset + len(glyphs_bytes))

        bitmap_offset = cursor
        cursor = align4(bitmap_offset + len(bitmap))
        pad_b = cursor - (bitmap_offset + len(bitmap))

        name_bytes = name.encode("ascii")[:15].ljust(16, b"\x00")
        entries_bin += struct.pack(
            "<16sBBBBIIII",
            name_bytes,
            data["line_height"],
            data["base_line"],
            data["bpp"],
            0,
            len(glyphs),
            glyphs_offset,
            bitmap_offset,
            len(bitmap),
        )

        payload_bin += glyphs_bytes + (b"\x00" * pad_g) + bitmap + (b"\x00" * pad_b)

    header_bin = struct.pack("<4sHH", b"EPDF", 2, len(rendered))

    os.makedirs(os.path.dirname(out_path), exist_ok=True)
    with open(out_path, "wb") as f:
        f.write(header_bin)
        f.write(entries_bin)
        if payload_pad:
            f.write(b"\x00" * payload_pad)
        f.write(payload_bin)

    total_bytes = os.path.getsize(out_path)
    print(f"Wrote {out_path} ({total_bytes} bytes / {total_bytes / 1024.0:.1f} KB / {total_bytes / (1024.0 * 1024.0):.2f} MB)")
    if total_bytes > MAX_PARTITION_BYTES:
        print(f"ERROR: Output size {total_bytes} exceeds 4MB partition limit ({MAX_PARTITION_BYTES})!", file=sys.stderr)
        sys.exit(1)


def main():
    parser = argparse.ArgumentParser(description="Generate 4bpp anti-aliased Japanese font pack (EPDF v2)")
    parser.add_argument("-o", "--out", default=DEFAULT_OUT, help="Output binary path")
    parser.add_argument("--reg-font", default=DEFAULT_REG_FONT, help="Path to NotoSansCJK-Regular.ttc")
    parser.add_argument("--bold-font", default=DEFAULT_BOLD_FONT, help="Path to NotoSansCJK-Bold.ttc")
    args = parser.parse_args()

    cps_full = collect_codepoints(include_jis_level2=True)
    cps_l1 = collect_codepoints(include_jis_level2=False)
    print(f"Collected {len(cps_full)} full (JIS L1+L2) and {len(cps_l1)} JIS L1 codepoints.")

    # jp_16_reg & jp_20_reg include full JIS L1+L2; jp_26_bold includes full JIS L1
    # (rare L2 kanji in 26px titles fall back seamlessly to jp_20_reg at runtime).
    specs = [
        ("jp_16_reg", args.reg_font, 16, cps_full),
        ("jp_20_reg", args.reg_font, 20, cps_full),
        ("jp_26_bold", args.bold_font, 26, cps_l1),
    ]

    rendered = []
    for name, font_path, px, cps in specs:
        print(f"Rasterizing {name} ({px}px, 4bpp, {len(cps)} cps) from {os.path.basename(font_path)}...")
        data = rasterize_font_4bpp(font_path, px, cps, ttc_index=0)
        print(
            f"  -> {len(data['glyphs'])} glyphs, {len(data['bitmap'])} bitmap bytes "
            f"({len(data['bitmap']) / 1024.0:.1f} KB), line_h={data['line_height']}, base={data['base_line']}"
        )
        rendered.append((name, data))

    write_epdf_v2(rendered, args.out)


if __name__ == "__main__":
    main()

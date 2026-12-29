#!/usr/bin/env python3
"""Slice and encode Tofu sprite sheets into compact RLE-indexed LVGL assets.

Each frame is stored in flash as:
  - 256-entry RGB565+A8 palette (768 bytes, entry 0 = fully transparent)
  - Byte-RLE compressed 8-bit palette index stream

At runtime, muse_charm_ui.c unpacks only the active frame (~0.5 ms) into a
single reusable RGB565A8 draw buffer in PSRAM (0 bytes internal RAM, ~300 KB
flash for 20 animated state frames).
"""

from __future__ import annotations

import argparse
from collections import deque
from dataclasses import dataclass
from pathlib import Path
from PIL import Image


@dataclass(frozen=True)
class FrameSpec:
    name: str
    sheet: str
    row: int
    col: int
    # Extra Y lift when jumping (relative to standing feet baseline)
    anchor_bottom: bool = True


# 20 curated Phase 1 frames covering all voice, idle, and tap reaction states.
FRAMES: list[FrameSpec] = [
    # Canva background-removed cutouts (alpha preserved: eye whites stay opaque
    # in dark mode, unlike white-keying the sheets which punched eyes out).
    FrameSpec("idle_0", "canva/idle_0.png", 0, 0),
    FrameSpec("idle_1", "canva/idle_1.png", 0, 0),
    FrameSpec("idle_2", "canva/idle_2.png", 0, 0),
    FrameSpec("idle_3", "canva/idle_3.png", 0, 0),
    FrameSpec("blink_half", "canva/blink_0.png", 0, 0),
    FrameSpec("blink_closed", "canva/blink_1.png", 0, 0),
    FrameSpec("listen_0", "canva/listening_0.png", 0, 0),
    FrameSpec("listen_1", "canva/listening_1.png", 0, 0),
    FrameSpec("talk_0", "canva/talking_0.png", 0, 0),
    FrameSpec("talk_1", "canva/talking_1.png", 0, 0),
    FrameSpec("talk_2", "canva/talking_2.png", 0, 0),
    FrameSpec("talk_3", "canva/talking_3.png", 0, 0),
    FrameSpec("think_0", "canva/thinking_0.png", 0, 0),
    FrameSpec("think_1", "canva/thinking_1.png", 0, 0),
    FrameSpec("think_2", "canva/thinking_0.png", 0, 0),
    FrameSpec("wave_0", "canva/wave_0.png", 0, 0),
    FrameSpec("wave_1", "canva/wave_1.png", 0, 0),
    FrameSpec("wave_2", "canva/wave_2.png", 0, 0),
    FrameSpec("wave_3", "canva/wave_3.png", 0, 0),
    FrameSpec("happy_0", "canva/happy_0.png", 0, 0, anchor_bottom=False),
    FrameSpec("happy_1", "canva/happy_1.png", 0, 0, anchor_bottom=False),
    FrameSpec("shy_0", "canva/shy_0.png", 0, 0),
    FrameSpec("shy_1", "canva/shy_1.png", 0, 0),
    FrameSpec("shy_2", "canva/shy_2.png", 0, 0),
    FrameSpec("shy_3", "canva/shy_3.png", 0, 0),
    FrameSpec("kiss_0", "canva/kiss_0.png", 0, 0),
    FrameSpec("kiss_1", "canva/kiss_1.png", 0, 0),
    FrameSpec("kiss_2", "canva/kiss_2.png", 0, 0),
    FrameSpec("sleepy_0", "canva/sleepy_0.png", 0, 0),
    FrameSpec("sleepy_1", "canva/sleepy_1.png", 0, 0),
    FrameSpec("wake_0", "canva/wake_0.png", 0, 0),
    FrameSpec("wake_1", "canva/wake_1.png", 0, 0),
    FrameSpec("wake_2", "canva/wake_2.png", 0, 0),
    FrameSpec("wake_3", "canva/wake_3.png", 0, 0),
]


def _find_runs(mask: list[bool], min_len: int) -> list[tuple[int, int]]:
    runs: list[tuple[int, int]] = []
    start: int | None = None
    for i, val in enumerate(mask):
        if val and start is None:
            start = i
        elif not val and start is not None:
            if i - start >= min_len:
                runs.append((start, i - 1))
            start = None
    if start is not None and len(mask) - start >= min_len:
        runs.append((start, len(mask) - 1))
    return runs


def detect_sheet_cells(im: Image.Image) -> list[list[tuple[int, int, int, int]]]:
    """Return 2D grid [row][col] of (x0, y0, x1, y1) inclusive bounding boxes."""
    rgb = im.convert("RGB")
    w, h = rgb.size
    px = rgb.load()
    row_has = [
        any(px[x, y][0] < 245 or px[x, y][1] < 245 or px[x, y][2] < 245 for x in range(w))
        for y in range(h)
    ]
    rows = _find_runs(row_has, 40)
    grid: list[list[tuple[int, int, int, int]]] = []
    for y0, y1 in rows:
        col_has = [
            any(
                px[x, y][0] < 245 or px[x, y][1] < 245 or px[x, y][2] < 245
                for y in range(y0, y1 + 1)
            )
            for x in range(w)
        ]
        cols = _find_runs(col_has, 30)
        row_boxes: list[tuple[int, int, int, int]] = []
        for x0, x1 in cols:
            # Tighten vertical bounds per cell
            cy0, cy1 = y1, y0
            for y in range(y0, y1 + 1):
                for x in range(x0, x1 + 1):
                    r, g, b = px[x, y]
                    if r < 245 or g < 245 or b < 245:
                        if y < cy0:
                            cy0 = y
                        if y > cy1:
                            cy1 = y
                        break
            row_boxes.append((x0, cy0, x1, cy1))
        grid.append(row_boxes)
    return grid


def remove_white_bg(cell: Image.Image) -> Image.Image:
    """Remove exterior white background and enclosed arm/hair/leg white gaps.

    Preserves Tofu's white camisole by checking border-pixel luminance around
    interior pure-white components: background holes are bounded directly by
    dark line-art/hair/skin, whereas camisole highlights are surrounded by
    off-white fabric shading.
    """
    # Add 4 px pure-white border so exterior BFS wraps cleanly around all sides.
    pad = 4
    w0, h0 = cell.size
    canvas = Image.new("RGB", (w0 + pad * 2, h0 + pad * 2), (255, 255, 255))
    canvas.paste(cell.convert("RGB"), (pad, pad))
    w, h = canvas.size
    px = canvas.load()

    def is_ext_bg(x: int, y: int) -> bool:
        r, g, b = px[x, y]
        return min(r, g, b) >= 232 and (max(r, g, b) - min(r, g, b)) <= 22

    bg = bytearray(w * h)
    q: deque[tuple[int, int]] = deque()
    for x in range(w):
        for y in (0, h - 1):
            if not bg[y * w + x] and is_ext_bg(x, y):
                bg[y * w + x] = 1
                q.append((x, y))
    for y in range(h):
        for x in (0, w - 1):
            if not bg[y * w + x] and is_ext_bg(x, y):
                bg[y * w + x] = 1
                q.append((x, y))

    while q:
        cx, cy = q.popleft()
        for nx, ny in ((cx - 1, cy), (cx + 1, cy), (cx, cy - 1), (cx, cy + 1)):
            if 0 <= nx < w and 0 <= ny < h:
                idx = ny * w + nx
                if not bg[idx] and is_ext_bg(nx, ny):
                    bg[idx] = 1
                    q.append((nx, ny))

    # Detect enclosed pure-white gaps (between arm & body, hair & neck, legs).
    # Camisole interior sits around y in [0.26..0.48], x in [0.32..0.68] and its
    # pure-white highlights touch light fabric (luma > 210), whereas background
    # holes are sharply outlined by dark ink/skin/hair (luma < 205).
    seen = bytearray(w * h)

    def is_pure_white(x: int, y: int) -> bool:
        r, g, b = px[x, y]
        return min(r, g, b) >= 245 and (max(r, g, b) - min(r, g, b)) <= 12

    for y in range(1, h - 1):
        for x in range(1, w - 1):
            idx = y * w + x
            if bg[idx] or seen[idx] or not is_pure_white(x, y):
                continue
            comp: list[tuple[int, int]] = []
            border_lumas: list[int] = []
            cq: deque[tuple[int, int]] = deque([(x, y)])
            seen[idx] = 1
            while cq:
                cx, cy = cq.popleft()
                comp.append((cx, cy))
                for nx, ny in ((cx - 1, cy), (cx + 1, cy), (cx, cy - 1), (cx, cy + 1)):
                    if 0 <= nx < w and 0 <= ny < h:
                        nidx = ny * w + nx
                        if bg[nidx]:
                            continue
                        if is_pure_white(nx, ny):
                            if not seen[nidx]:
                                seen[nidx] = 1
                                cq.append((nx, ny))
                        else:
                            r, g, b = px[nx, ny]
                            border_lumas.append((r * 3 + g * 6 + b) // 10)
            if len(comp) < 12:
                continue
            avg_x = sum(p[0] for p in comp) / (len(comp) * w)
            avg_y = sum(p[1] for p in comp) / (len(comp) * h)
            in_camisole_zone = (0.30 <= avg_x <= 0.70) and (0.23 <= avg_y <= 0.49)
            dark_ratio = (
                sum(1 for lv in border_lumas if lv < 205) / max(1, len(border_lumas))
            )
            # Clear background holes cleanly, while never punching into camisole.
            if (not in_camisole_zone and dark_ratio >= 0.42) or (
                in_camisole_zone and dark_ratio >= 0.78 and len(comp) < 280
            ):
                for cx, cy in comp:
                    bg[cy * w + cx] = 1

    # Soft 1-px edge anti-alias + white defringe so dark/light themes both look crisp.
    out = Image.new("RGBA", (w, h))
    opx = out.load()
    for y in range(h):
        for x in range(w):
            if bg[y * w + x]:
                opx[x, y] = (0, 0, 0, 0)
                continue
            r, g, b = px[x, y]
            # Check if adjacent to background
            touches_bg = False
            for nx, ny in ((x - 1, y), (x + 1, y), (x, y - 1), (x, y + 1)):
                if 0 <= nx < w and 0 <= ny < h and bg[ny * w + nx]:
                    touches_bg = True
                    break
            if touches_bg:
                luma = (r * 3 + g * 6 + b) // 10
                if luma >= 215:
                    # Estimate coverage from distance to pure white and un-premultiply.
                    alpha = max(0, min(255, int((255 - luma) * 255 / 45)))
                    if alpha <= 16:
                        opx[x, y] = (0, 0, 0, 0)
                    else:
                        af = alpha / 255.0
                        dr = max(0, min(255, int((r - 255.0 * (1.0 - af)) / af)))
                        dg = max(0, min(255, int((g - 255.0 * (1.0 - af)) / af)))
                        db = max(0, min(255, int((b - 255.0 * (1.0 - af)) / af)))
                        opx[x, y] = (dr, dg, db, alpha)
                    continue
            opx[x, y] = (r, g, b, 255)

    # Crop tightly to non-transparent pixels
    bbox = out.getbbox()
    if bbox:
        out = out.crop(bbox)
    return out


def rgb888_to_rgb565(r: int, g: int, b: int) -> int:
    return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)


def quantize_frame_rgba(im: Image.Image) -> tuple[bytes, bytes]:
    """Quantize an RGBA image to 256 (rgb565_lo, rgb565_hi, alpha) entries + 1B indices.

    Index 0 is always fully transparent (0, 0, 0).
    Indices 1..215 are opaque pixels quantized via median-cut.
    Indices 216..255 are semi-transparent anti-aliased edge pixels.
    """
    rgba = im.convert("RGBA")
    w, h = rgba.size
    px = rgba.load()

    # Collect opaque image on magenta key for clean PIL median-cut quantization
    opaque_img = Image.new("RGB", (w, h), (0, 0, 0))
    opx = opaque_img.load()
    opaque_coords: list[tuple[int, int]] = []
    edge_coords: list[tuple[int, int]] = []

    for y in range(h):
        for x in range(w):
            r, g, b, a = px[x, y]
            if a < 12:
                continue
            elif a >= 244:
                opx[x, y] = (r, g, b)
                opaque_coords.append((x, y))
            else:
                edge_coords.append((x, y))

    # Build palette (256 * 3 bytes: rgb565_lo, rgb565_hi, alpha)
    palette = bytearray(256 * 3)
    # Entry 0 = transparent (0, 0, 0)

    # Quantize opaque pixels using PIL median-cut (215 colors)
    q_opaque = opaque_img.quantize(colors=215, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.NONE)
    raw_pal = q_opaque.getpalette()[: 215 * 3]
    qpx = q_opaque.load()
    for i in range(min(215, len(raw_pal) // 3)):
        r, g, b = raw_pal[i * 3 : i * 3 + 3]
        c565 = rgb888_to_rgb565(r, g, b)
        p = (i + 1) * 3
        palette[p + 0] = c565 & 0xFF
        palette[p + 1] = (c565 >> 8) & 0xFF
        palette[p + 2] = 255

    # Bucket semi-transparent edge pixels into up to 40 entries (indices 216..255)
    edge_buckets: dict[tuple[int, int, int, int], list[tuple[int, int, int, int]]] = {}
    for x, y in edge_coords:
        r, g, b, a = px[x, y]
        key = (r >> 5, g >> 5, b >> 5, a >> 5)
        edge_buckets.setdefault(key, []).append((r, g, b, a))

    # Keep top 40 most frequent edge buckets; map any extras to nearest bucket
    sorted_buckets = sorted(edge_buckets.items(), key=lambda kv: len(kv[1]), reverse=True)
    edge_entries: list[tuple[int, int, int, int]] = []
    bucket_to_idx: dict[tuple[int, int, int, int], int] = {}
    for bi, (key, vals) in enumerate(sorted_buckets[:40]):
        n = len(vals)
        ar = sum(v[0] for v in vals) // n
        ag = sum(v[1] for v in vals) // n
        ab = sum(v[2] for v in vals) // n
        aa = sum(v[3] for v in vals) // n
        idx = 216 + bi
        c565 = rgb888_to_rgb565(ar, ag, ab)
        p = idx * 3
        palette[p + 0] = c565 & 0xFF
        palette[p + 1] = (c565 >> 8) & 0xFF
        palette[p + 2] = aa
        edge_entries.append((ar, ag, ab, aa))
        bucket_to_idx[key] = idx

    indices = bytearray(w * h)
    for y in range(h):
        row_off = y * w
        for x in range(w):
            r, g, b, a = px[x, y]
            if a < 12:
                indices[row_off + x] = 0
            elif a >= 244:
                indices[row_off + x] = min(215, qpx[x, y] + 1)
            else:
                key = (r >> 5, g >> 5, b >> 5, a >> 5)
                idx = bucket_to_idx.get(key)
                if idx is None and edge_entries:
                    best_i = 0
                    best_d = 1 << 30
                    for ei, (er, eg, eb, ea) in enumerate(edge_entries):
                        d = (r - er) ** 2 + (g - eg) ** 2 + (b - eb) ** 2 + (a - ea) ** 2 * 2
                        if d < best_d:
                            best_d = d
                            best_i = ei
                    idx = 216 + best_i
                indices[row_off + x] = idx if idx is not None else 0

    return bytes(palette), bytes(indices)


def rle_encode(data: bytes) -> bytes:
    """Compact byte RLE:
    - 0x80..0xFF: repeat next byte (ctrl - 0x80) + 3 times (3..130)
    - 0x00..0x7F: copy next (ctrl + 1) literal bytes (1..128)
    """
    out = bytearray()
    n = len(data)
    i = 0
    while i < n:
        # Check for run >= 3
        run_val = data[i]
        run_len = 1
        while i + run_len < n and data[i + run_len] == run_val and run_len < 130:
            run_len += 1
        if run_len >= 3:
            out.append(0x80 | (run_len - 3))
            out.append(run_val)
            i += run_len
            continue

        # Accumulate literal bytes until a run >= 3 or limit 128
        lit_start = i
        lit_len = 0
        while i < n and lit_len < 128:
            if i + 2 < n and data[i] == data[i + 1] == data[i + 2]:
                break
            i += 1
            lit_len += 1
        out.append(lit_len - 1)
        out.extend(data[lit_start : lit_start + lit_len])
    return bytes(out)


def rle_decode(enc: bytes, expected_len: int) -> bytes:
    out = bytearray()
    i = 0
    n = len(enc)
    while i < n and len(out) < expected_len:
        ctrl = enc[i]
        i += 1
        if ctrl & 0x80:
            count = (ctrl & 0x7F) + 3
            val = enc[i]
            i += 1
            out.extend(bytes([val]) * count)
        else:
            count = ctrl + 1
            out.extend(enc[i : i + count])
            i += count
    assert len(out) == expected_len, f"RLE length mismatch: {len(out)} != {expected_len}"
    return bytes(out)


def fmt_c_bytes(data: bytes, indent: str = "    ") -> str:
    lines = []
    for i in range(0, len(data), 16):
        chunk = data[i : i + 16]
        lines.append(indent + ", ".join(f"0x{b:02X}" for b in chunk) + ",")
    return "\n".join(lines)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("sprites_dir", type=Path, help="Directory with Tofu .webp sprite sheets")
    ap.add_argument("--out-c", type=Path, required=True)
    ap.add_argument("--out-h", type=Path, required=True)
    ap.add_argument("--height", type=int, default=310, help="Target standing height in pixels")
    ap.add_argument("--preview", type=Path, default=None, help="Optional contact sheet PNG path")
    args = ap.parse_args()

    sheet_cache: dict[str, tuple[Image.Image, list[list[tuple[int, int, int, int]]]]] = {}
    for spec in FRAMES:
        if spec.sheet.endswith(".png"):
            continue
        if spec.sheet not in sheet_cache:
            im = Image.open(args.sprites_dir / spec.sheet).convert("RGB")
            sheet_cache[spec.sheet] = (im, detect_sheet_cells(im))

    # Reference standing height = idle_0 height so scale is uniform across all poses
    if FRAMES[0].sheet.endswith(".png"):
        ref_im = Image.open(args.sprites_dir / FRAMES[0].sheet).convert("RGBA")
        ref_h = ref_im.getbbox()[3] - ref_im.getbbox()[1]
    else:
        ref_im, ref_grid = sheet_cache[FRAMES[0].sheet]
        rx0, ry0, rx1, ry1 = ref_grid[FRAMES[0].row][FRAMES[0].col]
        ref_h = ry1 - ry0 + 1
    scale = args.height / float(ref_h)

    encoded_frames = []
    preview_imgs: list[tuple[str, Image.Image]] = []
    max_w = 0
    max_h = 0
    total_flash = 0

    for spec in FRAMES:
        if spec.sheet.endswith(".png"):
            # Canva cutout: trust its alpha, never white-key (eyes stay intact).
            cut = Image.open(args.sprites_dir / spec.sheet).convert("RGBA")
            matted = cut.crop(cut.getbbox())
        else:
            im, grid = sheet_cache[spec.sheet]
            x0, y0, x1, y1 = grid[spec.row][spec.col]
            cell = im.crop((x0, y0, x1 + 1, y1 + 1))
            matted = remove_white_bg(cell)

        # Scale uniformly with LANCZOS; clamp max height so jumping frames fit cleanly
        nw = max(16, int(round(matted.width * scale)))
        nh = max(16, int(round(matted.height * scale)))
        if nh > args.height + 6:
            s2 = (args.height + 6) / float(nh)
            nw = max(16, int(round(nw * s2)))
            nh = args.height + 6
        resized = matted.resize((nw, nh), Image.Resampling.LANCZOS)

        # Snap tiny residual alpha noise (<12) to 0 after LANCZOS
        px = resized.load()
        for y in range(nh):
            for x in range(nw):
                r, g, b, a = px[x, y]
                if a < 14:
                    px[x, y] = (0, 0, 0, 0)

        pal, indices = quantize_frame_rgba(resized)
        rle = rle_encode(indices)
        # Round-trip integrity check
        assert rle_decode(rle, nw * nh) == indices

        # Reconstruct exact decoded RGBA for preview so we see what LVGL renders!
        dec = Image.new("RGBA", (nw, nh))
        dpx = dec.load()
        for y in range(nh):
            off = y * nw
            for x in range(nw):
                idx = indices[off + x]
                c565 = pal[idx * 3] | (pal[idx * 3 + 1] << 8)
                a = pal[idx * 3 + 2]
                r = ((c565 >> 11) & 0x1F) * 255 // 31
                g = ((c565 >> 5) & 0x3F) * 255 // 63
                b = (c565 & 0x1F) * 255 // 31
                dpx[x, y] = (r, g, b, a)
        preview_imgs.append((spec.name, dec))

        # Bottom-align standing frames; lift jumping frames slightly
        dy = (args.height - nh) // 2 if spec.anchor_bottom else -10
        max_w = max(max_w, nw)
        max_h = max(max_h, nh)
        total_flash += len(pal) + len(rle)
        encoded_frames.append((spec.name, nw, nh, dy, pal, rle))

    # Write header
    enum_lines = [f"    TOFU_FRAME_{name.upper()}," for name, *_ in encoded_frames]
    h_text = (
        "/* Auto-generated by esp32/tools/muse/gen_tofu_sprites.py. Do not edit by hand. */\n"
        "#pragma once\n\n"
        "#include <stdint.h>\n\n"
        "#ifdef __cplusplus\nextern \"C\" {\n#endif\n\n"
        "typedef enum {\n"
        + "\n".join(enum_lines)
        + "\n    TOFU_FRAME_COUNT\n"
        "} tofu_frame_id_t;\n\n"
        "typedef struct {\n"
        "    uint16_t w;\n"
        "    uint16_t h;\n"
        "    int16_t  y_off;\n"
        "    const uint8_t *palette; /* 256 * 3 bytes: rgb565_lo, rgb565_hi, alpha */\n"
        "    const uint8_t *rle;\n"
        "    uint32_t rle_size;\n"
        "} tofu_sprite_frame_t;\n\n"
        f"#define TOFU_SPRITE_MAX_W {max_w}\n"
        f"#define TOFU_SPRITE_MAX_H {max_h}\n\n"
        "extern const tofu_sprite_frame_t g_tofu_frames[TOFU_FRAME_COUNT];\n\n"
        "#ifdef __cplusplus\n}\n#endif\n"
    )
    args.out_h.write_text(h_text, encoding="utf-8")

    # Write C source
    c_parts = [
        "/* Auto-generated by esp32/tools/muse/gen_tofu_sprites.py. Do not edit by hand. */",
        '#include "muse_tofu_sprites.h"',
        "",
    ]
    for name, nw, nh, dy, pal, rle in encoded_frames:
        c_parts.append(f"static const uint8_t s_pal_{name}[768] = {{")
        c_parts.append(fmt_c_bytes(pal))
        c_parts.append("};")
        c_parts.append(f"static const uint8_t s_rle_{name}[{len(rle)}] = {{")
        c_parts.append(fmt_c_bytes(rle))
        c_parts.append("};")
        c_parts.append("")

    c_parts.append("const tofu_sprite_frame_t g_tofu_frames[TOFU_FRAME_COUNT] = {")
    for name, nw, nh, dy, pal, rle in encoded_frames:
        c_parts.append(
            f"    [TOFU_FRAME_{name.upper()}] = {{ {nw}, {nh}, {dy}, s_pal_{name}, s_rle_{name}, {len(rle)} }},"
        )
    c_parts.append("};")
    c_parts.append("")
    args.out_c.write_text("\n".join(c_parts), encoding="utf-8")

    print(
        f"Generated {args.out_c} ({len(encoded_frames)} frames, max={max_w}x{max_h}, "
        f"total flash={total_flash:,} bytes = {total_flash/1024:.1f} KB)"
    )

    if args.preview:
        cols = 5
        rows = (len(preview_imgs) + cols - 1) // cols
        cw, ch = max_w + 24, max_h + 36
        sheet = Image.new("RGB", (cols * cw, rows * ch), (255, 245, 240))
        for idx, (name, dec) in enumerate(preview_imgs):
            r, c = divmod(idx, cols)
            # Alternate pastel cream and dark plum cells so we check BOTH themes!
            bg_col = (255, 245, 240) if (r + c) % 2 == 0 else (34, 24, 48)
            tile = Image.new("RGB", (cw, ch), bg_col)
            ox = (cw - dec.width) // 2
            oy = ch - dec.height - 12
            tile.paste(dec, (ox, oy), dec)
            sheet.paste(tile, (c * cw, r * ch))
        args.preview.parent.mkdir(parents=True, exist_ok=True)
        sheet.save(args.preview)
        print(f"Saved preview contact sheet to {args.preview}")


if __name__ == "__main__":
    main()

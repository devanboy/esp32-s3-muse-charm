#!/usr/bin/env python3
"""
Generate Flash C headers (waking_first.jpg, avatar_static.jpg, Flash UI TC font)
and prepare sd_card_ready/muse/ (animations + full Traditional Chinese 2-bit AA font).
"""
import os
import io
import json
import struct
import shutil
from pathlib import Path
from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parent.parent
ANIM_SRC = ROOT / "muse-pin-animation-black" / "pin-frames"
FW_DIR = ROOT / "firmware"
SD_OUT = ROOT / "sd_card_ready" / "muse"

FONT_CANDIDATES = [
    r"C:\Windows\Fonts\msjhbd.ttc",  # 微軟正黑體 粗體 (crisp & luminous on pure-black IPS!)
    r"C:\Windows\Fonts\msjh.ttc",    # 微軟正黑體
    r"C:\Windows\Fonts\NotoSansTC-VF.ttf",
    r"C:\Windows\Fonts\mingliu.ttc",
]

UI_STRINGS = (
    "點按說話 聆聽中… 傳送中… Muse思考中… 找不到devan網路 離線錄音已暫存 "
    "喚醒中 待機 準備就緒 連線中 已連線 未連線 網路錯誤 逾時 重試 取消 "
    "請再按一次 錄音太短 錄音過長 上傳失敗 驗證失敗 伺服器錯誤 回覆完成 "
    "下一頁 上一頁 關閉 返回 休眠中 充電中 電量 低電量 未偵測到SD卡 "
    "載入動畫中 系統初始化 放開結束 按鍵翻頁 觸控點按 長按關機 "
    "完整內容在副聊天室 語音辨識失敗 空白錄音 重新嘗試 排隊中 處理中 "
    "秒 分 頁 共 第 錯誤 警告 成功 失敗 確定 繼續 暫停 停止 開始 結束 "
    "０１２３４５６７８９，。！？：；、「」『』（）—…·～％"
    " !\"#$%&'()*+,-./0123456789:;<=>?@ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_`abcdefghijklmnopqrstuvwxyz{|}~°±×÷•…—–“”‘’"
)


def pick_font(size: int) -> ImageFont.FreeTypeFont:
    for path in FONT_CANDIDATES:
        if os.path.exists(path):
            print(f"Using font: {path} @ {size}px")
            return ImageFont.truetype(path, size=size, index=0)
    raise FileNotFoundError("No Traditional Chinese TTF/TTC font found in C:\\Windows\\Fonts")


def collect_full_codepoints() -> list[int]:
    cps = set()
    # Printable ASCII
    for c in range(0x20, 0x7F):
        cps.add(c)
    # Latin-1 Supplement & General Punctuation & Arrows & Box/Misc symbols
    for start, end in [
        (0x00A0, 0x0100),
        (0x2010, 0x2040),
        (0x2190, 0x2200),
        (0x2460, 0x24FF),
        (0x25A0, 0x2600),
        (0x3000, 0x3040),
        (0x3105, 0x312A),  # Bopomofo
        (0xFF01, 0xFF65),  # Fullwidth ASCII/punctuation
    ]:
        for c in range(start, end):
            cps.add(c)

    # All Big5 (cp950) Traditional Chinese characters (~13,500 chars)
    for lead in range(0x81, 0xFF):
        for trail in list(range(0x40, 0x7F)) + list(range(0xA1, 0xFF)):
            try:
                ch = bytes([lead, trail]).decode("cp950")
                if len(ch) == 1:
                    cps.add(ord(ch))
            except UnicodeDecodeError:
                pass

    # Common Simplified/extra CJK from gb2312 (just in case)
    for lead in range(0xB0, 0xF8):
        for trail in range(0xA1, 0xFF):
            try:
                ch = bytes([lead, trail]).decode("gb2312")
                if len(ch) == 1:
                    cps.add(ord(ch))
            except UnicodeDecodeError:
                pass

    for ch in UI_STRINGS:
        cps.add(ord(ch))

    return sorted(cps)


def collect_flash_codepoints() -> list[int]:
    cps = set(range(0x20, 0x7F))
    for ch in UI_STRINGS:
        cps.add(ord(ch))
    return sorted(cps)


def build_mbf(font: ImageFont.FreeTypeFont, codepoints: list[int], line_height: int, baseline: int) -> bytes:
    """
    Build MBF1 binary font:
      Header (16B): 'MBF1', uint16 lineHeight, uint16 baseline, uint32 glyphCount, uint32 reserved
      Index (N * 12B):
        uint32 codepoint
        uint32 offset_and_adv  ((advance & 0x3F) << 26) | (offset & 0x03FFFFFF)
        uint8  width
        uint8  height
        int8   xOffset
        int8   yOffset
      Packed 2-bit alpha bitmap data (4 pixels/byte, MSB first)
    """
    ascent, descent = font.getmetrics()
    glyph_records = []
    bitmap_chunks = []

    # Render each glyph on a scratch canvas
    canvas_w = line_height * 2
    canvas_h = line_height * 2
    origin_x = 4
    origin_y = 4

    for cp in codepoints:
        ch = chr(cp)
        try:
            adv = int(round(font.getlength(ch)))
        except Exception:
            adv = line_height // 2
        adv = max(1, min(63, adv))

        img = Image.new("L", (canvas_w, canvas_h), 0)
        draw = ImageDraw.Draw(img)
        draw.text((origin_x, origin_y), ch, fill=255, font=font)
        bbox = img.getbbox()
        if bbox is None:
            # Whitespace or empty glyph
            glyph_records.append((cp, adv, 0, 0, 0, 0, b""))
            continue

        x0, y0, x1, y1 = bbox
        w = x1 - x0
        h = y1 - y0
        if w > 48 or h > 48:
            # Clamp extreme oversized glyphs
            x1 = min(x1, x0 + 48)
            y1 = min(y1, y0 + 48)
            w = x1 - x0
            h = y1 - y0

        crop = img.crop((x0, y0, x1, y1))
        pixels = list(crop.getdata())
        # Quantize 0..255 to 2-bit (0..3)
        packed = bytearray((len(pixels) + 3) // 4)
        for idx, val in enumerate(pixels):
            q = 0 if val < 40 else (1 if val < 115 else (2 if val < 195 else 3))
            byte_i = idx >> 2
            shift = 6 - ((idx & 3) * 2)
            packed[byte_i] |= (q << shift)

        x_off = max(-128, min(127, x0 - origin_x))
        y_off = max(-128, min(127, y0 - origin_y))
        glyph_records.append((cp, adv, w, h, x_off, y_off, bytes(packed)))

    header_size = 16
    index_size = len(glyph_records) * 12
    data_start = header_size + index_size

    out = bytearray()
    out += struct.pack("<4sHHII", b"MBF1", line_height, baseline, len(glyph_records), 0)

    cur_off = data_start
    for cp, adv, w, h, x_off, y_off, data in glyph_records:
        if cur_off >= (1 << 26):
            raise OverflowError("Font data exceeds 64MB offset limit")
        off_adv = ((adv & 0x3F) << 26) | (cur_off & 0x03FFFFFF)
        out += struct.pack("<IIBBbb", cp, off_adv, w, h, x_off, y_off)
        cur_off += len(data)

    for _, _, _, _, _, _, data in glyph_records:
        out += data

    return bytes(out)


def to_c_array(name: str, data: bytes) -> str:
    lines = [f"static const uint8_t {name}[] PROGMEM = {{"]
    for i in range(0, len(data), 16):
        chunk = ", ".join(f"0x{b:02X}" for b in data[i:i + 16])
        lines.append(f"  {chunk},")
    lines.append("};")
    lines.append(f"static const size_t {name}_LEN = {len(data)};\n")
    return "\n".join(lines)


def make_fullscreen_idle(src_path: Path) -> bytes:
    """
    Crop the generous left/right pure-black margins (x=18..222, w=204) of idle frames
    and Lanczos-scale to native full-screen 240x284 (aspect 0.850 -> 0.845, zero distortion!).
    """
    im = Image.open(src_path).convert("RGB")
    w, h = im.size
    crop = im.crop((18, 0, w - 18, h))
    full = crop.resize((240, 284), Image.Resampling.LANCZOS)
    buf = io.BytesIO()
    full.save(buf, format="JPEG", quality=82, subsampling=0)
    return buf.getvalue()


def make_reply_head(src_path: Path) -> bytes:
    """
    Crop the fox's half-head (ears + eyes + nose + smile + top of white fur) from idle_first.jpg
    and resize to 96x74 on pure black for the bottom-center of the V2 reply screen.
    """
    im = Image.open(src_path).convert("RGB")
    # Non-black fox head sits at x=32..204, y=6..148
    crop = im.crop((24, 4, 216, 152))  # 192 x 148 -> exact 2:1 scale to 96 x 74
    head = crop.resize((96, 74), Image.Resampling.LANCZOS)
    buf = io.BytesIO()
    head.save(buf, format="JPEG", quality=88, subsampling=0)
    return buf.getvalue()


def main():
    FW_DIR.mkdir(parents=True, exist_ok=True)
    if (SD_OUT / "anim").exists():
        shutil.rmtree(SD_OUT / "anim")
    (SD_OUT / "anim").mkdir(parents=True, exist_ok=True)
    (SD_OUT / "font").mkdir(parents=True, exist_ok=True)
    (SD_OUT / "queue").mkdir(parents=True, exist_ok=True)

    # 1. Stage native dark-mode animations to sd_card_ready/muse/anim/<state>/
    #    - 'idle' is reframed to full-screen 240x284 (滿版!)
    #    - other 4 states stay 240x240 (bottom-aligned flush on pure black 240x284)
    states = ["waking", "idle", "working", "making", "celebrate"]
    total_anim_bytes = 0
    for st in states:
        src_dir = ANIM_SRC / st
        dst_dir = SD_OUT / "anim" / st
        dst_dir.mkdir(parents=True, exist_ok=True)
        frames = sorted(src_dir.glob("frame_*.jpg"))
        for f in frames:
            if st == "idle":
                data = make_fullscreen_idle(f)
                (dst_dir / f.name).write_bytes(data)
                total_anim_bytes += len(data)
            else:
                shutil.copy2(f, dst_dir / f.name)
                total_anim_bytes += f.stat().st_size
        first_jpg = ANIM_SRC / f"{st}_first.jpg"
        if first_jpg.exists():
            if st == "idle":
                (SD_OUT / "anim" / first_jpg.name).write_bytes(make_fullscreen_idle(first_jpg))
            else:
                shutil.copy2(first_jpg, SD_OUT / "anim" / first_jpg.name)
        print(f"Staged {st}: {len(frames)} frames")
    avatar_png_src = ANIM_SRC / "avatar_static_240.png"
    if avatar_png_src.exists():
        shutil.copy2(avatar_png_src, SD_OUT / "anim" / avatar_png_src.name)
    print(f"Total staged animation size: {total_anim_bytes / 1024:.1f} KB")

    # 2. Prepare Flash JPEG assets (black-bg waking_first.jpg, avatar_static.jpg, reply_head.jpg)
    waking_first = (ANIM_SRC / "waking_first.jpg").read_bytes()

    avatar_png = Image.open(ANIM_SRC / "avatar_static_240.png").convert("RGBA")
    black_bg = Image.new("RGBA", avatar_png.size, (0, 0, 0, 255))
    black_bg.alpha_composite(avatar_png)
    avatar_rgb = black_bg.convert("RGB")
    if avatar_rgb.size != (240, 240):
        avatar_rgb = avatar_rgb.resize((240, 240), Image.Resampling.LANCZOS)
    buf = io.BytesIO()
    avatar_rgb.save(buf, format="JPEG", quality=85, subsampling=0)
    avatar_jpg = buf.getvalue()
    (SD_OUT / "anim" / "avatar_static.jpg").write_bytes(avatar_jpg)

    reply_head_jpg = make_reply_head(ANIM_SRC / "idle_first.jpg")
    (SD_OUT / "anim" / "reply_head.jpg").write_bytes(reply_head_jpg)
    print(f"Flash JPEGs: waking_first={len(waking_first)} B, avatar_static={len(avatar_jpg)} B, reply_head={len(reply_head_jpg)} B")

    # 3. Generate Flash subset TC font (18px) and Full SD TC font (18px)
    font18 = pick_font(18)
    flash_cps = collect_flash_codepoints()
    flash_mbf = build_mbf(font18, flash_cps, line_height=22, baseline=17)
    print(f"Flash UI font: {len(flash_cps)} glyphs, {len(flash_mbf) / 1024:.1f} KB")

    full_cps = collect_full_codepoints()
    full_mbf = build_mbf(font18, full_cps, line_height=22, baseline=17)
    (SD_OUT / "font" / "tc18.mbf").write_bytes(full_mbf)
    print(f"Full SD TC font (tc18.mbf): {len(full_cps)} glyphs, {len(full_mbf) / 1024:.1f} KB")

    # 4. Write firmware/flash_assets.h
    header = [
        "#pragma once",
        "#include <stdint.h>",
        "#include <stddef.h>",
        "#include <pgmspace.h>",
        "",
        "// Auto-generated by tools/generate_assets.py",
        "",
        to_c_array("WAKING_FIRST_JPG", waking_first),
        to_c_array("AVATAR_STATIC_JPG", avatar_jpg),
        to_c_array("REPLY_HEAD_JPG", reply_head_jpg),
        to_c_array("FLASH_FONT_MBF", flash_mbf),
    ]
    (FW_DIR / "flash_assets.h").write_text("\n".join(header), encoding="utf-8")
    print(f"Wrote {FW_DIR / 'flash_assets.h'}")


if __name__ == "__main__":
    main()

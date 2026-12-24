#!/usr/bin/env python3
"""Pack a PNG, PNG sequence, or animated GIF (+ optional WAV audio) into a
single drag-and-drop GemOS Boot Screen (.gbs / GBS1) file for /sdcard/bootscreens/.

Usage examples:
  # Pack an animated GIF + WAV chime into /sdcard/bootscreens/my_boot.gbs
  python3 tools/make_bootscreen.py --input anim.gif --audio chime.wav --title "My Boot" --output my_boot.gbs

  # Pack a folder of numbered PNGs at 24 fps
  python3 tools/make_bootscreen.py --input frames_dir/ --fps 24 --audio boot.wav --output custom.gbs
"""

from __future__ import annotations

import argparse
import struct
import wave
from pathlib import Path
from PIL import Image

SCREEN_W = 360
SCREEN_H = 240


def rgb888_to_argb1555(r: int, g: int, b: int) -> int:
    return 0x8000 | ((r & 0xF8) << 7) | ((g & 0xF8) << 2) | ((b & 0xF8) >> 3)


def rle16_encode(pixels: list[int]) -> bytes:
    out = bytearray()
    n = len(pixels)
    i = 0
    while i < n:
        # Check for run of identical pixels (min length 3)
        run = 1
        while i + run < n and run < 128 and pixels[i + run] == pixels[i]:
            run += 1
        if run >= 3:
            out.append(0x80 | (run - 1))
            out.extend(struct.pack("<H", pixels[i]))
            i += run
        else:
            lit_start = i
            lit_len = 0
            while i < n and lit_len < 128:
                if i + 2 < n and pixels[i] == pixels[i + 1] == pixels[i + 2]:
                    break
                i += 1
                lit_len += 1
            out.append(lit_len - 1)
            for p in pixels[lit_start : lit_start + lit_len]:
                out.extend(struct.pack("<H", p))
    return bytes(out)


def load_frames(inp: Path, bg_rgb: tuple[int, int, int], default_fps: int) -> list[tuple[list[int], int]]:
    pil_frames: list[tuple[Image.Image, int]] = []
    if inp.is_dir():
        pngs = sorted(p for p in inp.iterdir() if p.is_file() and p.suffix.lower() in (".png", ".bmp", ".jpg", ".jpeg"))
        if not pngs:
            raise SystemExit(f"No image frames found in {inp}")
        hold = max(16, 1000 // default_fps)
        for p in pngs:
            pil_frames.append((Image.open(p).convert("RGBA"), hold))
    else:
        im = Image.open(inp)
        n_frames = getattr(im, "n_frames", 1)
        for fi in range(n_frames):
            im.seek(fi)
            dur = int(im.info.get("duration", 1000 // default_fps))
            if dur <= 0:
                dur = max(16, 1000 // default_fps)
            pil_frames.append((im.convert("RGBA"), dur))

    result: list[tuple[list[int], int]] = []
    bg_img = Image.new("RGBA", (SCREEN_W, SCREEN_H), (*bg_rgb, 255))
    for frame, hold_ms in pil_frames:
        scale = min(SCREEN_W / frame.width, SCREEN_H / frame.height)
        nw = max(1, min(SCREEN_W, int(round(frame.width * scale))))
        nh = max(1, min(SCREEN_H, int(round(frame.height * scale))))
        resized = frame.resize((nw, nh), Image.Resampling.LANCZOS)
        canvas = bg_img.copy()
        canvas.alpha_composite(resized, ((SCREEN_W - nw) // 2, (SCREEN_H - nh) // 2))
        rgb = canvas.convert("RGB")
        px = [rgb888_to_argb1555(r, g, b) for (r, g, b) in rgb.getdata()]
        result.append((px, hold_ms))
    return result


def load_wav_pcm(wav_path: Path) -> tuple[bytes, int]:
    with wave.open(str(wav_path), "rb") as wf:
        ch = wf.getnchannels()
        sw = wf.getsampwidth()
        sr = wf.getframerate()
        raw = wf.readframes(wf.getnframes())

    if ch not in (1, 2) or sw not in (1, 2):
        raise SystemExit(f"Unsupported WAV format: ch={ch}, sampwidth={sw}")

    # Convert to signed 16-bit interleaved frames
    samples: list[int] = []
    if sw == 1:
        for b in raw:
            samples.append((b - 128) << 8)
    else:
        samples = list(struct.unpack(f"<{len(raw)//2}h", raw))

    rate_map = {48000: 0, 24000: 1, 16000: 2, 12000: 3}
    if sr in rate_map:
        dst_sr, rate_code = sr, rate_map[sr]
        out_samples = samples
    else:
        # Linearly resample to 24 kHz for FPGA PCM1
        dst_sr, rate_code = 24000, 1
        src_frames = len(samples) // ch
        dst_frames = max(1, int(round(src_frames * dst_sr / sr)))
        out_samples = []
        for i in range(dst_frames):
            pos = i * (sr / dst_sr)
            idx = int(pos)
            frac = pos - idx
            i0 = min(idx, src_frames - 1)
            i1 = min(idx + 1, src_frames - 1)
            for c in range(ch):
                s0 = samples[i0 * ch + c]
                s1 = samples[i1 * ch + c]
                out_samples.append(max(-32768, min(32767, int(round(s0 + (s1 - s0) * frac)))))

    if ch == 1 and (len(out_samples) & 1):
        out_samples.append(0)
    pcm_bytes = struct.pack(f"<{len(out_samples)}h", *out_samples)
    audio_flags = 1 | ((1 if ch == 2 else 0) << 1) | (rate_code << 2)
    return pcm_bytes, audio_flags


def main() -> int:
    ap = argparse.ArgumentParser(description="Build a GemOS .gbs (GBS1) boot screen package")
    ap.add_argument("--input", "-i", type=Path, required=True, help="PNG, GIF, or directory of PNG frames")
    ap.add_argument("--output", "-o", type=Path, required=True, help="Output .gbs path")
    ap.add_argument("--audio", "-a", type=Path, default=None, help="Optional uncompressed PCM .wav")
    ap.add_argument("--audio-delay-ms", type=int, default=0, help="Delay before audio starts (ms)")
    ap.add_argument("--fps", type=int, default=24, help="Default FPS for PNG sequences")
    ap.add_argument("--title", type=str, default="", help="Display name (<=31 chars)")
    ap.add_argument("--bg", type=str, default="000000", help="Letterbox background hex RRGGBB")
    args = ap.parse_args()

    bg_hex = args.bg.lstrip("#")
    bg_rgb = (int(bg_hex[0:2], 16), int(bg_hex[2:4], 16), int(bg_hex[4:6], 16))
    frames = load_frames(args.input, bg_rgb, args.fps)

    audio_bytes = b""
    audio_flags = 0
    if args.audio is not None:
        audio_bytes, audio_flags = load_wav_pcm(args.audio)

    header_sz = 64
    table_off = header_sz
    table_sz = len(frames) * 12
    audio_off = table_off + table_sz if audio_bytes else 0
    data_cursor = table_off + table_sz + len(audio_bytes)

    encoded_frames: list[tuple[bytes, int, int]] = []
    frame_entries = bytearray()
    for px, hold_ms in frames:
        rle = rle16_encode(px)
        raw_sz = len(px) * 2
        if len(rle) < raw_sz:
            blob, enc = rle, 1
        else:
            blob, enc = struct.pack(f"<{len(px)}H", *px), 0
        frame_entries.extend(struct.pack("<IIHH", data_cursor, len(blob), enc, min(65535, hold_ms)))
        encoded_frames.append((blob, enc, hold_ms))
        data_cursor += len(blob)

    title_bytes = args.title.encode("ascii", errors="ignore")[:31].ljust(32, b"\x00")
    hdr = struct.pack(
        "<4sHHHHHHIIII32s",
        b"GBS1",
        1,
        SCREEN_W,
        SCREEN_H,
        max(1, min(60, args.fps)),
        len(frames),
        audio_flags,
        audio_off,
        len(audio_bytes),
        max(0, args.audio_delay_ms),
        table_off,
        title_bytes,
    )
    assert len(hdr) == 64

    args.output.parent.mkdir(parents=True, exist_ok=True)
    with args.output.open("wb") as f:
        f.write(hdr)
        f.write(frame_entries)
        if audio_bytes:
            f.write(audio_bytes)
        for blob, _, _ in encoded_frames:
            f.write(blob)

    print(
        f"Wrote {args.output} ({args.output.stat().st_size:,} B): "
        f"{len(frames)} frame(s), audio={len(audio_bytes):,} B (flags=0x{audio_flags:X})"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

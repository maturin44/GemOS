#!/usr/bin/env python3
"""Convert a video (.mp4/.mov/.mkv/.webm/.avi), animated GIF, PNG, or folder of
PNG frames (+ optional audio) into a single drag-and-drop GemOS Boot Screen
(.gbs / GBS1) file for /sdcard/bootscreens/.

Dependencies:
  pip install pillow
  ffmpeg (only required for video inputs or non-WAV audio like .mp3/.m4a/.ogg)

Usage examples:
  # Convert a video clip (automatically extracts video + audio!)
  python3 tools/make_bootscreen.py -i intro.mp4 -o my_boot.gbs --title "My Intro"

  # Clip 4 seconds starting at 1.5s, center-cropped to fill 360x240 at 24 fps
  python3 tools/make_bootscreen.py -i clip.mp4 -o my_boot.gbs --start 1.5 --duration 4 --fit cover --fps 24

  # Convert a video WITHOUT audio
  python3 tools/make_bootscreen.py -i intro.mp4 -o silent.gbs --no-audio

  # Pack an animated GIF + WAV/MP3 chime
  python3 tools/make_bootscreen.py -i anim.gif -a chime.wav -o my_boot.gbs --title "My Boot"

  # Pack a folder of numbered PNGs at 24 fps
  python3 tools/make_bootscreen.py -i frames_dir/ --fps 24 -a boot.wav -o custom.gbs
"""

from __future__ import annotations

import argparse
import shutil
import struct
import subprocess
import tempfile
import wave
from pathlib import Path
from PIL import Image

SCREEN_W = 360
SCREEN_H = 240
MAX_FRAMES = 1200

VIDEO_EXTS = {".mp4", ".mov", ".mkv", ".webm", ".avi", ".m4v", ".flv", ".wmv", ".mpg", ".mpeg"}
IMAGE_EXTS = {".png", ".bmp", ".jpg", ".jpeg", ".webp"}


def rgb888_to_argb1555(r: int, g: int, b: int) -> int:
    return 0x8000 | ((r & 0xF8) << 7) | ((g & 0xF8) << 2) | ((b & 0xF8) >> 3)


def rle16_encode(pixels: list[int]) -> bytes:
    out = bytearray()
    n = len(pixels)
    i = 0
    while i < n:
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


def require_ffmpeg(reason: str) -> str:
    ff = shutil.which("ffmpeg")
    if not ff:
        raise SystemExit(
            f"Error: ffmpeg is required for {reason}, but was not found on PATH.\n"
            "Install it via:\n"
            "  Windows: winget install Gyan.FFmpeg\n"
            "  macOS:   brew install ffmpeg\n"
            "  Linux:   sudo apt install ffmpeg"
        )
    return ff


def fit_image_to_canvas(frame: Image.Image, bg_rgb: tuple[int, int, int], fit: str) -> Image.Image:
    rgba = frame.convert("RGBA")
    if fit == "cover":
        scale = max(SCREEN_W / rgba.width, SCREEN_H / rgba.height)
        nw = max(SCREEN_W, int(round(rgba.width * scale)))
        nh = max(SCREEN_H, int(round(rgba.height * scale)))
        resized = rgba.resize((nw, nh), Image.Resampling.LANCZOS)
        left = (nw - SCREEN_W) // 2
        top = (nh - SCREEN_H) // 2
        cropped = resized.crop((left, top, left + SCREEN_W, top + SCREEN_H))
        canvas = Image.new("RGBA", (SCREEN_W, SCREEN_H), (*bg_rgb, 255))
        canvas.alpha_composite(cropped, (0, 0))
        return canvas.convert("RGB")

    # Default: "contain" (preserve aspect ratio, centered with bg_rgb letterbox)
    scale = min(SCREEN_W / rgba.width, SCREEN_H / rgba.height)
    nw = max(1, min(SCREEN_W, int(round(rgba.width * scale))))
    nh = max(1, min(SCREEN_H, int(round(rgba.height * scale))))
    resized = rgba.resize((nw, nh), Image.Resampling.LANCZOS)
    canvas = Image.new("RGBA", (SCREEN_W, SCREEN_H), (*bg_rgb, 255))
    canvas.alpha_composite(resized, ((SCREEN_W - nw) // 2, (SCREEN_H - nh) // 2))
    return canvas.convert("RGB")


def image_to_argb1555(rgb: Image.Image) -> list[int]:
    data = rgb.get_flattened_data() if hasattr(rgb, "get_flattened_data") else rgb.getdata()
    return [rgb888_to_argb1555(r, g, b) for (r, g, b) in data]


def extract_video_to_frames_and_wav(
    video_path: Path,
    work_dir: Path,
    fps: int,
    bg_hex: str,
    fit: str,
    start_s: float | None,
    duration_s: float | None,
    want_audio: bool,
    audio_rate: int,
    stereo: bool,
) -> tuple[list[tuple[list[int], int]], Path | None]:
    ff = require_ffmpeg(f"converting video '{video_path.name}'")
    frames_dir = work_dir / "frames"
    frames_dir.mkdir(parents=True, exist_ok=True)

    # Cap duration automatically if not specified so we don't extract tens of thousands of frames
    max_dur = MAX_FRAMES / float(fps)
    eff_dur = min(duration_s, max_dur) if duration_s is not None else max_dur

    if fit == "cover":
        vf = (
            f"fps={fps},"
            f"scale={SCREEN_W}:{SCREEN_H}:force_original_aspect_ratio=increase:flags=lanczos,"
            f"crop={SCREEN_W}:{SCREEN_H}"
        )
    else:
        vf = (
            f"fps={fps},"
            f"scale={SCREEN_W}:{SCREEN_H}:force_original_aspect_ratio=decrease:flags=lanczos,"
            f"pad={SCREEN_W}:{SCREEN_H}:(ow-iw)/2:(oh-ih)/2:color=0x{bg_hex}"
        )

    cmd = [ff, "-y", "-loglevel", "error"]
    if start_s is not None and start_s > 0:
        cmd += ["-ss", f"{start_s:.3f}"]
    cmd += ["-i", str(video_path), "-t", f"{eff_dur:.3f}", "-vf", vf, "-frames:v", str(MAX_FRAMES)]
    cmd += [str(frames_dir / "f_%05d.png")]
    subprocess.run(cmd, check=True)

    pngs = sorted(frames_dir.glob("f_*.png"))
    if not pngs:
        raise SystemExit(f"ffmpeg produced no video frames from {video_path}")

    hold_ms = max(16, int(round(1000.0 / fps)))
    frames: list[tuple[list[int], int]] = []
    for p in pngs[:MAX_FRAMES]:
        with Image.open(p) as im:
            frames.append((image_to_argb1555(im.convert("RGB")), hold_ms))

    extracted_wav: Path | None = None
    if want_audio:
        wav_out = work_dir / "audio.wav"
        acmd = [ff, "-y", "-loglevel", "error"]
        if start_s is not None and start_s > 0:
            acmd += ["-ss", f"{start_s:.3f}"]
        # Trim audio cleanly to match extracted video length
        vid_dur = len(frames) / float(fps)
        acmd += [
            "-i", str(video_path),
            "-t", f"{vid_dur:.3f}",
            "-vn",
            "-ar", str(audio_rate),
            "-ac", "2" if stereo else "1",
            "-c:a", "pcm_s16le",
            str(wav_out),
        ]
        res = subprocess.run(acmd, capture_output=True)
        if res.returncode == 0 and wav_out.is_file() and wav_out.stat().st_size > 44:
            extracted_wav = wav_out
        else:
            print("Note: video has no usable audio track; packing silent .gbs")

    return frames, extracted_wav


def load_frames(
    inp: Path,
    bg_rgb: tuple[int, int, int],
    default_fps: int,
    fit: str,
) -> list[tuple[list[int], int]]:
    pil_frames: list[tuple[Image.Image, int]] = []
    if inp.is_dir():
        imgs = sorted(p for p in inp.iterdir() if p.is_file() and p.suffix.lower() in IMAGE_EXTS)
        if not imgs:
            raise SystemExit(f"No image frames found in {inp}")
        hold = max(16, int(round(1000.0 / default_fps)))
        for p in imgs[:MAX_FRAMES]:
            pil_frames.append((Image.open(p).convert("RGBA"), hold))
        if len(imgs) > MAX_FRAMES:
            print(f"Warning: truncated {len(imgs)} frames to hardware limit of {MAX_FRAMES}")
    else:
        im = Image.open(inp)
        n_frames = min(MAX_FRAMES, getattr(im, "n_frames", 1))
        if getattr(im, "n_frames", 1) > MAX_FRAMES:
            print(f"Warning: truncated {getattr(im, 'n_frames', 1)} GIF frames to hardware limit of {MAX_FRAMES}")
        for fi in range(n_frames):
            im.seek(fi)
            dur = int(im.info.get("duration", int(round(1000.0 / default_fps))))
            if dur <= 0:
                dur = max(16, int(round(1000.0 / default_fps)))
            pil_frames.append((im.convert("RGBA"), dur))

    result: list[tuple[list[int], int]] = []
    for frame, hold_ms in pil_frames:
        rgb = fit_image_to_canvas(frame, bg_rgb, fit)
        result.append((image_to_argb1555(rgb), hold_ms))
    return result


def convert_audio_to_wav(audio_path: Path, work_dir: Path, audio_rate: int, stereo: bool) -> Path:
    if audio_path.suffix.lower() == ".wav":
        return audio_path
    ff = require_ffmpeg(f"converting audio '{audio_path.name}'")
    wav_out = work_dir / "ext_audio.wav"
    subprocess.run(
        [
            ff, "-y", "-loglevel", "error",
            "-i", str(audio_path),
            "-ar", str(audio_rate),
            "-ac", "2" if stereo else "1",
            "-c:a", "pcm_s16le",
            str(wav_out),
        ],
        check=True,
    )
    return wav_out


def load_wav_pcm(wav_path: Path, target_rate: int | None = None, force_mono: bool = False) -> tuple[bytes, int]:
    with wave.open(str(wav_path), "rb") as wf:
        ch = wf.getnchannels()
        sw = wf.getsampwidth()
        sr = wf.getframerate()
        raw = wf.readframes(wf.getnframes())

    if ch not in (1, 2) or sw not in (1, 2):
        raise SystemExit(f"Unsupported WAV format: ch={ch}, sampwidth={sw} (expected 8/16-bit mono/stereo PCM)")

    samples: list[int] = []
    if sw == 1:
        for b in raw:
            samples.append((b - 128) << 8)
    else:
        samples = list(struct.unpack(f"<{len(raw)//2}h", raw))

    if force_mono and ch == 2:
        mono: list[int] = []
        for i in range(0, len(samples) - 1, 2):
            mono.append((samples[i] + samples[i + 1]) >> 1)
        samples = mono
        ch = 1

    rate_map = {48000: 0, 24000: 1, 16000: 2, 12000: 3}
    dst_sr = target_rate if (target_rate in rate_map) else (sr if sr in rate_map else 24000)
    rate_code = rate_map[dst_sr]

    if sr == dst_sr:
        out_samples = samples
    else:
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
    ap = argparse.ArgumentParser(
        description="Build a GemOS .gbs (GBS1) boot screen package from a video, GIF, PNG, or frame folder."
    )
    ap.add_argument("--input", "-i", type=Path, required=True, help="Video (.mp4/.mov/.mkv/.webm), GIF, PNG, or folder of PNGs")
    ap.add_argument("--output", "-o", type=Path, required=True, help="Output .gbs path (copy to /sdcard/bootscreens/)")
    ap.add_argument("--audio", "-a", type=Path, default=None, help="Optional audio file (.wav, or .mp3/.m4a/.ogg via ffmpeg)")
    ap.add_argument("--no-audio", action="store_true", help="Drop audio track when converting a video input")
    ap.add_argument("--audio-rate", type=int, choices=[48000, 24000, 16000, 12000], default=24000,
                    help="Target PCM sample rate (default: 24000 Hz)")
    ap.add_argument("--stereo", action="store_true", help="Keep stereo audio (default: mono, 2x smaller & larger FIFO margin)")
    ap.add_argument("--audio-delay-ms", type=int, default=0, help="Delay before audio starts (ms)")
    ap.add_argument("--fps", type=int, default=24, help="FPS for video or PNG sequence (1..60, default: 24)")
    ap.add_argument("--start", type=float, default=None, help="Start offset in seconds (video inputs)")
    ap.add_argument("--duration", type=float, default=None, help="Max duration in seconds (video inputs)")
    ap.add_argument("--fit", choices=["contain", "cover"], default="contain",
                    help="contain = letterbox preserving aspect ratio (default); cover = center-crop to fill 360x240")
    ap.add_argument("--title", type=str, default="", help="Display name shown in GemOS picker (<=31 chars)")
    ap.add_argument("--bg", type=str, default="000000", help="Letterbox background hex RRGGBB (default: 000000)")
    args = ap.parse_args()

    if not args.input.exists():
        raise SystemExit(f"Input not found: {args.input}")

    fps = max(1, min(60, args.fps))
    bg_hex = args.bg.lstrip("#")
    if len(bg_hex) != 6:
        raise SystemExit("--bg must be a 6-digit hex color like 000000 or FFFFFF")
    bg_rgb = (int(bg_hex[0:2], 16), int(bg_hex[2:4], 16), int(bg_hex[4:6], 16))

    is_video = args.input.is_file() and args.input.suffix.lower() in VIDEO_EXTS

    with tempfile.TemporaryDirectory(prefix="gemos_gbs_") as td:
        work_dir = Path(td)
        video_wav: Path | None = None
        if is_video:
            want_vid_audio = (not args.no_audio) and (args.audio is None)
            frames, video_wav = extract_video_to_frames_and_wav(
                args.input, work_dir, fps, bg_hex, args.fit,
                args.start, args.duration, want_vid_audio, args.audio_rate, args.stereo,
            )
        else:
            frames = load_frames(args.input, bg_rgb, fps, args.fit)

        audio_bytes = b""
        audio_flags = 0
        if not args.no_audio:
            src_audio: Path | None = None
            if args.audio is not None:
                if not args.audio.is_file():
                    raise SystemExit(f"Audio file not found: {args.audio}")
                src_audio = convert_audio_to_wav(args.audio, work_dir, args.audio_rate, args.stereo)
            elif video_wav is not None:
                src_audio = video_wav
            if src_audio is not None:
                audio_bytes, audio_flags = load_wav_pcm(
                    src_audio,
                    target_rate=args.audio_rate if (args.audio is None or args.audio.suffix.lower() != ".wav") else None,
                    force_mono=not args.stereo,
                )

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

    title_str = args.title or args.output.stem.replace("_", " ").replace("-", " ").title()
    title_bytes = title_str.encode("ascii", errors="ignore")[:31].ljust(32, b"\x00")
    hdr = struct.pack(
        "<4sHHHHHHIIII32s",
        b"GBS1",
        1,
        SCREEN_W,
        SCREEN_H,
        fps,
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

    total_ms = sum(h for _, _, h in encoded_frames)
    rate_labels = {0: "48kHz", 1: "24kHz", 2: "16kHz", 3: "12kHz"}
    audio_desc = "silent"
    if audio_bytes:
        ch_lbl = "stereo" if (audio_flags & 2) else "mono"
        rt_lbl = rate_labels.get((audio_flags >> 2) & 3, "?")
        audio_desc = f"{len(audio_bytes):,} B ({rt_lbl} {ch_lbl})"
    print(
        f"Wrote {args.output} ({args.output.stat().st_size:,} B): "
        f"{len(frames)} frame(s) (~{total_ms/1000:.2f}s @ {fps} fps), audio={audio_desc}, title='{title_str[:31]}'"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

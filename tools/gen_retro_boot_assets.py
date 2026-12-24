#!/usr/bin/env python3
"""Generates compact C++ assets for GemOS built-in retro boot screen demos:
  1. Mega Drive / Genesis ("GAME BUB!"):
     - Iconic Sega-style double-lined inline chrome logotype (4-bit alpha outer + inner channel)
     - Harmonized 4-voice Sonic-1-style "GAAAAME BUUUB!" vocal chant (16 kHz 4-bit IMA-ADPCM)
  2. Game Boy Classic (DMG):
     - Crisp condensed dot-matrix "GAME BUB" logo bitmap
  3. PlayStation Prism:
     - Clean geometric "GAME BUB" + "POWERED BY GEM OS" masks

Outputs:
  main/ui/retro_boot_art.hpp
  (optional) --preview-dir <dir> with preview PNGs & WAV for verification.
"""

from __future__ import annotations

import argparse
import math
import struct
import subprocess
import tempfile
import wave
from pathlib import Path

import numpy as np
from PIL import Image, ImageChops, ImageDraw, ImageFilter, ImageFont

FONT_BOLD = "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"
FONT_MONO = "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf"

# Standard IMA-ADPCM tables (identical to C++ decoder in boot_screen.cpp)
IMA_INDEX_TABLE = [
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8,
]
IMA_STEP_TABLE = [
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31,
    34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143,
    157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658,
    724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024,
    3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
]


def ima_adpcm_encode(samples: np.ndarray) -> bytes:
    """Encode signed 16-bit mono PCM into 4-bit IMA-ADPCM (low nibble first)."""
    pred = 0
    idx = 0
    nibbles: list[int] = []
    for s in samples:
        s_int = int(s)
        step = IMA_STEP_TABLE[idx]
        diff = s_int - pred
        code = 0
        if diff < 0:
            code = 8
            diff = -diff
        delta = step >> 3
        if diff >= step:
            code |= 4
            diff -= step
            delta += step
        if diff >= (step >> 1):
            code |= 2
            diff -= (step >> 1)
            delta += (step >> 1)
        if diff >= (step >> 2):
            code |= 1
            delta += (step >> 2)
        pred = pred - delta if (code & 8) else pred + delta
        pred = max(-32768, min(32767, pred))
        idx = max(0, min(88, idx + IMA_INDEX_TABLE[code]))
        nibbles.append(code & 0xF)
    if len(nibbles) & 1:
        nibbles.append(0)
    out = bytearray(len(nibbles) // 2)
    for i in range(0, len(nibbles), 2):
        out[i // 2] = nibbles[i] | (nibbles[i + 1] << 4)
    return bytes(out)


def ima_adpcm_decode(data: bytes, n_samples: int) -> np.ndarray:
    pred = 0
    idx = 0
    out = np.zeros(n_samples, dtype=np.int16)
    for i in range(n_samples):
        b = data[i >> 1]
        code = (b >> 4) & 0xF if (i & 1) else (b & 0xF)
        step = IMA_STEP_TABLE[idx]
        delta = step >> 3
        if code & 4:
            delta += step
        if code & 2:
            delta += step >> 1
        if code & 1:
            delta += step >> 2
        pred = pred - delta if (code & 8) else pred + delta
        pred = max(-32768, min(32767, pred))
        idx = max(0, min(88, idx + IMA_INDEX_TABLE[code]))
        out[i] = pred
    return out


def render_espeak_mono(text: str, voice: str, pitch: int, speed: int) -> tuple[np.ndarray, int]:
    """Synthesize a clean spoken stem with espeak-ng and return float32 [-1, 1] + sample rate."""
    with tempfile.NamedTemporaryFile(suffix=".wav", delete=False) as tf:
        wav_path = Path(tf.name)
    try:
        subprocess.run(
            ["espeak-ng", "-v", voice, "-p", str(pitch), "-s", str(speed), "-a", "180", "-w", str(wav_path), text],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        with wave.open(str(wav_path), "rb") as wf:
            sr = wf.getframerate()
            raw = wf.readframes(wf.getnframes())
            pcm = np.frombuffer(raw, dtype=np.int16).astype(np.float32) / 32768.0
        return pcm, sr
    finally:
        wav_path.unlink(missing_ok=True)


def trim_silence(x: np.ndarray, thresh: float = 0.015, pad: int = 200) -> np.ndarray:
    idx = np.where(np.abs(x) > thresh)[0]
    if len(idx) == 0:
        return x
    i0 = max(0, int(idx[0]) - pad)
    i1 = min(len(x), int(idx[-1]) + pad)
    return x[i0:i1]


def resample_linear(x: np.ndarray, src_sr: int, dst_sr: int) -> np.ndarray:
    if src_sr == dst_sr:
        return x.copy()
    n_out = max(1, int(round(len(x) * dst_sr / src_sr)))
    t_out = np.linspace(0.0, len(x) - 1, n_out, dtype=np.float64)
    return np.interp(t_out, np.arange(len(x), dtype=np.float64), x).astype(np.float32)


def phase_vocoder_stretch(x: np.ndarray, rate: float, n_fft: int = 512, hop: int = 128) -> np.ndarray:
    """Time-stretch by `rate` (>1 = faster, <1 = slower) without changing pitch."""
    win = np.hanning(n_fft).astype(np.float32)
    frames = []
    for pos in range(0, len(x) - n_fft, hop):
        frames.append(np.fft.rfft(x[pos : pos + n_fft] * win))
    if len(frames) < 2:
        return x.copy()
    spec = np.array(frames)
    n_frames, n_bins = spec.shape
    t_steps = np.arange(0, n_frames - 1, rate)
    omega = 2.0 * np.pi * hop * np.arange(n_bins) / n_fft
    phase_acc = np.angle(spec[0])
    out_len = int(len(t_steps) * hop) + n_fft
    y = np.zeros(out_len, dtype=np.float32)
    wsum = np.zeros(out_len, dtype=np.float32)

    for k, t in enumerate(t_steps):
        i0 = int(t)
        frac = t - i0
        s0, s1 = spec[i0], spec[i0 + 1]
        mag = (1.0 - frac) * np.abs(s0) + frac * np.abs(s1)
        dp = np.angle(s1) - np.angle(s0) - omega
        dp -= 2.0 * np.pi * np.round(dp / (2.0 * np.pi))
        phase_acc += omega + dp
        frame = np.fft.irfft(mag * np.exp(1j * phase_acc), n=n_fft).astype(np.float32) * win
        pos = k * hop
        y[pos : pos + n_fft] += frame
        wsum[pos : pos + n_fft] += win * win
    wsum = np.maximum(wsum, 1e-4)
    return y / wsum


def pitch_shift(x: np.ndarray, semitones: float) -> np.ndarray:
    """Shift pitch by `semitones` while preserving duration."""
    factor = 2.0 ** (semitones / 12.0)
    # Time-stretch by factor, then resample back to original length
    stretched = phase_vocoder_stretch(x, rate=1.0 / factor)
    t_out = np.linspace(0.0, len(stretched) - 1, len(x), dtype=np.float64)
    return np.interp(t_out, np.arange(len(stretched), dtype=np.float64), stretched).astype(np.float32)


def synth_sega_game_bub_voice(sr: int = 16000) -> np.ndarray:
    """Create the iconic 1991 Sonic-1-style harmonized 4-part choir 'GAAAAME BUUUB!' chant.

    Musical architecture (modeled after the classic Genesis 'SE-GAAA!' jingle):
      - Syllable 1 ('Game'): clear spoken/sung lead harmonized into a bright C-major choir
        (melody on E, chords +0, +3, +8, -4 semitones) with crisp initial consonant clarity.
      - Syllable 2 ('Bub'): drops a major 3rd (-4 semitones) into a lush, slightly sustained
        resolved C-major chord (+0, +4, +7, +12 semitones) with subtle choir shimmer and
        authentic 16-bit Genesis DAC warmth.
    """
    # Generate clean male + female stems separately for rich natural choir texture
    g_m, sr0 = render_espeak_mono("Game", "en-us+m3", pitch=64, speed=112)
    g_f, _   = render_espeak_mono("Game", "en-us+f3", pitch=68, speed=114)
    b_m, _   = render_espeak_mono("Bub",  "en-us+m3", pitch=48, speed=104)
    b_f, _   = render_espeak_mono("Bub",  "en-us+f3", pitch=52, speed=106)

    def prep(x: np.ndarray, target_ms: float) -> np.ndarray:
        y = trim_silence(resample_linear(x, sr0, sr))
        cur_ms = len(y) * 1000.0 / sr
        if cur_ms > 20.0:
            y = phase_vocoder_stretch(y, rate=cur_ms / target_ms)
        # Normalize
        pk = float(np.max(np.abs(y))) or 1.0
        return y / pk

    # "GAAAAME" ~ 410 ms, "BUUUUB!" ~ 560 ms (sung, punchy, unmistakable!)
    gm = prep(g_m, 410.0)
    gf = prep(g_f, 410.0)
    bm = prep(b_m, 560.0)
    bf = prep(b_f, 560.0)

    def harmonize(male: np.ndarray, fem: np.ndarray, intervals: list[tuple[float, float, int]]) -> np.ndarray:
        n = min(len(male), len(fem))
        m = male[:n]
        f = fem[:n]
        mix = np.zeros(n, dtype=np.float32)
        for semi, gain, use_fem in intervals:
            base = f if use_fem else m
            v = base if abs(semi) < 1e-3 else pitch_shift(base, semi)
            mix += v * gain
        # Keep clear dry consonant attack in first 75 ms so "G..." and "B..." are super intelligible!
        cons_n = min(n, int(sr * 0.075))
        env_dry = np.linspace(1.0, 0.0, cons_n, dtype=np.float32)
        mix[:cons_n] += (m[:cons_n] * 0.55 + f[:cons_n] * 0.35) * env_dry
        return mix

    # Syllable 1 ("GAAAAME"): E-led bright major choir (0=E, +3=G, +8=C5, -4=C4)
    syl1 = harmonize(gm, gf, [
        (0.0,  0.65, 0),
        (0.0,  0.45, 1),
        (3.0,  0.34, 1),
        (8.0,  0.26, 1),
        (-4.0, 0.36, 0),
    ])
    # Smooth join envelope on syllable 1
    fade1 = int(sr * 0.035)
    syl1[-fade1:] *= np.linspace(1.0, 0.15, fade1, dtype=np.float32)

    # Syllable 2 ("BUUUUB!"): C-led resolved major choir (melody drops major 3rd from syl1!)
    # Harmonic voices: 0 (C), +4 (E), +7 (G), +12 (C5 shimmer), -5 (G3 bass warmth)
    syl2 = harmonize(bm, bf, [
        (0.0,  0.70, 0),
        (0.0,  0.48, 1),
        (4.0,  0.38, 1),
        (7.0,  0.34, 1),
        (12.0, 0.18, 1),
        (-5.0, 0.28, 0),
    ])

    # Add subtle resonant choral shimmer pad under the vowel sustain of "Game" -> "Bub"
    # (just enough musical bloom to evoke the classic Genesis studio choir without muddying diction)
    gap = int(sr * 0.025)
    lead_in = int(sr * 0.04)
    tail = int(sr * 0.28)
    total = lead_in + len(syl1) + gap + len(syl2) + tail
    out = np.zeros(total, dtype=np.float32)

    p1 = lead_in
    out[p1 : p1 + len(syl1)] += syl1
    p2 = p1 + len(syl1) + gap
    out[p2 : p2 + len(syl2)] += syl2

    # Warm studio-reverb early reflections (short tapped delay, classic 1991 sample room feel)
    rev = np.zeros_like(out)
    for d_ms, g in [(19.0, 0.22), (37.0, 0.16), (61.0, 0.11), (93.0, 0.07)]:
        d = int(sr * d_ms / 1000.0)
        if d < len(out):
            rev[d:] += out[:-d] * g
    out = out + rev * 0.72

    # Gentle high-shelf presence + anti-mud HPF (~130 Hz) + Genesis 7.2 kHz LPF warmth
    freqs = np.fft.rfftfreq(len(out), 1.0 / sr)
    sp = np.fft.rfft(out)
    hpf = np.clip((freqs - 95.0) / 90.0, 0.0, 1.0)
    lpf = np.clip((7400.0 - freqs) / 900.0, 0.0, 1.0)
    presence = 1.0 + 0.35 * np.exp(-0.5 * ((freqs - 2400.0) / 850.0) ** 2)
    out = np.fft.irfft(sp * hpf * lpf * presence, n=len(out)).astype(np.float32)

    # Soft-clip warmth + clean fade-out
    out = np.tanh(out * 1.35)
    pk = float(np.max(np.abs(out))) or 1.0
    out = (out / pk) * 0.92
    f_out = int(sr * 0.09)
    out[-f_out:] *= np.linspace(1.0, 0.0, f_out, dtype=np.float32)
    out[: int(sr * 0.01)] *= np.linspace(0.0, 1.0, int(sr * 0.01), dtype=np.float32)

    return np.clip(np.round(out * 32767.0), -32768, 32767).astype(np.int16)


def pack_4bit(im: Image.Image) -> tuple[int, int, bytes]:
    w, h = im.size
    if w & 1:
        padded = Image.new("L", (w + 1, h), 0)
        padded.paste(im, (0, 0))
        im = padded
        w += 1
    px = list(im.getdata())
    packed = bytearray((w * h) // 2)
    for i in range(0, len(px), 2):
        a0 = min(15, (px[i] * 15 + 127) // 255)
        a1 = min(15, (px[i + 1] * 15 + 127) // 255)
        packed[i // 2] = (a0 << 4) | a1
    return w, h, bytes(packed)


def build_sega_logo_masks() -> tuple[tuple[int, int, bytes], tuple[int, int, bytes]]:
    """Build authentic Sega-style double-lined 'GAME BUB' logotype:
      - outer_mask: full bold rounded letter silhouettes
      - channel_mask: crisp inner cutout stripe running through the center of each stroke
    """
    # Supersample 4x for razor-sharp double-line channel
    cw, ch = 1280, 260
    font = ImageFont.truetype(FONT_BOLD, 152)
    outer = Image.new("L", (cw, ch), 0)
    d = ImageDraw.Draw(outer)

    text = "GAME BUB"
    x = 30
    for c in text:
        if c == " ":
            x += 58
            continue
        d.text((x, 42), c, fill=255, font=font, stroke_width=10, stroke_fill=255)
        x += int(round(d.textlength(c, font=font))) + 15

    # Create classic Sega inline channel by eroding the bold stroke inward
    eroded = outer.filter(ImageFilter.MinFilter(21))
    # Slight feather & sharpen so the inline channel looks clean after 4x downsample
    bbox = outer.getbbox()
    assert bbox is not None
    pad = 8
    box = (max(0, bbox[0] - pad), max(0, bbox[1] - pad), min(cw, bbox[2] + pad), min(ch, bbox[3] + pad))
    outer_c = outer.crop(box)
    inner_c = eroded.crop(box)

    target_w = 296
    scale = target_w / outer_c.width
    target_h = max(2, int(round(outer_c.height * scale)))
    outer_sm = outer_c.resize((target_w, target_h), Image.Resampling.LANCZOS)
    inner_sm = inner_c.resize((target_w, target_h), Image.Resampling.LANCZOS)

    # Combine: actually keeping outer_mask and inner_mask lets C++ draw crisp royal-blue chrome
    # on (outer - inner) and pure white/glow on inner!
    return pack_4bit(outer_sm), pack_4bit(inner_sm)


def build_dmg_logo_mask() -> tuple[int, int, bytes]:
    """Crisp bold Game Boy Classic 'GAME BUB' dot-matrix logo (4-bit alpha, rendered quantized)."""
    cw, ch = 1100, 220
    font = ImageFont.truetype(FONT_BOLD, 130)
    im = Image.new("L", (cw, ch), 0)
    d = ImageDraw.Draw(im)
    x = 24
    for c in "GAME BUB":
        if c == " ":
            x += 44
            continue
        d.text((x, 36), c, fill=255, font=font, stroke_width=4, stroke_fill=255)
        x += int(round(d.textlength(c, font=font))) + 6
    bbox = im.getbbox()
    assert bbox is not None
    crop = im.crop((max(0, bbox[0] - 4), max(0, bbox[1] - 4), min(cw, bbox[2] + 4), min(ch, bbox[3] + 4)))
    target_w = 228
    target_h = max(2, int(round(crop.height * (target_w / crop.width) * 0.85)))
    sm = crop.resize((target_w, target_h), Image.Resampling.LANCZOS)
    return pack_4bit(sm)


def build_caption_mask(text: str, target_h: int = 13, letter_spacing: int = 12) -> tuple[int, int, bytes]:
    font = ImageFont.truetype(FONT_BOLD, 64)
    im = Image.new("L", (1400, 120), 0)
    d = ImageDraw.Draw(im)
    x = 20
    for c in text:
        if c == " ":
            x += 34
            continue
        d.text((x, 20), c, fill=255, font=font, stroke_width=1, stroke_fill=255)
        x += int(round(d.textlength(c, font=font))) + letter_spacing
    bbox = im.getbbox()
    assert bbox is not None
    crop = im.crop((max(0, bbox[0] - 2), max(0, bbox[1] - 2), min(im.width, bbox[2] + 2), min(im.height, bbox[3] + 2)))
    tw = max(2, int(round(crop.width * (target_h / crop.height))))
    sm = crop.resize((tw, target_h), Image.Resampling.LANCZOS)
    return pack_4bit(sm)


def format_u8_array(name: str, data: bytes) -> str:
    lines = [f"inline constexpr uint8_t {name}[{len(data)}] = {{"]
    for i in range(0, len(data), 16):
        chunk = ", ".join(f"0x{b:02X}" for b in data[i : i + 16])
        lines.append(f"    {chunk},")
    lines.append("};")
    return "\n".join(lines)


def write_header(
    out_hpp: Path,
    sega_outer: tuple[int, int, bytes],
    sega_inner: tuple[int, int, bytes],
    sega_sub: tuple[int, int, bytes],
    dmg_logo: tuple[int, int, bytes],
    psx_sub: tuple[int, int, bytes],
    adpcm_bytes: bytes,
    n_samples: int,
) -> None:
    parts = [
        "#pragma once",
        "// Auto-generated by tools/gen_retro_boot_assets.py — DO NOT EDIT BY HAND.",
        "// Compact 4-bit alpha masks & 4-bit IMA-ADPCM 16 kHz Sega-style 'GAME BUB!' vocal chant.",
        "",
        "#include <cstdint>",
        "",
        "namespace gamebub::ui::retro_art {",
        "",
        f"inline constexpr uint16_t kSegaW = {sega_outer[0]};",
        f"inline constexpr uint16_t kSegaH = {sega_outer[1]};",
        format_u8_array("kSegaOuter", sega_outer[2]),
        "",
        format_u8_array("kSegaInner", sega_inner[2]),
        "",
        f"inline constexpr uint16_t kSegaSubW = {sega_sub[0]};",
        f"inline constexpr uint16_t kSegaSubH = {sega_sub[1]};",
        format_u8_array("kSegaSub", sega_sub[2]),
        "",
        f"inline constexpr uint16_t kDmgW = {dmg_logo[0]};",
        f"inline constexpr uint16_t kDmgH = {dmg_logo[1]};",
        format_u8_array("kDmgLogo", dmg_logo[2]),
        "",
        f"inline constexpr uint16_t kPsxSubW = {psx_sub[0]};",
        f"inline constexpr uint16_t kPsxSubH = {psx_sub[1]};",
        format_u8_array("kPsxSub", psx_sub[2]),
        "",
        f"inline constexpr uint32_t kSegaVoiceRateHz  = 16000;",
        f"inline constexpr uint32_t kSegaVoiceSamples = {n_samples};",
        format_u8_array("kSegaVoiceAdpcm", adpcm_bytes),
        "",
        "} // namespace gamebub::ui::retro_art",
        "",
    ]
    out_hpp.write_text("\n".join(parts), encoding="utf-8")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", type=Path, default=Path("main/ui/retro_boot_art.hpp"))
    ap.add_argument("--preview-dir", type=Path, default=None)
    args = ap.parse_args()

    sega_outer, sega_inner = build_sega_logo_masks()
    sega_sub = build_caption_mask("GEM OS  •  16-BIT", target_h=11, letter_spacing=14)
    dmg_logo = build_dmg_logo_mask()
    psx_sub  = build_caption_mask("POWERED BY GEM OS", target_h=11, letter_spacing=18)

    pcm = synth_sega_game_bub_voice(sr=16000)
    adpcm = ima_adpcm_encode(pcm)
    decoded = ima_adpcm_decode(adpcm, len(pcm))
    snr = 20.0 * math.log10((np.linalg.norm(pcm.astype(np.float64)) + 1e-9) /
                            (np.linalg.norm((pcm.astype(np.float64) - decoded.astype(np.float64))) + 1e-9))

    write_header(args.out, sega_outer, sega_inner, sega_sub, dmg_logo, psx_sub, adpcm, len(pcm))

    total_bytes = len(sega_outer[2]) + len(sega_inner[2]) + len(sega_sub[2]) + len(dmg_logo[2]) + len(psx_sub[2]) + len(adpcm)
    print(f"Wrote {args.out}:")
    print(f"  Sega logo  : {sega_outer[0]}x{sega_outer[1]} ({len(sega_outer[2])*2:,} B outer+inner)")
    print(f"  DMG logo   : {dmg_logo[0]}x{dmg_logo[1]} ({len(dmg_logo[2]):,} B)")
    print(f"  Sega voice : {len(pcm)} samples ({len(pcm)/16000:.2f}s @ 16kHz) -> {len(adpcm):,} B IMA-ADPCM (SNR {snr:.1f} dB)")
    print(f"  Total flash: {total_bytes:,} B ({total_bytes/1024:.1f} KiB)")

    if args.preview_dir:
        args.preview_dir.mkdir(parents=True, exist_ok=True)
        # Save decoded voice WAV for sanity check
        with wave.open(str(args.preview_dir / "sega_game_bub.wav"), "wb") as wf:
            wf.setnchannels(1)
            wf.setsampwidth(2)
            wf.setframerate(16000)
            wf.writeframes(decoded.tobytes())
        # Render Sega preview PNG (360x240)
        img = Image.new("RGB", (360, 240), (248, 250, 255))
        sw, sh, so = sega_outer
        _, _, si = sega_inner
        ox, oy = (360 - sw) // 2, 84
        for y in range(sh):
            t = y / max(1, sh - 1)
            br = int(12 + 24 * t)
            bg = int(84 + 78 * t)
            bb = int(196 + 56 * t)
            for x in range(sw):
                idx = y * sw + x
                ao = (so[idx >> 1] >> 4) & 0xF if (idx & 1) == 0 else (so[idx >> 1] & 0xF)
                ai = (si[idx >> 1] >> 4) & 0xF if (idx & 1) == 0 else (si[idx >> 1] & 0xF)
                if ao == 0:
                    continue
                # White inline channel inside royal blue metallic fill
                if ai > 0:
                    f = ai / 15.0
                    r = int(br * (1 - f) + 248 * f)
                    g = int(bg * (1 - f) + 250 * f)
                    b = int(bb * (1 - f) + 255 * f)
                else:
                    r, g, b = br, bg, bb
                fa = ao / 15.0
                pr = int(248 * (1 - fa) + r * fa)
                pg = int(250 * (1 - fa) + g * fa)
                pb = int(255 * (1 - fa) + b * fa)
                img.putpixel((ox + x, oy + y), (pr, pg, pb))
        img.save(args.preview_dir / "sega_preview.png")
        print(f"Wrote previews to {args.preview_dir}")


if __name__ == "__main__":
    main()

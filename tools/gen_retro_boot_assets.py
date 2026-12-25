#!/usr/bin/env python3
"""Generates compact C++ assets for GemOS built-in retro boot screen demos:
  1. Mega Drive / Genesis ("GAME BUB!"):
     - Iconic Sega-style double-lined inline chrome logotype (4-bit alpha outer + inner channel)
     - 3-voice bright C-major neural human choir singing "GAAAAME — BUUUUB!" via Praat TD-PSOLA
       (G4 -> E4 soaring lead, E4 -> C4 & C4 -> G3 harmony, 16 kHz 4-bit IMA-ADPCM)
  2. Game Boy Classic (DMG):
     - Crisp condensed dot-matrix "GAME BUB" logo bitmap
  3. PlayStation Classic (authentic 2-stage PS1 homage):
     - Part 1 (White SCE screen): serif "GEM OS" + "GAME BUB ENTERTAINMENT" + anti-aliased
       3D golden/orange/crimson split diamond
     - Part 2 (Black PS screen): 4-color 3D isometric "G" ribbon emblem + "GameBub" wordmark
       + "LICENSED BY GEM OS"
     - Authentic 2-stage PS1-style startup audio (warm lush brass-organ chord swell -> deep
       sub-bass + shimmering crystalline glass bell chimes & hall reverb, 16 kHz IMA-ADPCM)

Outputs:
  main/ui/retro_boot_art.hpp
  (optional) --preview-dir <dir> with preview PNGs & WAVs for visual/audio inspection.
"""

from __future__ import annotations

import argparse
import asyncio
import math
import subprocess
import tempfile
import wave
from pathlib import Path

import edge_tts
import numpy as np
import parselmouth
from parselmouth.praat import call
from PIL import Image, ImageDraw, ImageFilter, ImageFont
from scipy.signal import butter, sosfiltfilt

FONT_SANS  = "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"
FONT_SERIF = "/usr/share/fonts/truetype/dejavu/DejaVuSerif-Bold.ttf"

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


def _trim_wav(path: Path) -> tuple[np.ndarray, int]:
    snd = parselmouth.Sound(str(path))
    x = snd.values[0].astype(np.float64)
    sr = int(snd.sampling_frequency)
    win = max(1, int(sr * 0.010))
    rms = np.sqrt(np.convolve(x * x, np.ones(win) / win, mode="same"))
    pk = float(np.max(rms)) or 1.0
    idx = np.where(rms > pk * 0.035)[0]
    if len(idx) == 0:
        return x, sr
    lo = max(0, int(idx[0]) - int(sr * 0.020))
    hi = min(len(x), int(idx[-1]) + int(sr * 0.045))
    return x[lo:hi], sr


def _sing_word_praat(
    wav_path: Path,
    target_hz: float,
    target_dur_s: float,
    vib_hz: float = 5.4,
    vib_cents: float = 16.0,
    scoop_cents: float = -35.0,
    vowel_start_frac: float = 0.20,
    vowel_end_frac: float = 0.68,
    rng_seed: int = 1,
) -> np.ndarray:
    """Turn a real neural spoken word into crisp human singing via Praat TD-PSOLA."""
    rng = np.random.default_rng(rng_seed)
    x, sr = _trim_wav(wav_path)
    snd = parselmouth.Sound(x, sampling_frequency=sr)
    orig_dur = snd.get_total_duration()

    manip = call(snd, "To Manipulation", 0.008, 75.0, 520.0)
    pitch_tier = call("Create PitchTier", "sing", 0.0, orig_dur)
    n_pts = max(24, int(orig_dur / 0.012))
    drift = rng.uniform(-3.0, 3.0)
    for k in range(n_pts + 1):
        t = orig_dur * k / n_pts
        frac = k / n_pts
        scoop = scoop_cents * math.exp(-frac / 0.075)
        vib_env = max(0.0, min(1.0, (frac - 0.22) / 0.25))
        t_out = frac * target_dur_s
        vib = vib_env * vib_cents * math.sin(2.0 * math.pi * vib_hz * t_out)
        tail = -10.0 * max(0.0, (frac - 0.88) / 0.12)
        cents = scoop + vib + drift * math.sin(math.pi * frac) + tail
        hz = target_hz * (2.0 ** (cents / 1200.0))
        call(pitch_tier, "Add point", t, hz)
    call([manip, pitch_tier], "Replace pitch tier")

    dur_tier = call("Create DurationTier", "dur", 0.0, orig_dur)
    v0 = orig_dur * vowel_start_frac
    v1 = orig_dur * vowel_end_frac
    v_len = max(0.04, v1 - v0)
    non_v = orig_dur - v_len
    want_v = max(v_len * 0.75, target_dur_s - non_v)
    stretch = float(np.clip(want_v / v_len, 0.75, 2.8))
    ramp = min(0.035, v_len * 0.25)

    call(dur_tier, "Add point", 0.0, 1.0)
    call(dur_tier, "Add point", max(0.005, v0 - ramp), 1.0)
    call(dur_tier, "Add point", v0 + ramp, stretch)
    call(dur_tier, "Add point", max(v0 + ramp + 0.005, v1 - ramp), stretch)
    call(dur_tier, "Add point", min(orig_dur - 0.005, v1 + ramp), 1.0)
    call(dur_tier, "Add point", orig_dur, 1.0)
    call([manip, dur_tier], "Replace duration tier")

    res = call(manip, "Get resynthesis (overlap-add)")
    y = res.values[0].astype(np.float64)
    fi = min(len(y) // 6, int(sr * 0.008))
    fo = min(len(y) // 4, int(sr * 0.018))
    if fi > 0:
        y[:fi] *= np.linspace(0.0, 1.0, fi)
    if fo > 0:
        y[-fo:] *= np.linspace(1.0, 0.0, fo)
    return y


def synth_sega_game_bub_voice(sr: int = 16000) -> np.ndarray:
    """3-voice bright C-major neural human studio choir singing 'GAAAAME — BUUUUB!'
    in classic Sonic-1 triad harmony (Praat TD-PSOLA, zero bass mud):
      Lead Soprano (Aria)  : G4 (392.0 Hz) -> E4 (329.6 Hz)  [gain 1.25]
      Harmony 2   (Jenny)  : E4 (329.6 Hz) -> C4 (261.6 Hz)  [gain 0.72]
      Harmony 3   (Ava)    : C4 (261.6 Hz) -> G3 (196.0 Hz)  [gain 0.65]
    """
    singers = [
        ("aria",  "en-US-AriaNeural",  392.0, 329.6, 1.25, 5.6, 10),
        ("jenny", "en-US-JennyNeural", 329.6, 261.6, 0.72, 5.2, 16),
        ("ava",   "en-US-AvaNeural",   261.6, 196.0, 0.65, 4.9, 21),
    ]
    sr_in = 24000
    dur1, dur2, gap_s = 0.43, 0.57, 0.016

    with tempfile.TemporaryDirectory(prefix="gemos_sega_") as td:
        tdir = Path(td)

        async def _fetch():
            tasks = []
            for tag, voice, *_ in singers:
                for word, text in [("game", "Game"), ("bub", "Bub")]:
                    mp3 = tdir / f"{tag}_{word}.mp3"
                    tasks.append(edge_tts.Communicate(text, voice, rate="-28%").save(str(mp3)))
            await asyncio.gather(*tasks)

        asyncio.run(_fetch())

        tracks: list[np.ndarray] = []
        for idx, (tag, _voice, f1, f2, gain, vib, lead_ms) in enumerate(singers):
            for word in ("game", "bub"):
                subprocess.run(
                    [
                        "ffmpeg", "-y", "-loglevel", "error",
                        "-i", str(tdir / f"{tag}_{word}.mp3"),
                        "-ar", str(sr_in), "-ac", "1", "-c:a", "pcm_s16le",
                        str(tdir / f"{tag}_{word}.wav"),
                    ],
                    check=True,
                )
            w1 = _sing_word_praat(
                tdir / f"{tag}_game.wav", f1, dur1, vib_hz=vib,
                vowel_start_frac=0.20, vowel_end_frac=0.68, rng_seed=idx * 2 + 1,
            )
            w2 = _sing_word_praat(
                tdir / f"{tag}_bub.wav", f2, dur2, vib_hz=vib * 1.04,
                vowel_start_frac=0.18, vowel_end_frac=0.68, rng_seed=idx * 2 + 2,
            )
            w1 = w1 / (float(np.max(np.abs(w1))) or 1.0)
            w2 = w2 / (float(np.max(np.abs(w2))) or 1.0) * 1.06

            lead_n = int(sr_in * lead_ms / 1000.0)
            gap_n  = int(sr_in * gap_s)
            tr = np.zeros(lead_n + len(w1) + gap_n + len(w2) + int(sr_in * 0.25), dtype=np.float64)
            tr[lead_n : lead_n + len(w1)] += w1 * gain
            p2 = lead_n + len(w1) + gap_n
            tr[p2 : p2 + len(w2)] += w2 * gain
            tracks.append(tr)

    max_n = max(len(t) for t in tracks)
    mix = np.zeros(max_n, dtype=np.float64)
    for t in tracks:
        mix[: len(t)] += t

    # Smooth studio vocal room reverb (early reflections + warm 4.2 kHz damped tail)
    rev = np.zeros_like(mix)
    for d_ms, g in [(17.0, 0.24), (31.0, 0.19), (49.0, 0.14), (73.0, 0.10), (107.0, 0.06), (149.0, 0.04)]:
        d = int(sr_in * d_ms / 1000.0)
        if d < len(mix):
            rev[d:] += mix[:-d] * g
    sos_rev = butter(2, 4200.0, btype="low", fs=sr_in, output="sos")
    rev = sosfiltfilt(sos_rev, rev)
    out = mix + rev * 0.50

    sos_hp = butter(2, 85.0, btype="high", fs=sr_in, output="sos")
    out = sosfiltfilt(sos_hp, out)
    freqs = np.fft.rfftfreq(len(out), 1.0 / sr_in)
    sp = np.fft.rfft(out)
    presence = 1.0 + 0.30 * np.exp(-0.5 * ((freqs - 3000.0) / 1100.0) ** 2)
    lpf = np.clip((7300.0 - freqs) / 700.0, 0.0, 1.0)
    out = np.fft.irfft(sp * presence * lpf, n=len(out))
    out = np.tanh(out * 1.15)

    n_out = int(round(len(out) * sr / sr_in))
    out_sr = np.interp(np.linspace(0, len(out) - 1, n_out), np.arange(len(out)), out)
    pk = float(np.max(np.abs(out_sr))) or 1.0
    out_sr = (out_sr / pk) * 0.93
    nz = np.where(np.abs(out_sr) > 0.008)[0]
    if len(nz) > 0:
        out_sr = out_sr[: min(len(out_sr), int(nz[-1]) + int(sr * 0.14))]
    fo = min(len(out_sr) // 4, int(sr * 0.10))
    if fo > 0:
        out_sr[-fo:] *= np.linspace(1.0, 0.0, fo)
    return np.clip(np.round(out_sr * 32767.0), -32768, 32767).astype(np.int16)


def synth_psx_startup_audio(sr: int = 16000) -> np.ndarray:
    """Authentic 2-stage PlayStation 1 homage startup audio (4.05 s @ 16 kHz):
      - Stage 1 (0.00s - 1.95s, White SCE screen):
        Deep, majestic warm analog brass-organ chord swell (D2 + A2 + F3 + A3 + C4 + E4 + G4)
        with lush detuned chorus unison and slow opening resonant low-pass bloom!
      - Stage 2 (1.85s - 4.05s, Black PlayStation screen):
        Hypnotic deep F2 + C3 + F3 sub-drone underneath cascading crystalline FM glass chimes
        (F5 -> C6 -> G5 -> A5 -> D6 -> C6 -> G5 -> F5 -> A5 -> C6) floating in lush hall reverb!
    """
    dur = 4.05
    n = int(sr * dur)
    t = np.arange(n, dtype=np.float64) / sr
    out = np.zeros(n, dtype=np.float64)

    # --- Stage 1: Lush majestic SCE warm brass-organ swell (0.00s .. 2.25s) ---
    # Classic D-minor9 / F-major7 voicing with warm detuned unison pairs
    s1_notes = [
        (73.42,  0.26, 0.00),  # D2 deep sub
        (110.00, 0.22, 0.00),  # A2 fifth
        (146.83, 0.18, 0.02),  # D3
        (174.61, 0.17, 0.04),  # F3
        (220.00, 0.16, 0.06),  # A3
        (261.63, 0.15, 0.08),  # C4
        (329.63, 0.14, 0.10),  # E4
        (392.00, 0.12, 0.14),  # G4 shimmering top
        (523.25, 0.08, 0.22),  # C5 halo
    ]
    s1 = np.zeros(n, dtype=np.float64)
    for freq, amp, delay in s1_notes:
        tt = np.maximum(0.0, t - delay)
        active = (t >= delay).astype(np.float64)
        # Smooth majestic swell (0.45s attack), hold to 1.75s, graceful crossfade release to 2.45s
        env = np.clip(tt / 0.48, 0.0, 1.0) ** 1.4
        rel = np.clip((2.45 - t) / 0.72, 0.0, 1.0) ** 1.6
        # Slight upward pitch bloom at very start (signature PS1 synth warmth!)
        pitch_env = 1.0 - 0.008 * np.exp(-tt * 7.5)
        # Warm brass-organ harmonics (fundamental + 2nd + 3rd + 4th + gentle detuned chorus voice)
        ph1 = 2.0 * np.pi * freq * np.cumsum(pitch_env) / sr
        ph2 = 2.0 * np.pi * (freq * 1.0038) * np.cumsum(pitch_env) / sr
        bright = 0.35 + 0.65 * np.clip(tt / 0.70, 0.0, 1.0)
        w = (
            np.sin(ph1) + 0.85 * np.sin(ph2)
            + bright * 0.42 * np.sin(2.0 * ph1)
            + bright * 0.22 * np.sin(3.0 * ph1 + 0.4)
            + bright * 0.10 * np.sin(4.0 * ph1)
        )
        s1 += active * env * rel * amp * w

    out += s1 * 0.58

    # --- Stage 2: Deep hypnotic PS1 black-screen pad + cascading sparkling glass bells ---
    # Deep F2 + C3 + F3 + G3 atmospheric synth drone (1.80s .. 4.05s)
    s2_pad_notes = [
        (87.31,  0.24),  # F2
        (130.81, 0.22),  # C3
        (174.61, 0.16),  # F3
        (196.00, 0.12),  # G3 (magical suspended tension!)
        (261.63, 0.10),  # C4
    ]
    for freq, amp in s2_pad_notes:
        tt = np.maximum(0.0, t - 1.78)
        active = (t >= 1.78).astype(np.float64)
        env = np.clip(tt / 0.38, 0.0, 1.0) * np.clip((4.02 - t) / 1.15, 0.0, 1.0) ** 1.5
        w = (
            np.sin(2.0 * np.pi * freq * t)
            + 0.7 * np.sin(2.0 * np.pi * (freq * 1.0045) * t + 0.7)
            + 0.22 * np.sin(4.0 * np.pi * freq * t)
        )
        out += active * env * amp * 0.45 * w

    # Cascading sparkling FM glass chimes (classic PS1 shimmering bell motif!)
    chimes = [
        # (start_s, freq_hz, amp, decay_s)
        (1.88,  698.46, 0.22, 0.95),  # F5
        (1.96, 1046.50, 0.20, 0.90),  # C6
        (2.04,  783.99, 0.21, 0.95),  # G5
        (2.12, 1396.91, 0.16, 0.85),  # F6 crystalline sparkle
        (2.20,  880.00, 0.19, 0.95),  # A5
        (2.29, 1174.66, 0.17, 0.90),  # D6
        (2.38, 1046.50, 0.20, 1.05),  # C6
        (2.49,  783.99, 0.18, 1.10),  # G5
        (2.61, 1567.98, 0.13, 0.95),  # G6 high glass shimmer
        (2.74, 1046.50, 0.16, 1.10),  # C6
        (2.89,  698.46, 0.15, 1.15),  # F5 peaceful resolve
    ]
    for start_s, freq, amp, decay_s in chimes:
        i0 = int(start_s * sr)
        if i0 >= n:
            continue
        tt = np.arange(n - i0, dtype=np.float64) / sr
        # Crisp bell attack (4 ms) + glassy exponential decay
        env = np.clip(tt / 0.004, 0.0, 1.0) * np.exp(-tt / (decay_s * 0.48))
        # FM glass bell modulation (modulator at 2.756x gives authentic crystalline chime!)
        mod_idx = 1.65 * np.exp(-tt * 7.0)
        carrier = np.sin(2.0 * np.pi * freq * tt + mod_idx * np.sin(2.0 * np.pi * (freq * 2.756) * tt))
        shimmer = 0.35 * np.sin(2.0 * np.pi * (freq * 2.002) * tt) * np.exp(-tt * 3.5)
        out[i0:] += env * amp * (carrier + shimmer)

    # Lush multi-tap cathedral hall reverb (gives that unforgettable expansive PS1 space!)
    rev = np.zeros_like(out)
    taps = [
        (0.037, 0.28), (0.067, 0.24), (0.109, 0.20), (0.157, 0.17),
        (0.223, 0.14), (0.307, 0.11), (0.409, 0.08), (0.521, 0.05),
    ]
    for d_s, g in taps:
        d = int(sr * d_s)
        if d < n:
            rev[d:] += out[:-d] * g
    # Second diffusion pass for smooth velvet tail
    rev2 = np.zeros_like(rev)
    for d_s, g in [(0.053, 0.32), (0.097, 0.24), (0.173, 0.18)]:
        d = int(sr * d_s)
        if d < n:
            rev2[d:] += rev[:-d] * g
    out = out + rev * 0.62 + rev2 * 0.38

    # Gentle master polish (35 Hz HPF, warm 7.2 kHz LPF, soft saturation, clean fade-out)
    freqs = np.fft.rfftfreq(n, 1.0 / sr)
    sp = np.fft.rfft(out)
    hpf = np.clip((freqs - 30.0) / 30.0, 0.0, 1.0)
    lpf = np.clip((7400.0 - freqs) / 800.0, 0.0, 1.0)
    out = np.fft.irfft(sp * hpf * lpf, n=n)

    out = np.tanh(out * 1.15)
    pk = float(np.max(np.abs(out))) or 1.0
    out = (out / pk) * 0.90
    f_out = int(sr * 0.28)
    out[-f_out:] *= np.linspace(1.0, 0.0, f_out) ** 1.5
    out[: int(sr * 0.015)] *= np.linspace(0.0, 1.0, int(sr * 0.015))
    return np.clip(np.round(out * 32767.0), -32768, 32767).astype(np.int16)


def pack_4bit(im: Image.Image) -> tuple[int, int, bytes]:
    w, h = im.size
    if w & 1:
        padded = Image.new("L", (w + 1, h), 0)
        padded.paste(im, (0, 0))
        im = padded
        w += 1
    px = list(im.get_flattened_data() if hasattr(im, "get_flattened_data") else im.getdata())
    packed = bytearray((w * h) // 2)
    for i in range(0, len(px), 2):
        a0 = min(15, (px[i] * 15 + 127) // 255)
        a1 = min(15, (px[i + 1] * 15 + 127) // 255)
        packed[i // 2] = (a0 << 4) | a1
    return w, h, bytes(packed)


def build_sega_logo_masks() -> tuple[tuple[int, int, bytes], tuple[int, int, bytes]]:
    cw, ch = 1280, 260
    font = ImageFont.truetype(FONT_SANS, 152)
    outer = Image.new("L", (cw, ch), 0)
    d = ImageDraw.Draw(outer)

    x = 30
    for c in "GAME BUB":
        if c == " ":
            x += 58
            continue
        d.text((x, 42), c, fill=255, font=font, stroke_width=10, stroke_fill=255)
        x += int(round(d.textlength(c, font=font))) + 15

    eroded = outer.filter(ImageFilter.MinFilter(21))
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
    return pack_4bit(outer_sm), pack_4bit(inner_sm)


def build_dmg_logo_mask() -> tuple[int, int, bytes]:
    cw, ch = 1100, 220
    font = ImageFont.truetype(FONT_SANS, 130)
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


def build_text_mask(
    text: str,
    font_path: str,
    target_h: int,
    letter_spacing: int = 10,
    stroke: int = 1,
    aspect_x: float = 1.0,
) -> tuple[int, int, bytes]:
    font = ImageFont.truetype(font_path, 72)
    im = Image.new("L", (1800, 140), 0)
    d = ImageDraw.Draw(im)
    x = 20
    for c in text:
        if c == " ":
            x += 36
            continue
        d.text((x, 22), c, fill=255, font=font, stroke_width=stroke, stroke_fill=255)
        x += int(round(d.textlength(c, font=font))) + letter_spacing
    bbox = im.getbbox()
    assert bbox is not None
    crop = im.crop((max(0, bbox[0] - 2), max(0, bbox[1] - 2), min(im.width, bbox[2] + 2), min(im.height, bbox[3] + 2)))
    tw = max(2, int(round(crop.width * (target_h / crop.height) * aspect_x)))
    sm = crop.resize((tw, target_h), Image.Resampling.LANCZOS)
    return pack_4bit(sm)


def build_psx_sce_diamond() -> tuple[int, int, bytes]:
    """Crisp anti-aliased PS1/SCE golden-amber & orange-crimson 3D split diamond (104x104, 4-bit indexed):
      0 = transparent
      1 = bright golden-yellow outer diamond (#F5BD18)
      2 = warm amber bevel (#E59A14)
      3 = vivid orange-red upper-left triangle (#EC6C18)
      4 = rich crimson-red lower-right triangle (#DC2A1A)
    """
    S = 416
    im = Image.new("RGB", (S, S), (0, 0, 0))
    d = ImageDraw.Draw(im)
    cx = cy = S // 2
    r = 196
    C_GOLD   = (245, 189, 24)
    C_AMBER  = (229, 154, 20)
    C_ORANGE = (236, 108, 24)
    C_CRIM   = (220, 42, 26)

    # Outer golden diamond + subtle bottom-right amber depth rim
    d.polygon([(cx, cy - r), (cx + r, cy), (cx, cy + r), (cx - r, cy)], fill=C_GOLD)
    d.polygon([(cx + r, cy), (cx, cy + r), (cx, cy + r - 18), (cx + r - 18, cy)], fill=C_AMBER)
    # Iconic opposing orange & crimson inner triangles (exact SCE diagonal split!)
    d.polygon([(cx - 4, cy - r + 26), (cx - r + 38, cy - 8), (cx - 18, cy + 16)], fill=C_ORANGE)
    d.polygon([(cx + 4, cy + r - 26), (cx + r - 38, cy + 8), (cx + 18, cy - 16)], fill=C_CRIM)

    sm = im.resize((104, 104), Image.Resampling.NEAREST)
    palette = [(0, 0, 0), C_GOLD, C_AMBER, C_ORANGE, C_CRIM]
    px = list(sm.get_flattened_data() if hasattr(sm, "get_flattened_data") else sm.getdata())
    packed = bytearray((104 * 104) // 2)
    def nearest(rgb: tuple[int, int, int]) -> int:
        if rgb[0] < 24 and rgb[1] < 24 and rgb[2] < 24:
            return 0
        best_i, best_d = 1, 10**9
        for i in range(1, len(palette)):
            pr, pg, pb = palette[i]
            dd = (rgb[0] - pr) ** 2 + (rgb[1] - pg) ** 2 + (rgb[2] - pb) ** 2
            if dd < best_d:
                best_d, best_i = dd, i
        return best_i
    for i in range(0, len(px), 2):
        packed[i // 2] = (nearest(px[i]) << 4) | nearest(px[i + 1])
    return 104, 104, bytes(packed)


def build_psx_ribbon_emblem() -> tuple[int, int, bytes]:
    """Iconic 1994 PlayStation-style 4-color 3D isometric 'GB' ribbon emblem (128x92, 4-bit indexed):
      1 = Crimson Red (front upright stylized 'G' pillar)
      2 = Deep Red (3D side/inner extrusion)
      3 = Bright Gold-Yellow (front-left isometric ribbon sweep)
      4 = Emerald Green (mid isometric ribbon sweep)
      5 = Cyan-Blue (far-right isometric 'B' loop sweep)
    """
    W, H = 512, 368
    img = Image.new("RGB", (W, H), (0, 0, 0))
    d = ImageDraw.Draw(img)

    C_RED    = (228, 28, 46)
    C_DKRED  = (158, 14, 30)
    C_YELLOW = (244, 198, 22)
    C_GREEN  = (18, 178, 138)
    C_BLUE   = (24, 118, 218)

    # 1. Isometric 3D floor ribbon (gold -> emerald -> royal blue sweeping under the upright 'G')
    d.polygon([(74, 256), (222, 206), (234, 240), (126, 282), (80, 276)], fill=C_YELLOW)
    d.ellipse([(60, 234), (170, 296)], fill=C_YELLOW)
    d.ellipse([(102, 250), (164, 276)], fill=(0, 0, 0))

    d.polygon([(256, 214), (372, 246), (434, 272), (388, 300), (278, 268), (256, 248)], fill=C_GREEN)
    d.ellipse([(306, 236), (448, 302)], fill=C_BLUE)
    d.polygon([(256, 214), (362, 242), (348, 274), (256, 248)], fill=C_GREEN)
    d.ellipse([(332, 254), (402, 282)], fill=(0, 0, 0))

    # 2. Upright 3D crimson-red stylized 'G' monolith (PlayStation isometric perspective!)
    # Isometric plane slopes slightly downward to the right (+dx -> +0.26*dx in Y).
    # Deep-red 3D left extrusion along spine & inner undersides
    d.polygon([(176, 70), (196, 56), (196, 286), (176, 298)], fill=C_DKRED)
    # 3D deep-red underside of top arm & inward G-shelf
    d.polygon([(240, 102), (336, 134), (336, 148), (240, 116)], fill=C_DKRED)
    d.polygon([(266, 198), (300, 209), (300, 223), (266, 212)], fill=C_DKRED)
    # 3D deep-red bottom-left chamfer
    d.polygon([(176, 298), (196, 286), (226, 304), (206, 316)], fill=C_DKRED)

    # Front bright crimson 'G' face (single bold geometric C-arc + lower wall + inward G-bar)
    # Left vertical spine (chamfered top-left & bottom-left)
    d.polygon([(196, 56), (224, 44), (242, 50), (242, 310), (218, 302), (196, 286)], fill=C_RED)
    # Top arm sweeping right along isometric slope
    d.polygon([(224, 44), (326, 78), (344, 102), (344, 134), (300, 119), (300, 108), (240, 88), (240, 50)], fill=C_RED)
    # Bottom arm sweeping right along isometric slope
    d.polygon([(218, 302), (242, 272), (298, 291), (298, 209), (266, 198), (266, 166),
               (344, 192), (344, 318), (322, 336), (222, 303)], fill=C_RED)
    # Crisp inner cutout cleanup so the 'G' bowl is razor sharp
    d.polygon([(242, 116), (298, 135), (298, 162), (258, 149), (258, 214), (296, 227), (296, 274), (242, 256)], fill=(0, 0, 0))
    # Restore inner deep-red shadow edge on left side of inner cutout (gives rich 3D depth)
    d.polygon([(242, 116), (254, 120), (254, 260), (242, 256)], fill=C_DKRED)

    sm = img.resize((128, 92), Image.Resampling.NEAREST)
    palette = [(0, 0, 0), C_RED, C_DKRED, C_YELLOW, C_GREEN, C_BLUE]
    px = list(sm.get_flattened_data() if hasattr(sm, "get_flattened_data") else sm.getdata())
    packed = bytearray((128 * 92) // 2)
    def nearest(rgb: tuple[int, int, int]) -> int:
        if rgb[0] < 24 and rgb[1] < 24 and rgb[2] < 24:
            return 0
        best_i, best_d = 1, 10**9
        for i in range(1, len(palette)):
            pr, pg, pb = palette[i]
            dd = (rgb[0] - pr) ** 2 + (rgb[1] - pg) ** 2 + (rgb[2] - pb) ** 2
            if dd < best_d:
                best_d, best_i = dd, i
        return best_i
    for i in range(0, len(px), 2):
        packed[i // 2] = (nearest(px[i]) << 4) | nearest(px[i + 1])
    return 128, 92, bytes(packed)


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
    psx_sce_top: tuple[int, int, bytes],
    psx_sce_bot: tuple[int, int, bytes],
    psx_diamond: tuple[int, int, bytes],
    psx_emblem: tuple[int, int, bytes],
    psx_word: tuple[int, int, bytes],
    psx_sub: tuple[int, int, bytes],
    sega_adpcm: bytes,
    sega_samples: int,
    psx_adpcm: bytes,
    psx_samples: int,
) -> None:
    parts = [
        "#pragma once",
        "// Auto-generated by tools/gen_retro_boot_assets.py — DO NOT EDIT BY HAND.",
        "// Compact 4-bit alpha/indexed art & 16 kHz IMA-ADPCM audio for Mega Drive, DMG & PS1 boot demos.",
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
        f"inline constexpr uint16_t kPsxSceTopW = {psx_sce_top[0]};",
        f"inline constexpr uint16_t kPsxSceTopH = {psx_sce_top[1]};",
        format_u8_array("kPsxSceTop", psx_sce_top[2]),
        "",
        f"inline constexpr uint16_t kPsxSceBotW = {psx_sce_bot[0]};",
        f"inline constexpr uint16_t kPsxSceBotH = {psx_sce_bot[1]};",
        format_u8_array("kPsxSceBot", psx_sce_bot[2]),
        "",
        f"inline constexpr uint16_t kPsxDiamondW = {psx_diamond[0]};",
        f"inline constexpr uint16_t kPsxDiamondH = {psx_diamond[1]};",
        format_u8_array("kPsxDiamondIdx", psx_diamond[2]),
        "",
        f"inline constexpr uint16_t kPsxEmblemW = {psx_emblem[0]};",
        f"inline constexpr uint16_t kPsxEmblemH = {psx_emblem[1]};",
        format_u8_array("kPsxEmblemIdx", psx_emblem[2]),
        "",
        f"inline constexpr uint16_t kPsxWordW = {psx_word[0]};",
        f"inline constexpr uint16_t kPsxWordH = {psx_word[1]};",
        format_u8_array("kPsxWord", psx_word[2]),
        "",
        f"inline constexpr uint16_t kPsxSubW = {psx_sub[0]};",
        f"inline constexpr uint16_t kPsxSubH = {psx_sub[1]};",
        format_u8_array("kPsxSub", psx_sub[2]),
        "",
        "inline constexpr uint32_t kSegaVoiceRateHz  = 16000;",
        f"inline constexpr uint32_t kSegaVoiceSamples = {sega_samples};",
        format_u8_array("kSegaVoiceAdpcm", sega_adpcm),
        "",
        "inline constexpr uint32_t kPsxAudioRateHz   = 16000;",
        f"inline constexpr uint32_t kPsxAudioSamples  = {psx_samples};",
        format_u8_array("kPsxAudioAdpcm", psx_adpcm),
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
    sega_sub    = build_text_mask("GEM OS  •  16-BIT", FONT_SANS, target_h=11, letter_spacing=14)
    dmg_logo    = build_dmg_logo_mask()
    psx_sce_top = build_text_mask("GEM OS", FONT_SERIF, target_h=24, letter_spacing=20, stroke=2, aspect_x=1.08)
    psx_sce_bot = build_text_mask("GAME BUB ENTERTAINMENT", FONT_SERIF, target_h=11, letter_spacing=10, stroke=0)
    psx_diamond = build_psx_sce_diamond()
    psx_emblem  = build_psx_ribbon_emblem()
    psx_word    = build_text_mask("GameBub", FONT_SANS, target_h=24, letter_spacing=4, stroke=1, aspect_x=1.02)
    psx_sub     = build_text_mask("LICENSED BY GEM OS", FONT_SANS, target_h=9, letter_spacing=16, stroke=0)

    sega_pcm   = synth_sega_game_bub_voice(sr=16000)
    sega_adpcm = ima_adpcm_encode(sega_pcm)
    sega_dec   = ima_adpcm_decode(sega_adpcm, len(sega_pcm))
    sega_snr   = 20.0 * math.log10((np.linalg.norm(sega_pcm.astype(np.float64)) + 1e-9) /
                                   (np.linalg.norm((sega_pcm.astype(np.float64) - sega_dec.astype(np.float64))) + 1e-9))

    psx_pcm    = synth_psx_startup_audio(sr=16000)
    psx_adpcm  = ima_adpcm_encode(psx_pcm)
    psx_dec    = ima_adpcm_decode(psx_adpcm, len(psx_pcm))
    psx_snr    = 20.0 * math.log10((np.linalg.norm(psx_pcm.astype(np.float64)) + 1e-9) /
                                   (np.linalg.norm((psx_pcm.astype(np.float64) - psx_dec.astype(np.float64))) + 1e-9))

    write_header(
        args.out, sega_outer, sega_inner, sega_sub, dmg_logo,
        psx_sce_top, psx_sce_bot, psx_diamond, psx_emblem, psx_word, psx_sub,
        sega_adpcm, len(sega_pcm), psx_adpcm, len(psx_pcm),
    )

    total_bytes = sum(len(x[2]) for x in (
        sega_outer, sega_inner, sega_sub, dmg_logo,
        psx_sce_top, psx_sce_bot, psx_diamond, psx_emblem, psx_word, psx_sub
    )) + len(sega_adpcm) + len(psx_adpcm)
    print(f"Wrote {args.out}:")
    print(f"  Sega voice : {len(sega_pcm)} samples ({len(sega_pcm)/16000:.2f}s) -> {len(sega_adpcm):,} B IMA-ADPCM (SNR {sega_snr:.1f} dB)")
    print(f"  PSX audio  : {len(psx_pcm)} samples ({len(psx_pcm)/16000:.2f}s) -> {len(psx_adpcm):,} B IMA-ADPCM (SNR {psx_snr:.1f} dB)")
    print(f"  Total flash: {total_bytes:,} B ({total_bytes/1024:.1f} KiB)")

    if args.preview_dir:
        args.preview_dir.mkdir(parents=True, exist_ok=True)
        for name, pcm_d in [("sega_game_bub_v2.wav", sega_dec), ("psx_startup.wav", psx_dec)]:
            with wave.open(str(args.preview_dir / name), "wb") as wf:
                wf.setnchannels(1)
                wf.setsampwidth(2)
                wf.setframerate(16000)
                wf.writeframes(pcm_d.tobytes())

        def blit_mask(im: Image.Image, m: tuple[int, int, bytes], ox: int, oy: int, fg: tuple[int, int, int]):
            mw, mh, md = m
            for y in range(mh):
                for x in range(mw):
                    idx = y * mw + x
                    a = (md[idx >> 1] >> 4) & 0xF if (idx & 1) == 0 else (md[idx >> 1] & 0xF)
                    if a == 0:
                        continue
                    br, bg, bb = im.getpixel((ox + x, oy + y))
                    f = a / 15.0
                    im.putpixel((ox + x, oy + y), (
                        int(br * (1 - f) + fg[0] * f),
                        int(bg * (1 - f) + fg[1] * f),
                        int(bb * (1 - f) + fg[2] * f),
                    ))

        p2 = Image.new("RGB", (360, 240), (4, 4, 8))
        pal = [(0,0,0), (228,28,46), (158,14,30), (244,198,22), (18,178,138), (24,118,218)]
        ew, eh, ed = psx_emblem
        eox, eoy = (360 - ew) // 2, 42
        for y in range(eh):
            for x in range(ew):
                idx = y * ew + x
                c = (ed[idx >> 1] >> 4) & 0xF if (idx & 1) == 0 else (ed[idx >> 1] & 0xF)
                if 1 <= c < len(pal):
                    p2.putpixel((eox + x, eoy + y), pal[c])
        blit_mask(p2, psx_word, (360 - psx_word[0]) // 2, 148, (244, 246, 252))
        blit_mask(p2, psx_sub,  (360 - psx_sub[0]) // 2, 194, (168, 174, 190))
        p2.save(args.preview_dir / "psx_part2_v2.png")
        print(f"Wrote previews to {args.preview_dir}")


if __name__ == "__main__":
    main()

"""Turn a 16-bit PCM WAV into the speaker-test flash image (audio/test_audio.bin).

Takes a window from the start of the song (or --start), mixes it to mono, resamples it to 32 kHz (the firmware's
fixed rate), optionally high-passes and compresses it, adds 10 ms de-click ramps at the ends, encodes it, and
writes:

    "PCM1" | u32 sample_rate | u32 sample_count | u32 format | data
    format 0: int16 LE PCM; 2..6: ADPCM at that many bits a sample, in blocks (src/adpcm.h)

It also writes a .wav preview next to the .bin with exactly the samples the button decodes, so you can listen on
a PC to what the ESP plays (before the RC filter, amp and speaker).

Needs numpy (in `py`). The WAV can come from tools/transcode.ps1, which uses Windows' own decoder to turn an MP3
into a WAV.

    py tools/make_test_audio.py music.wav audio/test_audio.bin
        [--seconds 40] [--start auto|loudest|<s>] [--codec adpcm4] [--downmix energy|plain]
        [--hp 0] [--compress none|light|heavy]

Defaults (ADPCM4, energy-preserving downmix, no high-pass, no compression) give a clean speaker test: the preview
.wav should sound like a mono copy of the source.

--codec: pcm16, or adpcm2..adpcm6 (4 = standard IMA's quantiser, 16 kB/s at 32 kHz; 40 s is 640 kB).
--downmix (stereo sources): plain = (L+R)/2. energy = (L+R)/2 per frequency band, turned back up to the average
power of L and R in that band, which restores what L/R cancellation removed (reverb, wide parts). 2048-point
frames at 75 % overlap, the band powers smoothed over 50 ms, at most +12 dB.
--hp is a 4th-order high-pass in Hz (0 = off). Note the firmware's PDM output also has its own ~35 Hz high-pass,
and the amp input coupling is ~16 Hz.
--compress: none = peak-normalise only; light = gentle levelling (max +6 dB) and a soft limiter; heavy = strong
levelling (max +18 dB), driven limiter.

The ADPCM encoder is a port of src/adpcm.c's; tools/adpcm_check.c decodes a .bin with the firmware's own decoder
and compares it with the preview, to check the two stay bit-exact.
"""
import argparse
import math
import struct
import wave

import numpy as np

OUT_RATE = 32000  # must match SR in src/audio.c
TAPS = 24  # resampler half-width in input samples


def read_window(path, seconds, start_opt, downmix):
    w = wave.open(path, "rb")
    ch, width, rate, n = w.getnchannels(), w.getsampwidth(), w.getframerate(), w.getnframes()
    if width != 2:
        raise SystemExit("need 16-bit WAV")
    data = np.frombuffer(w.readframes(n), dtype="<i2").astype(np.float64).reshape(-1, ch)
    w.close()
    mono = data.mean(axis=1)  # plain, for finding the start
    if start_opt == "loudest":
        # Loudest window, scored on 1 s blocks of mean |x|.
        blk = rate
        scores = [np.abs(mono[i:i + blk]).sum() for i in range(0, len(mono), blk)]
        win = int(seconds)
        best = max(range(max(1, len(scores) - win)), key=lambda s: sum(scores[s:s + win]))
        start = best * blk
    elif start_opt == "auto":
        # Start of the song: first sample above -50 dBFS, backed off 10 ms.
        loud = np.nonzero(np.abs(mono) > 32768 * 10 ** (-50 / 20))[0]
        start = max(0, (int(loud[0]) if len(loud) else 0) - rate // 100)
    else:
        start = int(float(start_opt) * rate)
    end = start + int(seconds * rate)
    if ch == 2 and downmix == "energy":
        seg, how = energy_downmix(data[start:end, 0], data[start:end, 1], rate), "energy downmix"
    else:
        seg, how = mono[start:end].copy(), "plain downmix" if ch > 1 else "mono"
    print(f"source {n / rate:.1f}s {rate} Hz x{ch}; using {start / rate:.1f}s..{(start + len(seg)) / rate:.1f}s, {how}")
    return seg, rate


def energy_downmix(l, r, rate):
    n_fft, hop = 2048, 512
    win = np.sqrt(0.5 - 0.5 * np.cos(2 * np.pi * np.arange(n_fft) / n_fft))  # sqrt-Hann, both ends
    n = len(l)
    pad = np.zeros(n_fft)
    lp, rp = np.concatenate([pad, l, pad]), np.concatenate([pad, r, pad])
    out = np.zeros(len(lp))
    a = math.exp(-hop / rate / 0.05)  # per-frame smoothing, 50 ms
    et = em = np.zeros(n_fft // 2 + 1)
    for s in range(0, n + n_fft, hop):
        L, R = np.fft.rfft(lp[s:s + n_fft] * win), np.fft.rfft(rp[s:s + n_fft] * win)
        M = (L + R) / 2
        et = a * et + (1 - a) * (np.abs(L) ** 2 + np.abs(R) ** 2) / 2
        em = a * em + (1 - a) * np.abs(M) ** 2
        g = np.minimum(np.sqrt(et / (em + 1e-12)), 4.0)
        out[s:s + n_fft] += np.fft.irfft(M * g, n_fft) * win / 2  # sqrt-Hann^2 at 75 % overlap sums to 2
    return out[n_fft:n_fft + n]


def resample(x, rate_in, rate_out):
    # Hann-windowed sinc, TAPS input samples each side, normalised per output sample.
    ratio = rate_in / rate_out
    cutoff = min(1.0, rate_out / rate_in) * 0.9  # of input Nyquist
    t = np.arange(int(len(x) / ratio)) * ratio
    c = t.astype(np.int64)
    acc = np.zeros(len(t))
    norm = np.zeros(len(t))
    for k in range(-TAPS + 1, TAPS + 1):
        j = c + k
        ok = (j >= 0) & (j < len(x))
        d = t - j
        s = np.where(d == 0, cutoff, np.sin(np.pi * cutoff * d) / (np.pi * np.where(d == 0, 1, d)))
        h = s * (0.5 + 0.5 * np.cos(np.pi * d / TAPS)) * ok
        acc += x[np.clip(j, 0, len(x) - 1)] * h
        norm += h
    return np.where(norm != 0, acc / np.where(norm != 0, norm, 1), 0.0)


def highpass(x, rate, hz):
    # 2nd-order Butterworth biquad, applied twice (4th order).
    w0 = 2 * math.pi * hz / rate
    alpha = math.sin(w0) / math.sqrt(2)
    cw = math.cos(w0)
    b0, b1, b2 = (1 + cw) / 2, -(1 + cw), (1 + cw) / 2
    a0, a1, a2 = 1 + alpha, -2 * cw, 1 - alpha
    b0, b1, b2, a1, a2 = b0 / a0, b1 / a0, b2 / a0, a1 / a0, a2 / a0
    x = x.tolist()
    for _ in range(2):
        x1 = x2 = y1 = y2 = 0.0
        for i in range(len(x)):
            v = x[i]
            y = b0 * v + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2
            x2, x1, y2, y1 = x1, v, y1, y
            x[i] = y
    return np.array(x)


COMPRESS = {  # levelling target RMS, max gain, limiter drive
    "light": (0.25, 2.0, 1.0),
    "heavy": (0.50, 8.0, 1.5),
}


def compress(x, rate, mode):
    peak = float(np.abs(x).max()) or 1.0
    if mode == "none":
        return x / peak * 0.97
    # RMS levelling towards a target, then a soft (tanh) limiter. The RMS
    # window and the gain smoothing are both much longer than a bass cycle, so
    # the gain doesn't wobble within a waveform (that is audible distortion).
    target, max_gain, drive = COMPRESS[mode]
    att = math.exp(-1 / (0.080 * rate))
    rel = math.exp(-1 / (0.600 * rate))
    gs = math.exp(-1 / (0.050 * rate))
    env = target * target
    g_s = 1.0
    x = x.tolist()
    for i in range(len(x)):
        v = x[i] / peak
        e = v * v
        k = att if e > env else rel
        env = k * env + (1 - k) * e
        g = min(max_gain, target / math.sqrt(env + 1e-6))
        g_s = gs * g_s + (1 - gs) * g
        x[i] = math.tanh(v * g_s * drive) / math.tanh(drive) * 0.97
    return np.array(x)


# ADPCM: a port of src/adpcm.c (keep them identical; tools/adpcm_check.c checks).
ADPCM_BLOCK = 256
STEP = [
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97,
    107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871,
    5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623,
    27086, 29794, 32767]
ADJ8 = [-1, -1, -1, -1, 2, 4, 6, 8]
ADJ4 = [-1, -1, 2, 4]
ADJ2 = [-1, 2]


def adpcm_encode(pcm, bits):
    """pcm: list of ints. Returns (data bytes, decoded samples), the decoded ones exactly as the firmware gets them."""
    m = 1 << (bits - 1)
    adj = ADJ2 if bits == 2 else ADJ4 if bits == 3 else [ADJ8[q * 8 // m] for q in range(m)]
    pred, idx = 0, 0
    out, dec = bytearray(), []
    for b in range(0, len(pcm), ADPCM_BLOCK):
        blk = pcm[b:b + ADPCM_BLOCK]
        blk += [0] * (ADPCM_BLOCK - len(blk))
        out += struct.pack("<hBB", pred, idx, 0)
        acc = have = 0
        for v in blk:
            d = v - pred
            neg = d < 0
            mag = -d if neg else d
            q = min(mag * m // (2 * STEP[idx]), m - 1)
            diff = (2 * q + 1) * STEP[idx] // m
            pred = max(-32768, min(32767, pred - diff if neg else pred + diff))
            idx = max(0, min(88, idx + adj[q]))
            dec.append(pred)
            acc |= (neg << (bits - 1) | q) << have
            have += bits
            while have >= 8:
                out.append(acc & 0xFF)
                acc >>= 8
                have -= 8
    return bytes(out), dec[:len(pcm)]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src")
    ap.add_argument("dst")
    ap.add_argument("--seconds", type=float, default=40.0)
    ap.add_argument("--start", default="0",
                    help="seconds (default 0), auto = skip leading silence, or loudest")
    ap.add_argument("--codec", default="adpcm4", choices=["pcm16"] + [f"adpcm{b}" for b in range(2, 7)])
    ap.add_argument("--downmix", default="energy", choices=["energy", "plain"])
    ap.add_argument("--hp", type=float, default=0.0, help="high-pass Hz, 0 = off")
    ap.add_argument("--compress", choices=["none", "light", "heavy"], default="none")
    a = ap.parse_args()
    dst = a.dst
    seg, rate = read_window(a.src, a.seconds, a.start, a.downmix)
    y = seg if rate == OUT_RATE else resample(seg, rate, OUT_RATE)
    if a.hp > 0:
        y = highpass(y, OUT_RATE, a.hp)
    y = compress(y, OUT_RATE, a.compress)
    # 10 ms de-click ramps only (no audible fade).
    ramp = np.arange(OUT_RATE // 100) / (OUT_RATE // 100)
    y[:len(ramp)] *= ramp
    y[len(y) - len(ramp):] *= ramp[::-1]
    pcm = np.trunc(np.clip(y * 32767, -32767, 32767)).astype(np.int64).tolist()
    if a.codec == "pcm16":
        fmt, data, dec = 0, np.array(pcm, dtype="<i2").tobytes(), pcm
    else:
        fmt = int(a.codec[5:])
        data, dec = adpcm_encode(pcm, fmt)
    with open(dst, "wb") as f:
        f.write(b"PCM1" + struct.pack("<III", OUT_RATE, len(pcm), fmt))
        f.write(data)
    preview = dst.rsplit(".", 1)[0] + ".wav"
    dec16 = np.array(dec, dtype="<i2")
    with wave.open(preview, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(OUT_RATE)
        w.writeframes(dec16.tobytes())
    p = np.array(pcm, dtype=np.float64)
    rms = math.sqrt(float(np.mean(p * p)))
    peak = int(np.abs(p).max())
    err = p - dec16
    snr = "" if fmt == 0 else f"; codec SNR {10 * math.log10(float(np.mean(p * p)) / max(float(np.mean(err * err)), 1e-9)):.1f} dB"
    print(f"wrote {dst}: {len(pcm) / OUT_RATE:.1f}s at {OUT_RATE} Hz, {a.codec}, {16 + len(data)} bytes; "
          f"hp {a.hp:g} Hz, compress {a.compress}; peak {peak}, RMS {rms:.0f} "
          f"(crest {20 * math.log10(peak / rms):.1f} dB){snr}")
    print(f"preview {preview} (decoded, as the button plays it)")


if __name__ == "__main__":
    main()

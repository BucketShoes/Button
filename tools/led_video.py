"""Awake time from a slow-motion video of buttons with the debug awake LED on.

The red status LED is lit while a button is out of light sleep (main.c, sleep callbacks). Film the
buttons in slow motion, then:

    py tools/led_video.py VIDEO [--fps 240] [--start F] [--end F] [--buttons 4]

It finds the LEDs (spots that are often red, after taking out camera shake), reads each one's
redness per frame, leaves out frames near a display flash (the whole picture bright), and prints per
button: frames lit, flashes per second, flash lengths, long runs (scans), and how many buttons are lit
together. Needs opencv-python and numpy.

Phones: the file's frame rate is the playback rate (30), not the capture rate: pass --fps. Samsung
slow motion keeps a stretch at each end at real time; pick the slow part with --start/--end (frame
numbers). A lit frame means lit at some point during that frame's exposure, so lit fractions read high
by up to about a frame per flash.
"""
import argparse
import cv2
import numpy as np

p = argparse.ArgumentParser()
p.add_argument("video")
p.add_argument("--fps", type=float, default=240.0, help="capture rate")
p.add_argument("--start", type=int, default=0)
p.add_argument("--end", type=int, default=0, help="0: to the end")
p.add_argument("--buttons", type=int, default=4)
p.add_argument("--scale", type=int, default=5, help="downscale factor for analysis")
p.add_argument("--on", type=float, default=40, help="redness that counts as lit")
a = p.parse_args()

cap = cv2.VideoCapture(a.video)
n_all = int(cap.get(cv2.CAP_PROP_FRAME_COUNT))
end = a.end or n_all
cap.set(cv2.CAP_PROP_POS_FRAMES, a.start)
W = int(cap.get(cv2.CAP_PROP_FRAME_WIDTH)) // a.scale
H = int(cap.get(cv2.CAP_PROP_FRAME_HEIGHT)) // a.scale

# Pass 1: small grey and redness (red above the larger of green and blue) per frame.
ok, f = cap.read()
cap.set(cv2.CAP_PROP_POS_FRAMES, a.start)
W, H = f.shape[1] // a.scale, f.shape[0] // a.scale  # (as decoded: rotation applied)
N = end - a.start
gray = np.zeros((N, H, W), np.uint8)
red = np.zeros((N, H, W), np.uint8)
mean = np.zeros(N, np.float32)
n = 0
while n < N:
    ok, f = cap.read()
    if not ok:
        break
    s = cv2.resize(f, (W, H), interpolation=cv2.INTER_AREA).astype(np.int16)
    red[n] = np.clip(s[..., 2] - np.maximum(s[..., 0], s[..., 1]), 0, 255)
    gray[n] = cv2.cvtColor(s.astype(np.uint8), cv2.COLOR_BGR2GRAY)
    mean[n] = gray[n].mean()
    n += 1
    if n % 2000 == 0:
        print(f"read {n} frames", flush=True)
gray, red, mean = gray[:n], red[:n], mean[:n]
print(f"{n} frames, {n / a.fps:.1f} s at {a.fps:g} fps")

# Display flashes (and a margin round them) are left out.
flash = np.convolve(mean > np.median(mean) + 10, np.ones(41), "same") > 0

# Camera shake: phase correlation against a middle frame, smoothed.
win = cv2.createHanningWindow((W, H), cv2.CV_32F)
ref = gray[n // 2].astype(np.float32)
sh = np.array([cv2.phaseCorrelate(ref, g.astype(np.float32), win)[0] for g in gray])
k = 61
pad = np.pad(sh, ((k // 2, k // 2), (0, 0)), "edge")
ss = np.stack([np.convolve(pad[:, j], np.ones(k) / k, "valid") for j in range(2)], 1)

M0 = 40  # border for shifted frames


def warp(img, i):
    m = np.float32([[1, 0, -ss[i, 0] + M0], [0, 1, -ss[i, 1] + M0]])
    return cv2.warpAffine(img, m, (W + 2 * M0, H + 2 * M0))


# Where red shows most often: the LEDs.
acc = np.zeros((H + 2 * M0, W + 2 * M0), np.float32)
for i in range(n):
    if not flash[i]:
        acc += warp((red[i] > a.on).astype(np.float32), i)
core = (acc > 0.5 * acc.max()).astype(np.uint8)
nl, lab, st, cen = cv2.connectedComponentsWithStats(core)
idx = [i for i in np.argsort(-st[:, 4]) if i > 0][: a.buttons]
regs = sorted([(lab == i, cen[i]) for i in idx], key=lambda r: (round(r[1][1] / (H / 3)), r[1][0]))
names = [f"({c[0] * a.scale:.0f},{c[1] * a.scale:.0f})" for _, c in regs]
print("LEDs at (x,y in the frame):", ", ".join(names))

sig = np.zeros((n, len(regs)), np.float32)
for i in range(n):
    w = warp(red[i], i).astype(np.float32)
    for j, (mk, _) in enumerate(regs):
        sig[i, j] = w[mk].mean()
on = (sig > a.on) & ~flash[:, None]
ok = ~flash
T = ok.sum()
print(f"usable {T / a.fps:.1f} s (display flashes left out)\n")


def runs(o):
    r, i = [], 0
    while i < len(o):
        if o[i]:
            j = i
            while j < len(o) and o[j]:
                j += 1
            r.append((i, j))
            i = j
        else:
            i += 1
    return r


ms = 1000 / a.fps
for j, nm in enumerate(names):
    R = runs(on[:, j])
    short = [b - s for s, b in R if b - s < 40]
    long = [(s / a.fps, (b - s) * ms) for s, b in R if b - s >= 40]
    lit = on[:, j].sum() / T
    rate = len(short) / (T / a.fps)
    print(f"LED {nm}: lit {100 * lit:.1f}% of frames, {rate:.1f} flashes/s, "
          f"about {100 * max(0, lit - rate / a.fps):.0f}% awake after the exposure allowance")
    if short:
        h = np.bincount(np.minimum(short, 15))[1:]
        print(f"   flash length, frames 1..15+: {[int(x) for x in h]}  (median {np.median(short):.0f}, {np.median(short) * ms:.1f} ms)")
    if long:
        print("   long runs (s, ms): " + ", ".join(f"{t:.1f} {d:.0f}" for t, d in long))

cnt = on[ok].sum(1)
pk = on[ok].mean(0)
exp = np.zeros(len(regs) + 1)
for mask in range(1 << len(regs)):
    pr = 1.0
    for j in range(len(regs)):
        pr *= pk[j] if mask >> j & 1 else 1 - pk[j]
    exp[bin(mask).count("1")] += pr
print("\nLEDs lit together, share of frames (if independent):")
print("  " + "  ".join(f"{k}: {100 * (cnt == k).mean():.1f}% ({100 * exp[k]:.1f}%)" for k in range(len(regs) + 1)))

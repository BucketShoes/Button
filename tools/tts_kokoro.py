"""Render voice lines with Kokoro TTS (82M, Apache-2.0) to 24 kHz mono 16-bit WAVs.

Runs in its own venv (Kokoro needs Python 3.10-3.12; torch with CUDA for the GPU, or CPU is fine too):

    py -V:3.12 -m venv %USERPROFILE%\\venvs\\kokoro
    %USERPROFILE%\\venvs\\kokoro\\Scripts\\python -m pip install torch --index-url https://download.pytorch.org/whl/cu126
    %USERPROFILE%\\venvs\\kokoro\\Scripts\\python -m pip install kokoro soundfile

    %USERPROFILE%\\venvs\\kokoro\\Scripts\\python tools\\tts_kokoro.py OUTDIR [--voices af_heart,am_onyx]
        [--speed 1.0] [--lines FILE]       (FILE: one line of text per clip; default: a few game lines)

The first run downloads the model (~330 MB) to the Hugging Face cache. Each output is named
"<voice> - <text>.wav". Then tools/audio_previews.ps1 -Voices OUTDIR renders them in every storage format.
"""
import argparse
import os
import re
import time

import numpy as np
import soundfile as sf
from kokoro import KPipeline

LINES = [
    "Red team has captured the point.",
    "Blue team has captured the point.",
    "Thirty seconds remaining.",
    "Ten. Nine. Eight. Seven. Six. Five. Four. Three. Two. One.",
    "Game paused.",
    "Blue team wins!",
    "Hold the button to capture.",
]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("outdir")
    ap.add_argument("--voices", default="af_heart,am_onyx")
    ap.add_argument("--speed", type=float, default=1.0)
    ap.add_argument("--lines")
    a = ap.parse_args()
    lines = LINES
    if a.lines:
        with open(a.lines, encoding="utf-8") as f:
            lines = [l.strip() for l in f if l.strip()]
    os.makedirs(a.outdir, exist_ok=True)
    pipes = {}
    for voice in a.voices.split(","):
        lang = voice[0]  # a = American English, b = British English, ...
        if lang not in pipes:
            pipes[lang] = KPipeline(lang_code=lang, repo_id="hexgrad/Kokoro-82M")
        gap = np.zeros(12000, dtype=np.float32)  # 0.5 s between lines in the combined file
        allv = []
        for text in lines:
            t0 = time.perf_counter()
            audio = np.concatenate([r.audio.numpy() for r in pipes[lang](text, voice=voice, speed=a.speed)])
            dt = time.perf_counter() - t0
            name = f"{voice} - {re.sub(r'[^A-Za-z0-9 ,.!-]', '', text)[:60].strip()}.wav"
            sf.write(os.path.join(a.outdir, name), audio, 24000, subtype="PCM_16")
            print(f"{name}: {len(audio) / 24000:.1f} s of audio in {dt:.2f} s")
            allv += [audio, gap]
        # Every line in one file (for tools/audio_previews.ps1 -Voices OUTDIR\combined).
        os.makedirs(os.path.join(a.outdir, "combined"), exist_ok=True)
        sf.write(os.path.join(a.outdir, "combined", f"lines-{voice}.wav"), np.concatenate(allv), 24000,
                 subtype="PCM_16")


if __name__ == "__main__":
    main()

"""Render emotional voice lines with Zonos-v0.1 (Zyphra, Apache-2.0) to 44.1 kHz mono 16-bit WAVs.

Zonos clones a voice from a reference clip (10-30 s of speech) and takes an emotion vector, a speaking rate
and a pitch variation per line. Runs in its own venv (Python 3.12, torch with CUDA):

    py -V:3.12 -m venv %USERPROFILE%\\venvs\\zonos
    ...\\Scripts\\python -m pip install torch torchaudio --index-url https://download.pytorch.org/whl/cu126
    git clone https://github.com/Zyphra/Zonos %USERPROFILE%\\venvs\\zonos-src
    ...\\Scripts\\python -m pip install -e %USERPROFILE%\\venvs\\zonos-src espeakng-loader soundfile

    ...\\Scripts\\python tools\\tts_zonos.py OUTDIR --ref "audio\\voice kokoro\\combined\\lines-am_onyx.wav"

espeak-ng comes from the espeakng-loader wheel (no system install). The first run downloads the model
(~3.3 GB) to the Hugging Face cache.
"""
import argparse
import os
import time

import espeakng_loader
import numpy as np
import soundfile as sf

os.environ.setdefault("PHONEMIZER_ESPEAK_LIBRARY", espeakng_loader.get_library_path())
os.environ.setdefault("ESPEAK_DATA_PATH", espeakng_loader.get_data_path())

import torch  # noqa: E402
from zonos.conditioning import make_cond_dict  # noqa: E402
from zonos.model import Zonos  # noqa: E402
from zonos.speaker_cloning import SpeakerEmbeddingLDA  # noqa: E402

# Emotion vector order: happiness, sadness, disgust, fear, surprise, anger, other, neutral.
EMO = {
    "neutral": [0.05, 0.05, 0.05, 0.05, 0.05, 0.05, 0.1, 0.8],
    "excited": [0.6, 0.0, 0.0, 0.05, 0.3, 0.05, 0.1, 0.1],
    "triumph": [0.9, 0.0, 0.0, 0.0, 0.2, 0.1, 0.1, 0.0],
    "shock": [0.2, 0.0, 0.0, 0.2, 0.9, 0.1, 0.1, 0.0],
    "bored": [0.0, 0.5, 0.2, 0.0, 0.0, 0.0, 0.2, 0.5],
    "tense1": [0.0, 0.0, 0.0, 0.2, 0.1, 0.0, 0.1, 0.7],
    "tense2": [0.0, 0.0, 0.0, 0.5, 0.3, 0.0, 0.1, 0.3],
    "tense3": [0.0, 0.0, 0.0, 0.8, 0.5, 0.1, 0.1, 0.0],
}

# (file name, text, emotion, speaking rate in phonemes/s (default 15), pitch variation (default 20))
LINES = [
    ("capture neutral", "Blue team has captured the point.", "neutral", 15, 20),
    ("capture excited", "Blue team has captured the point!", "excited", 17, 60),
    ("capture last second", "Blue team captures it at the last second!", "shock", 19, 90),
    ("capture bored", "Blue team. Again.", "bored", 11, 8),
    ("win", "Blue team wins!", "triumph", 15, 120),
    ("thirty seconds neutral", "Thirty seconds remaining.", "neutral", 15, 20),
    ("thirty seconds tense", "Thirty seconds remaining.", "tense2", 17, 45),
    ("count 5", "Five.", "tense1", 14, 20),
    ("count 4", "Four.", "tense1", 15, 30),
    ("count 3", "Three.", "tense2", 16, 45),
    ("count 2", "Two.", "tense3", 18, 60),
    ("count 1", "One!", "tense3", 20, 90),
]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("outdir")
    ap.add_argument("--ref", required=True, help="reference voice clip (10-30 s of speech)")
    ap.add_argument("--model", default="Zyphra/Zonos-v0.1-transformer")
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    os.makedirs(a.outdir, exist_ok=True)
    dev = "cuda" if torch.cuda.is_available() else "cpu"
    model = Zonos.from_pretrained(a.model, device=dev)
    ref, rsr = sf.read(a.ref, dtype="float32", always_2d=True)
    # The speaker-embedding model on the CPU: built on the GPU, newer torchaudio mixes devices in its mel
    # filterbank ("Expected all tensors to be on the same device"). It runs once per voice.
    model.spk_clone_model = SpeakerEmbeddingLDA(device="cpu")
    speaker = model.make_speaker_embedding(torch.from_numpy(ref.mean(axis=1))[None], rsr).to(dev)
    voice = os.path.splitext(os.path.basename(a.ref))[0].replace("lines-", "")
    sr = model.autoencoder.sampling_rate
    count = []
    for name, text, emo, rate, pitch in LINES:
        t0 = time.perf_counter()
        cond = make_cond_dict(text=text, speaker=speaker, language="en-us", emotion=EMO[emo],
                              speaking_rate=rate, pitch_std=pitch)
        # Zonos sometimes ends a very short line at once (a single word can come out as 0.01 s): try the next
        # seed while it's shorter than ~40 ms a character.
        for seed in range(a.seed, a.seed + 8):
            torch.manual_seed(seed)
            codes = model.generate(model.prepare_conditioning(cond), disable_torch_compile=True,  # no MSVC here
                                   progress_bar=False)
            audio = model.autoencoder.decode(codes).cpu().numpy()[0].mean(axis=0).astype(np.float32)
            if len(audio) >= 0.04 * len(text) * sr:
                break
        dt = time.perf_counter() - t0
        sf.write(os.path.join(a.outdir, f"{voice} - {name}.wav"), audio, sr, subtype="PCM_16")
        print(f"{voice} - {name}: {len(audio) / sr:.1f} s of audio in {dt:.1f} s (seed {seed})", flush=True)
        if name.startswith("count"):  # one number a second, as the countdown plays them
            count += [audio, np.zeros(max(0, sr - len(audio)), dtype=np.float32)]
    sf.write(os.path.join(a.outdir, f"{voice} - countdown 5 to 1.wav"), np.concatenate(count), sr, subtype="PCM_16")


if __name__ == "__main__":
    main()

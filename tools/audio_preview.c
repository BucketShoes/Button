// Preview audio storage formats and speaker processing on a PC: what the button would play, as a 48 kHz WAV.
//
//   in.wav (16-bit PCM or 32-bit float, any rate, mixed to mono)
//     -> 48 kHz -> [processing: --hp, --lt, --pbass] -> peak-normalise to 0.97 (as make_test_audio.py)
//     -> storage rate (--rate) -> codec encode + decode (--codec) -> back to 48 kHz (--up-taps, the firmware's
//        upsampler) -> out.wav
//
// The output WAV is what the firmware would send to the PDM: listen on a PC, or flash it with
// make_test_audio.py (it's already at the level that script normalises to, so it won't change).
//
//   gcc -O3 -march=native -std=c11 -Wall -Isrc tools/audio_preview.c src/adpcm.c -lm -o build/audio_preview.exe
//   build/audio_preview.exe IN.wav OUT.wav [--rate 24000] [--codec pcm16|mulaw|adpcm2..adpcm6]
//       [--hp HZ] [--lt F0:Q0:FP:QP] [--pbass HZ:GAIN[:replace]] [--up-taps 32] [--seconds 40]
//
// --codec adpcmN: the firmware's ADPCM (src/adpcm.c): IMA ADPCM generalised to N = 2..6 bits a sample, in
//   256-sample blocks that each record the decoder state (so a clip can be played from any block).
// --clip FILE: also write the encoded clip (at the storage rate, before any --speaker) for tools/audio_bank.c.
// --hp: 4th-order Butterworth high-pass.
// --lt F0:Q0:FP:QP: Linkwitz transform, the inverse of a 2nd-order speaker roll-off at F0 (Q0), replacing it
//   with one at FP (QP). Boosts the bass by up to (F0/FP)^2.
// --pbass HZ:GAIN: psychoacoustic bass. The content below HZ is turned into its 2nd..5th harmonics (Chebyshev
//   polynomials of the envelope-normalised bass), band-limited to HZ..6*HZ and added at GAIN (1 = the same
//   amplitude as the bass). ":replace" also high-passes the original at HZ.
// --speaker: finally filter through a simple speaker model (4th-order high-pass at 650 Hz, flat above: the
//   datasheet's trend, without its jig-specific peaks), so headphones play roughly what the button's speaker
//   would. --speaker-datasheet: through the datasheet curve itself (spk_curve; +10 dB at 7 kHz, so use
//   --gain -10 with it). --gain DB: a fixed output gain (no re-normalising after it).
// --start S, --seconds S: the part of the input used (default from 0, 40 s).
// --keep-level: don't re-normalise after the processing; apply the original's normalisation and --gain
//   instead, like a volume setting (e.g. --gain -30 --lt ... for "quiet, with the bass boosted").
// --downmix plain|energy|phase|left|right|side: read a stereo file and make the mono this way (see downmix()).
// --up-taps: taps per output sample of the storage -> 48 kHz upsampler (a Kaiser-windowed sinc, i.e. a
//   polyphase FIR). 32 is what the firmware would plausibly run.
//
// Prints the data rate, how long a clip fits in the 4 MB audio partition, the codec's SNR and the loudness
// change from the processing (RMS after normalising, against the unprocessed input normalised the same way).
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "adpcm.h"  // src/: the firmware's codec

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#define OUT_SR 48000
#define PART_BYTES (4 * 1024 * 1024 - 16)
#define PEAK 0.97f

typedef struct {
    float *x;
    int n;
} buf_t;

static void die(const char *m)
{
    fprintf(stderr, "audio_preview: %s\n", m);
    exit(1);
}

// ---- WAV I/O ----

static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t rd16(const uint8_t *p) { return p[0] | p[1] << 8; }

// Mixed to mono, or with `right` the first two channels separately (a mono file gives the same in both).
static buf_t wav_read(const char *path, int *rate, buf_t *right)
{
    FILE *f = fopen(path, "rb");
    if (!f) die("can't open input");
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = malloc(len);
    if (fread(d, 1, len, f) != (size_t)len) die("read failed");
    fclose(f);
    if (len < 12 || memcmp(d, "RIFF", 4) || memcmp(d + 8, "WAVE", 4)) die("not a WAV");
    int fmt = 0, ch = 0, bits = 0;
    const uint8_t *data = NULL;
    uint32_t dlen = 0;
    for (long p = 12; p + 8 <= len;) {
        uint32_t sz = rd32(d + p + 4);
        if (!memcmp(d + p, "fmt ", 4)) {
            fmt = rd16(d + p + 8), ch = rd16(d + p + 10), *rate = rd32(d + p + 12), bits = rd16(d + p + 22);
            if (fmt == 0xFFFE) fmt = rd16(d + p + 32);  // extensible: the subformat GUID's first word
        } else if (!memcmp(d + p, "data", 4)) {
            data = d + p + 8;
            dlen = sz;
            if (p + 8 + (long)dlen > len) dlen = len - p - 8;
        }
        p += 8 + sz + (sz & 1);
    }
    if (!data || !ch) die("no fmt/data chunk");
    if (!((fmt == 1 && bits == 16) || (fmt == 3 && bits == 32))) die("need 16-bit PCM or 32-bit float");
    int bps = bits / 8;
    buf_t b = {malloc(sizeof(float) * (dlen / (bps * ch) + 1)), (int)(dlen / (bps * ch))};
    if (right) *right = (buf_t){malloc(sizeof(float) * (b.n + 1)), b.n};
    for (int i = 0; i < b.n; i++) {
        float s = 0, v[2] = {0, 0};
        for (int c = 0; c < ch; c++) {
            const uint8_t *q = data + ((size_t)i * ch + c) * bps;
            float x;
            if (fmt == 1) {
                x = (int16_t)rd16(q) / 32768.0f;
            } else {
                uint32_t u = rd32(q);
                memcpy(&x, &u, 4);
            }
            s += x;
            if (c < 2) v[c] = x;
        }
        if (right) {
            b.x[i] = v[0];
            right->x[i] = ch > 1 ? v[1] : v[0];
        } else {
            b.x[i] = s / ch;
        }
    }
    free(d);
    return b;
}

static void put32(FILE *f, uint32_t v) { fwrite(&v, 4, 1, f); }
static void put16(FILE *f, uint16_t v) { fwrite(&v, 2, 1, f); }

static void wav_write(const char *path, buf_t b, int rate)
{
    FILE *f = fopen(path, "wb");
    if (!f) die("can't write output");
    fwrite("RIFF", 1, 4, f), put32(f, 36 + b.n * 2), fwrite("WAVEfmt ", 1, 8, f);
    put32(f, 16), put16(f, 1), put16(f, 1), put32(f, rate), put32(f, rate * 2), put16(f, 2), put16(f, 16);
    fwrite("data", 1, 4, f), put32(f, b.n * 2);
    for (int i = 0; i < b.n; i++) {
        float v = b.x[i] * 32767.0f;
        int16_t s = (int16_t)lrintf(v > 32767 ? 32767 : v < -32767 ? -32767 : v);
        fwrite(&s, 2, 1, f);
    }
    fclose(f);
}

// ---- Resampling: Kaiser-windowed sinc at fractional positions ----

static double bessel_i0(double x)
{
    double s = 1, t = 1;
    for (int k = 1; k < 40; k++) {
        t *= (x / (2 * k)) * (x / (2 * k));
        s += t;
    }
    return s;
}

// half = half-width in input samples; cutoff as a fraction of the lower rate's Nyquist.
static buf_t resample(buf_t in, int rin, int rout, int half, double cutoff, double beta)
{
    if (rin == rout) {
        buf_t o = {malloc(sizeof(float) * in.n), in.n};
        memcpy(o.x, in.x, sizeof(float) * in.n);
        return o;
    }
    double c = (rout < rin ? (double)rout / rin : 1.0) * cutoff;  // of the input Nyquist
    int g = rin, b = rout;
    while (b) {
        int t = g % b;
        g = b, b = t;
    }
    int phases = rout / g, taps = 2 * half;
    // One kernel per phase (the polyphase bank), each normalised to unity DC gain.
    double *bank = malloc(sizeof(double) * phases * taps), i0b = bessel_i0(beta);
    for (int p = 0; p < phases; p++) {
        double frac = (double)p * g / rout, norm = 0;
        for (int i = 0; i < taps; i++) {
            double dd = frac + half - 1 - i, r = dd / half;  // tap i is input j0 - half + 1 + i
            double s = dd == 0 ? c : sin(M_PI * c * dd) / (M_PI * dd);
            double h = (r <= -1 || r >= 1) ? 0 : s * bessel_i0(beta * sqrt(1 - r * r)) / i0b;
            bank[p * taps + i] = h;
            norm += h;
        }
        for (int i = 0; i < taps; i++) bank[p * taps + i] /= norm;
    }
    int n = (int)((int64_t)in.n * rout / rin);
    buf_t o = {malloc(sizeof(float) * (n + 1)), n};
    for (int k = 0; k < n; k++) {
        int64_t pos = (int64_t)k * rin;
        int j0 = (int)(pos / rout), p = (int)(pos % rout) / g;
        const double *h = bank + p * taps;
        double acc = 0;
        for (int i = 0; i < taps; i++) {
            int j = j0 - half + 1 + i;
            if (j >= 0 && j < in.n) acc += in.x[j] * h[i];
        }
        o.x[k] = (float)acc;
    }
    free(bank);
    return o;
}

// ---- Filters ----

typedef struct {
    double b0, b1, b2, a1, a2, x1, x2, y1, y2;
} bq_t;

static void bq_run(bq_t *f, float *x, int n)
{
    for (int i = 0; i < n; i++) {
        double v = x[i], y = f->b0 * v + f->b1 * f->x1 + f->b2 * f->x2 - f->a1 * f->y1 - f->a2 * f->y2;
        f->x2 = f->x1, f->x1 = v, f->y2 = f->y1, f->y1 = y;
        x[i] = (float)y;
    }
}

static bq_t bq_pass(int hp, double hz, double q, int sr)  // RBJ cookbook
{
    double w = 2 * M_PI * hz / sr, al = sin(w) / (2 * q), cw = cos(w), a0 = 1 + al;
    bq_t f = {0};
    f.b0 = (hp ? (1 + cw) / 2 : (1 - cw) / 2) / a0;
    f.b1 = (hp ? -(1 + cw) : (1 - cw)) / a0;
    f.b2 = f.b0;
    f.a1 = -2 * cw / a0, f.a2 = (1 - al) / a0;
    return f;
}

static void butter4(int hp, float *x, int n, double hz, int sr)
{
    bq_t a = bq_pass(hp, hz, 0.5412, sr), b = bq_pass(hp, hz, 1.3066, sr);
    bq_run(&a, x, n), bq_run(&b, x, n);
}

// Linkwitz transform (bilinear, prewarped at each pole pair's own frequency is overkill at these frequencies).
static bq_t linkwitz(double f0, double q0, double fp, double qp, int sr)
{
    double c = 2.0 * sr, w0 = 2 * M_PI * f0, wp = 2 * M_PI * fp;
    double nb0 = c * c + w0 / q0 * c + w0 * w0, nb1 = 2 * (w0 * w0 - c * c), nb2 = c * c - w0 / q0 * c + w0 * w0;
    double da0 = c * c + wp / qp * c + wp * wp, da1 = 2 * (wp * wp - c * c), da2 = c * c - wp / qp * c + wp * wp;
    bq_t f = {nb0 / da0, nb1 / da0, nb2 / da0, da1 / da0, da2 / da0, 0, 0, 0, 0};
    return f;
}

static void pbass(buf_t b, double hz, double gain, int replace, int sr)
{
    int n = b.n;
    float *lo = malloc(sizeof(float) * n), *h = malloc(sizeof(float) * n);
    memcpy(lo, b.x, sizeof(float) * n);
    butter4(0, lo, n, hz, sr);
    double att = exp(-1 / (0.001 * sr)), rel = exp(-1 / (0.100 * sr)), env = 0;
    for (int i = 0; i < n; i++) {
        double a = fabs(lo[i]);
        env = a > env ? att * env + (1 - att) * a : rel * env + (1 - rel) * a;
        double e = env > 1e-5 ? env : 1e-5, u = lo[i] / e;
        if (u > 1) u = 1;
        if (u < -1) u = -1;
        double u2 = u * u, u3 = u2 * u;
        double t2 = 2 * u2 - 1, t3 = 4 * u3 - 3 * u, t4 = 8 * u2 * u2 - 8 * u2 + 1, t5 = 16 * u3 * u2 - 20 * u3 + 5 * u;
        // Harmonic weights falling off like a bright bass note; they sum to ~1 so GAIN 1 ~ the bass's amplitude.
        h[i] = (float)(env * (0.40 * t2 + 0.30 * t3 + 0.18 * t4 + 0.12 * t5));
    }
    butter4(1, h, n, hz, sr);
    butter4(0, h, n, hz * 6, sr);
    if (replace) butter4(1, b.x, n, hz, sr);
    for (int i = 0; i < n; i++) b.x[i] += (float)(gain * h[i]);
    free(lo), free(h);
}

// The FS-1540's datasheet response (dB SPL, 0.5 W at 0.1 m), read off its graph by eye. Below 250 Hz it's
// extended at 12 dB/octave; above 10 kHz (off the graph; the datasheet only says "Fo~20K, +-10 dB") it's held
// at the 10 kHz value. 90 dB (the 1-4 kHz average) is 0 dB here.
static const float spk_curve[][2] = {
    {20, 16},    {62.5, 36},  {125, 48},   {250, 60},   {300, 64},   {350, 66},   {400, 69},   {450, 73},
    {500, 77},   {550, 80},   {600, 82},   {650, 86},   {700, 89},   {750, 92.5}, {800, 90.5}, {900, 91},
    {1000, 92},  {1100, 93},  {1200, 91},  {1400, 90.5}, {1600, 88}, {1800, 90},  {2000, 90},  {2200, 87},
    {2500, 88.5}, {3000, 90}, {3500, 90},  {4000, 89},  {4500, 91},  {5000, 92},  {5200, 89},  {5500, 94},
    {6000, 98},  {6500, 100}, {7000, 100}, {7500, 101}, {8000, 97},  {8500, 96},  {9000, 97.5}, {10000, 99},
    {24000, 99}};

static double spk_db(double f)
{
    int n = sizeof spk_curve / sizeof spk_curve[0];
    if (f <= spk_curve[0][0]) return spk_curve[0][1] - 90;
    for (int i = 1; i < n; i++)
        if (f <= spk_curve[i][0]) {  // linear in dB against log frequency
            double t = log(f / spk_curve[i - 1][0]) / log(spk_curve[i][0] / spk_curve[i - 1][0]);
            return spk_curve[i - 1][1] + t * (spk_curve[i][1] - spk_curve[i - 1][1]) - 90;
        }
    return spk_curve[n - 1][1] - 90;
}

// Filter through the datasheet curve: a linear-phase FIR (frequency sampling, Blackman window). The real
// speaker is minimum-phase, but it's the magnitude that's audible here.
static void speaker_sim(buf_t b, int sr)
{
    enum { N = 2047 };  // 23 Hz resolution at 48 kHz
    double *h = calloc(N, sizeof(double));
    int half = N / 2;
    for (int n = 0; n < N; n++) {
        double acc = 0;
        for (int k = 0; k <= half; k++) {
            double f = (double)k * sr / N, g = pow(10, spk_db(f > 1 ? f : 1) / 20);
            acc += (k ? 2 : 1) * g * cos(2 * M_PI * k * (n - half) / N);
        }
        double w = 0.42 - 0.5 * cos(2 * M_PI * n / (N - 1)) + 0.08 * cos(4 * M_PI * n / (N - 1));
        h[n] = acc / N * w;
    }
    float *y = calloc(b.n, sizeof(float));
    for (int i = 0; i < b.n; i++) {
        double acc = 0;
        int lo = i - half < 0 ? 0 : i - half, hi = i + half >= b.n ? b.n - 1 : i + half;
        for (int j = lo; j <= hi; j++) acc += b.x[j] * h[j - i + half];
        y[i] = (float)acc;
    }
    memcpy(b.x, y, sizeof(float) * b.n);
    free(y), free(h);
}

// Simple speaker model (general trends only, since the case's tubes and grille change the details): a 4th-order
// Butterworth high-pass at 650 Hz, flat above. Against the datasheet: -2 dB at 700 Hz, -17 at 400, -33 at 250.
static void speaker_simple(buf_t b, int sr) { butter4(1, b.x, b.n, 650, sr); }

// ---- Stereo to mono ----

typedef struct {
    double re, im;
} cpx_t;

static void fft(cpx_t *a, int n, int inv)  // in place, radix 2
{
    for (int i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            cpx_t t = a[i];
            a[i] = a[j], a[j] = t;
        }
    }
    for (int len = 2; len <= n; len <<= 1) {
        double ang = 2 * M_PI / len * (inv ? 1 : -1);
        cpx_t wl = {cos(ang), sin(ang)};
        for (int i = 0; i < n; i += len) {
            cpx_t w = {1, 0};
            for (int k = 0; k < len / 2; k++) {
                cpx_t u = a[i + k], v = a[i + k + len / 2];
                cpx_t t = {v.re * w.re - v.im * w.im, v.re * w.im + v.im * w.re};
                a[i + k] = (cpx_t){u.re + t.re, u.im + t.im};
                a[i + k + len / 2] = (cpx_t){u.re - t.re, u.im - t.im};
                w = (cpx_t){w.re * wl.re - w.im * wl.im, w.re * wl.im + w.im * wl.re};
            }
        }
    }
}

// plain: (L+R)/2. left, right: one channel. side: (L-R)/2, i.e. what the plain downmix cancels.
// energy: (L+R)/2 per STFT bin, rescaled to the bin's average channel power (|L|^2+|R|^2)/2 (smoothed over
//   ~50 ms, gain capped at +12 dB), so content that cancels in the sum comes back at its level.
// phase: per bin, magnitude (|L|+|R|)/2 with the sum's phase (the louder channel's where the sum cancels):
//   both channels lined up in phase before adding, so nothing cancels.
static buf_t downmix(buf_t l, buf_t r, const char *mode, int sr)
{
    int n = l.n;
    buf_t o = {calloc(n + 1, sizeof(float)), n};
    if (!strcmp(mode, "plain") || !strcmp(mode, "left") || !strcmp(mode, "right") || !strcmp(mode, "side")) {
        for (int i = 0; i < n; i++)
            o.x[i] = !strcmp(mode, "left")    ? l.x[i]
                     : !strcmp(mode, "right") ? r.x[i]
                     : !strcmp(mode, "side")  ? (l.x[i] - r.x[i]) / 2
                                              : (l.x[i] + r.x[i]) / 2;
        return o;
    }
    int energy = !strcmp(mode, "energy");
    if (!energy && strcmp(mode, "phase")) die("--downmix plain|energy|phase|left|right|side");
    enum { N = 2048, HOP = N / 4 };
    double win[N];
    for (int i = 0; i < N; i++) win[i] = sqrt(0.5 - 0.5 * cos(2 * M_PI * i / N));  // sqrt-Hann, both ends
    cpx_t *L = malloc(sizeof(cpx_t) * N), *R = malloc(sizeof(cpx_t) * N), *M = malloc(sizeof(cpx_t) * N);
    double *et = calloc(N, sizeof(double)), *em = calloc(N, sizeof(double));
    double a = exp(-(double)HOP / sr / 0.05);  // per-frame smoothing, 50 ms
    for (int s = -N; s < n; s += HOP) {
        for (int i = 0; i < N; i++) {
            int j = s + i;
            double lv = j >= 0 && j < n ? l.x[j] : 0, rv = j >= 0 && j < n ? r.x[j] : 0;
            L[i] = (cpx_t){lv * win[i], 0}, R[i] = (cpx_t){rv * win[i], 0};
        }
        fft(L, N, 0), fft(R, N, 0);
        for (int k = 0; k < N; k++) {
            double ml = hypot(L[k].re, L[k].im), mr = hypot(R[k].re, R[k].im);
            cpx_t m = {(L[k].re + R[k].re) / 2, (L[k].im + R[k].im) / 2};
            double mm = hypot(m.re, m.im);
            if (energy) {
                et[k] = a * et[k] + (1 - a) * (ml * ml + mr * mr) / 2;
                em[k] = a * em[k] + (1 - a) * mm * mm;
                double g = sqrt(et[k] / (em[k] + 1e-12));
                if (g > 4) g = 4;
                M[k] = (cpx_t){m.re * g, m.im * g};
            } else {
                double mag = (ml + mr) / 2;
                cpx_t ph = mm > 0.1 * mag ? m : ml >= mr ? L[k] : R[k];
                double pm = hypot(ph.re, ph.im);
                M[k] = pm > 0 ? (cpx_t){ph.re / pm * mag, ph.im / pm * mag} : (cpx_t){0, 0};
            }
        }
        fft(M, N, 1);
        for (int i = 0; i < N; i++) {
            int j = s + i;
            if (j >= 0 && j < n) o.x[j] += (float)(M[i].re / N * win[i] / 2);  // sqrt-Hann^2 at 75 % sums to 2
        }
    }
    free(L), free(R), free(M), free(et), free(em);
    return o;
}

// ---- Codecs ----

// ADPCM with the firmware's own codec (src/adpcm.c): encode in blocks, then decode those blocks, so s ends up
// exactly what the button decodes. Returns the encoded blocks (for --clip) and their size.
static uint8_t *adpcm(int16_t *s, int n, int bits, size_t *bytes)
{
    int nb = (n + ADPCM_BLOCK - 1) / ADPCM_BLOCK, bb = ADPCM_BLOCK_BYTES(bits);
    uint8_t *enc = malloc((size_t)nb * bb);
    adpcm_state_t st = {0, 0};
    int16_t blk[ADPCM_BLOCK];
    for (int b = 0; b < nb; b++) {
        int k = n - b * ADPCM_BLOCK < ADPCM_BLOCK ? n - b * ADPCM_BLOCK : ADPCM_BLOCK;
        memset(blk, 0, sizeof blk);
        memcpy(blk, s + b * ADPCM_BLOCK, 2 * k);
        adpcm_encode_block(&st, blk, bits, enc + (size_t)b * bb);
        adpcm_decode_block(enc + (size_t)b * bb, bits, blk);
        memcpy(s + b * ADPCM_BLOCK, blk, 2 * k);
    }
    *bytes = (size_t)nb * bb;
    return enc;
}

// A clip for the bank (tools/audio_bank.c packs them; src/audio.c plays them):
//   "CLP1" | u32 rate | u32 samples | u8 bits (16 PCM, 2..6 ADPCM) | u8 0 | u16 0 | the data.
// It plays at its own rate (the firmware switches the PDM to it), so there's no upsampling in it.
static void clip_write(const char *path, int rate, int bits, const int16_t *pcm, int n, const uint8_t *enc,
                       size_t bytes)
{
    FILE *f = fopen(path, "wb");
    if (!f) die("can't write the clip");
    uint32_t h[4] = {0, (uint32_t)rate, (uint32_t)n, (uint32_t)bits};
    memcpy(h, "CLP1", 4);
    fwrite(h, 4, 4, f);
    if (bits == 16) fwrite(pcm, 2, n, f);
    else fwrite(enc, 1, bytes, f);
    fclose(f);
}

static int16_t mulaw_rt(int16_t v)  // G.711 mu-law encode then decode
{
    int sign = v < 0, x = sign ? -(int)v : v;
    if (x > 32635) x = 32635;
    x += 0x84;
    int exp = 7;
    for (int mask = 0x4000; !(x & mask) && exp > 0; mask >>= 1) exp--;
    int mant = (x >> (exp + 3)) & 0x0F;
    int y = ((mant << 3) + 0x84) << exp;
    y -= 0x84;
    return (int16_t)(sign ? -y : y);
}

// ---- main ----

static double rms(buf_t b)
{
    double s = 0;
    for (int i = 0; i < b.n; i++) s += (double)b.x[i] * b.x[i];
    return sqrt(s / (b.n ? b.n : 1));
}

static void normalise(buf_t b)
{
    float pk = 0;
    for (int i = 0; i < b.n; i++) pk = fabsf(b.x[i]) > pk ? fabsf(b.x[i]) : pk;
    if (pk > 0)
        for (int i = 0; i < b.n; i++) b.x[i] *= PEAK / pk;
}

int main(int argc, char **argv)
{
    if (argc < 3) die("usage: audio_preview IN.wav OUT.wav [options] (see the source header)");
    int rate = 48000, bits = 16, mulaw = 0, up_taps = 32, replace = 0, speaker = 0, keep_level = 0;
    double hp = 0, pb_hz = 0, pb_gain = 0, seconds = 40, start = 0, lt[4] = {0}, gain_db = 0;
    const char *dmx = NULL, *clip = NULL;
    for (int i = 3; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : "";
        if (!strcmp(a, "--rate")) rate = atoi(v), i++;
        else if (!strcmp(a, "--codec")) {
            if (!strcmp(v, "pcm16")) bits = 16;
            else if (!strcmp(v, "mulaw")) mulaw = 1, bits = 8;
            else if (!strncmp(v, "adpcm", 5)) bits = atoi(v + 5);
            else die("unknown codec");
            if (bits < 2 || (bits > 6 && bits != 8 && bits != 16)) die("adpcm bits 2..6");
            i++;
        } else if (!strcmp(a, "--hp")) hp = atof(v), i++;
        else if (!strcmp(a, "--lt")) {
            if (sscanf(v, "%lf:%lf:%lf:%lf", &lt[0], &lt[1], &lt[2], &lt[3]) != 4) die("--lt F0:Q0:FP:QP");
            i++;
        } else if (!strcmp(a, "--pbass")) {
            char mode[16] = "";
            if (sscanf(v, "%lf:%lf:%15s", &pb_hz, &pb_gain, mode) < 2) die("--pbass HZ:GAIN[:replace]");
            replace = !strcmp(mode, "replace");
            i++;
        } else if (!strcmp(a, "--up-taps")) up_taps = atoi(v), i++;
        else if (!strcmp(a, "--seconds")) seconds = atof(v), i++;
        else if (!strcmp(a, "--start")) start = atof(v), i++;
        else if (!strcmp(a, "--speaker")) speaker = 1;
        else if (!strcmp(a, "--speaker-datasheet")) speaker = 2;
        else if (!strcmp(a, "--downmix")) dmx = v, i++;
        else if (!strcmp(a, "--gain")) gain_db = atof(v), i++;
        else if (!strcmp(a, "--keep-level")) keep_level = 1;
        else if (!strcmp(a, "--clip")) clip = v, i++;
        else die("unknown option");
    }

    int in_sr = 0;
    buf_t in, inr = {0};
    in = wav_read(argv[1], &in_sr, dmx ? &inr : NULL);
    int skip = (int)(start * in_sr);  // --start: drop the first seconds (both channels)
    if (skip > 0) {
        if (skip >= in.n) die("--start is past the end");
        memmove(in.x, in.x + skip, sizeof(float) * (in.n - skip));
        if (dmx) memmove(inr.x, inr.x + skip, sizeof(float) * (in.n - skip));
        in.n = inr.n = in.n - skip;
    }
    if (seconds > 0 && in.n > seconds * in_sr) in.n = inr.n = (int)(seconds * in_sr);
    if (dmx) in = downmix(in, inr, dmx, in_sr);
    // To 48 kHz, high quality (PC side).
    buf_t x = resample(in, in_sr, OUT_SR, 64, 0.95, 9.0);
    buf_t ref = {malloc(sizeof(float) * x.n), x.n};
    memcpy(ref.x, x.x, sizeof(float) * x.n);
    normalise(ref);

    float pk_in = 0;
    for (int i = 0; i < x.n; i++) pk_in = fabsf(x.x[i]) > pk_in ? fabsf(x.x[i]) : pk_in;
    if (lt[0] > 0) {
        bq_t f = linkwitz(lt[0], lt[1], lt[2], lt[3], OUT_SR);
        bq_run(&f, x.x, x.n);
    }
    if (pb_hz > 0) pbass(x, pb_hz, pb_gain, replace, OUT_SR);
    if (hp > 0) butter4(1, x.x, x.n, hp, OUT_SR);
    float peak_db = 0;
    if (keep_level) {
        // The original's normalisation and --gain applied before the codec, like a volume setting: the
        // processing changes the level, and the peak may pass full scale (reported; clipped in the WAV).
        float g = (pk_in > 0 ? PEAK / pk_in : 1) * (float)pow(10, gain_db / 20), pk = 0;
        for (int i = 0; i < x.n; i++) {
            x.x[i] *= g;
            pk = fabsf(x.x[i]) > pk ? fabsf(x.x[i]) : pk;
        }
        peak_db = 20 * log10f(pk > 0 ? pk : 1e-9f);
        gain_db = 0;
    } else {
        normalise(x);
    }

    // Down to the storage rate (PC side, high quality), quantise to int16, codec.
    buf_t st = resample(x, OUT_SR, rate, 64, 0.90, 9.0);
    int16_t *s = malloc(2 * st.n);
    for (int i = 0; i < st.n; i++) {
        float v = st.x[i] * 32767.0f;
        s[i] = (int16_t)lrintf(v > 32767 ? 32767 : v < -32767 ? -32767 : v);
    }
    double sig = 0, err = 0;
    int16_t *orig = malloc(2 * st.n);
    memcpy(orig, s, 2 * st.n);
    uint8_t *enc = NULL;
    size_t enc_bytes = 0;
    if (mulaw)
        for (int i = 0; i < st.n; i++) s[i] = mulaw_rt(s[i]);
    else if (bits < 16)
        enc = adpcm(s, st.n, bits, &enc_bytes);
    if (clip) {
        if (mulaw) die("--clip: the firmware doesn't play mu-law");
        clip_write(clip, rate, bits, s, st.n, enc, enc_bytes);
    }
    for (int i = 0; i < st.n; i++) {
        sig += (double)orig[i] * orig[i];
        err += (double)(s[i] - orig[i]) * (s[i] - orig[i]);
        st.x[i] = s[i] / 32767.0f;
    }

    // Back to 48 kHz with the firmware's upsampler: up_taps input taps per output sample.
    buf_t out = resample(st, rate, OUT_SR, up_taps / 2, 0.90, 7.0);
    if (speaker == 1) speaker_simple(out, OUT_SR);
    if (speaker == 2) speaker_sim(out, OUT_SR);
    if (gain_db != 0) {
        float g = (float)pow(10, gain_db / 20);
        for (int i = 0; i < out.n; i++) out.x[i] *= g;
    }
    wav_write(argv[2], out, OUT_SR);

    // Level as heard: through the datasheet curve with --speaker, otherwise through a crude model (2nd-order
    // high-pass at the 850 Hz resonance, Q 1). Unlike the plain RMS, which boosted sub-bass inflates.
    double lv = 20 * log10(rms(x) / rms(ref));
    if (speaker == 2) {
        speaker_sim(x, OUT_SR), speaker_sim(ref, OUT_SR);
    } else if (speaker == 1) {
        speaker_simple(x, OUT_SR), speaker_simple(ref, OUT_SR);
    } else {
        bq_t sa = bq_pass(1, 850, 1.0, OUT_SR), sb = bq_pass(1, 850, 1.0, OUT_SR);
        bq_run(&sa, x.x, x.n), bq_run(&sb, ref.x, ref.n);
    }
    double lspk = 20 * log10(rms(x) / rms(ref));

    const char *name = strrchr(argv[2], '\\') ? strrchr(argv[2], '\\') + 1 : argv[2];
    double bps = rate * bits / 8.0;
    printf("%-34s %5.1f kB/s  4 MB: %4.0f s  SNR %s%4.1f dB  level %+5.1f dB, via speaker %+5.1f dB\n", name,
           bps / 1000, PART_BYTES / bps, err > 0 ? "" : ">", err > 0 ? 10 * log10(sig / err) : 99.0, lv, lspk);
    if (keep_level) printf("%-34s peak before the codec %+.1f dBFS%s\n", "", peak_db, peak_db > 0 ? " (CLIPS)" : "");
    return 0;
}

#!/usr/bin/env python3
"""Objective checks for voice-changer output (development tool).

usage: analyze.py input.wav output.wav --st SEMITONES --fr FORMANT_RATIO [--floor 50]

Reports pitch accuracy (output/input F0 ratio vs. target), leakage of the original
pitch, formant scaling (Burg LPC via Praat), harmonics-to-noise ratio, jitter/shimmer
and transient "click" counts.  Output is expected to be latency-compensated.
"""
import argparse
import numpy as np
import parselmouth
from parselmouth.praat import call
import soundfile as sf


def load(p):
    x, sr = sf.read(p)
    if x.ndim > 1:
        x = x.mean(1)
    return x.astype(np.float64), sr


def f0_track(x, sr, floor, ceil, step=0.01):
    s = parselmouth.Sound(x, sr)
    p = s.to_pitch_ac(time_step=step, pitch_floor=floor, pitch_ceiling=ceil)
    return p.selected_array['frequency'], s, p


def formants(snd, max_formant, step=0.01):
    fm = snd.to_formant_burg(time_step=step, max_number_of_formants=5, maximum_formant=max_formant)
    n = call(fm, "Get number of frames")
    out = np.zeros((n, 3))
    for i in range(n):
        t = call(fm, "Get time from frame number", i + 1)
        for k in range(3):
            v = call(fm, "Get value at time", k + 1, t, "Hertz", "Linear")
            out[i, k] = v if v == v else 0.0
    return out


def hnr(snd, floor):
    h = snd.to_harmonicity_cc(time_step=0.01, minimum_pitch=floor)
    v = h.values[0]
    v = v[v > -100]
    return float(np.mean(v)) if len(v) else float('nan')


def jitter_shimmer(snd, floor, ceil):
    pp = call(snd, "To PointProcess (periodic, cc)", floor, ceil)
    j = call(pp, "Get jitter (local)", 0, 0, 0.0001, 0.02, 1.3)
    sh = call([snd, pp], "Get shimmer (local)", 0, 0, 0.0001, 0.02, 1.3, 1.6)
    return j * 100, sh * 100


def clicks(x, sr):
    # 2 ms frames of high-passed energy; count frames > 15 dB above local median
    from scipy.signal import butter, sosfilt
    sos = butter(4, 6000, 'hp', fs=sr, output='sos')
    h = sosfilt(sos, x)
    fl = int(0.002 * sr)
    n = len(h) // fl
    e = 10 * np.log10(np.mean(h[: n * fl].reshape(n, fl) ** 2, axis=1) + 1e-14)
    lvl = 10 * np.log10(np.mean(x[: n * fl].reshape(n, fl) ** 2, axis=1) + 1e-14)
    cnt = 0
    for i in range(10, n - 10):
        nb = np.median(np.r_[e[i - 10:i - 1], e[i + 2:i + 11]])
        if e[i] > nb + 15 and lvl[i] > -50:
            cnt += 1
    return cnt


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('inp')
    ap.add_argument('out')
    ap.add_argument('--st', type=float, default=0.0)
    ap.add_argument('--fr', type=float, default=1.0)
    ap.add_argument('--floor', type=float, default=50.0)
    ap.add_argument('--ceil', type=float, default=900.0)
    ap.add_argument('--maxf', type=float, default=5000.0, help='Praat max formant for the input')
    ap.add_argument('--quiet', action='store_true')
    a = ap.parse_args()

    x, sr = load(a.inp)
    y, sr2 = load(a.out)
    n = min(len(x), len(y))
    x, y = x[:n], y[:n]
    fx, sx, _ = f0_track(x, sr, a.floor, a.ceil)
    fy, sy, _ = f0_track(y, sr2, a.floor, a.ceil * 2)
    m = min(len(fx), len(fy))
    fx, fy = fx[:m], fy[:m]
    both = (fx > 0) & (fy > 0)
    target = 2 ** (a.st / 12.0)
    ratio = fy[both] / fx[both]
    on = np.mean(np.abs(np.log2(ratio / target)) < np.log2(1.03)) if both.any() else 0
    leak = np.mean(np.abs(np.log2(ratio)) < np.log2(1.03)) if (both.any() and abs(a.st) > 1) else 0
    vin = np.mean(fx > 0)
    vout_given_in = np.mean(fy[fx > 0] > 0) if (fx > 0).any() else 0

    Fx = formants(sx, a.maxf)
    Fy = formants(sy, a.maxf * a.fr)
    k = min(len(Fx), len(Fy), m)
    vv = both[:k]
    fr_meas = []
    for i in range(3):
        a_ = Fx[:k, i][vv]
        b_ = Fy[:k, i][vv]
        ok = (a_ > 0) & (b_ > 0)
        fr_meas.append(float(np.median(b_[ok] / a_[ok])) if ok.any() else float('nan'))

    hx, hy = hnr(sx, a.floor), hnr(sy, a.floor)
    jx, shx = jitter_shimmer(sx, a.floor, a.ceil)
    jy, shy = jitter_shimmer(sy, a.floor, a.ceil * 2)
    cx, cy = clicks(x, sr), clicks(y, sr2)
    rx = 20 * np.log10(np.sqrt(np.mean(x ** 2)) + 1e-12)
    ry = 20 * np.log10(np.sqrt(np.mean(y ** 2)) + 1e-12)
    res = dict(ratio_med=float(np.median(ratio)) if both.any() else 0, target=target, on_target=float(on), leak=float(leak),
               voiced_in=float(vin), voiced_kept=float(vout_given_in), formant_ratio=fr_meas,
               hnr_in=hx, hnr_out=hy, jitter_in=jx, jitter_out=jy, shimmer_in=shx, shimmer_out=shy,
               clicks_in=cx, clicks_out=cy, rms_in=rx, rms_out=ry)
    print(' '.join(f"{k}={(round(v, 3) if isinstance(v, float) else ([round(z, 3) for z in v] if isinstance(v, list) else v))}" for k, v in res.items()))


if __name__ == '__main__':
    main()

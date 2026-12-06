# Sound for the PPsuperIA2 intro (8 s, 48 kHz stereo, s16le), synced to intro2.py.
import sys
import numpy as np
from scipy import signal

SR = 48000
DUR = 8.0
N = int(SR * DUR)
t = np.arange(N) / SR
rng = np.random.default_rng(3)
L = np.zeros(N)
R = np.zeros(N)

def env_ad(t0, attack, decay, shape=1.0):
    e = np.zeros(N)
    a = (t >= t0) & (t < t0 + attack)
    e[a] = ((t[a] - t0) / attack) ** shape
    d = t >= t0 + attack
    e[d] = np.exp(-(t[d] - t0 - attack) / decay)
    return e

def band(x, lo, hi, order=2):
    sos = signal.butter(order, [lo, hi], btype='band', fs=SR, output='sos')
    return signal.sosfilt(sos, x)

def lowpass(x, f, order=2):
    return signal.sosfilt(signal.butter(order, f, btype='low', fs=SR, output='sos'), x)

def highpass(x, f, order=2):
    return signal.sosfilt(signal.butter(order, f, btype='high', fs=SR, output='sos'), x)

def put(x, gain=1.0, pan=0.0):
    global L, R
    L += x * gain * (1 - max(0, pan))
    R += x * gain * (1 + min(0, pan))

def seg(a, b):
    return np.clip((t - a) / (b - a), 0, 1)

noise = rng.standard_normal(N)

# ambient pad (D minor), slow swell, brighter after the reveal
pad = np.zeros(N)
for f, g in ((73.42, 1.0), (110.0, 0.7), (146.83, 0.55), (174.61, 0.4), (220.0, 0.25)):
    for det in (-0.6, 0.6):
        pad += g * np.sin(2 * np.pi * (f + det) * t + rng.uniform(0, 6.28))
pad = lowpass(pad, 900)
pad_env = np.clip(t / 1.4, 0, 1) * (0.55 + 0.45 * seg(4.7, 5.4)) * (1 - seg(7.3, 8.0))
put(pad * pad_env, 0.045)

def click(t0, gain, bright=4000):
    burst = noise * env_ad(t0, 0.0008, 0.012)
    put(band(burst, 1500, min(bright, 20000)), gain)
    thump = np.sin(2 * np.pi * 120 * t) * env_ad(t0, 0.001, 0.05)
    put(thump, gain * 0.5)

def whirr(t0, t1, f0, f1, gain):
    k = seg(t0, t1)
    e = np.sin(np.pi * k) ** 1.5 * ((t >= t0) & (t < t1))
    x = band(noise, 300, 2400) * e
    freq = f0 + (f1 - f0) * k
    ph = 2 * np.pi * np.cumsum(freq) / SR
    tone = (np.sin(ph) + 0.4 * np.sin(2 * ph)) * e
    put(x * 0.6 + tone * 0.25, gain)

# lid opens: latch click + spring
click(0.70, 0.55)
whirr(0.72, 1.45, 180, 320, 0.10)
# disc falling: airy whoosh
wk = seg(1.25, 2.5)
whoosh = band(noise, 600, 5000) * np.sin(np.pi * wk) ** 2 * ((t >= 1.25) & (t < 2.5))
put(whoosh, 0.07, pan=-0.2)
# disc seats
click(2.50, 0.6, 9000)
ping = np.sin(2 * np.pi * 2200 * t) * env_ad(2.50, 0.001, 0.08)
put(ping, 0.05)
# lid closes
whirr(2.6, 3.3, 300, 160, 0.09)
click(3.30, 0.8)
put(np.sin(2 * np.pi * 58 * t) * env_ad(3.30, 0.004, 0.22), 0.45)
# boot: power chime + spin-up
for f, d in ((659.25, 0.0), (987.77, 0.11)):
    bell = (np.sin(2 * np.pi * f * t) + 0.35 * np.sin(2 * np.pi * f * 2.01 * t)) * env_ad(3.38 + d, 0.004, 0.55)
    put(bell, 0.12, pan=0.15 if d else -0.15)
k = seg(3.35, 4.35)
spin_f = 140 + 900 * k ** 1.6
spin = np.sin(2 * np.pi * np.cumsum(spin_f) / SR) * np.sin(np.pi * k) * ((t >= 3.35) & (t < 4.35))
put(spin + 0.5 * band(noise, 800, 3000) * np.sin(np.pi * k) * ((t >= 3.35) & (t < 4.35)), 0.06)
# lid reopens
click(4.25, 0.5)
whirr(4.27, 4.95, 200, 380, 0.08)
# riser into the reveal
rk = seg(4.3, 4.95)
riser = highpass(noise, 1200) * rk ** 2.5 * ((t >= 4.3) & (t < 4.97))
put(riser, 0.16)
# impact: sub boom + bright chord + sparkle
put(np.sin(2 * np.pi * 44 * t + 3 * env_ad(4.95, 0.002, 0.2)) * env_ad(4.95, 0.003, 0.9), 0.55)
put(lowpass(noise, 300) * env_ad(4.95, 0.002, 0.25), 0.35)
chord = np.zeros(N)
for f in (293.66, 369.99, 440.0, 587.33, 739.99):
    for det in (-1.2, 0.0, 1.2):
        ph = 2 * np.pi * (f + det) * t
        chord += np.sin(ph) + 0.3 * np.sin(2 * ph) + 0.12 * np.sin(3 * ph)
chord = lowpass(chord, 5000) * env_ad(4.97, 0.03, 1.6) * (1 - seg(7.3, 8.0))
put(chord, 0.022)
for i in range(26):
    t0 = rng.uniform(5.0, 7.0)
    f = rng.choice([1174.66, 1479.98, 1760.0, 2349.32, 2959.96])
    put(np.sin(2 * np.pi * f * t) * env_ad(t0, 0.002, 0.25), 0.03, pan=rng.uniform(-0.7, 0.7))

# master: gentle fades, normalise to -1 dBFS
fade = np.clip(t / 0.05, 0, 1) * (1 - seg(7.6, 8.0))
L *= fade
R *= fade
peak = max(np.abs(L).max(), np.abs(R).max())
g = 10 ** (-1 / 20) / peak
pcm = np.empty(N * 2, np.int16)
pcm[0::2] = np.clip(L * g * 32767, -32768, 32767).astype(np.int16)
pcm[1::2] = np.clip(R * g * 32767, -32768, 32767).astype(np.int16)
out = sys.argv[1] if len(sys.argv) > 1 else 'audio_s16le_48k_stereo.pcm'
pcm.tofile(out)
print('samples', N, 'bytes', pcm.nbytes, 'gain', round(g, 3))

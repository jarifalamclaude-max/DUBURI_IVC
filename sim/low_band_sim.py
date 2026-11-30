"""low_band_sim.py - WATER (3-8.75 kHz) vs LOW (1.5-4.4 kHz) in the 25x25x8 m pool with the user's chain:
VB-SP06 CCTV pickup (unknown underwater HF roll-off, built-in AGC) -> [22 nF HPF] -> LM386 (x200 / x20, clips)
-> 1 uF / 22k / 15k / 10k network -> ESP32 ADC. Uses the real C core (sim/libamcore.so).

The mic's underwater response is unknown, so its high-frequency roll-off fc is
swept (1.5 / 2.5 / 4 kHz) and the mic's own electronic noise is set equal to a
quiet pool (90 dB re 1 uPa equivalent). Results: sim/results/low_band_stress.txt
    make -C tests && python3 sim/low_band_sim.py        (~10 min on 4 cores)
"""
import ctypes, json, multiprocessing as mp, os, sys
import numpy as np, scipy.signal as sg
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import pool_sim as ps, arena_sim as A

FA = ps.FA
L = ctypes.CDLL(os.path.join(os.path.dirname(os.path.abspath(__file__)), "libamcore.so"))
L.am_mode_tone_hz.restype = ctypes.c_float; L.am_mode_tone_hz.argtypes = [ctypes.c_int, ctypes.c_int]
L.am_rx_sizeof.restype = ctypes.c_int
L.am_rx_init.argtypes = [ctypes.c_void_p, ctypes.c_float]
L.am_rx_set_mode.argtypes = [ctypes.c_void_p, ctypes.c_int]
L.am_tx_build.argtypes = [ctypes.POINTER(ps.Packet), ctypes.POINTER(ctypes.c_uint8)]
L.am_rx_process.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint16), ctypes.c_int]
L.am_rx_pop.argtypes = [ctypes.c_void_p, ctypes.POINTER(ps.Result)]; L.am_rx_pop.restype = ctypes.c_int
MODES = {"WATER": (0, 0.020), "LOW": (2, 0.040)}
FS_ADC = 50600.0

def lp2(x, fc):
    sos = sg.butter(2, fc, "low", fs=FA, output="sos"); return sg.sosfilt(sos, x)
def hp1(x, fc):
    b, a = sg.bilinear([1/(2*np.pi*fc), 0], [1/(2*np.pi*fc), 1], FA); return sg.lfilter(b, a, x)
def lp1(x, fc):
    b, a = sg.bilinear([1.0], [1/(2*np.pi*fc), 1.0], FA); return sg.lfilter(b, a, x)

def one(args):
    seed, mode, d, sl, nl, thr, fc_mic, hpf, gain, reps = args[:10]
    self_db = args[10] if len(args) > 10 else None
    mnum, slot = MODES[mode]
    rng = np.random.default_rng(seed)
    pos = A.positions(rng, d)
    if pos is None: return None
    a, b = pos
    pkt = ps.Packet(2, 1, int(rng.integers(0, 16)), 0x2, int(rng.integers(32, 127)), int(rng.integers(32, 127)))
    tones = (ctypes.c_uint8 * 64)(); L.am_tx_build(ctypes.byref(pkt), tones)
    hz = [L.am_mode_tone_hz(mnum, i) for i in range(24)]
    # square wave like the ESP32 LEDC, each copy then 0.4 s gap
    lead, gap, tail = 1.0, 0.4, 0.8
    n_slot = int(slot * FA); seq = []
    for r in range(reps):
        f = np.concatenate([np.full(n_slot, hz[t]) for t in tones])
        seq.append(f); seq.append(np.zeros(int(gap * FA)))
    f_inst = np.concatenate([np.zeros(int(lead * FA))] + seq + [np.zeros(int(tail * FA))])
    ph = np.cumsum(2 * np.pi * f_inst / FA); sq = np.where(f_inst > 0, np.sign(np.sin(ph)), 0.0)
    s = ps.tx_chain(sq, rng)
    i0 = int(lead * FA); i1 = i0 + 64 * n_slot
    s *= 10 ** (sl / 20) / np.sqrt(ps.band_power(s[i0:i1], 1400, 9000))
    p = sg.fftconvolve(s, ps.pool_ir(a, b, A.DIMS, A.R_WALL, A.R_WALL, A.R_SURF))[:len(s)]
    n = ps.pool_noise(len(p), rng, thrusters=thr, whine_hz=None, clicks=True, pinger_hz=None)
    n *= 10 ** (nl / 20) / np.sqrt(ps.band_power(n))
    v = (p + n) * 10 ** (-200 / 20)                       # pressure -> volts (unknown sens.)
    v = lp2(v, fc_mic) if fc_mic else v                   # CCTV mic underwater: HF roll-off
    if self_db is not None:                               # mic's own electronic noise (white, after the roll-off)
        w = rng.standard_normal(len(v)); w *= 10 ** (self_db / 20) * 1e-10 / np.sqrt(ps.band_power(w))
        v = v + w
    v = hp1(v, 80)                                        # mic's own coupling
    # built-in AGC: holds total output at ~0.3 V rms (hum included), max 60 dB gain
    rms = np.sqrt(np.mean(v[i0:i1] ** 2)); v *= min(1000.0, 0.3 / max(rms, 1e-12))
    v = np.clip(v, -3.0, 3.0)                             # 6 Vpp line out
    if hpf: v = hp1(v, 720)                               # 22 nF into the 10k pot
    # volume pot: the user turns it up until it just stops clipping on the packet
    pk = np.percentile(np.abs(v[i0:i1]), 99.9) * gain
    pot = min(1.0, 1.7 / max(pk, 1e-9))
    v = np.clip(v * pot * gain, -1.9, 1.9)                # LM386 on 5 V
    v = lp1(hp1(v, 20), 10300) / 4.67                     # network + anti-alias
    x = ps.adc(v / 0.00075, FS_ADC, rng, offset=1.32 / 0.00075)
    buf = (ctypes.c_uint8 * L.am_rx_sizeof())(); L.am_rx_init(buf, ctypes.c_float(FS_ADC * 1.0002))
    if mnum: L.am_rx_set_mode(buf, mnum)
    arr = (ctypes.c_uint16 * len(x))(*x.tolist())
    L.am_rx_process(buf, arr, len(x))
    r = ps.Result(); ok = 0; comb = 0
    while L.am_rx_pop(buf, ctypes.byref(r)):
        if r.pkt.tup() == pkt.tup(): ok = 1; comb |= r.combined > 0
    return dict(ok=ok, comb=int(comb))

def run(pool, label, **kw):
    N = int(os.environ.get("N", "16"))
    out = {}
    for mode in ("WATER", "LOW"):
        row = []
        for d in kw["dists"]:
            args = [(70000 + 31 * d + i, mode, d, kw["sl"], kw["nl"], kw["thr"], kw["fc"], kw["hpf"], kw["gain"], kw["reps"]) for i in range(N)]
            r = [x for x in pool.map(one, args) if x]
            row.append((d, sum(x["ok"] for x in r), len(r), sum(x["comb"] for x in r)))
        out[mode] = row
        print(f"{label:58s} {mode:5s} " + "  ".join(f"{d}m {ok}/{n}" + (f"(c{c})" if c else "") for d, ok, n, c in row), flush=True)
    return out

if __name__ == "__main__":
    N = int(os.environ.get("N", "16"))
    res = []
    with mp.Pool() as pool:
        for fc in (1500, 2500, 4000):
            for sl in (132.6, 122.6, 112.6, 107.6):
                for reps in (1, 2):
                    line = []
                    for mode in ("WATER", "LOW"):
                        args = [(80000 + i, mode, 20, sl, 90.0, False, fc, True, 200, reps, 90.0) for i in range(N)]
                        r = [x for x in pool.map(one, args) if x]
                        ok, c = sum(x["ok"] for x in r), sum(x["comb"] for x in r)
                        line.append(f"{mode} {ok:2d}/{len(r)}" + (f" (combined {c})" if c else ""))
                        res.append(dict(fc=fc, sl=sl, reps=reps, mode=mode, ok=ok, n=len(r), comb=c))
                    print(f"mic roll-off {fc} Hz, self-noise 90 dB, 20 m, SL {sl:5.1f}, {reps} cop{'y ' if reps == 1 else 'ies'}:  " + "   ".join(line), flush=True)
    json.dump(res, open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "results", "low_band_stress.json"), "w"), indent=1)

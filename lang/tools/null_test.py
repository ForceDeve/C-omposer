#!/usr/bin/env python3
"""null_test.py <reference-cm7> <new-cm7> [max-dB]

Renders the benchmark songs with two builds of cm7 and subtracts the
results. Passes when the difference (the "null") stays below max-dB
(default -100 dBFS) everywhere: inaudible, even soloed. For changes that are
meant to sound the same without being bit-identical, like new maths
functions. Run from the repo root.
"""
import math, os, struct, subprocess, sys, tempfile, time, wave

SONGS = [
    ("acoustic_guitar", ["lang/demo/guitars.cm7", "--call", "acoustic_guitar"]),
    ("electric_guitar", ["lang/demo/guitars.cm7", "--call", "electric_guitar"]),
    ("synths", ["editor/templates/synths.cm7"]),
    ("showcase", ["editor/templates/showcase.cm7"]),
    ("basic", ["editor/templates/basic.cm7"]),
    ("glass_hours", ["lang/demo/glass_hours.cm7"]),
]


def read(path):
    with wave.open(path) as w:
        n, width, ch = w.getnframes(), w.getsampwidth(), w.getnchannels()
        raw = w.readframes(n)
    if width == 3:
        full = 1 << 23
        vals = [int.from_bytes(raw[i:i + 3], "little", signed=True) for i in range(0, len(raw), 3)]
    elif width == 2:
        full = 1 << 15
        vals = list(struct.unpack("<%dh" % (len(raw) // 2), raw))
    else:
        raise SystemExit("%s: %d-byte samples" % (path, width))
    return [v / full for v in vals], ch


def db(x):
    return -math.inf if x <= 0 else 20 * math.log10(x)


def main():
    if len(sys.argv) < 3:
        raise SystemExit(__doc__)
    ref, new = sys.argv[1], sys.argv[2]
    limit = float(sys.argv[3]) if len(sys.argv) > 3 else -100.0
    out = tempfile.mkdtemp(dir="/tmp")
    worst = -math.inf
    for name, args in SONGS:
        files, times = [], []
        for tag, exe in (("ref", ref), ("new", new)):
            f = os.path.join(out, "%s.%s.wav" % (name, tag))
            t = time.time()
            r = subprocess.run([exe] + args + ["-o", f], capture_output=True, text=True)
            times.append((time.time() - t) * 1000)
            if r.returncode:
                print("%s: cm7 failed (%s)\n%s" % (name, tag, r.stdout + r.stderr))
                return 1
            files.append(f)
        a, _ = read(files[0])
        b, _ = read(files[1])
        n = min(len(a), len(b))
        peak = max((abs(a[i] - b[i]) for i in range(n)), default=0.0)
        rms = math.sqrt(sum((a[i] - b[i]) ** 2 for i in range(n)) / max(n, 1))
        if len(a) != len(b):
            peak = 1.0
        worst = max(worst, db(peak))
        print("%-16s ref %6.0f ms  new %6.0f ms   null peak %7.1f dB  rms %7.1f dB%s" % (
            name, times[0], times[1], db(peak), db(rms), "" if len(a) == len(b) else "  LENGTHS DIFFER"))
        for f in files:
            os.remove(f)
    os.rmdir(out)
    ok = worst <= limit
    print("worst null %.1f dB (limit %.1f dB): %s" % (worst, limit, "inaudible" if ok else "TOO LOUD"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())

"""Regenerate/check the frozen measurement-only8x64 Kaiser-sinc table (Python3.12+)."""
from pathlib import Path
import argparse, math, hashlib

def bessel_i0(x):
    total = term = 1.0
    for k in range(1, 80):
        term *= x*x/(4*k*k)
        total += term
        if term < total*1e-17:
            break
    return total

def generated():
    rows = [[0.0]*8 for _ in range(64)]
    for phase in range(1, 8):
        values = []
        for tap in range(64):
            distance = tap-32+phase/8
            window = bessel_i0(8.6*math.sqrt(max(0, 1-(distance/32)**2)))/bessel_i0(8.6)
            values.append(math.sin(math.pi*distance)/(math.pi*distance)*window)
        normalizer = sum(values)
        for tap, value in enumerate(values):
            rows[tap][phase-1] = value/normalizer
    return ("#pragma once\n#include <array>\nnamespace aura::detail\n{\n"
            "// Generated cardinal-sinc/Kaiser beta8.6, radius32, per-phase DC normalization.\n"
            "// Columns1/8..7/8 plus a zero SIMD lane. Integer phase uses the delayed raw sample; an immediate raw floor is also retained.\n"
            "inline constexpr std::array<std::array<double,8>,64> truePeakCoefficients{{\n"
            + ''.join('    {{'+','.join(format(v,'.17g') for v in row)+'}},\n' for row in rows)
            + "}};\n}\n")

if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--write', action='store_true', help='replace the source table; default only verifies')
    args = parser.parse_args()
    target = Path(__file__).resolve().parents[1]/'src/audio/TruePeakCoefficients.h'
    text = generated()
    if args.write:
        target.write_text(text, encoding='utf-8')
    else:
        if target.read_text(encoding='utf-8') != text:
            raise SystemExit('Coefficient source differs; do not silently retune the frozen design.')
    print(hashlib.sha256(text.encode('utf-8')).hexdigest())

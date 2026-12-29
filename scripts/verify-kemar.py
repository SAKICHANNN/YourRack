"""Check (or explicitly regenerate) the embedded official KEMAR WAV subset."""
from pathlib import Path
import argparse, hashlib, io, struct, wave

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--write', action='store_true')
args = parser.parse_args()
folder = Path(__file__).resolve().parents[1] / 'third_party/kemar'
data = (folder / 'H0e030a.wav').read_bytes()
assert hashlib.sha256(data).hexdigest() == 'c70f9f2ac84851bdbd1443ee6256e03513d23e8dc9f0e05cc38a0fddd5737f11'
with wave.open(io.BytesIO(data), 'rb') as w:
    assert (w.getnchannels(), w.getsampwidth(), w.getframerate(), w.getnframes(), w.getcomptype()) == (2, 2, 44100, 128, 'NONE')
    values = struct.unpack('<256h', w.readframes(128))
header = '// Generated from H0e030a.wav by scripts/verify-kemar.py.\n// Copyright 1994 MIT Media Laboratory; see LICENSE.txt and README.md.\n#pragma once\n#include <array>\n#include <cstdint>\nnamespace aura::kemar\n{\ninline constexpr std::array<std::int16_t, 256> right30{{\n'
header += '\n'.join('    ' + ', '.join(map(str, values[i:i+16])) + ',' for i in range(0, 256, 16))
header += '\n}};\n}\n'
target = folder / 'Kemar30Data.h'
if args.write:
    target.write_text(header, encoding='utf-8')
assert target.read_text(encoding='utf-8') == header
angles = {
    15: 'bfb6dcb2b295efbb815e90d1ba4ce659ebf19f2ce2c970dfe5884caf1305d334',
    45: '4f4b9dfbc10dbdd18caa1f7c93ede32f37513983ee462f0a0bf66ff4ac6b1871',
    60: '7e74dce6af51573be98e198906c9f6a0c44eac7b89af2cc6c6b7ffca7e61fc49',
}
angle_header = '// Generated from official zero-elevation KEMAR WAVs by scripts/verify-kemar.py.\n// Copyright 1994 MIT Media Laboratory; see LICENSE.txt and README.md.\n#pragma once\n#include <array>\n#include <cstdint>\nnamespace aura::kemar\n{\n'
for angle, expected in angles.items():
    data = (folder / f'H0e{angle:03}a.wav').read_bytes()
    assert hashlib.sha256(data).hexdigest() == expected
    with wave.open(io.BytesIO(data), 'rb') as w:
        assert (w.getnchannels(), w.getsampwidth(), w.getframerate(), w.getnframes(), w.getcomptype()) == (2, 2, 44100, 128, 'NONE')
        values = struct.unpack('<256h', w.readframes(128))
    angle_header += f'inline constexpr std::array<std::int16_t, 256> right{angle}' + '{{\n'
    angle_header += '\n'.join('    ' + ', '.join(map(str, values[i:i+16])) + ',' for i in range(0, 256, 16))
    angle_header += '\n}};\n'
angle_header += '}\n'
target = folder / 'KemarAnglesData.h'
if args.write:
    target.write_text(angle_header, encoding='utf-8')
assert target.read_text(encoding='utf-8') == angle_header
print('KEMAR original WAV hash, PCM format and all 256 embedded integers verified')
print('15/45/60-degree original WAV hashes, formats and all 768 additional integers verified')

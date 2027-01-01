"""Build and pack the Windows x64 app. Requires Python 3.10+, CMake and VS 2022."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[1]
LICENSES = """ASIO-GPL-3.0.txt ASIO-LICENSE.txt AUTOEQ-LICENSE CLAP-LICENSE
FLAC-LICENSE.txt HarfBuzz-COPYING JPEG-README JUCE-LICENSE.md LIBEBUR128-COPYING
lilv-COPYING LV2-COPYING Ogg-LICENSE.txt PNG-LICENSE R8BRAIN-LICENSE serd-COPYING
SheenBidi-LICENSE sord-COPYING sratom-COPYING Vorbis-COPYING VST3-LICENSE.txt zlib-LICENSE""".split()
PRESETS = """neutral parallel-space colour-space precision-eq soft-colour gentle-resonance
adjustable-crossfeed gentle-crossfeed nearfield-room headphone-listening speaker-listening
first-listen headphone-light speaker-light gentle-resonance-short headphone-speakers
empty-rack linear-precision-eq""".split()
FILES = """LICENSE THIRD_PARTY.md START_HERE.txt docs/LISTENING.md docs/images/setup.png
docs/BUILDING.md docs/PLUGIN_STATE.md
assets/listening-curves/COPYING assets/listening-curves/NOTICE assets/listening-curves/README.md
assets/listening-curves/low-volume-light.txt assets/listening-curves/low-volume-medium.txt
assets/listening-curves/preamps.json third_party/autoeq/README.md third_party/autoeq/manifest.json
third_party/kemar/LICENSE.txt third_party/kemar/README.md""".split()


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def payload():
    # Never sweep an install, build folder, plugin directory or user preset library.
    yield from FILES
    for name in LICENSES:
        yield f"licenses/{name}"
    directory = "third_party/autoeq"
    manifest = json.loads((ROOT / directory / "manifest.json").read_text(encoding="utf-8"))
    for profile in manifest["profiles"]:
        for field, checksum in (("source_file", "sha256"), ("readme_file", "readme_sha256")):
            name = profile[field]
            if not re.fullmatch(r"profiles/[a-z0-9-]+(?:\.README\.md|\.txt)", name):
                raise ValueError("Unexpected headphone profile name")
            relative = f"{directory}/{name}"
            if digest(ROOT / relative) != profile[checksum]:
                raise ValueError(f"Headphone profile checksum failed for {relative}")
            yield relative


def build(build_dir, jobs):
    subprocess.run([
        "cmake", "-S", str(ROOT), "-B", str(build_dir), "-G", "Visual Studio 17 2022", "-A", "x64",
        "-DCMAKE_CONFIGURATION_TYPES=Release", "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded",
        "-DAURA_BUILD_WINDOWS_APP=ON", "-DAURA_BUILD_GRAPH=ON", "-DAURA_BUILD_FIXTURES=OFF",
        f"-DAURA_APP_OUTPUT_DIRECTORY:PATH={build_dir / 'app'}",
    ], check=True)
    subprocess.run([
        "cmake", "--build", str(build_dir), "--config", "Release", "--parallel", str(jobs),
        "--target", "AuraRack", "--", "-nodeReuse:false",
    ], check=True)
    return build_dir / "app" / "Release" / "YourRack.exe"


def package(exe, output, name):
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="yourrack-", dir=output.parent) as temp:
        stage = Path(temp) / name
        stage.mkdir()
        if not exe.is_file() or exe.resolve() != exe:
            raise ValueError("Missing or redirected application binary")
        inputs = list(payload())
        allowed = ["YourRack.exe", *inputs, *(f"presets/{stem}.aura" for stem in PRESETS)]
        if len({path.casefold() for path in allowed}) != len(allowed):
            raise ValueError("Duplicate distribution path")
        shutil.copyfile(exe, stage / "YourRack.exe")
        for relative in inputs:
            src = ROOT / relative
            if not src.is_file() or src.resolve() != src:
                raise ValueError(f"Missing or redirected distribution input {relative}")
            dst = stage / relative
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(src, dst)
        # Export the built-in sessions into a fresh folder. No audio device is opened.
        presets = stage / "presets"
        subprocess.run([str(stage / "YourRack.exe"), "--export-factory-presets", str(presets)],
                       cwd=stage, check=True, creationflags=subprocess.CREATE_NO_WINDOW)
        files = [stage / relative for relative in sorted(allowed)]
        if set(files) != {f for f in stage.rglob("*") if f.is_file()}:
            raise ValueError("Missing or unexpected files in the distribution folder")
        for f in files:
            if not f.is_file() or f.resolve() != f:
                raise ValueError(f"Missing or redirected output {f.name}")
            if f.suffix == ".aura":
                json.loads(f.read_text(encoding="utf-8-sig"))
        hashes = "".join(f"{digest(f)}  {f.relative_to(stage).as_posix()}\n" for f in files)
        manifest = stage / "SHA256SUMS.txt"
        manifest.write_text(hashes, encoding="utf-8", newline="\n")
        archive = Path(temp) / output.name
        with zipfile.ZipFile(archive, "x", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
            for f in [*files, manifest]:
                z.write(f, f.relative_to(temp).as_posix())
        with zipfile.ZipFile(archive) as z:
            for f in [*files, manifest]:
                if hashlib.sha256(z.read(f.relative_to(temp).as_posix())).hexdigest() != digest(f):
                    raise RuntimeError(f"ZIP integrity check failed for {f.name}")
        # Windows rename is atomic within this folder and refuses an existing target.
        archive.rename(output)
    print(f"{digest(output)}  {output}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build" / "portable-x64")
    parser.add_argument("--jobs", type=int, choices=range(1, 17), default=2)
    parser.add_argument("--output", type=Path, help="New ZIP file, default dist/YourRack-<version>-Windows-x64.zip")
    args = parser.parse_args()
    if sys.platform != "win32":
        parser.error("Use Windows x64 with Visual Studio 2022")
    cmake = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
    version = re.search(r"project\(AuraRack VERSION (\d+\.\d+\.\d+) ", cmake).group(1)
    name = f"YourRack-{version}-Windows-x64"
    output = (args.output or ROOT / "dist" / (name + ".zip")).absolute()
    build_dir = args.build_dir.resolve()
    if output.exists() or output.suffix.lower() != ".zip":
        parser.error("Choose a new ZIP filename with --output")
    if build_dir == ROOT or build_dir == Path(build_dir.anchor):
        parser.error("Choose a dedicated build directory")
    package(build(build_dir, args.jobs), output, name)


if __name__ == "__main__":
    main()

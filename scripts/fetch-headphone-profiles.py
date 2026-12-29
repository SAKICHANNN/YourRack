#!/usr/bin/env python3
"""Rebuild the offline AutoEq catalog; --fetch retrieves only the pinned files.

No third-party Python dependencies. Without --fetch, reads the checked-in bytes
and verifies their SHA-256 hashes before regenerating the embedded C++ table.
Changing the upstream pin/catalog is an intentional source review, never runtime
behavior. Does not download measurements, CSVs, images, impulses, or full trees.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import urllib.parse
import urllib.request

COMMIT = "7ae0f56d53074872b028649617a22bbb4232feb7"
REPOSITORY = "https://github.com/jaakkopasanen/AutoEq"
RAW = "https://raw.githubusercontent.com/jaakkopasanen/AutoEq/" + COMMIT + "/"
TARGET = "AutoEq仓库预计算目标（见来源）"
MODELS = [
    ("sennheiser-hd600-oratory1990", "Sennheiser HD 600"),
    ("sennheiser-hd650-oratory1990", "Sennheiser HD 650"),
    ("sennheiser-hd800s-oratory1990", "Sennheiser HD 800 S"),
    ("sennheiser-hd560s-oratory1990", "Sennheiser HD 560S"),
    ("akg-k371-oratory1990", "AKG K371"),
    ("akg-k702-oratory1990", "AKG K702"),
    ("audio-technica-ath-m50x-oratory1990", "Audio-Technica ATH-M50x"),
    ("hifiman-sundara-post2020-oratory1990", "HIFIMAN Sundara (post-2020 earpads)"),
    ("hifiman-edition-xs-oratory1990", "HIFIMAN Edition XS"),
    ("beyerdynamic-dt770-pro-80ohm-crinacle", "Beyerdynamic DT 770 Pro (80 Ohm)"),
    ("beyerdynamic-dt990-pro-oratory1990", "Beyerdynamic DT 990 Pro"),
    ("beyerdynamic-dt1990-analytic-oratory1990", "Beyerdynamic DT 1990 (analytic earpads)"),
]
ROOT = Path(__file__).resolve().parents[1]
DATA = ROOT / "third_party/autoeq"
LICENSE = ROOT / "licenses/AUTOEQ-LICENSE"
CPP = ROOT / "src/audio/HeadphoneProfiles.cpp"


def digest(data):
    return hashlib.sha256(data).hexdigest()


def download(url):
    request = urllib.request.Request(url, headers={"User-Agent": "YourRack-pinned-AutoEq-catalog"})
    with urllib.request.urlopen(request, timeout=30) as response:
        data = response.read(1024 * 1024 + 1)
    if len(data) > 1024 * 1024:
        raise ValueError("Upstream file exceeds bounded download size: " + url)
    return data


def quoted_path(path):
    return urllib.parse.quote(path, safe="/")


def fetch():
    index = download(RAW + "results/README.md")
    readme = download(RAW + "README.md")
    license_data = download(RAW + "LICENSE")
    # Read the official project and recommended-results instructions, but only
    # retain hashes for these large indexes. Keep each small per-model README.
    if not readme.startswith(b"# AutoEq") or b"# Recommended Results" not in index:
        raise ValueError("Unexpected upstream documentation")
    records = []
    files = []
    lines = index.decode("utf-8").splitlines()
    for identity, model in MODELS:
        prefix = "- [" + model + "](./"
        links = [line[len(prefix):-1] for line in lines if line.startswith(prefix) and line.endswith(")")]
        if len(links) != 1:
            raise ValueError("Expected one exact recommended link for " + model)
        upstream = "results/" + urllib.parse.unquote(links[0])
        source_path = upstream + "/" + model + " GraphicEQ.txt"
        source_url = RAW + quoted_path(source_path)
        readme_url = RAW + quoted_path(upstream + "/README.md")
        source = download(source_url)
        model_readme = download(readme_url)
        if not model_readme.decode("utf-8").startswith("# " + model + "\n"):
            raise ValueError("README model mismatch for " + model)
        credit = upstream.split("/")[1]
        record = dict(id=identity, model=model, measurement_source=credit,
                      measurement_context=upstream.split("/")[2], target=TARGET,
                      target_status="Exact target not specified by the per-model README; no certification inferred.",
                      source_url=source_url, sha256=digest(source),
                      source_file="profiles/" + identity + ".txt",
                      readme_url=readme_url, readme_sha256=digest(model_readme),
                      readme_file="profiles/" + identity + ".README.md",
                      recommended_index_line=next(line for line in lines if line.startswith(prefix)))
        records.append(record)
        files.extend([(DATA / record["source_file"], source), (DATA / record["readme_file"], model_readme)])
    manifest = dict(repository=REPOSITORY, commit=COMMIT, license="MIT",
                    license_url=RAW + "LICENSE", license_sha256=digest(license_data),
                    recommended_index_url=RAW + "results/README.md", recommended_index_sha256=digest(index),
                    project_readme_url=RAW + "README.md", project_readme_sha256=digest(readme),
                    profiles=records)
    files.extend([(LICENSE, license_data), (DATA / "manifest.json", (json.dumps(manifest, ensure_ascii=False, indent=2) + "\n").encode("utf-8"))])
    for path, data in files:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)


def literal(value):
    if ")AUTOEQ\"" in value:
        raise ValueError("C++ raw-string delimiter occurs in upstream input")
    return 'utf8(R"AUTOEQ(' + value + ')AUTOEQ")'


def generate():
    manifest = json.loads((DATA / "manifest.json").read_text(encoding="utf-8"))
    if manifest["commit"] != COMMIT or digest(LICENSE.read_bytes()) != manifest["license_sha256"]:
        raise ValueError("Pinned commit/license mismatch")
    rows = []
    for record, (identity, model) in zip(manifest["profiles"], MODELS, strict=True):
        if record["id"] != identity or record["model"] != model:
            raise ValueError("Catalog identity/order mismatch")
        source = (DATA / record["source_file"]).read_bytes()
        readme = (DATA / record["readme_file"]).read_bytes()
        if digest(source) != record["sha256"] or digest(readme) != record["readme_sha256"]:
            raise ValueError("Raw file SHA-256 mismatch for " + model)
        # Preserve raw bytes as UTF-8; this does not normalize the response,
        # infer a preamp, or substitute the README's parametric/fixed-band EQ.
        text = source.decode("utf-8")
        if not text.startswith("GraphicEQ: ") or len(source) > 65536:
            raise ValueError("Unexpected GraphicEQ source format for " + model)
        attributed = ("# AutoEq / " + model + "\n# Measurement source: " + record["measurement_source"]
                      + " / " + record["measurement_context"] + "\n# Target: " + record["target"]
                      + "\n# Source: " + record["source_url"] + "\n# AutoEq commit: " + COMMIT
                      + "\n# Original GraphicEQ SHA-256: " + record["sha256"]
                      + "\n# MIT License - Copyright (c) 2018-2022 Jaakko Pasanen\n" + text)
        values = [identity, model, record["measurement_source"], record["target"], record["source_url"], attributed]
        rows.append("        { " + ",\n          ".join(literal(value) for value in values) + " }")
    table = "\n    static const std::vector<HeadphoneProfile> profiles {\n" + ",\n".join(rows) + "\n    };\n    "
    original = CPP.read_text(encoding="utf-8")
    updated, count = re.subn(r"(?<=// AUTOEQ_CATALOG_BEGIN).*?(?=// AUTOEQ_CATALOG_END)",
                             lambda match: table, original, flags=re.DOTALL)
    if count != 1:
        raise ValueError("Expected one generated catalog region")
    CPP.write_bytes(updated.encode("utf-8"))
    print("Embedded", len(rows), "pinned profiles; byte-preserved source SHA-256 verified.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fetch", action="store_true", help="Fetch only the source-pinned catalog and license before generation")
    args = parser.parse_args()
    if args.fetch:
        fetch()
    generate()

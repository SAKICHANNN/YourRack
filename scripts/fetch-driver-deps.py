"""Fetch pinned official NuGet build packages into .deps; never install anything.

Digests were checked against NuGet x-ms-meta-SHA512 on 2026-10-01.
Microsoft SDK/WDK packages are build prerequisites, not shipped product files.
"""
import base64
import concurrent.futures
import hashlib
import json
import pathlib
import urllib.request
import zipfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
DESTINATION = ROOT / '.deps' / 'driver-toolchain'
VERSION = '10.0.26100.6584'
PACKAGES = {
    'microsoft.windows.wdk.x64': 'jhddaBnhMDqt3GVr32RVTtaR0KHmZDjY0JCTMn10OQpk4+AShXCK9QA09vBazp8ni1Mju84qM5SGXfIfnyOJ+g==',
    'microsoft.windows.sdk.cpp.x64': '+5EwELwOvsSzgGrHDQ0stdaOtYZHGfJ9cvx9bN6D88KzOU+JLsFL1bEKE4K7U0kd99rva/uv1P5aDvQWRCg7OQ==',
    'microsoft.windows.sdk.cpp': 'KrHXNRT0sr3BqmvVBir0Z/cr1I66MvmZ6YTwBazi0Tz7P356uRCCynjl3/rZwsS0JLYCdD/+flTSN101rcmm+g==',
}


def sha512(path):
    with path.open('rb') as stream:
        return base64.b64encode(hashlib.file_digest(stream, 'sha512').digest()).decode('ascii')


def fetch(name, digest):
    archive = DESTINATION / (name + '.' + VERSION + '.nupkg')
    url = f'https://api.nuget.org/v3-flatcontainer/{name}/{VERSION}/{archive.name}'
    if not archive.exists():
        partial = archive.with_suffix('.partial')
        print(f'downloading {name} {VERSION}', flush=True)
        with urllib.request.urlopen(url, timeout=120) as response, partial.open('wb') as target:
            while block := response.read(1 << 20):
                target.write(block)
        if sha512(partial) != digest:
            raise RuntimeError(f'{name}: download SHA512 mismatch; partial retained')
        partial.replace(archive)
    if sha512(archive) != digest:
        raise RuntimeError(f'{name}: cached SHA512 mismatch')
    folder = DESTINATION / (name + '.' + VERSION)
    folder.mkdir(exist_ok=True)
    # Validate every archive member before any extraction. Existing user files
    # outside this dedicated package directory are never overwritten/deleted.
    with zipfile.ZipFile(archive) as package:
        for entry in package.infolist():
            path = (folder / entry.filename).resolve()
            if not path.is_relative_to(folder.resolve()) or ':' in entry.filename:
                raise RuntimeError(f'{name}: unsafe ZIP member {entry.filename!r}')
        package.extractall(folder)
    print(f'verified and extracted {name}', flush=True)
    return {'name': name, 'version': VERSION, 'url': url, 'sha512': digest, 'bytes': archive.stat().st_size}


if __name__ == '__main__':
    DESTINATION.mkdir(parents=True, exist_ok=True)
    with concurrent.futures.ThreadPoolExecutor(max_workers=3) as pool:
        jobs = [pool.submit(fetch, name, digest) for name, digest in PACKAGES.items()]
        records = [job.result() for job in jobs]
    (DESTINATION / 'verified-packages.json').write_text(json.dumps(records, indent=2), encoding='utf8')
    print('Build packages only. No installer, registry, device or boot settings changed.', flush=True)

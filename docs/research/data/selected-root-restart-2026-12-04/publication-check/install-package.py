#!/usr/bin/env python3
"""Install a verified package and its raw publication checks for review."""
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import shutil

ROOT = Path('/mnt/c/Users/imike/cupidcoin/build/restart-selected-root')
BUILD = ROOT / 'build'
PACKAGE = BUILD / 'package-selected-root-01'
CHECK = Path('/home/imike/.local/state/cupidcoin-validation/restart-selected-root-595a52580b2c/publication-check-01')
DESTINATION = ROOT / 'docs/research/data/selected-root-restart-2026-12-04'


def require(value, message):
    if not value:
        raise ValueError(message)


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def receipt(path):
    return {'bytes': path.stat().st_size, 'sha256': digest(path)}


def document(path):
    return json.loads(path.read_text(encoding='utf-8'))


report = document(CHECK / 'report.json')
require(report['status'] == 'passed', 'Publication check did not pass')
require(report['extracted']['root_manifest_complete'] is True and
        report['extracted']['measurement_manifest_complete'] is True,
        'Publication manifest checks are incomplete')
require(report['complete_single_gzip_member_checked'] is True, 'Gzip stream was not checked')
require(report['verifier_sha256'] == digest(BUILD / 'verify-selected-root-package.py'),
        'Publication checker changed after verification')
require(len(report['measurement_verification']) == 2 and
        all(item['report']['status'] == 'passed' for item in report['measurement_verification']),
        'Measurement verification is incomplete')
for name, expected in report['package_files'].items():
    require(receipt(PACKAGE / name) == expected, 'Checked package changed: ' + name)
require(not DESTINATION.exists(), 'Publication directory already exists')
DESTINATION.mkdir()
copied = {}


def copy(source, name):
    target = DESTINATION / name
    target.parent.mkdir(parents=True, exist_ok=True)
    expected = receipt(source)
    shutil.copy2(source, target)
    require(receipt(source) == expected and receipt(target) == expected, 'Copy differs: ' + name)
    copied[name] = expected


for name in report['package_files']:
    copy(PACKAGE / name, name)
copy(BUILD / 'selected-root-archive-README.md', 'README.md')
copy(BUILD / 'verify-selected-root-package.py', 'verify-package.py')
copy(CHECK / 'report.json', 'publication-check/report.json')
for path in sorted((CHECK / 'verification').rglob('*')):
    require(not path.is_symlink(), 'Unexpected symlink in verification output')
    if path.is_file():
        copy(path, 'publication-check/' + path.relative_to(CHECK).as_posix())
copy(Path(__file__), 'publication-check/install-package.py')
require(all(item['bytes'] < 95 * 1024 * 1024 for item in copied.values()), 'Publication file is too large')
manifest = ''.join(copied[name]['sha256'] + '  ' + name + '\n' for name in sorted(copied))
with (DESTINATION / 'SHA256SUMS').open('x', encoding='utf-8', newline='\n') as stream:
    stream.write(manifest)
require({path.relative_to(DESTINATION).as_posix() for path in DESTINATION.rglob('*') if path.is_file()} ==
        set(copied) | {'SHA256SUMS'}, 'Publication has unexpected files')
with (BUILD / 'publication-install-01.json').open('x', encoding='utf-8', newline='\n') as stream:
    json.dump({'status': 'installed', 'destination': str(DESTINATION), 'files': copied,
               'manifest': receipt(DESTINATION / 'SHA256SUMS'),
               'installed_utc': datetime.now(timezone.utc).isoformat()}, stream, sort_keys=True, indent=2)
    stream.write('\n')
print(json.dumps({'status': 'installed', 'files_excluding_manifest': len(copied),
                  'archive': copied['raw-evidence.tar.gz'], 'destination': str(DESTINATION)}, sort_keys=True))

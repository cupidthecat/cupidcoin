#!/usr/bin/env python3
"""Install the checked metadata evidence and its review receipts."""
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import shutil

ROOT = Path('/mnt/c/Users/imike/cupidcoin/build/metadata-shadow-files')
BUILD = ROOT / 'build'
PACKAGE = BUILD / 'package-metadata-shadow-02'
CHECK = Path('/home/imike/ms3/publication-check-02')
DESTINATION = ROOT / 'docs/research/data/metadata-shadow-2026-12-04'
RECEIPT = BUILD / 'publication-install-01.json'
REVISION = 'ec5117a4d357bffe94ae7b7906f75f7c60425722'
OUTPUTS = {'raw-evidence.tar.gz', 'inventory.json', 'packaging-input.json', 'packaging.json'}


def require(value, message):
    if not value:
        raise ValueError(message)


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def receipt(path):
    require(path.is_file() and not path.is_symlink(), 'Expected a regular file: ' + str(path))
    return {'bytes': path.stat().st_size, 'sha256': digest(path)}


def document(path):
    return json.loads(path.read_text(encoding='utf-8'))


inputs = {}


def pin(path, expected=None):
    actual = receipt(path)
    require(expected is None or actual == expected, 'Checked input changed: ' + str(path))
    require(path not in inputs or inputs[path] == actual, 'Input changed during preflight: ' + str(path))
    inputs[path] = actual
    return actual


pin(CHECK / 'report.json')
report = document(CHECK / 'report.json')
require(report['schema'] == 'metadata-shadow-evidence-publication-check-v1' and report['status'] == 'passed',
        'Publication check did not pass')
require(report['package_form'] == 'bare' and report['outer_manifest_checked'] is False,
        'Expected the initial four-file package check')
require(report['extracted']['root_manifest_complete'] is True and
        report['extracted']['measurement_manifest_complete'] is True,
        'Publication manifest checks are incomplete')
require(report['complete_single_gzip_member_checked'] is True, 'Gzip stream was not checked')
require(report['verifier_sha256'] == pin(BUILD / 'verify-metadata-shadow-package.py')['sha256'],
        'Publication checker changed after verification')
measured = report['measurement_verification']
require(measured['status'] == 'passed' and measured['source_revision'] == REVISION and
        measured['commands'] == 52 and measured['ordinary_samples'] == 36 and
        measured['allocation_samples'] == 12 and measured['artifact_calls'] == 34 and
        measured['archived_code_executed'] is False,
        'Measurement reconciliation is incomplete')
require(set(report['package_files']) == OUTPUTS and {path.name for path in PACKAGE.iterdir()} == OUTPUTS,
        'Bare package membership differs')
for name, expected in report['package_files'].items():
    pin(PACKAGE / name, expected)
detail = CHECK / 'verification/measurement-reconciliation.json'
require((CHECK / 'verification').is_dir() and not (CHECK / 'verification').is_symlink() and
        {path.name for path in (CHECK / 'verification').iterdir()} == {'measurement-reconciliation.json'},
        'Detailed measurement reconciliation is missing or has unexpected siblings')
pin(detail)
require(document(detail) == measured, 'Detailed reconciliation differs from the passed report')
require(not DESTINATION.exists() and not DESTINATION.is_symlink() and
        not RECEIPT.exists() and not RECEIPT.is_symlink(), 'Publication output already exists')
pin(BUILD / 'metadata-shadow-archive-README.md')
pin(Path(__file__).resolve())
for source, expected in inputs.items():
    require(receipt(source) == expected, 'Input changed before installation: ' + str(source))
DESTINATION.mkdir()
copied = {}


def copy(source, name):
    target = DESTINATION / name
    target.parent.mkdir(parents=True, exist_ok=True)
    expected = inputs[source]
    require(receipt(source) == expected, 'Input changed before copying: ' + name)
    shutil.copy2(source, target)
    require(receipt(source) == expected and receipt(target) == expected, 'Copy differs: ' + name)
    copied[name] = expected


for name in sorted(report['package_files']):
    copy(PACKAGE / name, name)
copy(BUILD / 'metadata-shadow-archive-README.md', 'README.md')
copy(BUILD / 'verify-metadata-shadow-package.py', 'verify-package.py')
copy(CHECK / 'report.json', 'publication-check/report.json')
copy(detail, 'publication-check/verification/measurement-reconciliation.json')
copy(Path(__file__).resolve(), 'publication-check/install-package.py')
require(all(item['bytes'] < 95 * 1024 * 1024 for item in copied.values()), 'Publication file is too large')
manifest = ''.join(copied[name]['sha256'] + '  ' + name + '\n' for name in sorted(copied))
with (DESTINATION / 'SHA256SUMS').open('x', encoding='utf-8', newline='\n') as stream:
    stream.write(manifest)
require({path.relative_to(DESTINATION).as_posix() for path in DESTINATION.rglob('*') if path.is_file()} ==
        set(copied) | {'SHA256SUMS'}, 'Publication has unexpected files')
for name, expected in copied.items():
    require(receipt(DESTINATION / name) == expected, 'Publication changed before completion: ' + name)
for source, expected in inputs.items():
    require(receipt(source) == expected, 'Input changed during installation: ' + str(source))
with RECEIPT.open('x', encoding='utf-8', newline='\n') as stream:
    json.dump({'status': 'installed', 'destination': str(DESTINATION), 'files': copied,
               'manifest': receipt(DESTINATION / 'SHA256SUMS'),
               'installed_utc': datetime.now(timezone.utc).isoformat()}, stream, sort_keys=True, indent=2)
    stream.write('\n')
print(json.dumps({'status': 'installed', 'files_excluding_manifest': len(copied),
                  'archive': copied['raw-evidence.tar.gz'], 'destination': str(DESTINATION)}, sort_keys=True))

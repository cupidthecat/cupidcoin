#!/usr/bin/env python3
"""Retain precise CTest transcript times alongside the coarser JUnit values."""
import hashlib
import json
from pathlib import Path
import re
import shutil

ROOT = Path('/mnt/c/Users/imike/cupidcoin/build/private-index-phases')
ARCHIVE = ROOT / 'docs/research/data/private-index-phases-2026-12-03'
summary_path = ARCHIVE / 'validation-summary.json'
original_path = ARCHIVE / 'provenance/initial-validation-summary.json'
if original_path.exists():
    raise SystemExit('qualification summary already completed; preserve the existing result')
summary = json.loads(summary_path.read_text())
diagnostics = {}
for family, cases in (('qualifications', {'gcc': 'qualification/gcc', 'clang': 'qualification/clang'}),
                      ('development', {'gcc-01': 'provenance/development/gcc-01',
                                       'gcc-integration-02': 'provenance/development/gcc-integration-02'})):
    for name, directory in cases.items():
        path = ARCHIVE / directory / 'command-output.log'
        text = path.read_text()
        matches = re.findall(r'^Total Test time \(real\) = +([0-9.]+) sec$', text, re.MULTILINE)
        if len(matches) != 1:
            raise RuntimeError(f'{name}: missing or ambiguous CTest transcript duration')
        actual = float(matches[0])
        item = summary[family][name]
        reported = item['elapsed_seconds']
        if not 0 <= actual - reported < 1.01:
            raise RuntimeError(f'{name}: JUnit/transcript durations differ unexpectedly')
        item['ctest_junit_reported_seconds'] = reported
        item['elapsed_seconds'] = actual
        item['elapsed_seconds_source'] = str(path.relative_to(ARCHIVE))
        if family == 'qualifications':
            complete = text + (ARCHIVE / directory / 'LastTest.log').read_text()
            found = [line for line in complete.splitlines() if re.search(
                r'warning:|runtime error:|ERROR: (?:AddressSanitizer|LeakSanitizer)|SUMMARY: (?:AddressSanitizer|UndefinedBehaviorSanitizer)', line)]
            if found:
                raise RuntimeError(f'{name}: compiler/sanitizer diagnostics need review: {found}')
            diagnostics[name] = {'compiler_or_sanitizer_diagnostics_found': 0,
                                 'checked_logs': [directory + '/command-output.log', directory + '/LastTest.log']}
summary['diagnostic_review'] = diagnostics
summary['timing_note'] = 'elapsed_seconds comes from the complete CTest command transcript; the JUnit duration is retained separately with its original coarser precision.'
shutil.copyfile(summary_path, original_path)
shutil.copytree(ROOT / 'build/provenance/qualification-summary-attempt-01',
                ARCHIVE / 'provenance/qualification-summary-attempt-01')
summary_path.write_text(json.dumps(summary, indent=2, sort_keys=True) + '\n')
shutil.copyfile(Path(__file__), ARCHIVE / 'commands' / Path(__file__).name)
manifest = ARCHIVE / 'SHA256SUMS'
retained = sorted(path for path in ARCHIVE.rglob('*') if path.is_file() and path != manifest
                  and '__pycache__' not in path.parts)
manifest.write_text(''.join(f'{hashlib.sha256(path.read_bytes()).hexdigest()}  {path.relative_to(ARCHIVE).as_posix()}\n'
                            for path in retained))
print(json.dumps({'qualifications': {name: {'suites': value['suites'], 'seconds': value['elapsed_seconds']}
                                    for name, value in summary['qualifications'].items()},
                  'diagnostics': diagnostics, 'retained_files': len(retained)}, indent=2))

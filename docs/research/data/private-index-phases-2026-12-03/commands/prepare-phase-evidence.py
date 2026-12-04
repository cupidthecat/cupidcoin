#!/usr/bin/env python3
"""Retain qualification and replay evidence before writing the measured report."""
import hashlib
import json
from pathlib import Path
import shutil
import tarfile
import xml.etree.ElementTree as ET

ROOT = Path('/mnt/c/Users/imike/cupidcoin/build/private-index-phases')
REVISION = '79ae68aba52f55627a6b0408ea1fb8f3ff667e2b'
VALIDATION = Path('/home/imike/.local/state/cupidcoin-validation/private-index-phases-79ae68aba52f')
ARCHIVE = ROOT / 'docs/research/data/private-index-phases-2026-12-03'
QUALIFICATION = ROOT / 'build/qualification' / REVISION


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def write_json(path, value):
    with path.open('x', encoding='utf-8', newline='\n') as output:
        json.dump(value, output, indent=2, sort_keys=True)
        output.write('\n')


def suite_summary(directory):
    require((directory / 'exit-code.txt').read_text().strip() == '0', f'qualification failed: {directory}')
    report = ET.parse(directory / 'ctest.xml').getroot()
    tests = list(report.iter('testcase'))
    require(tests and all(not any(test.find(tag) is not None for tag in ('failure', 'error', 'skipped'))
                          for test in tests), f'qualification contains a failed or skipped suite: {directory}')
    suites = [report] if report.tag == 'testsuite' else list(report.iter('testsuite'))
    return {'suites': len(tests), 'elapsed_seconds': sum(float(suite.attrib.get('time', 0)) for suite in suites),
            'names': [test.attrib['name'] for test in tests], 'exit_code': 0}


def refresh_manifest(directory):
    manifest = directory / 'SHA256SUMS'
    retained = sorted(path for path in directory.rglob('*') if path.is_file() and path != manifest
                      and '__pycache__' not in path.parts)
    manifest.write_text(''.join(f'{digest(path)}  {path.relative_to(directory).as_posix()}\n' for path in retained), encoding='utf-8')
    return len(retained)


def main():
    require(not ARCHIVE.exists(), 'phase archive already exists')
    staging = ARCHIVE.with_name(ARCHIVE.name + '.incomplete')
    require(not staging.exists(), 'incomplete phase archive already exists; inspect and preserve it before retrying')
    measurement = ROOT / 'build/measurements/private-index-phases'
    run = json.loads((measurement / 'measurement-run.json').read_text())
    require(run['status'] == 'passed' and run['benchmark_revision'] == REVISION, 'measurement is incomplete')
    require(len(run['commands']) == 10 and all(command['exit_code'] == 0 for command in run['commands']),
            'measurement command list differs')
    qualifications = {compiler: suite_summary(QUALIFICATION / compiler) for compiler in ('gcc', 'clang')}
    require(all(value['suites'] == 53 for value in qualifications.values()), 'selected suite count differs')
    require(sorted(qualifications['gcc']['names']) == sorted(qualifications['clang']['names']), 'qualification suite sets differ')
    source_catalog = (QUALIFICATION / 'gcc/source-sha256.txt').read_bytes()
    require(source_catalog == (QUALIFICATION / 'clang/source-sha256.txt').read_bytes(), 'qualified source manifests differ')
    tar = ROOT / 'build/private-index-phases-79ae68aba52f.tar'
    tar_sha256 = digest(tar)
    with tarfile.open(tar) as source_archive:
        require(source_archive.pax_headers.get('comment') == REVISION, 'source archive revision differs')
    for compiler in ('gcc', 'clang'):
        require((QUALIFICATION / compiler / 'revision.txt').read_text().strip() == REVISION,
                f'{compiler} qualification revision differs')
        archive_catalog = (QUALIFICATION / compiler / 'archive-sha256.txt').read_text().splitlines()
        require(archive_catalog == [f'{tar_sha256}  {tar}'],
                f'{compiler} qualified source archive differs from the retained tar')
        proof = json.loads((QUALIFICATION / compiler / 'build-identity.json').read_text())
        require(proof['status'] == 'passed', f'{compiler} build identity has not passed')
    shutil.copytree(measurement, staging)
    shutil.copyfile(ROOT / 'build/verify-private-index-phases.py', staging / 'verify.py')
    (staging / 'qualification').mkdir()
    for compiler in ('gcc', 'clang'):
        shutil.copytree(QUALIFICATION / compiler, staging / 'qualification' / compiler)
        for family in ('source', 'binary', 'dependency'):
            shutil.copyfile(QUALIFICATION / compiler / f'{family}-sha256.txt', staging / f'{compiler}-{family}-sha256.txt')
    (staging / 'source-archive-sha256.txt').write_text(f'{tar_sha256}  {tar.name}\n', encoding='utf-8')
    provenance = staging / 'provenance'
    provenance.mkdir()
    shutil.copytree(ROOT / 'build/development', provenance / 'development')
    shutil.copyfile(ROOT / 'build/check-phase-build-identity-before-review.py', provenance / 'check-phase-build-identity-before-review.py')
    commands = staging / 'commands'
    commands.mkdir()
    for filename in ('check-private-phases.sh', 'check-private-phases-integration.sh',
                     'qualify-private-phases.sh', 'inspect-phase-build.sh', 'measure-private-phases.py',
                     'prepare-phase-evidence.py', 'derive-private-phase-results.py', 'check-phase-build-identity.py',
                     'check-phase-build-identity-selftest.py', 'finish-phase-paper.sh', 'render-phase-paper.py'):
        shutil.copyfile(ROOT / 'build' / filename, commands / filename)
    shutil.copyfile(ROOT / 'build/phase-verifier-independent-review-01.txt',
                    provenance / 'phase-verifier-independent-review-01.txt')
    # Recover the warning-stage test only when the recorded hash proves the bytes.
    current = ROOT / 'tests/private_index_phase_integration_tests.cpp'
    old = current.read_bytes().replace(b'using Rows = std::map<Hash, Bytes>;', b'using Rows = std::map<Bytes, Bytes>;')
    corrected_loop = b'''    while (query.row()) {
        const auto encoded = query.bytes(0);
        require(encoded.size() == 48, "private row hash is exactly 48 bytes");
        Hash hash{};
        std::copy(encoded.begin(), encoded.end(), hash.begin());
        require(result.emplace(hash, query.bytes(1)).second, "private rows have distinct keys");
    }'''
    old_loop = b'''    while (query.row()) require(result.emplace(query.bytes(0), query.bytes(1)).second,
                                "private rows have distinct keys");'''
    require(old.count(corrected_loop) == 1, 'cannot identify corrected integration fixture loop')
    old = old.replace(corrected_loop, old_loop)
    old_catalog = dict(line.split('  ', 1)[::-1] for line in
                       (provenance / 'development/gcc-01/source-sha256.txt').read_text().splitlines())
    require(hashlib.sha256(old).hexdigest() == old_catalog['tests/private_index_phase_integration_tests.cpp'],
            'recovered warning-stage test does not match its original source catalog')
    (provenance / 'integration-test-before-warning-fix.cpp').write_bytes(old)
    roots = {'source': {'gcc-source-sha256.txt': str(VALIDATION / 'src'),
                        'clang-source-sha256.txt': str(VALIDATION / 'src'),
                        'source-archive-sha256.txt': str(ROOT / 'build')},
             'binary': {f'{compiler}-binary-sha256.txt': str(VALIDATION / compiler) for compiler in ('gcc', 'clang')}}
    write_json(staging / 'verification-roots.json', roots)
    summary = {
        'schema': 'cupid.private-index-phase-qualification.v1', 'source_revision': REVISION,
        'qualified_source_files': len(source_catalog.splitlines()), 'qualifications': qualifications,
        'development': {label: suite_summary(provenance / 'development' / label)
                        for label in ('gcc-01', 'gcc-integration-02')},
        'measurement_commands': len(run['commands']), 'measurement_status': run['status'],
        'limits': ['The local gates exclude Qt, optional independent cryptographic interoperability and fuzz targets.',
                  'Clang instruments CupidCoin and the fixtures; the reused OpenSSL and SQLite static libraries are not sanitizer-instrumented.',
                  'The first development run passed but reported a GCC vector-comparison warning; its exact fixture bytes and logs are retained.',
                  'The initial development build-identity report predates strengthened archive-byte and forwarded-link checks; final compiler reports use the corrected helper.',
                  'These are internal tests and source-qualified observations, not an independent security audit.'],
    }
    write_json(staging / 'validation-summary.json', summary)
    retained_files = refresh_manifest(staging)
    require(digest(tar) == tar_sha256, 'source archive changed during evidence assembly')
    require(not ARCHIVE.exists(), 'phase archive appeared during evidence assembly')
    staging.rename(ARCHIVE)
    print(json.dumps({'archive': str(ARCHIVE), 'retained_files_excluding_manifest': retained_files,
                      'qualification': summary}, indent=2))


if __name__ == '__main__':
    main()

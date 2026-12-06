#!/usr/bin/env python3
"""Read a frozen local execution binding; never execute a package or fetch data."""
import hashlib
import json
import os
from pathlib import Path
import re
import stat


CONFIGURATION = 'corrected-attested-release-funded-a-to-b'
BASELINE_SOURCE = '4d3ed9ecc194ddd6a1c82a69c311ee5115038c70'
SIGNER_WORKFLOW = 'cupidthecat/cupidcoin/.github/workflows/testnet-packages.yml'
CONTROL_NAMES = (
    'PLAN.md',
    'qualify_extended_recovery.py',
    'supervise_extended_recovery.py',
    'qualification_inputs.py',
    'BASELINE-CONTROLS.json',
)
ARTIFACT_NAMES = (
    'package_archive',
    'package_identity',
    'attestation_bundle',
    'attestation_verification',
)


def require(condition, message):
    if not condition:
        raise ValueError(message)


def digest(path):
    value = hashlib.sha256()
    with path.open('rb') as source:
        for block in iter(lambda: source.read(1024 * 1024), b''):
            value.update(block)
    return value.hexdigest()


def hex_value(value, width, label):
    require(isinstance(value, str) and re.fullmatch('[0-9a-f]{' + str(width) + '}', value),
            f'{label}: expected a complete lowercase hexadecimal identity')
    return value


def regular_file(value, label):
    require(isinstance(value, str) and value and '\0' not in value,
            f'{label}: an absolute local path is required')
    path = Path(value)
    require(path.is_absolute(), f'{label}: an absolute local path is required')
    require(stat.S_ISREG(path.lstat().st_mode), f'{label}: expected a regular file, not a link')
    return path


def directory(value, label):
    require(isinstance(value, str) and value and '\0' not in value,
            f'{label}: an absolute existing directory is required')
    path = Path(value)
    require(path.is_absolute() and path != Path(path.anchor),
            f'{label}: use an absolute directory below the filesystem root')
    require(stat.S_ISDIR(path.lstat().st_mode), f'{label}: expected an ordinary directory')
    return path


def checked_artifact(item, label):
    require(isinstance(item, dict), f'{label}: missing artifact binding')
    path = regular_file(item.get('path'), label)
    expected = hex_value(item.get('sha256'), 64, label + '.sha256')
    size = item.get('bytes')
    require(type(size) is int and size > 0, f'{label}: a positive exact byte length is required')
    require(path.stat().st_size == size, f'{label}: byte length differs from the frozen binding')
    require(digest(path) == expected, f'{label}: hash differs from the frozen binding')
    return path


def load_inputs(out):
    """Require reviewed identities before a supervisor or node can be started.

    The attestation receipt is an existing local verification result. This
    routine binds its exact bytes and subject policy; it does not perform a
    second cryptographic verification or turn the receipt into a signature.
    """
    out = Path(out)
    path = out / 'execution-spec.json'
    require(path.exists(),
            'UNBOUND: execution-spec.json is absent; bind the merged source, attested package, '
            'binaries and reviewed control hashes before execution')
    require(stat.S_ISREG(path.lstat().st_mode), 'execution-spec.json must be a regular file')
    raw = path.read_bytes()
    spec = json.loads(raw)
    require(spec.get('schema_version') == 1, 'execution spec schema differs')
    require(spec.get('state') == 'frozen-for-reviewed-execution',
            'execution spec is not frozen for reviewed execution')
    require(spec.get('configuration') == CONFIGURATION, 'execution configuration differs')
    require(os.name == 'posix' and Path('/proc/self/status').exists(),
            'this retained workload requires Linux /proc and process groups')
    candidate = spec.get('candidate', {})
    source = hex_value(candidate.get('source_revision'), 40, 'candidate.source_revision')
    require(source != BASELINE_SOURCE, 'the failed baseline is not the corrected shipping candidate')
    require(candidate.get('source_ref') == 'refs/heads/main', 'candidate must bind the main merge')
    require(candidate.get('target') == 'linux-x86_64', 'candidate platform differs')
    require(candidate.get('profile') == 'testnet-v1', 'candidate profile differs')
    require(candidate.get('build_configuration') == 'Release', 'candidate must be the shipping Release build')

    controls = spec.get('controls', {})
    require(set(controls) == set(CONTROL_NAMES), 'exact reviewed control inventory is required')
    for name in CONTROL_NAMES:
        expected = hex_value(controls[name], 64, 'controls.' + name)
        control = out / name
        require(stat.S_ISREG(control.lstat().st_mode), f'{name}: expected an ordinary control file')
        require(digest(control) == expected, f'{name}: reviewed control hash differs')

    records = spec.get('artifacts', {})
    require(set(records) == set(ARTIFACT_NAMES), 'exact package/provenance artifact inventory is required')
    artifacts = {name: checked_artifact(records[name], name) for name in ARTIFACT_NAMES}
    package = artifacts['package_archive']
    expected_name = f'cupidcoin-testnet-v1-linux-x86_64-{source[:12]}.tar.gz'
    require(package.name == expected_name, 'package basename is not the exact candidate subject')
    identity = json.loads(artifacts['package_identity'].read_bytes())
    build = identity.get('build_info', {})
    require(identity.get('archive_sha256') == records['package_archive']['sha256'],
            'package identity archive digest differs')
    require(Path(identity.get('archive', '')).resolve() == package.resolve(),
            'package identity archive path differs')
    require(build.get('source_revision') == source and build.get('target') == 'linux-x86_64'
            and build.get('profile') == 'testnet-v1', 'BUILD-INFO candidate identity differs')
    hex_value(identity.get('build_info_sha256'), 64, 'package identity BUILD-INFO digest')
    require(isinstance(build.get('toolchain'), dict) and build['toolchain'].get('cxx'),
            'package identity must retain the toolchain record')

    binary_directory = directory(spec.get('binary_directory'), 'binary_directory')
    require(Path(identity.get('binary_directory', '')).resolve() == binary_directory.resolve(),
            'package identity extracted directory differs')
    expected_binaries = spec.get('binaries', {})
    require(set(expected_binaries) == {'cupidcoin', 'cupidcoin-history'},
            'both exact shipping executables are required')
    for name, item in expected_binaries.items():
        require(isinstance(item, dict), name + ': binary binding is missing')
        require(set(item) == {'sha256', 'bytes'}, name + ': exact hash and byte-length fields are required')
        path = checked_artifact({'path': str(binary_directory / name), **item}, name)
        require(path == binary_directory / name, name + ': binary path override is not allowed')
        require(os.access(path, os.X_OK), name + ': extracted executable is not executable')
        require(identity.get('binaries', {}).get(name) == item,
                name + ': package identity binary record differs')
        require(build.get('sha256', {}).get('bin/' + name) == item['sha256'],
                name + ': BUILD-INFO executable hash differs')

    receipt = json.loads(artifacts['attestation_verification'].read_bytes())
    require(receipt.get('source_revision') == source and receipt.get('source_ref') == 'refs/heads/main'
            and receipt.get('deny_self_hosted_runners') is True,
            'retained verification receipt lacks the exact source/main/hosted policy')
    matches = [item for item in receipt.get('subjects', []) if item.get('file') == package.name]
    require(len(matches) == 1, 'retained verification receipt must name the package exactly once')
    subject = matches[0]
    require(subject.get('sha256') == records['package_archive']['sha256']
            and subject.get('signer_workflow') == SIGNER_WORKFLOW
            and subject.get('bundle') == artifacts['attestation_bundle'].name
            and subject.get('bundle_sha256') == records['attestation_bundle']['sha256'],
            'retained verification subject, workflow or saved bundle differs')
    require(receipt.get('attestation_source') == 'retained local bundles supplied with --bundle',
            'the saved bundle must have been verified against the actual package')
    scratch_parent = directory(spec.get('scratch_parent'), 'scratch_parent')
    require(os.access(scratch_parent, os.W_OK | os.X_OK), 'scratch_parent is not writable/searchable')
    return {
        'spec': spec, 'spec_sha256': hashlib.sha256(raw).hexdigest(),
        'source_revision': source, 'artifacts': artifacts,
        'package_identity': identity, 'binary_directory': binary_directory,
        'binaries': expected_binaries, 'scratch_parent': scratch_parent,
    }

#!/usr/bin/env python3
"""Extract the two verified shipping executables into a fresh Linux directory."""
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import tarfile
import tempfile

REVISION = '3e321eb98998db10019da058881cd97ea0348ef8'
EPOCH = 1796533493
ROOT = Path(__file__).resolve().parent / 'candidate-3e321eb98998'
TOP = 'cupidcoin-testnet-v1-linux-x86_64-' + REVISION[:12]
ARCHIVE = ROOT / 'node' / 'linux-x86_64' / (TOP + '.tar.gz')
OUTPUT = ROOT / 'release-package-identity.json'


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def digest(path):
    require(path.is_file() and not path.is_symlink(), 'Expected regular input: ' + str(path))
    value = hashlib.sha256()
    with path.open('rb') as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b''):
            value.update(chunk)
    return value.hexdigest()


def member_bytes(archive, name, limit):
    member = archive.getmember(TOP + '/' + name)
    require(member.isfile() and 0 < member.size <= limit, 'Unexpected package member: ' + name)
    with archive.extractfile(member) as stream:
        data = stream.read(member.size + 1)
    require(len(data) == member.size, 'Package member size changed: ' + name)
    return data


def main():
    require(not OUTPUT.exists(), 'Extraction receipt already exists; do not repeat')
    candidate = json.loads((ROOT / 'candidate-source.json').read_text())
    require(candidate['source_revision'] == REVISION and candidate['source_date_epoch'] == EPOCH
            and candidate['source_tree'] == '81e6b08b5eceb6ff1939cbd2c691c710f8669598',
            'Candidate source binding differs')
    receipt_path = ROOT / 'retained-bundle-verification.json'
    receipt = json.loads(receipt_path.read_text())
    require(receipt['source_revision'] == REVISION and receipt['source_ref'] == 'refs/heads/main'
            and receipt['deny_self_hosted_runners'] is True
            and receipt['attestation_source'] == 'retained local bundles supplied with --bundle',
            'Expected retained-bundle verification is absent')
    subjects = [row for row in receipt['subjects'] if row['file'] == ARCHIVE.name]
    require(len(subjects) == 1, 'Expected exactly one verified x86 package subject')
    subject = subjects[0]
    require(subject['signer_workflow'] == 'cupidthecat/cupidcoin/.github/workflows/testnet-packages.yml',
            'Unexpected signing workflow')
    require(digest(ARCHIVE) == subject['sha256'], 'Archive differs from signed subject')
    require(digest(ROOT / 'attestations' / subject['bundle']) == subject['bundle_sha256'],
            'Verified attestation bundle changed')
    qualification = json.loads((ROOT / 'local-x86-package-qualification.json').read_text())
    require(qualification['source_revision'] == REVISION
            and qualification['target'] == 'linux-x86_64'
            and qualification['package_layout'] == 2, 'Local package qualification differs')
    payloads = {}
    with tarfile.open(ARCHIVE, 'r:gz') as archive:
        members = archive.getmembers()
        require(len(members) <= 64 and len({row.name for row in members}) == len(members),
                'Unexpected or duplicate package members')
        info_bytes = member_bytes(archive, 'BUILD-INFO.json', 128 * 1024)
        build = json.loads(info_bytes)
        require((build['source_revision'], build['source_date_epoch'], build['target'],
                 build['profile'], build['package_layout'])
                == (REVISION, EPOCH, 'linux-x86_64', 'testnet-v1', 2),
                'Internal build identity differs')
        for name in ('cupidcoin', 'cupidcoin-history'):
            data = member_bytes(archive, 'bin/' + name, 64 * 1024 * 1024)
            expected = build['sha256']['bin/' + name]
            require(hashlib.sha256(data).hexdigest() == expected
                    == qualification['binary_sha256']['bin/' + name],
                    'Executable differs from package qualification: ' + name)
            payloads[name] = data
    require(digest(ARCHIVE) == subject['sha256'], 'Archive changed during extraction')
    directory = Path(tempfile.mkdtemp(prefix='cupid-attested-corrected-binaries-', dir='/home/LOCAL_USER'))
    binaries = {}
    for name, data in payloads.items():
        destination = directory / name
        with destination.open('xb') as stream:
            stream.write(data)
        destination.chmod(0o700)
        binaries[name] = {'sha256': digest(destination), 'bytes': destination.stat().st_size}
        require(binaries[name]['sha256'] == build['sha256']['bin/' + name],
                'Extracted executable changed')
    result = {
        'recorded_utc': datetime.now(timezone.utc).isoformat(),
        'archive': str(ARCHIVE), 'archive_sha256': subject['sha256'],
        'binary_directory': str(directory), 'binaries': binaries,
        'build_info_sha256': hashlib.sha256(info_bytes).hexdigest(), 'build_info': build,
        'attestation_verification': str(receipt_path),
        'attestation_verification_sha256': digest(receipt_path),
        'local_package_qualification_sha256': digest(ROOT / 'local-x86-package-qualification.json'),
        'extraction_control_sha256': digest(Path(__file__)),
        'extraction_scope': 'Only the two expected regular executable members were written into a fresh Linux directory; no binary was invoked.',
    }
    with OUTPUT.open('x') as stream:
        stream.write(json.dumps(result, indent=2) + '\n')
    print(json.dumps({'identity': str(OUTPUT), 'binary_directory': str(directory),
                      'binaries': binaries}, indent=2))


if __name__ == '__main__':
    main()

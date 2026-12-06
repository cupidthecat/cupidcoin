#!/usr/bin/env python3
"""Verify the completed diagnostic build and freeze one execution specification."""
import hashlib
import json
from pathlib import Path

OUT = Path(__file__).resolve().parent
BUILD_EVIDENCE = OUT.parent.parent/'winning-reorg-profile-build'
BASE = '4d3ed9ecc194ddd6a1c82a69c311ee5115038c70'
INPUT_SHA = 'fd3d303c98fa35b69201bf544d9b0ab54be38740aae840ec89f05d0b34b914b1'
CONTROLS = {
    'profile_winning_recovery.py':'898f48b49cb0429b54c8c40ef64d48f0da13cafb242096b9c3d3ebe6f9f2f7c3',
    'supervise_focused_profile.py':'4b48e6d9e70ce5e5e8c3705d4247cb60bb906dfb6d31ef1a7f649294963cb002',
    'PLAN.md':'33809fb476d7ad05558c9956917e26b56e802dab3972b6fda40d0ad496b347fd',
    'prepare_profile_inputs.py':'084d3df4e0f9473aa46fbec8c0fc892ffa7dc6f814bfc3ec4fe637899ac2247a',
}
def identity(path):
    path = Path(path)
    if not path.is_file() or path.is_symlink():
        raise RuntimeError(f'not a regular input file: {path}')
    digest = hashlib.sha256()
    with path.open('rb') as stream:
        for chunk in iter(lambda:stream.read(1024*1024),b''):
            digest.update(chunk)
    return {'path':str(path),'bytes':path.stat().st_size,'sha256':digest.hexdigest()}

def check(record):
    actual = identity(record['path'])
    if actual != record:
        raise RuntimeError(f'input identity differs: {record["path"]}')
    return actual

def main():
    record_path = BUILD_EVIDENCE/'build-record.json'
    build_identity = identity(record_path)
    build = json.loads(record_path.read_text())
    if (not build['completed'] or build['source_revision']!=BASE or
        build['build_configuration']!='Release' or any(c['returncode'] for c in build['commands'])):
        raise RuntimeError('diagnostic build did not complete as reviewed')
    if build['core']['sha256']!='595e3711cb9aec5924722013e7f1a1078b7268df0428ef7a47ca3e34c0d4d61f':
        raise RuntimeError('diagnostic core differs from the reviewed build')
    if build['instrumentation_patch']['sha256']!='ef7fc1005b90539a4bce9d44d48b484dbaec11a34d82ad293d2fd8943b65c801':
        raise RuntimeError('instrumentation patch differs from the reviewed build')
    verified = []
    for key in ('core','binary_evidence_copy','instrumentation_patch','base_archive',
                'source_manifest','source_archive'):
        verified.append(check(build[key]))
    for item in build['dependencies']+build['build_controls']+build['reviewed_changed_files']:
        verified.append(check(item))
    for command in build['commands']:
        verified.append(check(command['log']))
    controls = {}
    for name,expected in CONTROLS.items():
        item = identity(OUT/name)
        if item['sha256']!=expected:
            raise RuntimeError(f'reviewed focused control differs: {name}')
        controls[name] = item
    manifest = identity(OUT/'input-manifest.json')
    if manifest['sha256']!=INPUT_SHA:
        raise RuntimeError('reviewed input manifest differs')
    helper = identity(OUT.parent/'release-comparison'/'qualify_extended_recovery.py')
    if helper['sha256']!='e8929338745afbaf1963b0f85a3e9ddfd5a3370b06886ec5c23a31896dd4f667':
        raise RuntimeError('frozen helper changed')
    history = identity('/home/LOCAL_USER/cupid-attested-release-binaries-xuf64x5b/cupidcoin-history')
    if (history['bytes']!=9152112 or
        history['sha256']!='c0c6c9e86b2ded965686d69e7d4a676a52da32f2e6cce89a4258d5aa152f0e69'):
        raise RuntimeError('attested archive helper changed')
    metadata = [identity(BUILD_EVIDENCE/name) for name in (
        'CMakeCache.txt','compile_commands.json','build.ninja','CMakeFiles_rules.ninja',
        'CMakeFiles_CMakeConfigureLog.yaml','source-revision.txt','source-status.txt')]
    spec = {
        'purpose':'One focused diagnostic from canonical retained fixtures; preparation for final review does not authorize launch.',
        'source_revision':BASE,'build_configuration':'Release',
        'core':build['core'],'history':history,'instrumentation_patch':build['instrumentation_patch'],
        'input_manifest_sha256':INPUT_SHA,'input_manifest':manifest,
        'controls':controls,'frozen_helper':helper,'build_record':build_identity,
        'build_record_contents':build,'build_metadata':metadata,
        'verified_build_inputs':verified,
        'profile_selector':{'environment':'CUPID_REORG_PROFILE_HEIGHT','value':'3001','scope':'receiver spawn only'},
        'comparison_limits':'The instrumented target uses GCC 13.3 and locally built OpenSSL/SQLite archives; the attested shipping target uses GCC 11.4 with different dependency archive identities. This is phase attribution, not an attested shipping binary or controlled compiler/optimization comparison. Instrumentation and host scheduling can affect timing.',
        'expected_outcomes':'Input/recorder/operation/state errors remain failures. Retain every response-time miss even when all state checks complete. Require both inner and independent supervisor results; no automatic retry.',
    }
    encoded = json.dumps(spec,indent=2)+'\n'
    with (OUT/'execution-spec.json').open('x') as stream:
        stream.write(encoded)
    print(json.dumps({'execution_spec':str(OUT/'execution-spec.json'),
                      'sha256':hashlib.sha256(encoded.encode()).hexdigest(),
                      'core':spec['core'],'build_record':build_identity,
                      'verified_build_input_count':len(verified),'controls':controls}),flush=True)

if __name__ == '__main__':
    main()

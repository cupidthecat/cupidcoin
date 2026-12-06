#!/usr/bin/env python3
"""Copy two already verified public archives and closed export evidence only."""
import argparse
import gzip
import hashlib
import json
from pathlib import Path, PurePosixPath


CATALOG_SHA = '7e391f6f8226eb900359bd7950258b0bb9a1d8fc87c69592d181107309b2bec4'
SUMMARY_SHA = 'c7a744e3f380f356f42f099251c6524aaf7d2e2f3c33de39bd8155566c2e848b'
OLD_SHA = '2f8105884a2ddce5a4774a9e5065d3a36962f38f55a6e79400628351d5ddccca'
PROVIDER_SHA = '218419304c427897f415049639f9afce76d43709736684260495beacd0a8ba3e'


def sha(value):
    return hashlib.sha256(value).hexdigest()


def encoded(value):
    return (json.dumps(value,indent=2)+'\n').encode()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--evidence-root',type=Path,required=True)
    args = parser.parse_args()
    root = args.evidence_root.resolve()
    source = root/'winning-reorg-fixture-export'
    destination = Path(__file__).resolve().parent/'fixture-data'
    assert not destination.exists()
    assert sha((source/'evidence-digests.json').read_bytes()) == CATALOG_SHA
    assert sha((source/'evidence-summary.json').read_bytes()) == SUMMARY_SHA
    catalog = json.loads((source/'evidence-digests.json').read_bytes())
    assert len(catalog['files']) == 14
    for row in catalog['files']:
        name = Path(row['path'])
        assert len(name.parts) == 1 and name.name not in ('.','..')
        path = source/name
        assert path.is_file() and not path.is_symlink()
        payload = path.read_bytes()
        assert len(payload) == row['bytes'] and sha(payload) == row['sha256'], name
    result = json.loads((source/'export-result.json').read_bytes())
    supervisor = json.loads((source/'supervision-result.json').read_bytes())
    assert result['completed'] and result['passed'] and not result['failures']
    assert supervisor['passed'] and supervisor['returncode'] == 0
    assert not supervisor['timed_out'] and not supervisor['leftover_process_group']
    assert result['originals_unchanged'] and result['original_before'] == result['original_after']
    assert result['complete_provider_before'] == result['complete_provider_after']
    assert result['export_report'] == result['verify_report']
    assert result['selected_history'] == result['clone_after_history']
    old_payload = (source/'old-selected-3000.archive').read_bytes()
    assert len(old_payload) == 1871732 and sha(old_payload) == OLD_SHA
    provider = Path(result['complete_provider_after']['path'])
    assert provider.name == 'before-cycle-1.archive' and provider.is_file() and not provider.is_symlink()
    provider_payload = provider.read_bytes()
    assert len(provider_payload) == 2201471 and sha(provider_payload) == PROVIDER_SHA
    local_home = PurePosixPath(result['workdir']).parent
    assert local_home.parent == PurePosixPath('/home')
    mounted = PurePosixPath(result['public_archive_candidate']['path']).parts
    index = mounted.index('Users')
    assert mounted[1] == 'mnt' and index == 3
    mounted_home = PurePosixPath(*mounted[:index+2]).as_posix()
    windows_home = mounted[2].upper()+':\\Users\\'+mounted[index+1]
    public_windows_home = mounted[2].upper()+':\\Users\\LOCAL_USER'
    replacements = (
        ('local_home_prefix',str(local_home).encode(),b'/home/LOCAL_USER'),
        ('mounted_home_prefix',mounted_home.encode(),('/mnt/'+mounted[2]+'/Users/LOCAL_USER').encode()),
        ('windows_home_json',windows_home.replace('\\','\\\\').encode(),public_windows_home.replace('\\','\\\\').encode()),
        ('windows_home_prefix',windows_home.encode(),public_windows_home.encode()),
    )
    records = []
    destination.mkdir()
    def retain(payload,target,label,binary=False):
        original = payload
        changes = {}
        if not binary:
            for name,old,new in replacements:
                count = payload.count(old)
                if count:
                    payload = payload.replace(old,new)
                    changes[name] = count
            payload.decode()
        stored = gzip.compress(payload,compresslevel=6,mtime=0) if target.endswith('.gz') else payload
        path = destination/target
        path.parent.mkdir(parents=True,exist_ok=True)
        with path.open('xb') as output:
            output.write(stored)
        records.append({
            'source':label,'original_bytes':len(original),'original_sha256':sha(original),
            'public_path':target,'public_bytes':len(stored),'public_sha256':sha(stored),
            'decoded_public_bytes':len(payload),'decoded_public_sha256':sha(payload),
            'binary_unchanged':binary,'replacements':changes,
        })
    for row in catalog['files']:
        name = row['path']
        if name == 'old-selected-3000.archive':
            continue
        retain((source/name).read_bytes(),'evidence/'+name,'winning-reorg-fixture-export/'+name)
    for name in ('evidence-digests.json','evidence-summary.json'):
        retain((source/name).read_bytes(),'evidence/'+name,'winning-reorg-fixture-export/'+name)
    retain(old_payload,'old-selected-3000.archive.gz','winning-reorg-fixture-export/old-selected-3000.archive',True)
    retain(provider_payload,'before-cycle-1.archive.gz','public-regtest-inputs/before-cycle-1.archive',True)
    provenance = {
        'scope':'Closed clone-only export and two existing public regtest archives; no node or export was invoked by this publication copy.',
        'original_export_files_verified':14,
        'normalization':'Only listed local-path byte replacements in text. Archive contents are unchanged; gzip mtime is zero.',
        'artifacts':records,
        'excluded':['wallets and private credentials','six-file stopped database snapshot','export clone','executables'],
    }
    (destination/'provenance.json').write_bytes(encoded(provenance))
    manifest = {'files':[{'path':p.relative_to(destination).as_posix(),'bytes':p.stat().st_size,'sha256':sha(p.read_bytes())}
                         for p in sorted(destination.rglob('*')) if p.is_file()]}
    (destination/'manifest.json').write_bytes(encoded(manifest))
    print(json.dumps({'original_export_files_verified':14,'public_files':len(manifest['files']),
                      'archives':2,'old_selected_sha256':OLD_SHA,'provider_sha256':PROVIDER_SHA,
                      'node_or_export_execution':False}))


if __name__ == '__main__':
    main()

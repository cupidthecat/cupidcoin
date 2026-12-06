#!/usr/bin/env python3
"""Verify public fixture bytes and closed receipts without restoring a database."""
import gzip
import hashlib
import json
from pathlib import Path
import re


def sha(value):
    return hashlib.sha256(value).hexdigest()


def main():
    data = Path(__file__).resolve().parent/'fixture-data'
    manifest = json.loads((data/'manifest.json').read_bytes())
    names = set()
    for row in manifest['files']:
        relative = Path(row['path'])
        assert not relative.is_absolute() and '..' not in relative.parts
        path = data/relative
        assert path.is_file() and not path.is_symlink()
        payload = path.read_bytes()
        assert len(payload) == row['bytes'] and sha(payload) == row['sha256']
        names.add(relative.as_posix())
    assert names == {p.relative_to(data).as_posix() for p in data.rglob('*')
                     if p.is_file() and p.name != 'manifest.json'}
    provenance = json.loads((data/'provenance.json').read_bytes())
    catalog = json.loads((data/'evidence/evidence-digests.json').read_bytes())
    originals = {row['path']:row for row in catalog['files']}
    assert len(originals) == 14
    for row in provenance['artifacts']:
        payload = (data/row['public_path']).read_bytes()
        assert len(payload) == row['public_bytes'] and sha(payload) == row['public_sha256']
        decoded = gzip.decompress(payload) if row['public_path'].endswith('.gz') else payload
        assert len(decoded) == row['decoded_public_bytes'] and sha(decoded) == row['decoded_public_sha256']
        if row['binary_unchanged']:
            assert sha(decoded) == row['original_sha256'] and len(decoded) == row['original_bytes']
            assert not row['replacements']
        else:
            text = decoded.decode()
            assert not re.search(r"/home/(?!LOCAL_USER(?:/|['\"\\]))[^/\s'\"\\]+",text)
            assert not re.search(r"/mnt/[a-z]/Users/(?!LOCAL_USER(?:/|['\"\\]))[^/\s'\"\\]+",text)
        name = row['source'].rsplit('/',1)[1]
        if name in originals:
            assert row['original_sha256'] == originals[name]['sha256']
            assert row['original_bytes'] == originals[name]['bytes']
    result = json.loads((data/'evidence/export-result.json').read_bytes())
    supervisor = json.loads((data/'evidence/supervision-result.json').read_bytes())
    assert result['completed'] and result['passed'] and not result['failures']
    assert supervisor['passed'] and supervisor['returncode'] == 0
    assert not supervisor['timed_out'] and not supervisor['leftover_process_group']
    assert supervisor['limit_seconds'] == 180 and supervisor['elapsed_seconds'] <= 180
    assert len(result['commands']) == 2
    assert [row['label'] for row in result['commands']] == ['export','verify']
    assert all(row['returncode'] == 0 and not row['timed_out']
               and row['seconds'] <= row['limit_seconds'] for row in result['commands'])
    assert all(row['argv'][2] == 'regtest' for row in result['commands'])
    assert result['original_before'] == result['original_after'] and len(result['original_before']) == 6
    assert result['complete_provider_before'] == result['complete_provider_after'] and result['originals_unchanged']
    assert result['selected_history'] == result['clone_after_history']
    assert result['selected_history']['selected_height'] == result['selected_history']['block_records'] == 3000
    report = json.loads((data/'evidence/export.stdout').read_bytes())
    assert report == json.loads((data/'evidence/verify.stdout').read_bytes()) == result['export_report'] == result['verify_report']
    assert report['source_bound'] and report['block_records'] == 3000 and 'height' not in report
    assert report['commitment'] == '524efd5f9039876981d33302b284d2b51edf13221de1a63c0db7716fe2f670c04ed38d690bfd44bcc4c3a5d381803bcf'
    old = gzip.decompress((data/'old-selected-3000.archive.gz').read_bytes())
    provider = gzip.decompress((data/'before-cycle-1.archive.gz').read_bytes())
    assert len(old) == report['archive_bytes'] == 1871732
    assert sha(old) == result['archive']['sha256'] == '2f8105884a2ddce5a4774a9e5065d3a36962f38f55a6e79400628351d5ddccca'
    assert len(provider) == 2201471
    assert sha(provider) == result['complete_provider_after']['sha256'] == '218419304c427897f415049639f9afce76d43709736684260495beacd0a8ba3e'
    outcome = {'public_files_checked':len(names),'original_catalog_files':14,'verified_public_archives':2,
               'old_selected_records':3000,'closed_export_passed':True,'node_or_export_execution':False}
    print(json.dumps(outcome))
    return outcome


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""Catalog and reconcile closed export evidence without invoking the helper."""
from datetime import datetime
import hashlib
import json
from pathlib import Path

OUT=Path(__file__).resolve().parent
def sha(p):
    return hashlib.sha256(p.read_bytes()).hexdigest()
def span(r):
    return (datetime.fromisoformat(r['finished_utc'])-datetime.fromisoformat(r['started_utc'])).total_seconds()
inner=json.loads((OUT/'export-result.json').read_text())
outer=json.loads((OUT/'supervision-result.json').read_text())
assert inner['passed'] and inner['completed'] and not inner['failures'] and outer['passed']
assert not outer['timed_out'] and not outer['leftover_process_group'] and outer['returncode']==0
assert inner['export_report']==inner['verify_report']
assert inner['original_before']==inner['original_after']
assert inner['complete_provider_before']==inner['complete_provider_after']
assert inner['driver']['sha256']==outer['driver_sha256']==sha(OUT/'export_public_fixture.py')
assert inner['plan']['sha256']==outer['plan_sha256']==sha(OUT/'PLAN.md')
assert [c['label'] for c in inner['commands']]==['export','verify']
assert all(c['returncode']==0 and not c['timed_out'] and c['seconds']<=c['limit_seconds']
           for c in inner['commands'])
archive=OUT/'old-selected-3000.archive'
assert archive.stat().st_size==inner['public_archive_candidate']['bytes']==inner['export_report']['archive_bytes']
assert sha(archive)==inner['archive']['sha256']==inner['public_archive_candidate']['sha256']
files=[{'path':p.name,'bytes':p.stat().st_size,'sha256':sha(p)}
       for p in sorted(OUT.iterdir()) if p.is_file()]
catalog={'files':files,'scope':'Closed controls, raw command streams, results and public archive candidate.'}
with (OUT/'evidence-digests.json').open('x') as f:
    f.write(json.dumps(catalog,indent=2)+'\n')
summary={'inner_passed':True,'supervisor_passed':True,'originals_unchanged':True,
         'catalog_sha256':sha(OUT/'evidence-digests.json'),'file_count':len(files),
         'result_sha256':sha(OUT/'export-result.json'),'supervisor_sha256':sha(OUT/'supervision-result.json'),
         'archive':inner['public_archive_candidate'],'archive_commitment':inner['export_report']['commitment'],
         'selected_history':inner['selected_history'],
         'selected_height_provenance':'Read-only immutable SQL canonical-parent walk; the archive report itself does not contain height.',
         'inner_monotonic_seconds':inner['elapsed_seconds'],'inner_utc_span_seconds':span(inner),
         'supervisor_monotonic_seconds':outer['elapsed_seconds'],'supervisor_utc_span_seconds':span(outer),
         'scope':'Canonical history export from a verified clone; restores do not reproduce original SQLite/policy bytes.'}
with (OUT/'evidence-summary.json').open('x') as f:
    f.write(json.dumps(summary,indent=2)+'\n')
print(json.dumps({'summary_sha256':sha(OUT/'evidence-summary.json'),**summary},indent=2))


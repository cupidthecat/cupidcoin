#!/usr/bin/env python3
"""Compare command streams from two closed profiles; no node or database writes."""
from collections import Counter
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path

OUT = Path(__file__).resolve().parent

def identity(path):
    return {'path':str(path),'bytes':path.stat().st_size,
            'sha256':hashlib.sha256(path.read_bytes()).hexdigest()}

def inspect(folder):
    first=json.loads((folder/'supervised.stdout').read_text().splitlines()[0])
    run=folder/Path(first['workdir']).name
    result=json.loads((run/'result.json').read_text())
    events=[json.loads(line) for line in (run/'events.jsonl').read_text().splitlines()]
    ends={e['label']:e for e in events if e['kind']=='command_end'}
    boundaries={
        'preparation_complete':next(e['t'] for e in events if e['kind']=='preparation_complete'),
        'recovery_phase':next(e['t'] for e in events if e['kind']=='phase' and e['phase']=='initial-winning-recovery'),
        'live_proof':next(e['t'] for e in events if e['kind']=='live_state_verified'),
        'service_stops':[{'label':e['label'],'t':e['t']} for e in events if e['kind']=='service_stop'],
    }
    core=result['execution_spec']['core']['path']
    history=result['execution_spec']['history']['path']
    starts=[e for e in events if e['kind']=='command_start']
    commands=[]
    for e in starts:
        argv=[x.replace(first['workdir'],'$RUN') for x in e['argv']]
        argv[0]=(
            '$CORE' if e['argv'][0]==core else '$HISTORY' if e['argv'][0]==history else argv[0])
        if argv[0]=='$CORE':
            at=argv.index('--datadir')
            kind='$CORE '+argv[at+2]
            role=argv[at+1]
        elif argv[0]=='$HISTORY':
            kind='$HISTORY '+argv[1]
            role=None
        else:
            kind=argv[0]
            role=None
        if e['t']<boundaries['preparation_complete']:
            phase='preparation'
        elif e['t']<boundaries['recovery_phase']:
            phase='baseline'
        elif e['t']<boundaries['live_proof']:
            phase='initial-winning-recovery-before-live-proof'
        else:
            phase='after-live-proof'
        end=ends[e['label']]
        commands.append({'label':e['label'],'kind':kind,'role':role,'phase':phase,
                         'argv':argv,'start_t':e['t'],'end_t':end['t'],
                         'seconds':end['seconds'],'returncode':end['returncode'],
                         'stdout':identity(run/(e['label']+'.stdout')),
                         'stderr':identity(run/(e['label']+'.stderr'))})
    assert len(starts)==len(ends)==len(commands)
    assert all(c['returncode']==0 for c in commands)
    return {'result':identity(run/'result.json'),'events':identity(run/'events.jsonl'),
            'boundaries':boundaries,'commands':commands,
            'kind_counts':dict(Counter(c['kind'] for c in commands)),
            'kind_phase_counts':dict(Counter(c['kind']+' | '+c['phase'] for c in commands))}

def main():
    baseline=inspect(OUT.parent/'focused-profile')
    corrected=inspect(OUT)
    all_kinds=sorted(set(baseline['kind_counts'])|set(corrected['kind_counts']))
    changes=[{'kind':k,'baseline':baseline['kind_counts'].get(k,0),
              'corrected':corrected['kind_counts'].get(k,0),
              'difference':corrected['kind_counts'].get(k,0)-baseline['kind_counts'].get(k,0)}
             for k in all_kinds if baseline['kind_counts'].get(k,0)!=corrected['kind_counts'].get(k,0)]
    all_phases=sorted(set(baseline['kind_phase_counts'])|set(corrected['kind_phase_counts']))
    phase_changes=[{'kind_phase':k,'baseline':baseline['kind_phase_counts'].get(k,0),
                   'corrected':corrected['kind_phase_counts'].get(k,0),
                   'difference':corrected['kind_phase_counts'].get(k,0)-baseline['kind_phase_counts'].get(k,0)}
                  for k in all_phases if baseline['kind_phase_counts'].get(k,0)!=corrected['kind_phase_counts'].get(k,0)]
    result={'scope':'Read-only closed command-stream comparison; original evidence and summary files unchanged.',
            'created_utc':datetime.now(timezone.utc).isoformat(),
            'baseline':baseline,'corrected':corrected,'kind_changes':changes,'phase_changes':phase_changes}
    output=OUT/'command-comparison.json'
    with output.open('x') as stream:
        stream.write(json.dumps(result,indent=2)+'\n')
    print(json.dumps({'output':identity(output),'kind_changes':changes,'phase_changes':phase_changes,
                      'baseline_boundaries':baseline['boundaries'],'corrected_boundaries':corrected['boundaries'],
                      'changed_kind_samples':{which:[{k:v for k,v in c.items() if k not in ('stdout','stderr')}
                           for c in ([c for c in data['commands'] if c['kind'] in {x['kind'] for x in changes}][:3]+
                                     [c for c in data['commands'] if c['kind'] in {x['kind'] for x in changes}][-3:])]
                           for which,data in (('baseline',baseline),('corrected',corrected))}},indent=2))
if __name__=='__main__':
    main()


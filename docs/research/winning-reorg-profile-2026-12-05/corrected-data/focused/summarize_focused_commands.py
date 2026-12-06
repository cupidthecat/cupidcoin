#!/usr/bin/env python3
"""Compact and verify an already captured, closed command comparison."""
from collections import Counter
import hashlib
import json
from pathlib import Path

OUT=Path(__file__).resolve().parent
def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()
def main():
    source=OUT/'command-comparison.json'
    data=json.loads(source.read_text())
    baseline=data['baseline']
    corrected=data['corrected']
    ordinary=lambda v:[c for c in v['commands'] if c['kind']!='$CORE rpc-info']
    before=ordinary(baseline)
    after=ordinary(corrected)
    providers={}
    def normalized(v,label):
        event_path=Path(v['events']['path'])
        assert sha(event_path)==v['events']['sha256']
        events=[json.loads(line) for line in event_path.read_text().splitlines()]
        provider=next(e for e in events if e['kind']=='service_start' and e['label']=='reconstruction-provider')
        assert provider['endpoint'].startswith('127.0.0.1:')
        assert provider['argv'][provider['argv'].index('--listen')+1]==provider['endpoint']
        providers[label]=provider
        rows=[]
        for c in ordinary(v):
            argv=list(c['argv'])
            if c['kind']=='$CORE sync':
                assert argv[6]==provider['endpoint']
                argv[6]='$RECONSTRUCTION_PROVIDER_LOOPBACK'
            rows.append(argv)
        return rows
    assert normalized(baseline,'baseline')==normalized(corrected,'corrected')
    assert len(before)==len(after)==18
    assert data['kind_changes']==[{'kind':'$CORE rpc-info','baseline':433,'corrected':439,'difference':6}]
    assert all(c['phase']=='initial-winning-recovery-before-live-proof'
               for v in (baseline,corrected) for c in v['commands'] if c['kind']=='$CORE rpc-info')
    phases={}
    for label,v in (('baseline',baseline),('corrected',corrected)):
        polls=[c for c in v['commands'] if c['kind']=='$CORE rpc-info']
        phases[label]={'command_count':len(v['commands']),'poll_count':len(polls),
                       'poll_first_start':polls[0]['start_t'],'poll_last_end':polls[-1]['end_t'],
                       'boundaries':v['boundaries'],
                       'non_poll_commands':[{k:c[k] for k in ('label','kind','phase','start_t','end_t','argv')}
                                            for c in ordinary(v)]}
    result={
        'source':{'path':str(source),'bytes':source.stat().st_size,'sha256':sha(source)},
        'all_18_non_poll_commands_identical_after_declared_normalization':True,
        'normalization':'Only run directory, declared core/history executable path and the verified reconstruction-provider loopback port are normalized. Other arguments remain exact.',
        'reconstruction_provider_bindings':providers,
        'preparation_non_poll_commands':16,'post_live_proof_non_poll_commands':2,
        'changed_command_kind':'receiver rpc-info','baseline_polls':433,'corrected_polls':439,
        'extra_completions':6,
        'explanation':'The unchanged wait_tip helper polls rpc-info until the expected tip, with a 0.10-second pause between unsuccessful observations. All differing command counts occur in that convergence wait before live state proof. The count is observed progress/response dependent; it is not a fixed transaction or recovery-work count.',
        'other_workload_change':'None in command sequence: the 16 preparation commands and the two post-stop reopen/collection commands are identical after declared binary/run-path/provider-port normalization. No added repair or reindex command.',
        'scope':'The direct socket monitoring probes are separate event records and are not these CLI convergence polls.',
        'runs':phases}
    output=OUT/'command-comparison-summary.json'
    with output.open('x') as stream:
        stream.write(json.dumps(result,indent=2)+'\n')
    print(json.dumps({'output':str(output),'bytes':output.stat().st_size,'sha256':sha(output),
                      'non_poll_sequence_identical':True,
                      'baseline_non_poll_commands':phases['baseline']['non_poll_commands'],
                      'corrected_non_poll_commands':phases['corrected']['non_poll_commands']},indent=2))
if __name__=='__main__':
    main()


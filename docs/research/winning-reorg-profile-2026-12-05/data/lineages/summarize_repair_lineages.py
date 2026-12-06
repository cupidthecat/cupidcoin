#!/usr/bin/env python3
"""Extract a compact summary from the fixed lineage artifact; no node execution."""
import hashlib
import json
from pathlib import Path
base=Path(__file__).resolve().parent
path=base/'repair-lineage-analysis.json'
raw=path.read_bytes()
digest=hashlib.sha256(raw).hexdigest()
if digest!='b1831b4ce05d7a917ef7c63795a27d9dd06fddefcf676b6dc6f4c8ab4239d0df':
    raise AssertionError('lineage artifact changed')
data=json.loads(raw)
keys=('method','evidence_scope','source_locations','common_ancestor','old_path_blocks',
      'new_existing_path_blocks','initial_derived_tree_omissions','actual_post_tree_omissions',
      'all_post_omission_ids_match_derived','repair_count','derived_unique_repaired_blocks',
      'final_fork_actual_omitted_undo','derived_previously_validated_omitted_fork_undo',
      'omitted_fork_undo_outside_derived_repair_lineages','payloads')
summary={key:data[key] for key in keys}
summary['full_artifact']={'path':str(path),'bytes':len(raw),'sha256':digest}
summary['lineages']=[{key:value for key,value in row.items() if key!='ordered_derived_lineage'}
                     for row in data['lineages']]
output=base/'repair-lineage-summary.json'
with output.open('x') as stream:
    stream.write(json.dumps(summary,indent=2)+'\n')
print(json.dumps({'summary':str(output),'sha256':hashlib.sha256(output.read_bytes()).hexdigest(),
                  'lineages':summary['lineages']},indent=2))


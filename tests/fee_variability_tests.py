# Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
"""Check the historical fee archive offline, including its failure boundaries."""
import contextlib
import copy
import io
import json
from pathlib import Path
import runpy


def reject(rows, proofs, reason):
    try:
        study["verify"](rows, proofs)
    except ValueError as error:
        if reason in str(error):
            return
        raise AssertionError(f"unexpected rejection: {error}") from error
    raise AssertionError(f"accepted damaged archive: {reason}")


study = runpy.run_path(str(Path(__file__).resolve().parents[1] / "contrib/fee_variability.py"))
archive = study["ARCHIVE"]
rows = study["read"](archive)
proofs = json.loads((archive / "coinbases.json").read_text())
if len(rows) != 432 or len(proofs) != 11:
    raise AssertionError("wrong historical sample size")
output = io.StringIO()
with contextlib.redirect_stdout(output):
    study["report"](rows)
if output.getvalue() != (archive / "summary.txt").read_text():
    raise AssertionError("fee report differs from the recorded results")

reject(rows[1:], proofs, "block heights")
changed = copy.deepcopy(rows)
changed[1]["header"] = ("00" * 4 + "ff" * 32) + rows[1]["header"][72:]
reject(changed, proofs, "header chain")
changed = copy.deepcopy(rows)
changed[0]["fees_sats"] += 1
reject(changed, proofs, "fees and reward")
changed[0]["claimed_sats"] += 1
reject(changed, proofs, "coinbase payout")
reject(rows, proofs[:-1], "coinbase sample")
changed_proofs = copy.deepcopy(proofs)
raw = bytearray.fromhex(proofs[0]["raw"])
raw[0] ^= 1
changed_proofs[0]["raw"] = raw.hex()
reject(rows, changed_proofs, "transaction ID")
changed_proofs = copy.deepcopy(proofs)
changed_proofs[0]["merkle"][0] = "ff" * 32
reject(rows, changed_proofs, "header commitment")
print("432 headers, 11 coinbases, the published fee scenarios and seven damaged-archive cases passed")

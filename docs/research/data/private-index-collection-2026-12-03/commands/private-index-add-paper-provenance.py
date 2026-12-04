#!/usr/bin/env python3
"""Archive completed whitepaper provenance without compiling or rendering."""
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import re
import shutil

ROOT = next(parent for parent in Path(__file__).resolve().parents
            if (parent / "CMakeLists.txt").is_file() and (parent / "src/chain.cpp").is_file())
ARCHIVE = ROOT / "docs/research/data/private-index-collection-2026-12-03"
PAPER = ROOT / "build/paper"
DESTINATION = ARCHIVE / "paper"
PDF_SHA = "46cd0f3f672ddab3423891a454daa065976d8cf67a572657a9e09983706e82de"
TEX_SHA = "b9f9761a77785d6008a7d1aa7f187a482965b1aecbbfde85ddf71964a768e3fb"
EPOCH = 1796256000


def need(condition, message):
    if not condition:
        raise RuntimeError(message)


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def copy(source, destination):
    need(source.is_file() and source.suffix.lower() not in (".pdf", ".png"), f"Unexpected provenance file: {source}")
    destination.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(source, destination)
    need(sha(source) == sha(destination), f"Provenance copy differs: {destination}")


def write_json(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(value, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def diagnostic_lines(text):
    patterns = {
        "warnings": r"^(?:(?:LaTeX(?: Font)?|Package\s+[^:]+|Class\s+[^:]+)\s+Warning\b|\s*warning:)",
        "overfull_boxes": r"^Overfull \\[hv]box",
        "underfull_boxes": r"^Underfull \\[hv]box",
        "undefined_references_or_citations": r"(?:Citation|Reference).*undefined|There were undefined",
        "missing_glyphs": r"^Missing character:",
        "errors": r"^(?:!|\s*error:)",
    }
    return {name: [{"line": index, "text": line} for index, line in enumerate(text.splitlines(), 1)
                   if re.search(pattern, line, re.IGNORECASE)]
            for name, pattern in patterns.items()}


need(sha(ROOT / "docs/whitepaper.tex") == TEX_SHA, "Current TeX source differs")
need(sha(ROOT / "docs/whitepaper.pdf") == PDF_SHA, "Published PDF differs")
source_before = (PAPER / "source-before-sha256.txt").read_text().split()
need(source_before[0] == TEX_SHA and Path(source_before[1]) == ROOT / "docs/whitepaper.tex",
     "Pre-build source catalog differs")
version = (PAPER / "tectonic-version.txt").read_text().strip()
need(version == "Tectonic 0.17.0", "Tectonic version differs")
script = (ROOT / "build/finish-private-paper.sh").read_text()
need(f"SOURCE_DATE_EPOCH={EPOCH}" in script and "--only-cached" in script, "Recorded build settings differ")
render = json.loads((PAPER / "final-a/render-report.json").read_text())
need(render["pdf_sha256"] == PDF_SHA and render["tex_sha256"] == TEX_SHA and render["pages"] == 47 and
     render["baseline_pages"] == 45 and len(render["changed_pages"]) == 37, "Render provenance differs")

reviews = [
    {"reviewer": "root", "contact_sheets": ["contact-3.png", "contact-4.png"],
     "contact_pages": list(range(23, 35)), "full_page_images": [],
     "result": "No blocking visual defect; no changes requested."},
    {"reviewer": "storage_review", "contact_sheets": ["contact-1.png", "contact-2.png"],
     "contact_pages": [6, 8, 10, 11, 13, 14, 17, 18, 19, 20, 21, 22],
     "full_page_images": [6, 17, 18, 19, 20, 22],
     "review_scope": "Supplied final-a raster images; no new rendering or independent compilation.",
     "nonblocking_observations": ["A one-line paragraph opening at the bottom of page 19 continues onto page 20."],
     "result": "No blocking visual defect; no changes requested."},
    {"reviewer": "ordered_metadata", "contact_sheets": ["contact-5.png", "contact-6.png", "contact-7.png"],
     "contact_pages": list(range(35, 48)), "full_page_images": [35, 37, 38, 43, 46],
     "result": "No visual or semantic change requested; measurement prose and qualification paragraph matched the reviewed evidence."},
]
reviewed = sorted({page for review in reviews for page in review["contact_pages"]})
need(reviewed == render["changed_pages"], "Reported reviews do not cover exactly the changed pages")
builds = {}
for stage in ("final-a", "final-b"):
    directory = PAPER / stage
    need(sha(directory / "whitepaper.pdf") == PDF_SHA, f"{stage}: PDF differs")
    info = (directory / "pdfinfo.txt").read_text()
    need(re.search(r"^Pages:\s+47$", info, re.M) and
         re.search(r"^File size:\s+295562 bytes$", info, re.M), f"{stage}: PDF metadata differs")
    compile_text = (directory / "compile-output.log").read_text()
    tex_text = (directory / "whitepaper.log").read_text()
    need("using only cached resource files" in compile_text and
         "Output written on whitepaper.xdv (47 pages, 1821996 bytes)." in tex_text, f"{stage}: incomplete build log")
    diagnostics = {"compile_output": diagnostic_lines(compile_text), "tex_log": diagnostic_lines(tex_text)}
    need(not any(entries for stream in diagnostics.values() for entries in stream.values()),
         f"{stage}: build diagnostics need explicit review")
    for name in ("compile-output.log", "whitepaper.log", "pdfinfo.txt"):
        copy(directory / name, DESTINATION / stage / name)
    builds[stage] = {"pdf_sha256": PDF_SHA, "pdf_bytes": (directory / "whitepaper.pdf").stat().st_size,
                    "pages": 47, "diagnostics": diagnostics,
                    "auxiliary_rerun_notes": [line for line in compile_text.splitlines() if "Rerunning TeX" in line]}
need((PAPER / "final-a/whitepaper.pdf").read_bytes() == (PAPER / "final-b/whitepaper.pdf").read_bytes(),
     "Compiled PDFs are not byte-identical")
for name in ("tectonic-version.txt", "source-before-sha256.txt"):
    copy(PAPER / name, DESTINATION / name)
copy(PAPER / "final-a/render-report.json", DESTINATION / "render-report.json")
for name in ("finish-private-paper.sh", "render-private-paper.py"):
    copy(ROOT / "build" / name, ARCHIVE / "commands" / name)
copy(Path(__file__), ARCHIVE / "commands/private-index-add-paper-provenance.py")

provenance = {
    "schema": "cupid.private-index-collection.whitepaper.v1",
    "tectonic_version": version, "only_cached_resources": True, "source_date_epoch": EPOCH,
    "fixed_metadata_time_utc": datetime.fromtimestamp(EPOCH, timezone.utc).isoformat(),
    "metadata_time_is_not_build_time": True, "tex_sha256": TEX_SHA, "pdf_sha256": PDF_SHA,
    "source_unchanged_across_builds": True, "published_pdf_matches_final_a": True,
    "builds_byte_identical": True, "builds": builds, "pages": 47,
    "visual_review": {"basis": "Review reports from the root and named agents in the development session.",
        "changed_pages": render["changed_pages"], "changed_page_count": 37, "all_changed_pages_reviewed": True,
        "reviews": reviews, "result": "No blocking defect; no source or PDF change requested.",
        "limits": "This was an internal visual and evidence-consistency review, not independent professional security review. Review images were not duplicated in this archive."},
    "informational_messages": [
        "Tectonic used cached resources and reran TeX after an auxiliary file changed.",
        "The final TeX logs report unchanged bookmark data.",
        "Microtype used generic protrusion settings for the lmtt and cmtt font families; these are informational messages."],
    "archive_contents": "Compile logs, TeX logs, pdfinfo output, render report, version, hash catalogs and exact scripts. No duplicate PDFs or PNG pages.",
    "reproduction_limit": "Identical output was demonstrated twice with the same cached Tectonic environment and fixed epoch; cross-platform byte reproducibility was not established.",
}
write_json(DESTINATION / "provenance.json", provenance)
(ARCHIVE / "paper-source-sha256.txt").write_text(f"{TEX_SHA}  docs/whitepaper.tex\n")
(ARCHIVE / "paper-binary-sha256.txt").write_text("".join(f"{PDF_SHA}  {path}\n" for path in
    ("docs/whitepaper.pdf", "build/paper/final-a/whitepaper.pdf", "build/paper/final-b/whitepaper.pdf")))
roots = json.loads((ARCHIVE / "verification-roots.json").read_text())
roots["source"]["paper-source-sha256.txt"] = str(ROOT)
roots["binary"]["paper-binary-sha256.txt"] = str(ROOT)
write_json(ARCHIVE / "verification-roots.json", roots)
environment = json.loads((ARCHIVE / "environment.json").read_text())
environment["verification_roots_as_used"] = roots
write_json(ARCHIVE / "environment.json", environment)
summary = json.loads((ARCHIVE / "validation-summary.json").read_text())
summary["whitepaper"] = {"provenance": "paper/provenance.json", "tex_sha256": TEX_SHA, "pdf_sha256": PDF_SHA,
    "pages": 47, "tectonic_version": version, "source_date_epoch": EPOCH, "only_cached_resources": True,
    "two_builds_byte_identical": True, "published_pdf_matches": True, "source_unchanged": True,
    "warnings_errors_undefined_references_or_citations": 0, "overfull_underfull_boxes": 0,
    "changed_pages_reviewed": 37, "visual_blocking_defects_reported": 0,
    "reproducibility_scope": "Two builds in the same cached toolchain environment with the fixed epoch."}
write_json(ARCHIVE / "validation-summary.json", summary)
need(not any(path.suffix.lower() in (".pdf", ".png") for path in DESTINATION.rglob("*") if path.is_file()),
     "Paper provenance unexpectedly contains duplicate output images")
print(json.dumps({"paper_provenance_added": True, "pages": 47, "changed_pages_reviewed": 37,
                  "tex_sha256": TEX_SHA, "pdf_sha256": PDF_SHA, "build_diagnostics": "No warnings, errors, undefined references/citations or overfull/underfull boxes."}))

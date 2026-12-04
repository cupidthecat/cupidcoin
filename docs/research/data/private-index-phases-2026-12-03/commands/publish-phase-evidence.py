#!/usr/bin/env python3
"""Retain final paper provenance and prepare the complete evidence manifest."""
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess

ROOT = Path("/mnt/c/Users/imike/cupidcoin/build/private-index-phases")
ARCHIVE = ROOT / "docs/research/data/private-index-phases-2026-12-03"
FINAL = ROOT / "build/paper-layout-final"
EARLIER = ROOT / "build/paper"
PDF_SHA = "44c52c8d0fff5d600923b3b7f84a00042c31fa218f56e5e4cd8c4fabb8ccc08c"
TEX_SHA = "1b39c6e9f298be5201b054e319995e497086eff0cdeb37315da89afe96f49b50"
OLD_PDF_SHA = "46cd0f3f672ddab3423891a454daa065976d8cf67a572657a9e09983706e82de"
FIRST_PDF_SHA = "2a1b8560f60454b01f8428befc6354c85191b0fb898d50a1a7ab2cb037d9a905"
FIRST_TEX_SHA = "d855ea32683e127b59b8c8d14438eafe299950986d9b28663425a900acf63a6a"


def require(condition, message):
    if not condition:
        raise ValueError(message)


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def copy_new(source, destination):
    require(not destination.exists(), f"refusing existing evidence: {destination}")
    destination.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(source, destination)
    require(digest(source) == digest(destination), f"copied bytes differ: {destination}")


def retain_paper(source, destination):
    for name in ("tectonic-version.txt", "source-before-sha256.txt"):
        copy_new(source / name, destination / name)
    for stage in ("final-a", "final-b"):
        for name in ("compile-output.log", "whitepaper.log", "pdfinfo.txt"):
            copy_new(source / stage / name, destination / stage / name)
    copy_new(source / "final-a/render-report.json", destination / "render-report.json")


def main():
    require(digest(ROOT / "docs/whitepaper.pdf") == OLD_PDF_SHA, "published PDF changed before replacement")
    require(digest(ROOT / "docs/whitepaper.tex") == TEX_SHA, "final LaTeX source changed")
    require(digest(EARLIER / "source-before-layout.tex") == FIRST_TEX_SHA, "earlier LaTeX source changed")
    for stage in ("final-a", "final-b"):
        require(digest(FINAL / stage / "whitepaper.pdf") == PDF_SHA, "final PDF pair differs")
        require(digest(EARLIER / stage / "whitepaper.pdf") == FIRST_PDF_SHA, "earlier PDF pair differs")
        for name in ("compile-output.log", "whitepaper.log"):
            lines = (FINAL / stage / name).read_text().splitlines()
            diagnostics = [line for line in lines if
                           re.search(r"(^warning:|^error:|^!|LaTeX Warning:|Package .* Warning:|Overfull|Underfull)", line)]
            require(not diagnostics, f"paper diagnostic: {diagnostics}")
    report = json.loads((FINAL / "final-a/render-report.json").read_text())
    require(report["pdf_sha256"] == PDF_SHA and report["tex_sha256"] == TEX_SHA and
            report["baseline_pdf_sha256"] == OLD_PDF_SHA and report["pages"] == 49 and
            report["changed_pages"] == [8, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49],
            "final render identity differs")
    pages = sorted((FINAL / "final-a").glob("page-*.png"))
    require(len(pages) == 49, "incomplete rendered paper")
    layout_changes = [page.name for page in pages if digest(page) != digest(EARLIER / "final-a" / page.name)]
    require(layout_changes == ["page-38.png", "page-39.png"], "unexpected layout correction scope")
    require(digest(ARCHIVE / "comparison.json") == "5bd86932858504c2f9098b7b8ab0c20a341a4b8dbdeb430673abd72502ffa2d4",
            "reviewed comparison changed")
    require(digest(ARCHIVE / "environment.json") == "8b92a59b5b984e29ebf603c0b2168448077da264a09e91155ed9de352142efa4",
            "reviewed environment changed")
    paper = ARCHIVE / "paper"
    prior = ARCHIVE / "provenance/paper-before-layout"
    require(not paper.exists() and not prior.exists(), "paper evidence already exists")
    retain_paper(FINAL, paper)
    retain_paper(EARLIER, prior)
    for name in ("source-before-layout.tex", "finish-phase-paper-before-layout.sh", "render-phase-paper-before-layout.py"):
        copy_new(EARLIER / name, prior / name)
    for name, old_name in (("finish-phase-paper.sh", "finish-phase-paper-before-layout.sh"),
                           ("render-phase-paper.py", "render-phase-paper-before-layout.py")):
        destination = ARCHIVE / "commands" / name
        require(digest(destination) == digest(EARLIER / old_name), f"earlier command changed: {name}")
        shutil.copyfile(ROOT / "build" / name, destination)
    copy_new(ROOT / "build/phase-measurement-review.json",
             ARCHIVE / "provenance/raw-measurement-review.json")
    copy_new(Path(__file__), ARCHIVE / "commands" / Path(__file__).name)
    poppler = subprocess.run(["pdftoppm", "-v"], text=True, capture_output=True, check=True)
    (paper / "poppler-version.txt").write_text(poppler.stdout + poppler.stderr)
    proof = {
        "schema": "cupid.private-index-phase-paper.v1", "source_date_epoch": 1796256000,
        "pdf_path": "docs/whitepaper.pdf", "pdf_sha256": PDF_SHA,
        "tex_path": "docs/whitepaper.tex", "tex_sha256": TEX_SHA,
        "pages": 49, "two_final_builds_identical": True, "final_compile_diagnostics": [],
        "render_dpi": 90, "baseline_pdf_sha256": OLD_PDF_SHA,
        "changed_pages": report["changed_pages"],
        "earlier_pdf_sha256": FIRST_PDF_SHA, "earlier_tex_sha256": FIRST_TEX_SHA,
        "layout_correction_pages": [38, 39],
        "other_47_page_renders_identical_to_first_build": True,
        "visual_review": {
            "root": [8, 38, 39, 40, 41, 42], "internal_second_reader": [43, 44, 45, 46, 47, 48, 49],
            "root_final_recheck": [38, 39],
            "result": "No clipping, overlap or remaining layout defect observed.",
            "scope": "Internal visual review of rendered pages; not an independent security assessment."
        },
        "final_command": "bash build/finish-phase-paper.sh build/paper-layout-final",
        "note": "The first equation intro broke across pages. Final samepage grouping fixes that layout only."
    }
    (paper / "proof.json").write_text(json.dumps(proof, indent=2) + "\n")
    shutil.copyfile(FINAL / "final-a/whitepaper.pdf", ROOT / "docs/whitepaper.pdf")
    require(digest(ROOT / "docs/whitepaper.pdf") == PDF_SHA, "published PDF copy differs")
    files = sorted(path for path in ARCHIVE.rglob("*") if path.is_file() and path.name != "SHA256SUMS")
    require(all("__pycache__" not in path.parts for path in files), "unexpected Python cache")
    (ARCHIVE / "SHA256SUMS").write_text("".join(
        f"{digest(path)}  {path.relative_to(ARCHIVE).as_posix()}\n" for path in files))
    print(json.dumps({"status": "prepared", "files_excluding_manifest": len(files),
                      "bytes_excluding_manifest": sum(path.stat().st_size for path in files),
                      "pdf_sha256": PDF_SHA, "tex_sha256": TEX_SHA,
                      "next_gate": "Strict mapped archive verification and committed-export verification."}))


if __name__ == "__main__":
    main()

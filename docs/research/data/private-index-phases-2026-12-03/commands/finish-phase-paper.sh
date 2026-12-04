#!/usr/bin/env bash
set -euo pipefail
source_dir=/mnt/c/Users/imike/cupidcoin/build/private-index-phases
paper_relative="${1:-build/paper}"
paper_root="$source_dir/$paper_relative"
mkdir -p "$paper_root"
/mnt/c/Users/imike/cupidcoin/.deps/tectonic/tectonic --version > "$paper_root/tectonic-version.txt"
sha256sum "$source_dir/docs/whitepaper.tex" > "$paper_root/source-before-sha256.txt"
for stage in final-a final-b; do
    paper_output="$paper_root/$stage"
    test ! -e "$paper_output"
    mkdir "$paper_output"
    SOURCE_DATE_EPOCH=1796256000 /mnt/c/Users/imike/cupidcoin/.deps/tectonic/tectonic \
        --only-cached --keep-logs --outdir "$paper_output" "$source_dir/docs/whitepaper.tex" \
        > "$paper_output/compile-output.log" 2>&1
    sha256sum "$paper_output/whitepaper.pdf"
    pdfinfo "$paper_output/whitepaper.pdf" > "$paper_output/pdfinfo.txt"
done
cmp "$paper_root/final-a/whitepaper.pdf" "$paper_root/final-b/whitepaper.pdf"
sha256sum -c "$paper_root/source-before-sha256.txt"
python3 -B "$source_dir/build/render-phase-paper.py" "$paper_relative"

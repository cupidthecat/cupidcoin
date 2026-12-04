import hashlib
import json
from pathlib import Path
import subprocess
import sys
from PIL import Image, ImageDraw, ImageFont

root = Path('/mnt/c/Users/imike/cupidcoin/build/private-index-phases')
paper = root / (sys.argv[1] if len(sys.argv) == 2 else 'build/paper')
current = paper / 'final-a'
baseline = paper / 'baseline'
baseline.mkdir(parents=True, exist_ok=True)

def render(pdf, directory):
    subprocess.run(['pdftoppm', '-r', '90', '-png', str(pdf), str(directory / 'page')], check=True)
    return sorted(directory.glob('page-*.png'))

before = render(root / 'docs/whitepaper.pdf', baseline)
after = render(current / 'whitepaper.pdf', current)
digest = lambda path: hashlib.sha256(path.read_bytes()).hexdigest()
changed = [index for index, path in enumerate(after, 1)
           if index > len(before) or digest(path) != digest(before[index - 1])]
font = ImageFont.truetype('/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf', 18)
sheets = []
for first in range(0, len(changed), 6):
    pages = changed[first:first + 6]
    width, height = Image.open(after[0]).size
    sheet = Image.new('RGB', (width * 3, (height + 28) * 2), 'white')
    draw = ImageDraw.Draw(sheet)
    for position, number in enumerate(pages):
        x, y = position % 3 * width, position // 3 * (height + 28)
        draw.text((x + 12, y + 4), f'Page {number}', fill='black', font=font)
        with Image.open(after[number - 1]) as page:
            sheet.paste(page.convert('RGB'), (x, y + 28))
    target = current / f'contact-{len(sheets) + 1}.png'
    sheet.save(target)
    sheets.append(target.name)
report = {'pdf_sha256': digest(current / 'whitepaper.pdf'),
          'tex_sha256': digest(root / 'docs/whitepaper.tex'), 'pages': len(after),
          'baseline_pdf_sha256': digest(root / 'docs/whitepaper.pdf'),
          'baseline_pages': len(before), 'changed_pages': changed, 'contact_sheets': sheets}
(current / 'render-report.json').write_text(json.dumps(report, indent=2) + '\n')
print(json.dumps(report))

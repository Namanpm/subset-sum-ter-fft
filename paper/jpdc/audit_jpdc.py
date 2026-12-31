#!/usr/bin/env python3
"""Consistency audit of the JPDC manuscript package. Reads only; writes nothing.

  1  generated files equal a fresh build; source hashes equal provenance.json
  2  headline numbers re-derived from the raw records by independent code
  3  those numbers equal the values stated in the result READMEs
  4  no numeral typed into the manuscript text (numbers come from macros)
  5  abstract <= 250 words and no citation; 3-5 highlights of <= 85 characters
  6  numbers in highlights and cover letter are generated values
  7  citations, labels, figures, macros and the required declarations
  8  frozen kernel files unchanged; protected PDF/TeX files unchanged
  9  LaTeX log of the compiled PDF (if present)

Exit status 1 if any check fails. Run: python audit_jpdc.py
"""
from __future__ import annotations

import hashlib
import importlib.util
import json
import re
import statistics
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
TEX = HERE / 'manuscript_jpdc.tex'
BIB = HERE / 'references_jpdc.bib'

failures: list[str] = []
warnings: list[str] = []


def check(name: str, ok: bool, detail: str = '') -> None:
    print(f"[{'PASS' if ok else 'FAIL'}] {name}" + (f': {detail}' if detail else ''))
    if not ok:
        failures.append(name)


def warn(name: str, detail: str) -> None:
    print(f'[WARN] {name}: {detail}')
    warnings.append(name)


def sha256(p: Path) -> str:
    h = hashlib.sha256()
    with p.open('rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''):
            h.update(block)
    return h.hexdigest()


def jsonl(rel: str) -> list[dict]:
    return [json.loads(x) for x in (REPO / rel).read_text(encoding='utf-8').splitlines() if x.strip()]


def git(*args: str) -> subprocess.CompletedProcess:
    return subprocess.run(['git', *args], cwd=REPO, capture_output=True, text=True)


# ------------------------------------------------------------------ 1 build and provenance
spec = importlib.util.spec_from_file_location('build', HERE / 'build_jpdc_artifacts.py')
build = importlib.util.module_from_spec(spec)
spec.loader.exec_module(build)
R, D = build.compute()
files = build.outputs(R, D)
stale = [p.relative_to(HERE).as_posix() for p, body in files.items()
         if not p.is_file() or p.read_text(encoding='utf-8') != body]
check('generated files equal a fresh build', not stale, ', '.join(stale) or f'{len(files)} files, {len(R.items)} values')
prov = json.loads((HERE / 'generated' / 'provenance.json').read_text(encoding='utf-8'))
bad = [s['path'] for s in prov['sources'].values() if sha256(REPO / s['path']) != s['sha256']]
check('source files match provenance.json', not bad, ', '.join(bad) or f"{len(prov['sources'])} sources")
for s in prov['sources'].values():
    rel = s['path']
    if git('ls-files', '--error-unmatch', rel).returncode != 0:
        warn('source not committed', rel)
    elif git('diff', '--quiet', 'HEAD', '--', rel).returncode != 0:
        warn('source modified since HEAD', rel)
figs = sorted(re.findall(r'\\includegraphics\[[^\]]*\]\{([^}]+)\}', TEX.read_text(encoding='utf-8')))
missing = [f for f in figs if not (HERE / f).is_file()]
check('figure files exist', not missing and bool(figs), ', '.join(missing) or f'{len(figs)} figures')
V = {k: v['value'] for k, v in R.items.items()}


# ------------------------------------------------------------------ 2 independent re-derivation
def eq(name: str, macro: str, value: str) -> None:
    check(f'independent: {name}', V[macro] == value, f'\\{macro}={V[macro]} recomputed={value}')


A = 'results/arwlf-parallel/'
p3 = jsonl(A + 'phase3/n108_s0x1001_phase3.jsonl')
w = {}
for r in p3:
    w.setdefault(r['config'], []).append(r['wall_ms'])
s1, s24 = statistics.median(w['serial']) / 1e3, statistics.median(w['steal:24:all']) / 1e3
eq('strong-scaling serial median (s)', 'PthreeSerial', f'{s1:,.1f}')
eq('strong-scaling 24-thread median (s)', 'PthreeTwentyFour', f'{s24:,.1f}')
eq('strong-scaling 24-thread speedup', 'PthreeTwentyFourSpeedup', f'{s1 / s24:.2f}')
p2 = jsonl(A + 'phase2/n108_s0x1001_phase2.jsonl')
m2 = {}
for r in p2:
    m2.setdefault((r['backend'], r['threads']), []).append(r['wall_ms'])
m2 = {k: statistics.median(v) for k, v in m2.items()}
for b, mac in (('ips2ra', 'Ips'), ('abseil', 'Abseil'), ('k2', 'Ktwo'), ('hash', 'Hash')):
    eq(f'baseline {b} / ARWLF at 24 threads', f'Ptwo{mac}RatioTwentyFour', f"{m2[b, 24] / m2['arwlf', 24]:.1f}")
eq('ARWLF one-thread sample time (s)', 'PtwoArwlfOne', f"{m2['arwlf', 1] / 1e3:,.1f}")
par = jsonl(A + 'phase4a/attempts_parallel.jsonl')
ser = jsonl(A + 'phase4a/attempts_serial.jsonl')
octo = jsonl('results/arwlf/full-solve-n108-s0x8001/attempts.jsonl')
eq('October root total (h)', 'FourRootOctH', f"{sum(r['root_ms'] for r in octo) / 3.6e6:.2f}")
eq('parallel root total (h)', 'FourRootParH', f"{sum(r['root_ms'] for r in par) / 3.6e6:.2f}")
pr = {r['attempt']: r['root_ms'] for r in par}
sp = {r['attempt']: r['root_ms'] / pr[r['attempt']] for r in ser}
eq('same-session speedup, attempt 0', 'FourSpeedupZero', f'{sp[0]:.2f}')
eq('same-session speedup, attempt 31', 'FourSpeedupLast', f'{sp[31]:.2f}')
eq('same-session speedup, mean', 'FourSpeedupSame', f'{(sp[0] + sp[31]) / 2:.1f}')
check('independent: every 4a attempt NoWitnessThisAttempt',
      {r['status'] for r in par + ser + octo} == {'NoWitnessThisAttempt'} and len(par) == len(octo) == 32)
p5 = {g: jsonl(A + f'phase5/{g}.jsonl') for g in ('sparse', 'moderate', 'dense', 'skewed')}


def med5(g: str, b: str, t: int, mode: str = 'digest') -> float:
    return statistics.median(r['wall_ms'] for r in p5[g] if r['backend'] == b and r['threads'] == t and r['mode'] == mode)


eq('sparse IPS2Ra / ARWLF, 1 thread', 'PfiveSparseIpsOne', f"{med5('sparse', 'ips2ra', 1) / med5('sparse', 'arwlf', 1):.2f}")
eq('skewed Abseil / ARWLF, 24 threads', 'PfiveSkewedAbseilTwentyFour',
   f"{med5('skewed', 'abseil', 24) / med5('skewed', 'arwlf', 24):.2f}")
sk = next(r for r in p5['skewed'] if r['backend'] == 'arwlf')
blocks = round(sk['x_mean_overflow_blocks'] * 8192 * 64)
visits = sk['y_nonempty_leaves'] * blocks
mant, exp = f'{visits:.3e}'.split('e')
eq('skewed overflow visits', 'PfiveVisits', rf'\ensuremath{{{mant}\times10^{{{int(exp)}}}}}')
mant, exp = f"{visits * (sk['q_size'] / 64) / 8192:.3e}".split('e')
eq('skewed predicted overflow rows', 'PfivePredicted', rf'\ensuremath{{{mant}\times10^{{{int(exp)}}}}}')
eq('skewed recorded overflow rows', 'PfiveRecorded', f"{sk['rows'] - sk['main_rows']:,}")
roof = {(r['kernel'], r['threads']): r['median'] for r in jsonl(A + 'phase2b/hw_roofline.jsonl')}
eq('read bandwidth, 24 threads (GB/s)', 'RoofReadTwentyFour', f"{roof['read', 24]:.1f}")
eq('AVX2 scaling 1 to 24 threads', 'RoofAluScale', f"{roof['alu', 24] / roof['alu', 1]:.2f}")
duck = jsonl(A + 'phase2b/pilot_cells8.jsonl')
eq('DuckDB logical pairs (billions)', 'DuckPairsB', f"{duck[0]['logical_pairs'] / 1e9:.1f}")
pil = jsonl(A + 'pilot-n108/n108_s0x1001_pilot3.jsonl')
eq('pilot maximum build share (%)', 'PilotShareMax',
   f"{max(100 * r['sum_build_ms'] / r['sum_thread_ms'] for r in pil if 'sum_build_ms' in r):.3f}")
eq('pilot 24-thread peak (% of RAM)', 'PilotPeakPct',
   f"{100 * max(r['peak_ws_sampled_mib'] for r in pil if r['threads'] == 24) / pil[0]['physical_ram_mib']:.1f}")


# ------------------------------------------------------------------ 3 README cross-checks
def readme(rel: str) -> str:
    return (REPO / rel).read_text(encoding='utf-8')


def cross(name: str, macro: str, stated: str) -> None:
    check(f'README: {name}', V[macro] == stated, f'\\{macro}={V[macro]} README={stated}')


r2 = readme(A + 'phase2/README.md')
for label, mac in (('ARWLF', 'Arwlf'), ('IPS2Ra sort-merge', 'Ips'), ('Abseil hash join', 'Abseil'), ('K2', 'Ktwo'),
                   ('Hash join', 'Hash')):
    m = re.search(rf'^\| {re.escape(label)} \| ([\d,.]+) \(.*?\) \| ([\d,.]+) \(.*?\) \| ([\d,.]+) \(', r2, re.M)
    for t, g in zip(('One', 'Eight', 'TwentyFour'), (1, 2, 3)):
        cross(f'phase 2 {label} {t}', f'Ptwo{mac}{t}', m.group(g))
    if mac != 'Arwlf':
        m = re.search(rf'^\| {re.escape(label)} \| ([\d.]+)x \| ([\d.]+)x \| ([\d.]+)x \|', r2, re.M)
        for t, g in zip(('One', 'Eight', 'TwentyFour'), (1, 2, 3)):
            cross(f'phase 2 {label} ratio {t}', f'Ptwo{mac}Ratio{t}', m.group(g))
r3 = readme(A + 'phase3/README.md')
m = re.search(r'^\| steal 24, all \| 24 \| ([\d,.]+) \| ([\d,.]+)-([\d,.]+) \| ([\d.]+) \|', r3, re.M)
cross('phase 3 24-thread median', 'PthreeTwentyFour', m.group(1))
cross('phase 3 24-thread speedup', 'PthreeTwentyFourSpeedup', f'{float(m.group(4)):.2f}')
m = re.search(r'^\| serial \(frozen `run_arwlf`\) \| 1 \| ([\d,.]+) \|', r3, re.M)
cross('phase 3 serial median', 'PthreeSerial', m.group(1))
rb = readme(A + 'phase2b/README.md')
m = re.search(r'^\| 24 \| ([\d.]+) \([\d.]+\) \| ([\d.]+) \([\d.]+\) \| ([\d.]+) \([\d.]+\) \| ([\d.]+) \(', rb, re.M)
for mac, g in (('RoofReadTwentyFour', 1), ('RoofCopyTwentyFour', 2), ('RoofAddTwentyFour', 3), ('RoofAluTwentyFour', 4)):
    cross(f'roofline {mac}', mac, m.group(g))
for t, mac in ((1, 'DuckOne'), (8, 'DuckEight'), (24, 'DuckTwentyFour')):
    m = re.search(rf'^\| {t} +\| [\d./ ]+\| ([\d.]+) +\|', rb, re.M)
    cross(f'DuckDB median, {t} threads', mac, m.group(1))
cross('snapshot pass at 24 threads (ms)', 'RoofPassTwentyFour', re.search(r'at least\s+([\d.]+) ms at the 24-thread', rb).group(1))
r5 = readme(A + 'phase5/README.md')
for g in ('sparse', 'moderate', 'dense', 'skewed'):
    m = re.search(rf'^\| {g} \| digest \| ([\d.]+)x \| [\d.]+x \| ([\d.]+)x \| ([\d.]+)x \| [\d.]+x \| ([\d.]+)x \|', r5, re.M)
    n = g.capitalize()
    for mac, grp in ((f'Pfive{n}IpsOne', 1), (f'Pfive{n}IpsTwentyFour', 2), (f'Pfive{n}AbseilOne', 3),
                     (f'Pfive{n}AbseilTwentyFour', 4)):
        cross(f'phase 5 {mac}', mac, m.group(grp))
cross('phase 5 recorded overflow rows', 'PfiveRecorded', re.search(r'Recorded: ([\d,]+)\.', r5).group(1))


# ------------------------------------------------------------------ 4 no numerals typed into the text
tex = TEX.read_text(encoding='utf-8')
check('manuscript is ASCII', all(ord(c) < 128 for c in tex))
check('bibliography is ASCII', all(ord(c) < 128 for c in BIB.read_text(encoding='utf-8')))
pre, body = tex.split(r'\begin{document}', 1)
body = body.split(r'\end{document}', 1)[0]
PRE_OK = (r'\\documentclass\[preprint,review,12pt\]', r'\\usepackage\[T1\]\{fontenc\}', r'\\newcommand\{\\OrcidNote\}',
          r'\\newcommand\{\\ZenodoLink\}', r'\\newcommand\{\\ipsra\}', r'^%',
          r'^\\setlength\{\\emergencystretch\}\{3em\}$', r'^\\newcommand\{\\tablefont\}')  # layout only
pre_bad = [ln for ln in pre.splitlines() if re.search(r'\d', ln) and not any(re.search(p, ln) for p in PRE_OK)]
check('preamble numerals limited to options and author metadata', not pre_bad, ' | '.join(pre_bad))


def strip_comments(s: str) -> str:
    return re.sub(r'(?<!\\)%.*', '', s)


b = strip_comments(body)
math: list[str] = []


def take(m: re.Match) -> str:
    math.append(m.group(0))
    return ' MATH '


b = re.sub(r'\\begin\{(equation|align)\*?\}.*?\\end\{\1\*?\}', take, b, flags=re.S)
b = re.sub(r'(?<!\\)\$.*?(?<!\\)\$', take, b, flags=re.S)
for cmd in ('cite', 'ref', 'eqref', 'label', 'includegraphics', 'input', 'bibliography', 'bibliographystyle', 'begin',
            'end', 'url', 'nolinkurl', 'fntext', 'cortext', 'corref', 'fnref', 'ead'):
    b = re.sub(r'\\' + cmd + r'(\[[^\]]*\])?\{[^{}]*\}', ' ', b)
TEXT_OK = (r'AVX2', r'SHA-256', r'K2', r'RQ[1-5]', r'3SUM', r'IPS\\textsuperscript\{2\}Ra', r'SplitMix64', r'Opus~5\.5', r'GPT~6\.3')
t = b
for p in TEXT_OK:
    t = re.sub(p, ' ', t)
left = [m.group(0) for m in re.finditer(r'\S*\d\S*', t)]
check('no numerals typed into the manuscript text', not left, ' | '.join(left[:20]))
bad_math = [x for x in math if any(tok not in ('0', '1', '2') for tok in re.findall(r'\d+', x))]
check('math uses only the digits 0, 1 and 2 (other numbers are macros)', not bad_math, ' | '.join(bad_math[:10]))

# ------------------------------------------------------------------ 5 abstract and highlights
abstract = re.search(r'\\begin\{abstract\}(.*?)\\end\{abstract\}', tex, re.S).group(1)
check('abstract has no citation', '\\cite' not in abstract)


def expand(s: str) -> str:
    s = re.sub(r'(?<!\\)\$.*?(?<!\\)\$', ' X ', s, flags=re.S)
    s = s.replace(r'\ipsra{}', 'IPS2Ra').replace(r'\ipsra', 'IPS2Ra').replace(r'\xt{}', 'x').replace(r'\xt', 'x')
    s = re.sub(r'\\([A-Za-z]+)(\{\})?', lambda m: V.get(m.group(1), ''), s)
    s = re.sub(r'\\ensuremath\{([^{}]*(\{[^{}]*\})*[^{}]*)\}', r'\1', s)
    return re.sub(r'[~{}\\]', ' ', s)


words = [x for x in expand(abstract).split() if re.search(r'[A-Za-z0-9]', x)]
check('abstract at most 250 words', len(words) <= 250, f'{len(words)} words')
hl = [ln[2:] for ln in (HERE / 'highlights.txt').read_text(encoding='utf-8').splitlines() if ln.startswith('- ')]
check('3 to 5 highlights', 3 <= len(hl) <= 5, f'{len(hl)}')
for i, h in enumerate(hl, 1):
    check(f'highlight {i} at most 85 characters', len(h) <= 85, f'{len(h)}')

# ------------------------------------------------------------------ 6 numbers in companion texts
values = set()
for v in V.values():
    plain = re.sub(r'\\texttt\{(.*)\}', r'\1', v.replace(r'\allowbreak{}', '')).replace('\\_', '_')
    values.add(plain)
    values.update(x.strip() for x in re.split(r'--| / |, ', plain))
for name, extra in (('highlights.txt', ()), ('cover_letter.txt', (r'0009-0003-6564-0033', r'2\^w', r'IPS2Ra', r'\[a\]',
                                                                   r'\[b\]', r'\[c\]'))):
    s = (HERE / name).read_text(encoding='utf-8')
    for doi in (V['ZenodoConcept'], V['ZenodoPrevious']):
        s = s.replace(doi, ' ')
    for p in extra:
        s = re.sub(p, ' ', s)
    toks = [m.group(0).rstrip('.,') for m in re.finditer(r'\d[\d,.]*', s)]
    unknown = [x for x in toks if x not in values]
    check(f'every number in {name} is a generated value', not unknown, ', '.join(unknown))
check('cover letter carries the manuscript title',
      re.search(r'\\title\{([^}]*)\}', tex).group(1).lower() in ' '.join((HERE / 'cover_letter.txt').read_text(
          encoding='utf-8').split()).lower())

# ------------------------------------------------------------------ 7 references, labels, macros, declarations
cites = set()
for m in re.finditer(r'\\cite[tp]?\{([^}]*)\}', tex):
    cites.update(k.strip() for k in m.group(1).split(','))
keys = set(re.findall(r'@\w+\{([^,]+),', BIB.read_text(encoding='utf-8')))
check('every citation is in the bibliography', not (cites - keys), ', '.join(sorted(cites - keys)))
check('every bibliography entry is cited', not (keys - cites), ', '.join(sorted(keys - cites)))
labels = set(re.findall(r'\\label\{([^}]*)\}', tex))
refs = set(re.findall(r'\\(?:eq)?ref\{([^}]*)\}', tex))
check('every reference has a label', not (refs - labels), ', '.join(sorted(refs - labels)))
if labels - refs:
    warn('labels never referenced', ', '.join(sorted(labels - refs)))
defined = set(V) | set(re.findall(r'\\newcommand\{\\(\w+)\}', (HERE / 'generated' / 'tables.tex').read_text(
    encoding='utf-8'))) | set(re.findall(r'\\newcommand\{\\(\w+)\}', pre))
used = set(re.findall(r'\\([A-Z][A-Za-z]+)(?![A-Za-z])', body))
known = {'Loop', 'EndLoop', 'If', 'ElsIf', 'Else', 'EndIf', 'State', 'Return'}
check('every capitalised macro in the text is defined', not (used - defined - known),
      ', '.join(sorted(used - defined - known)))
decl = ['Declaration of competing interest', 'Funding', 'CRediT authorship contribution statement',
        'Data and code availability',
        'Declaration of generative AI and AI-assisted technologies in the manuscript preparation process']
pos = [tex.find(r'\section*{' + d + '}') for d in decl]
check('required declarations present', all(p >= 0 for p in pos), ', '.join(d for d, p in zip(decl, pos) if p < 0))
check('AI declaration sits immediately before the references',
      pos[-1] >= 0 and pos[-1] == max(pos) and tex.find(r'\bibliography{', pos[-1]) > pos[-1])

# ------------------------------------------------------------------ 8 frozen and protected files
d1 = git('diff', '--quiet', '--', 'ter2_root/frozen').returncode
d2 = git('diff', '--cached', '--quiet', '--', 'ter2_root/frozen').returncode
check('git diff ter2_root/frozen is empty (worktree and index)', d1 == 0 and d2 == 0)
pins = [ln.split() for ln in (REPO / 'ter2_root/frozen_root_backends.sha256').read_text(encoding='utf-8').splitlines()
        if ln.strip()]
# The pins hash LF-normalised content (as reviewer/check_build_sources.py documents); core.autocrlf
# checks the files out with CRLF.
bad = [rel for h, rel in pins
       if hashlib.sha256((REPO / rel).read_bytes().replace(b'\r\n', b'\n')).hexdigest() != h]
check('frozen files match their pinned SHA-256 (LF-normalised)', not bad, ', '.join(bad) or f'{len(pins)} files')
prot = json.loads((REPO / 'paper/qa/continuation-20261009/protected_files_before.json').read_text(encoding='utf-8'))
changed = [rel for rel, v in prot.items() if sha256(REPO / rel) != v['sha256']]
check('protected PDF/TeX files unchanged', not changed, ', '.join(changed) or f'{len(prot)} files')
cur = {p.relative_to(REPO).as_posix() for p in REPO.rglob('*')
       if p.is_file() and p.suffix.lower() in ('.pdf', '.tex') and '.git' not in p.parts}
protset = {k.replace('\\', '/') for k in prot}
added = sorted(cur - protset)
check('no protected PDF/TeX file moved or removed', not (protset - cur), ', '.join(sorted(protset - cur)))
outside = [a for a in added if not a.startswith('paper/jpdc/')]
check('new PDF/TeX files only under paper/jpdc', not outside, ', '.join(outside))
if added:
    warn('validate_docx_only.py strict mode will list these as added', f'{len(added)} files under paper/jpdc')

# ------------------------------------------------------------------ 9 compiled PDF
pdf, log = HERE / 'manuscript_jpdc.pdf', HERE / 'manuscript_jpdc.log'
if pdf.is_file() and log.is_file():
    lg = log.read_text(encoding='utf-8', errors='replace')
    newest = max(p.stat().st_mtime for p in [TEX, BIB] + [p for p in files if p.parent.name == 'generated'])
    check('compiled PDF is newer than its sources', pdf.stat().st_mtime >= newest)
    undefined = re.findall(r'(?:Reference|Citation) `[^\']+\' on page \d+ undefined', lg)
    check('no undefined references or citations in the LaTeX log', not undefined and 'There were undefined' not in lg,
          '; '.join(undefined[:5]))
    over = len(re.findall(r'Overfull \\hbox', lg))
    if over:
        warn('overfull boxes in the LaTeX log', str(over))
    pages = re.search(r'Output written on .*?\((\d+) pages', lg)
    print(f"[INFO] compiled PDF: {pages.group(1) if pages else '?'} pages")
else:
    warn('compiled PDF', 'not present')

print(f'\n{len(failures)} failed, {len(warnings)} warnings')
sys.exit(1 if failures else 0)

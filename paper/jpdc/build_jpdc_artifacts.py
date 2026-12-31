#!/usr/bin/env python3
"""Every number, table, figure and companion text of the JPDC manuscript.

Reads only recorded results (results/), pinned sources and committed project
documents; it measures nothing. Each value written to generated/numbers.tex
is listed in generated/provenance.json with its source files (SHA-256) and
its derivation. audit_jpdc.py re-derives the headline values independently
and checks the manuscript against them.

    python build_jpdc_artifacts.py               numbers, tables, companions, figures
    python build_jpdc_artifacts.py --no-figures  everything except the figures
    python build_jpdc_artifacts.py --check       compare with the files on disk, write nothing

Figures need matplotlib; everything else needs only the standard library.
"""
from __future__ import annotations

import argparse
import csv
import hashlib
import json
import re
import statistics
import sys
from datetime import datetime, timezone
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
GEN = HERE / 'generated'
FIG = HERE / 'figures'

TITLE = ('Parallel exact three-list modular joins by adaptive radix wide-leaf '
         'filtering on a hybrid multicore CPU')

_A = 'results/arwlf-parallel/'
SOURCES = {
    'P2': _A + 'phase2/n108_s0x1001_phase2.jsonl',
    'P2_README': _A + 'phase2/README.md',
    'P2_GUARD': _A + 'phase2/bench_guard_phase2.csv',
    'P2B_DUCK': _A + 'phase2b/pilot_cells8.jsonl',
    'P2B_CHECK': _A + 'phase2b/pilot_cells8_check.jsonl',
    'P2B_ROOF': _A + 'phase2b/hw_roofline.jsonl',
    'P2B_README': _A + 'phase2b/README.md',
    'P2B_GUARD': _A + 'phase2b/bench_guard_phase2b.csv',
    'P2B_ROOF_GUARD': _A + 'phase2b/bench_guard_roofline.csv',
    'P3': _A + 'phase3/n108_s0x1001_phase3.jsonl',
    'P3_README': _A + 'phase3/README.md',
    'P3_GUARD': _A + 'phase3/bench_guard_phase3.csv',
    'PILOT': _A + 'pilot-n108/n108_s0x1001_pilot3.jsonl',
    'P4A_PAR': _A + 'phase4a/attempts_parallel.jsonl',
    'P4A_SER': _A + 'phase4a/attempts_serial.jsonl',
    'P4A_PROV': _A + 'phase4a/provenance.jsonl',
    'P4A_FREEZE': _A + 'phase4a/build_freeze.json',
    'P4A_GUARD': _A + 'phase4a/bench_guard_phase4a.csv',
    'OCT_ATT': 'results/arwlf/full-solve-n108-s0x8001/attempts.jsonl',
    'OCT_PROV': 'results/arwlf/full-solve-n108-s0x8001/provenance.jsonl',
    'P5_SPARSE': _A + 'phase5/sparse.jsonl',
    'P5_MODERATE': _A + 'phase5/moderate.jsonl',
    'P5_DENSE': _A + 'phase5/dense.jsonl',
    'P5_SKEWED': _A + 'phase5/skewed.jsonl',
    'P5_README': _A + 'phase5/README.md',
    'P5_GUARD': _A + 'phase5/bench_guard_phase5.csv',
    'PLANS': 'PHASE_PLANS.txt',
    'AGENTS': 'AGENTS.md',
    'NOTES': 'paper/SUBMISSION_NOTES.md',
    'LICENSE': 'LICENSE',
    'FROZEN_HPP': 'ter2_root/frozen/ter_arwlf.hpp',
    'FROZEN_AVX2': 'ter2_root/frozen/ter_arwlf_avx2.cpp',
    'FROZEN_MR8': 'ter2_root/frozen/ter_microreport8_kernels.hpp',
    'FROZEN_SHA': 'ter2_root/frozen_root_backends.sha256',
    'DRIVER_HPP': 'ter2_root/campaign/ter_arwlf_parallel.hpp',
}
REGIMES = ('sparse', 'moderate', 'dense', 'skewed')
P5KEY = {r: 'P5_' + r.upper() for r in REGIMES}
P_SET = frozenset({13, 12, 23, 22, 11, 10, 1, 0})  # the 8 P processors (records' cpus)
FOREIGN_LIMIT = 2  # guard samples with more foreign CPU cores than this are counted and listed
TH = {1: 'One', 2: 'Two', 4: 'Four', 8: 'Eight', 12: 'Twelve', 16: 'Sixteen', 20: 'Twenty', 24: 'TwentyFour'}
METHODS = ('arwlf', 'ips2ra', 'abseil', 'k2', 'hash')
MNAME = {'arwlf': 'Arwlf', 'ips2ra': 'Ips', 'abseil': 'Abseil', 'k2': 'Ktwo', 'hash': 'Hash'}
MLABEL = {'arwlf': 'ARWLF', 'ips2ra': r'IPS\textsuperscript{2}Ra sort-merge', 'abseil': 'Abseil hash join',
          'k2': 'K2 (tiled, own)', 'hash': 'Hash join (own)'}
MPLAIN = {'arwlf': 'ARWLF', 'ips2ra': 'IPS²Ra sort-merge', 'abseil': 'Abseil hash join',
          'k2': 'K2 (tiled, own)', 'hash': 'Hash join (own)'}
RNAME = {r: r.capitalize() for r in REGIMES}


def fail(msg: str) -> None:
    raise SystemExit(f'build_jpdc_artifacts: {msg}')


# ---------------------------------------------------------------- inputs

def path(key: str) -> Path:
    return REPO / SOURCES[key]


_text_cache: dict[str, str] = {}


def text(key: str) -> str:
    if key not in _text_cache:
        p = path(key)
        if not p.is_file():
            fail(f'missing source {SOURCES[key]}')
        _text_cache[key] = p.read_text(encoding='utf-8')
    return _text_cache[key]


def jsonl(key: str) -> list[dict]:
    rows = [json.loads(line) for line in text(key).splitlines() if line.strip()]
    if not rows:
        fail(f'{SOURCES[key]}: no records')
    return rows


def jsonf(key: str) -> dict:
    return json.loads(text(key))


def guard_rows(key: str) -> list[dict]:
    return list(csv.DictReader(text(key).splitlines()))


def one(values, what: str):
    s = set(values)
    if len(s) != 1:
        fail(f'{what}: expected one value, found {sorted(map(str, s))}')
    return next(iter(s))


def find(key: str, pattern: str, group: int = 1) -> str:
    hits = list(re.finditer(pattern, text(key)))
    if len(hits) != 1:
        fail(f'{SOURCES[key]}: {len(hits)} matches for {pattern!r}')
    return hits[0].group(group)


def need(cond: bool, msg: str) -> None:
    if not cond:
        fail(msg)


def utc(s: str) -> datetime:
    return datetime.strptime(s, '%Y-%m-%dT%H:%M:%SZ').replace(tzinfo=timezone.utc)


median = statistics.median


# ---------------------------------------------------------------- formatting

def fx(x: float, d: int) -> str:
    return f'{x:,.{d}f}'


def fi(n: int) -> str:
    return f'{n:,}'


def rng(lo: float, hi: float, d: int) -> str:
    a, b = fx(lo, d), fx(hi, d)
    return a if a == b else f'{a}--{b}'


def sci(x: float, d: int) -> str:
    mant, exp = f'{x:.{d}e}'.split('e')
    return rf'\ensuremath{{{mant}\times10^{{{int(exp)}}}}}'


def tt(s: str) -> str:
    """Typewriter text that may break after an underscore or a hyphen."""
    body = s.replace('\\', r'\textbackslash{}').replace('#', r'\#')
    body = body.replace('_', r'\_\allowbreak{}').replace('-', r'-\allowbreak{}')
    return r'\texttt{' + body + '}'


def short(commit: str) -> str:
    need(re.fullmatch(r'[0-9a-f]{40}', commit) is not None, f'bad commit {commit}')
    return commit[:7]


# ---------------------------------------------------------------- registry

class Registry:
    """Macro name -> value, with the sources and the derivation of each."""

    def __init__(self) -> None:
        self.items: dict[str, dict] = {}

    def put(self, name: str, value, sources, how: str) -> str:
        if not re.fullmatch(r'[A-Za-z]+', name):
            fail(f'bad macro name {name!r}')
        if name in self.items:
            fail(f'macro {name} defined twice')
        for s in sources:
            if s not in SOURCES:
                fail(f'{name}: unknown source {s}')
        self.items[name] = {'value': str(value), 'sources': sorted(set(sources)), 'how': how}
        return str(value)

    def v(self, name: str) -> str:
        return self.items[name]['value']


def guard_stats(key: str, pattern: str) -> dict:
    """Guard samples taken while a benchmark matching pattern ran."""
    rows = guard_rows(key)
    act = [r for r in rows if re.search(pattern, r['benchmarks'] or '')]
    need(bool(act), f'{SOURCES[key]}: no active samples')
    f = [float(r['foreign_cpu_cores']) for r in act]
    return {
        'all': len(rows), 'active': len(act),
        'ac_off_all': sum(r['on_ac'] != '1' for r in rows),
        'ac_off_active': sum(r['on_ac'] != '1' for r in act),
        'aff_failed': sum(int(r['affinity_failed'] or 0) for r in act),
        'foreign_median': median(f), 'foreign_mean': statistics.fmean(f), 'foreign_max': max(f),
        'over2': sum(x > FOREIGN_LIMIT for x in f), 'first': act[0]['utc'], 'last': act[-1]['utc'],
    }


# ---------------------------------------------------------------- host and constants

def host_and_constants(R: Registry, D: dict) -> None:
    src = ['P2', 'P3', 'PILOT', 'P2B_DUCK'] + list(P5KEY.values())
    rows = [r for k in src for r in jsonl(k)]
    R.put('PCores', one((r['p_processors'] for r in rows), 'p_processors'), src, 'p_processors in every record')
    R.put('ECores', one((r['e_processors'] for r in rows), 'e_processors'), src, 'e_processors in every record')
    R.put('LogicalCPUs', int(R.v('PCores')) + int(R.v('ECores')), src, 'p_processors + e_processors')
    ram = one((r['physical_ram_mib'] for r in rows + jsonl('P2B_ROOF')), 'physical_ram_mib')
    D['ram'] = ram
    R.put('RamMiB', fi(ram), src + ['P2B_ROOF'], 'physical_ram_mib in every record')
    main = [r['main_thread_cpu'] for k in ('P2', 'P3', 'PILOT') + tuple(P5KEY.values()) for r in jsonl(k)]
    main += [r['pinned_cpu'] for k in ('P4A_PAR', 'P4A_SER') for r in jsonl(k)]
    R.put('MainCPU', one(main, 'main thread CPU'), ['P2', 'P3', 'PILOT', 'P4A_PAR', 'P4A_SER'] + list(P5KEY.values()),
          'main_thread_cpu / pinned_cpu in every record of Phases 1b-5')
    cpu = re.sub(r'\((?:R|TM)\)', '', jsonf('P4A_FREEZE')['cpu'])
    R.put('HostCPU', re.sub(r'\s+', ' ', cpu).strip(), ['P4A_FREEZE'], 'build_freeze.json cpu, (R)/(TM) removed')
    comp = {r['compiler'] for k in ('P2', 'P3', 'P2B_DUCK', 'P2B_ROOF') + tuple(P5KEY.values()) for r in jsonl(k)}
    ver = set()
    for c in comp:
        m = re.fullmatch(r'MSVC (\d\d)(\d\d)\d{5}', c)  # _MSC_FULL_VER: major, minor, build
        need(m is not None, f'compiler {c!r}')
        ver.add(f'{m.group(1)}.{m.group(2)}')
    R.put('MsvcVersion', one(ver, 'MSVC major.minor'), ['P2', 'P3', 'P2B_DUCK', 'P2B_ROOF'] + list(P5KEY.values()),
          'compiler _MSC_FULL_VER, major.minor')
    lib = [r for k in ('P2',) + tuple(P5KEY.values()) for r in jsonl(k)]
    R.put('AbseilVersion', one((r['abseil'] for r in lib), 'abseil'), ['P2'] + list(P5KEY.values()), 'abseil field')
    R.put('IpsCommit', one((r['ips2ra'][:7] for r in lib), 'ips2ra'), ['P2'] + list(P5KEY.values()), 'ips2ra commit, 7 hex')
    R.put('IpsPatch', tt(one((r['ips2ra_patch'] for r in lib), 'ips2ra_patch')), ['P2'] + list(P5KEY.values()),
          'ips2ra_patch field')
    R.put('TbbVersion', one((r['onetbb'] for r in lib), 'onetbb').lstrip('v'), ['P2'] + list(P5KEY.values()), 'onetbb')
    p5s = list(P5KEY.values())
    R.put('MemLimitMiB', fi(one((r['memory_limit_mib'] for r in lib), 'memory_limit_mib')), ['P2'] + p5s,
          'memory_limit_mib (process job ceiling)')
    R.put('WsSampleMs', one((r['ws_sample_ms'] for r in lib), 'ws_sample_ms'), ['P2'] + p5s, 'working-set sampling')
    dv = one((r['duckdb_version'] for r in jsonl('P2B_DUCK')), 'duckdb_version')
    R.put('DuckVersion', re.match(r'v(\d+\.\d+\.\d+)', dv).group(1), ['P2B_DUCK'], 'duckdb_version, number only')

    # Kernel and driver constants from the pinned sources.
    leaf = int(find('FROZEN_HPP', r'kLeafBits = (\d+)U;'))
    lanes = int(find('FROZEN_HPP', r'kPacket = (\d+)U;'))
    chunks = int(find('FROZEN_HPP', r'kChunks = (\d+)U;'))
    words = int(find('FROZEN_HPP', r'std::uint32_t word\[kChunks\]\[(\d+)\];'))
    split = int(find('FROZEN_MR8', r'kSplitBits = (\d+)U;'))
    R.put('LeafBits', leaf, ['FROZEN_HPP'], 'kLeafBits')
    R.put('Leaves', fi(1 << leaf), ['FROZEN_HPP'], '1 << kLeafBits')
    R.put('Lanes', lanes, ['FROZEN_HPP'], 'kPacket (lanes per row)')
    R.put('Chunks', chunks, ['FROZEN_HPP'], 'kChunks (8-bit chunks of the 32-bit mid)')
    R.put('ChunkBits', words * 32, ['FROZEN_HPP'], 'LeafTables word[kChunks][8] x 32 bits per chunk map')
    R.put('LeafTableBytes', chunks * words * 4, ['FROZEN_HPP'], 'sizeof LeafTables = kChunks x 8 x 4 bytes')
    need((1 << leaf) * chunks * words * 4 == 1 << 20, 'Y filter table is not 1 MiB')
    R.put('YTableMiB', ((1 << leaf) * chunks * words * 4) >> 20, ['FROZEN_HPP'], 'leaves x sizeof LeafTables / 2^20')
    R.put('MidBits', find('FROZEN_HPP', r'const std::uint(\d+)_t\* x_lo = nullptr;'), ['FROZEN_HPP'],
          'RowSweep::x_lo element width (mid & 0xFFFF lanes)')
    R.put('FamilyBits', split, ['FROZEN_MR8'], 'kSplitBits')
    R.put('Families', 1 << split, ['FROZEN_MR8'], 'kSplitRadix = 1 << kSplitBits')
    R.put('Cells', fi((1 << split) ** 2), ['FROZEN_MR8'], 'families squared')
    R.put('ReplayPieces', find('DRIVER_HPP', r'kReplayPieces = (\d+)U;'), ['DRIVER_HPP'], 'kReplayPieces')
    R.put('ClaimRule', find('DRIVER_HPP', r'kStealClaimRule = (\d+)U;'), ['DRIVER_HPP'], 'kStealClaimRule')
    lines = text('FROZEN_AVX2').splitlines()
    start = [i + 1 for i, ln in enumerate(lines) if ln.strip().startswith('// Overflow: the 16-lane blocks')]
    end = [i for i, ln in enumerate(lines) if ln.strip() == 'return tested;']
    need(len(start) == 1 and len(end) == 1, 'overflow loop not found')
    R.put('OverflowLines', f'{start[0]}--{end[0]}', ['FROZEN_AVX2'], 'comment line to the line before return tested;')
    frozen = [ln for ln in text('FROZEN_SHA').splitlines() if ln.strip()]
    R.put('FrozenFiles', len(frozen), ['FROZEN_SHA'], 'lines of frozen_root_backends.sha256')
    topo = re.search(r'topology `(\d+) -> (\d+) -> (\d+) -> (\d+)`', text('AGENTS'))
    need(topo is not None, 'TER topology not in AGENTS.md')
    for name, g in zip(('TopoLthree', 'TopoLtwo', 'TopoLone', 'TopoLzero'), topo.groups()):
        R.put(name, g, ['AGENTS'], 'AGENTS.md implemented topology')
    lo, hi = re.search(r'(\d+) <= w <= (\d+)', text('PLANS')).groups()
    R.put('WidthMin', lo, ['PLANS'], 'Phase 5 supported widths')
    R.put('WidthMax', hi, ['PLANS'], 'Phase 5 supported widths')
    R.put('HighBitsMax', int(hi) - 64, ['PLANS'], 'WidthMax - 64')
    R.put('Licence', find('LICENSE', r'\A(\w+) License'), ['LICENSE'], 'LICENSE first line')
    R.put('AnchorN', find('PLANS', r'ter_arwlf_parallel_anchor \(n=(\d+) snapshot'), ['PLANS'], 'Phase 1 anchor root')
    R.put('RangeWordBits', find('DRIVER_HPP', r'One lock-free\s*//\s*(\d+)-bit word per thread'), ['DRIVER_HPP'],
          'Steal range word width')
    wb, fb = re.search(r'W = min\(w, (\d+)\) - (\d+)', text('PLANS')).groups()
    need(int(fb) == split, 'family bits differ')
    R.put('WordBits', wb, ['PLANS'], 'key word width in W = min(w, 64) - 6')
    R.put('DispatcherGate', find('PLANS', r'admits ARWLF at <= 1/(\d+)\)'), ['PLANS'], 'dispatcher packet gate, 1/x')
    R.put('TerLeafEntries', find('PLANS', r'TER Phase 2 sample had about (\d+) per leaf'), ['PLANS'],
          'X entries per leaf on the TER sample')
    R.put('PfiveLeafEntries', find('PLANS', r'about (\d+) X entries per leaf'), ['PLANS'], 'X entries per leaf, Phase 5')
    doi = re.search(r'Zenodo DOI (10\.5281/zenodo\.\d+) \(concept DOI (10\.5281/zenodo\.\d+)\)', text('NOTES'))
    need(doi is not None, 'Zenodo DOIs not found')
    R.put('ZenodoPrevious', doi.group(1), ['NOTES'], 'previous Zenodo version DOI')
    R.put('ZenodoConcept', doi.group(2), ['NOTES'], 'Zenodo concept DOI')

    # Fixed schedule of every ARWLF run (driver records).
    arw = [r for k in ('P2',) + tuple(P5KEY.values()) for r in jsonl(k) if r['backend'] == 'arwlf']
    arw += [r for r in jsonl('P3') if r['config'] != 'serial'] + jsonl('P4A_PAR')
    need(one((r['schedule'] for r in arw), 'schedule') == 'steal', 'schedule not steal')
    R.put('Grain', one((r['grain'] for r in arw), 'grain'), ['P2', 'P3', 'P4A_PAR'] + list(P5KEY.values()), 'grain')
    R.put('StealBatches', one((r['steal_batches'] for r in arw), 'steal_batches'),
          ['P2', 'P3', 'P4A_PAR'] + list(P5KEY.values()), 'steal_batches')
    need(str(one((r['steal_claim_rule'] for r in arw), 'claim rule')) == R.v('ClaimRule'), 'claim rule differs')


# ---------------------------------------------------------------- pilot 3

PILOT_CFGS = ('serial', 'steal:8:p', 'steal:24:all', 'steal:24:all:1:16', 'steal:24:all:1:4',
              'dynamic:24:all:4', 'static:24:all')
PILOT_LABEL = {'serial': 'Frozen serial', 'steal:8:p': 'Steal, 8 P', 'steal:24:all': 'Steal (batches 8), 24',
               'steal:24:all:1:16': 'Steal (batches 16), 24', 'steal:24:all:1:4': 'Steal (batches 4), 24',
               'dynamic:24:all:4': 'Dynamic (grain 4), 24', 'static:24:all': 'Static, 24'}


def pilot(R: Registry, D: dict) -> None:
    rows = jsonl('PILOT')
    need(len(rows) == 28 and all(r['status'] == 'Completed' and r['exact'] is True for r in rows), 'pilot 3 records')
    need({r['config'] for r in rows} == set(PILOT_CFGS), 'pilot configs')
    R.put('PilotRecords', len(rows), ['PILOT'], 'records')
    R.put('PilotRepeats', one((sum(1 for x in rows if x['config'] == r['config'] and x['mode'] == r['mode'])
                               for r in rows), 'pilot repeats'), ['PILOT'], 'records per configuration and pass')
    st24 = [r['steals'] for r in rows if r['config'] == 'steal:24:all']
    R.put('PilotSteals', rng(min(st24), max(st24), 0), ['PILOT'], 'steals per steal:24:all run')
    R.put('PilotCommit', short(one((r['git_commit'] for r in rows), 'commit')), ['PILOT'], 'git_commit')
    R.put('PilotDirty', one((r['git_dirty_at_configure'] for r in rows), 'dirty'), ['PILOT'], 'git_dirty_at_configure')
    m = re.search(r'committed unchanged as (\w+) / (\w+)', text('PLANS'))
    need(m is not None, 'pilot source commits')
    R.put('PilotSourceCommits', f'{m.group(1)}/{m.group(2)}', ['PLANS'], 'Pilot 3 caveat in PHASE_PLANS.txt')
    par = [r for r in rows if r['config'] != 'serial']
    share = [100 * r['sum_build_ms'] / r['sum_thread_ms'] for r in par]
    R.put('PilotShareMax', fx(max(share), 3), ['PILOT'], 'max over parallel records of 100 sum_build_ms / sum_thread_ms')
    s24 = [100 * r['sum_build_ms'] / r['sum_thread_ms'] for r in par if r['config'] == 'steal:24:all']
    R.put('PilotShareSteal', rng(min(s24), max(s24), 3), ['PILOT'], 'steal:24:all build share, min--max')
    peak = max(r['peak_ws_sampled_mib'] for r in rows if r['threads'] == 24)
    R.put('PilotPeakMiB', fx(peak, 0), ['PILOT'], 'max peak_ws_sampled_mib, 24 threads')
    R.put('PilotPeakPct', fx(100 * peak / D['ram'], 1), ['PILOT'], 'peak / physical_ram_mib')
    R.put('PilotShareThreshold', find('PLANS', r'per-thread wall\) is at least (\d+)%'), ['PLANS'], 'decision rule')
    R.put('PilotRamThreshold', find('PLANS', r'exceeds\s+(\d+)% of physical RAM'), ['PLANS'], 'decision rule')
    R.put('PilotFans', find('PLANS', r'CPU fans about (\d+-\d+) %').replace('-', '--'), ['PLANS'], 'Pilot 3 host note')
    R.put('PilotPackageC', find('PLANS', r'package held\s+near (\d+-\d+) C').replace('-', '--'), ['PLANS'],
          'Pilot 3 host note')
    m = re.search(r'P-core mean was (\d\.\d)-(\d\.\d) GHz and the E-core mean (\d\.\d)-(\d\.\d) GHz', text('PLANS'))
    need(m is not None, 'pilot clocks')
    R.put('PilotPGHz', f'{m.group(1)}--{m.group(2)}', ['PLANS'], 'Pilot 3 guard: P-core mean clock, 24 threads')
    R.put('PilotEGHz', f'{m.group(3)}--{m.group(4)}', ['PLANS'], 'Pilot 3 guard: E-core mean clock, 24 threads')
    R.put('PilotSoloGHz', find('PLANS', r'CPU 13 about (\d\.\d+) GHz in serial'), ['PLANS'], 'Pilot 3 guard: CPU 13 serial')
    m = re.search(r'CPU 23 (\d\.\d+) GHz, CPU 13\s+(\d\.\d+) GHz', text('PLANS'))
    need(m is not None, 'one-core clocks')
    R.put('ClockCoreTwentyThree', m.group(1), ['PLANS'], 'CPU 23 clock, one core loaded (2026-12-10)')
    R.put('ClockCoreThirteen', m.group(2), ['PLANS'], 'CPU 13 clock, one core loaded (2026-12-10)')
    table = []
    for c in PILOT_CFGS:
        for mode in ('digest', 'witness'):
            g = [r for r in rows if r['config'] == c and r['mode'] == mode]
            need(len(g) == 2, f'pilot {c} {mode}')
            w = [r['wall_ms'] / 1000 for r in g]
            row = {'cfg': c, 'mode': mode, 'wall': (min(w), max(w)), 'speedup': None, 'slow': None, 'ybuilds': None}
            if c != 'serial':
                sp = [r['speedup'] for r in g]
                row['speedup'] = (min(sp), max(sp))
                sl = [100 * (r['slowest_thread_ms'] / r['mean_thread_ms'] - 1) for r in g]
                row['slow'] = (min(sl), max(sl))
                yb = [r['y_builds'] for r in g]
                row['ybuilds'] = (min(yb), max(yb))
            table.append(row)
    D['pilot'] = table
    sw_ = [x for r in table if r['cfg'] == 'serial' for x in r['wall']]
    R.put('PilotSerial', rng(min(sw_), max(sw_), 1), ['PILOT'], 'frozen serial wall s, both passes, min--max')
    st = [r for r in table if r['cfg'] == 'static:24:all']
    R.put('PilotStaticDigest', rng(*next(r for r in st if r['mode'] == 'digest')['speedup'], 1), ['PILOT'],
          'static:24:all digest speedup min--max')
    R.put('PilotStaticWitness', rng(*next(r for r in st if r['mode'] == 'witness')['speedup'], 1), ['PILOT'],
          'static:24:all witness speedup min--max')
    sw = next(r for r in st if r['mode'] == 'witness')['slow']
    R.put('PilotStaticWitnessSlow', rng(sw[0], sw[1], 1), ['PILOT'], 'static witness slowest above mean, %')
    s8 = next(r for r in table if r['cfg'] == 'steal:24:all' and r['mode'] == 'digest')
    R.put('PilotStealDigest', rng(*s8['speedup'], 1), ['PILOT'], 'steal:24:all digest speedup min--max')
    R.put('PilotAltBatches', one((r['steal_batches'] for r in rows if r['config'] == 'steal:24:all:1:16'), 'batches'),
          ['PILOT'], 'steal_batches of the steal:24:all:1:16 configuration')
    R.put('PilotDynamicGrain', one((r['grain'] for r in rows if r['config'] == 'dynamic:24:all:4'), 'dynamic grain'),
          ['PILOT'], 'grain of the dynamic:24:all:4 configuration')


# ---------------------------------------------------------------- phase 3

P3_CFGS = ('serial', 'steal:1:p', 'steal:2:p', 'steal:4:p', 'steal:8:p', 'steal:12:all', 'steal:16:all',
           'steal:20:all', 'steal:24:all')


def phase3(R: Registry, D: dict) -> None:
    rows = jsonl('P3')
    need(len(rows) == 27 and all(r['status'] == 'Completed' and r['exact'] is True for r in rows), 'phase 3 records')
    R.put('PthreeRecords', len(rows), ['P3'], 'records')
    R.put('PthreeCommit', short(one((r['git_commit'] for r in rows), 'commit')), ['P3'], 'git_commit')
    need(one((r['git_dirty_at_configure'] for r in rows), 'dirty') == 0, 'phase 3 dirty')
    R.put('PthreeRows', fi(one((r['rows'] for r in rows), 'rows')), ['P3'], 'AVX2 rows, equal in every record')
    n_ = one((r['n'] for r in rows), 'n')
    w_ = one((r['Q'] for r in rows), 'w')
    R.put('TerW', w_, ['P3'], 'quotient width w of the n=108 root (record field Q)')
    R.put('TerResidual', one((r['W'] for r in rows), 'W'), ['P3'], 'residual bits W')
    R.put('TerRone', n_ - w_, ['P3'], 'inherited modulus exponent r1 = n - w')
    R.put('TerRoot', tt(one((r['root'] for r in rows), 'root')), ['P3'], 'root snapshot name')
    R.put('PthreeFirst', min(r['utc'] for r in rows)[:10], ['P3'], 'first record date (UTC)')
    R.put('PthreeLast', max(r['utc'] for r in rows)[:10], ['P3'], 'last record date (UTC)')
    by = {c: sorted(r['wall_ms'] / 1000 for r in rows if r['config'] == c) for c in P3_CFGS}
    need(all(len(v) == 3 for v in by.values()), 'phase 3 repeats')
    R.put('PthreeRepeats', 3, ['P3'], 'records per configuration')
    R.put('PthreeConfigs', len(P3_CFGS), ['P3'], 'configurations')
    thr = {c: one((r['threads'] for r in rows if r['config'] == c), c) for c in P3_CFGS}
    serial = median(by['serial'])
    R.put('PthreeSerial', fx(serial, 1), ['P3'], 'median serial wall_ms / 1000')
    R.put('PthreeSerialRange', rng(by['serial'][0], by['serial'][2], 1), ['P3'], 'serial min--max')
    table, spreads = [], []
    for c in P3_CFGS:
        w = by[c]
        md = median(w)
        sp, t = serial / md, thr[c]
        table.append({'cfg': c, 'threads': t, 'med': md, 'lo': w[0], 'hi': w[2], 'sp': sp, 'sp_lo': serial / w[2],
                      'sp_hi': serial / w[0], 'eff': sp / t})
        spreads.append(((w[2] - w[0]) / md * 100, t))
        if c != 'serial':
            R.put(f'Pthree{TH[t]}', fx(md, 1), ['P3'], f'median wall, {c}')
            R.put(f'Pthree{TH[t]}Range', rng(w[0], w[2], 1), ['P3'], f'min--max wall, {c}')
            R.put(f'Pthree{TH[t]}Speedup', fx(sp, 2), ['P3'], f'serial median / {c} median')
            R.put(f'Pthree{TH[t]}Eff', fx(sp / t, 2), ['P3'], f'speedup / threads, {c}')
    D['p3'] = table
    worst = max(spreads)
    R.put('PthreeMaxSpread', fx(worst[0], 1), ['P3'], '(max - min) / median, largest configuration')
    R.put('PthreeMaxSpreadThreads', worst[1], ['P3'], 'threads of that configuration')
    g = guard_rows('P3_GUARD')
    R.put('PthreeAcOff', sum(r['on_ac'] != '1' for r in g), ['P3_GUARD'], 'guard samples with on_ac != 1')
    D['p3_serial'] = serial


# ---------------------------------------------------------------- phase 2

def phase2(R: Registry, D: dict) -> None:
    rows = jsonl('P2')
    need(len(rows) == 45 and all(r['status'] == 'Completed' and r['exact'] is True for r in rows), 'phase 2 records')
    R.put('PtwoRecords', len(rows), ['P2'], 'records')
    R.put('PtwoCommit', short(one((r['git_commit'] for r in rows), 'commit')), ['P2'], 'git_commit')
    need(one((r['git_dirty_at_configure'] for r in rows), 'dirty') == 0, 'phase 2 dirty')
    need(one((r['mode'] for r in rows), 'mode') == 'digest', 'phase 2 mode')
    R.put('PtwoCells', one((r['cells'] for r in rows), 'cells'), ['P2'], 'cells per record')
    R.put('PtwoPairs', fi(one((r['logical_pairs'] for r in rows), 'pairs')), ['P2'], 'logical_pairs')
    R.put('PtwoSampleSeed', one((r['sample_seed'] for r in rows), 'seed'), ['P2'], 'sample_seed')
    R.put('PtwoSampleRule', tt(one((r['sample_rule'] for r in rows), 'rule')), ['P2'], 'sample_rule')
    ratio = one((r['sample_mean_cost'] for r in rows), 'cost') / one((r['whole_mean_cost'] for r in rows), 'cost')
    R.put('PtwoCostRatio', fx(ratio, 5), ['P2'], 'sample_mean_cost / whole_mean_cost')
    R.put('PtwoResidue', one((r['residue_exact'] for r in rows), 'residue'), ['P2'], 'residue_exact')
    walls = {(m, t): sorted(r['wall_ms'] / 1000 for r in rows if r['backend'] == m and r['threads'] == t)
             for m in METHODS for t in (1, 8, 24)}
    need(all(len(v) == 3 for v in walls.values()), 'phase 2 repeats')
    R.put('PtwoRepeats', 3, ['P2'], 'records per method and thread count')
    R.put('OneThread', min(r['threads'] for r in rows), ['P2'], 'smallest thread count measured')
    R.put('PtwoMethods', len(METHODS), ['P2'], 'methods')
    med = {k: median(v) for k, v in walls.items()}
    for m in METHODS:
        for t in (1, 8, 24):
            R.put(f'Ptwo{MNAME[m]}{TH[t]}', fx(med[m, t], 1), ['P2'], f'median wall s, {m} {t} threads')
            if m != 'arwlf':
                R.put(f'Ptwo{MNAME[m]}Ratio{TH[t]}', fx(med[m, t] / med['arwlf', t], 1), ['P2'],
                      f'median {m} / median ARWLF, {t} threads')
        for t in (8, 24):
            R.put(f'Ptwo{MNAME[m]}Speedup{TH[t]}', fx(med[m, 1] / med[m, t], 2), ['P2'], f'{m} 1-thread / {t}-thread')
    spreads = [((v[2] - v[0]) / median(v) * 100, k) for k, v in walls.items()]
    worst = max(spreads)
    R.put('PtwoMaxSpread', fx(worst[0], 1), ['P2'], 'largest (max-min)/median')
    D['p2'] = {'walls': walls, 'med': med}
    # Consistency with the Phase 3 one-thread driver on the full root, scaled by cells.
    p3one = median(r['wall_ms'] / 1000 for r in jsonl('P3') if r['config'] == 'steal:1:p')
    scaled = p3one * int(R.v('PtwoCells')) / int(R.v('Cells').replace(',', ''))
    R.put('PtwoScaledPthree', fx(scaled, 1), ['P2', 'P3', 'FROZEN_MR8'], 'Phase 3 steal:1:p median x 64/4096')
    R.put('PtwoConsistency', fx(abs(med['arwlf', 1] - scaled) / scaled * 100, 1), ['P2', 'P3'], 'relative gap, %')
    # Throughput capacity from per-thread telemetry (ARWLF).
    arw = [r for r in rows if r['backend'] == 'arwlf']
    solo = median(r['rows'] / r['wall_ms'] for r in arw if r['threads'] == 1)
    one_wall = med['arwlf', 1] * 1000
    need(one((r['thread_cpu'][0] for r in arw if r['threads'] == 1), 'solo cpu') == int(R.v('MainCPU')), 'solo CPU')
    cap = {}
    for t in (8, 24):
        vals = []
        for r in (x for x in arw if x['threads'] == t):
            rate = [ro / w for ro, w in zip(r['thread_rows'], r['thread_wall_ms'])]
            p = [x for x, c in zip(rate, r['thread_cpu']) if c in P_SET]
            e = [x for x, c in zip(rate, r['thread_cpu']) if c not in P_SET]
            c_ = sum(rate) / solo
            sp = one_wall / r['wall_ms']
            vals.append({'p': statistics.fmean(p) / solo, 'e': statistics.fmean(e) / statistics.fmean(p) if e else None,
                         'cap': c_, 'sp': sp, 'bal': sp / c_, 'slow': r['slowest_thread_ms'] / r['mean_thread_ms']})
        agg = {k: median(v[k] for v in vals) if vals[0][k] is not None else None for k in vals[0]}
        cap[t] = agg
        R.put(f'Cap{TH[t]}PRate', fx(agg['p'], 2), ['P2'], 'median over repeats: mean P-thread rows/ms / solo rows/ms')
        R.put(f'Cap{TH[t]}', fx(agg['cap'], 2), ['P2'], 'median over repeats: sum of thread rates / solo rate')
        R.put(f'Cap{TH[t]}Speedup', fx(agg['sp'], 2), ['P2'], 'median 1-thread wall / record wall')
        R.put(f'Cap{TH[t]}Balance', fx(agg['bal'], 2), ['P2'], 'speedup / capacity, median over repeats')
        R.put(f'Cap{TH[t]}Slowest', fx(agg['slow'], 2), ['P2'], 'slowest / mean thread wall, median')
    R.put('CapTwentyFourERate', fx(cap[24]['e'], 2), ['P2'], 'mean E-thread rate / mean P-thread rate, median')
    c24 = cap[24]
    nt = int(R.v('LogicalCPUs'))
    R.put('CapGap', fx(nt - c24['sp'], 2), ['P2'], 'threads - median speedup (solo-core equivalents)')
    R.put('CapLossP', fx(nt * (1 - c24['p']), 2), ['P2'], 'threads x (1 - P rate / solo rate)')
    R.put('CapLossE', fx(nt * c24['p'] - c24['cap'], 2), ['P2'], 'threads x P rate / solo - capacity')
    R.put('CapLossImb', fx(c24['cap'] - c24['sp'], 2), ['P2'], 'capacity - speedup')
    D['cap'] = cap
    gs = guard_stats('P2_GUARD', r'ter_')
    R.put('PtwoGuardActive', fi(gs['active']), ['P2_GUARD'], 'guard samples while the benchmark ran')
    R.put('PtwoGuardForeign', fx(gs['foreign_median'], 2), ['P2_GUARD'], 'median foreign CPU cores')
    R.put('PtwoGuardOverTwo', fx(100 * gs['over2'] / gs['active'], 1), ['P2_GUARD'], '% samples > 2 foreign cores')
    need(gs['ac_off_active'] == 0 and gs['aff_failed'] == 0, 'phase 2 guard AC/affinity')


# ---------------------------------------------------------------- phase 2b

def phase2b(R: Registry, D: dict) -> None:
    duck, check = jsonl('P2B_DUCK'), jsonl('P2B_CHECK')
    need(len(duck) == 9 and len(check) == 9, 'DuckDB records')
    need(all(r['status'] == 'Completed' for r in duck), 'DuckDB status')
    R.put('DuckCommit', short(one((r['git_commit'] for r in duck), 'commit')), ['P2B_DUCK'], 'git_commit')
    need(one((r['git_dirty_at_configure'] for r in duck), 'dirty') == 0, 'DuckDB dirty')
    exact = sum(c['exact'] is True and c['mismatches'] == [] and c['k2_crosscheck'] is True for c in check)
    R.put('DuckRuns', len(duck), ['P2B_DUCK'], 'records')
    R.put('DuckExact', exact, ['P2B_CHECK'], 'exact, no mismatches, K2 cross-check true')
    need(exact == len(duck), 'DuckDB not all exact')
    R.put('DuckCells', one((r['sample_size'] for r in duck), 'cells'), ['P2B_DUCK'], 'sample_size')
    R.put('DuckRepeats', one((r['repeats_planned'] for r in duck), 'repeats'), ['P2B_DUCK'], 'repeats_planned')
    pairs = one((r['logical_pairs'] for r in duck), 'pairs')
    R.put('DuckPairs', fi(pairs), ['P2B_DUCK'], 'logical_pairs')
    R.put('DuckPairsB', fx(pairs / 1e9, 1), ['P2B_DUCK'], 'logical_pairs / 1e9')
    R.put('DuckTriples', one((r['triples'] for r in duck), 'triples'), ['P2B_DUCK'], 'triples')
    need(one((c['triples'] for c in check), 'ref triples') == 0, 'DuckDB reference triples')
    R.put('DuckMemMiB', fi(one((r['duckdb_memory_limit_mib'] for r in duck), 'mem')), ['P2B_DUCK'], 'memory limit')
    p2pairs = int(R.v('PtwoPairs').replace(',', ''))
    R.put('DuckPairRatio', fx(p2pairs / pairs, 4), ['P2', 'P2B_DUCK'], '64-cell pairs / 8-cell pairs')
    tab = []
    for t in (1, 8, 24):
        g = [r for r in duck if r['threads'] == t]
        w = sorted(r['wall_ms'] / 1000 for r in g)
        md = median(w)
        u = [r['process_cpu_utilization'] for r in g]
        rate = pairs / md / 1e9
        arw = p2pairs / D['p2']['med']['arwlf', t] / 1e9
        R.put(f'Duck{TH[t]}', fx(md, 1), ['P2B_DUCK'], f'median join wall s, {t} threads')
        R.put(f'Duck{TH[t]}Util', rng(min(u), max(u), 2), ['P2B_DUCK'], 'process CPU / wall, min--max')
        R.put(f'Duck{TH[t]}Rate', fx(rate, 3), ['P2B_DUCK'], 'G logical pairs / s')
        R.put(f'ArwlfRate{TH[t]}', fx(arw, 1), ['P2'], 'ARWLF 64-cell G logical pairs / s')
        R.put(f'Duck{TH[t]}Projected', fx(arw / rate, 0), ['P2', 'P2B_DUCK'], 'ARWLF rate / DuckDB rate (projection)')
        tab.append({'t': t, 'w': w, 'md': md, 'u': (min(u), max(u)), 'rate': rate, 'arw': arw, 'proj': arw / rate})
    D['duck'] = tab
    R.put('DuckStopFirst', find('P2B_README', r'stopped by the author after (\d+) min'), ['P2B_README'], 'README')
    R.put('DuckStopSecond', find('P2B_README', r'stopped after about (\d+ h \d+ min)'), ['P2B_README'], 'README')
    m = re.search(r'about (\d+) x 10\^(\d+) for these cells', text('P2B_README'))
    need(m is not None, 'candidate count')
    R.put('DuckOldCandidates', rf'\ensuremath{{{m.group(1)}\times10^{{{m.group(2)}}}}}', ['P2B_README'], 'README')

    roof = jsonl('P2B_ROOF')
    need(len(roof) == 32, 'roofline rows')
    R.put('RoofCommit', short(one((r['git_commit'] for r in roof), 'commit')), ['P2B_ROOF'], 'git_commit')
    val = {(r['kernel'], r['threads']): r for r in roof}
    need(len(val) == 32, 'roofline keys')
    D['roof'] = {k: (r['median'], r['best']) for k, r in val.items()}
    for k in ('read', 'copy', 'add', 'alu'):
        for t in (1, 8, 24):
            R.put(f'Roof{k.capitalize()}{TH[t]}', fx(val[k, t]['median'], 1), ['P2B_ROOF'], f'median {k}, {t} threads')
    R.put('RoofAluScale', fx(val['alu', 24]['median'] / val['alu', 1]['median'], 2), ['P2B_ROOF'], 'alu 24 / alu 1')
    R.put('RoofAluScaleEight', fx(val['alu', 8]['median'] / val['alu', 1]['median'], 2), ['P2B_ROOF'], 'alu 8 / 1')
    R.put('RoofReadScale', fx(val['read', 24]['median'] / val['read', 1]['median'], 2), ['P2B_ROOF'], 'read 24 / 1')
    R.put('RoofWindows', one((len(r['repeats']) for r in roof), 'windows'), ['P2B_ROOF'], 'timed windows')
    R.put('RoofWindowMs', fi(one((r['window_ms'] for r in roof), 'window')), ['P2B_ROOF'], 'window_ms')
    R.put('RoofArrayMiB', one((r['array_mib'] for r in roof), 'array'), ['P2B_ROOF'], 'array_mib')
    R.put('RoofLaneBits', find('P2B_README', r'counts (\d+)-bit lane operations'), ['P2B_README'], 'alu lane width')
    snap = int(find('P2B_README', r'whole ([\d,]+)-byte snapshot').replace(',', ''))
    R.put('SnapshotBytes', fi(snap), ['P2B_README'], 'snapshot file size, README')
    p24 = snap / (val['read', 24]['median'] * 1e9)
    p1 = snap / (val['read', 1]['median'] * 1e9)
    R.put('RoofPassTwentyFour', fx(p24 * 1e3, 1), ['P2B_ROOF', 'P2B_README'], 'snapshot bytes / 24-thread read, ms')
    R.put('RoofPassOne', fx(p1 * 1e3, 1), ['P2B_ROOF', 'P2B_README'], 'snapshot bytes / 1-thread read, ms')
    p3_24 = next(x for x in D['p3'] if x['cfg'] == 'steal:24:all')['med']
    R.put('RoofPassFraction', sci(p24 / p3_24, 1), ['P2B_ROOF', 'P2B_README', 'P3'], 'pass / ARWLF 24-thread time')
    g = guard_stats('P2B_ROOF_GUARD', r'ter_hw_roofline')
    R.put('RoofForeignMean', fx(g['foreign_mean'], 2), ['P2B_ROOF_GUARD'], 'mean foreign cores while it ran')
    R.put('RoofForeignMax', fx(g['foreign_max'], 1), ['P2B_ROOF_GUARD'], 'max foreign cores while it ran')
    gd = guard_stats('P2B_GUARD', r'duckdb')  # includes the two stopped attempts; AC only
    need(gd['ac_off_active'] == 0, 'DuckDB AC')


# ---------------------------------------------------------------- phase 4a

def phase4a(R: Registry, D: dict) -> None:
    par = {r['attempt']: r for r in jsonl('P4A_PAR')}
    ser = {r['attempt']: r for r in jsonl('P4A_SER')}
    prov = {r['attempt']: r for r in jsonl('P4A_PROV')}
    octo = {r['attempt']: r for r in jsonl('OCT_ATT')}
    oprov = {r['attempt']: r for r in jsonl('OCT_PROV')}
    fr = jsonf('P4A_FREEZE')
    n = fr['max_attempts']
    for d, what in ((par, 'parallel'), (prov, 'provenance'), (octo, 'October'), (oprov, 'October provenance')):
        need(sorted(d) == list(range(n)), f'phase 4a {what} attempts')
    need(sorted(ser) == sorted(fr['serial_attempts']), 'serial attempts')
    R.put('FourAttempts', n, ['P4A_FREEZE'], 'max_attempts')
    R.put('FourSeed', fr['seed'], ['P4A_FREEZE'], 'seed')
    R.put('FourN', one((r['n'] for r in par.values()), 'n'), ['P4A_PAR'], 'n')
    R.put('FourThreads', one((r['threads'] for r in par.values()), 'threads'), ['P4A_PAR'], 'threads')
    need(fr['threads'] == int(R.v('FourThreads')), 'freeze threads')
    R.put('FourCommit', short(one((r['git_commit'] for r in par.values()), 'commit')), ['P4A_PAR'], 'git_commit')
    need(short(fr['git_commit']) == R.v('FourCommit'), 'freeze commit')
    need(one((r['git_dirty_at_configure'] for r in list(par.values()) + list(ser.values())), 'dirty') == 0, '4a dirty')
    R.put('FourOctCommit', short(one((r['git_commit'] for r in octo.values()), 'commit')), ['OCT_ATT'], 'October commit')
    R.put('FourOctDirty', one((r['git_dirty_at_configure'] for r in octo.values()), 'dirty'), ['OCT_ATT'], 'October dirty')
    R.put('FourOctCPU', one((r['pinned_cpu'] for r in octo.values()), 'cpu'), ['OCT_ATT'], 'October pinned_cpu')
    R.put('FourOctFirst', min(r['utc'] for r in octo.values())[:10], ['OCT_ATT'], 'October first record date')
    statuses = {r['status'] for r in list(par.values()) + list(ser.values()) + list(octo.values())}
    need(statuses == {'NoWitnessThisAttempt'}, f'4a statuses {statuses}')
    need(all(r['parallel_status'] == 'Completed' and r['placed'] is True for r in par.values()), '4a driver status')
    keyf = ('status', 'residue_exact', 'structural_triples', 'unique_parents')
    need(all(tuple(par[a][k] for k in keyf) == tuple(octo[a][k] for k in keyf) for a in range(n)), 'outputs != October')
    res = [par[a]['residue_exact'] for a in range(n)]
    R.put('FourResidueAttempts', sum(x > 0 for x in res), ['P4A_PAR', 'OCT_ATT'], 'attempts with residue-exact triples')
    R.put('FourResidueMax', max(res), ['P4A_PAR'], 'largest residue-exact count')
    R.put('FourResidueTotal', sum(res), ['P4A_PAR'], 'sum of residue-exact counts')
    need(all(par[a]['structural_triples'] == 0 and par[a]['unique_parents'] == 0 for a in range(n)), '4a parents')
    for a in ser:
        need(ser[a]['digest'] == par[a]['digest'], f'attempt {a}: serial digest != parallel')
        need(all(v in (0, '0x0') for v in ser[a]['digest'].values()), f'attempt {a}: digest not zero')
    R.put('FourDigestFields', len(ser[0]['digest']), ['P4A_SER'], 'fields in the 14-field digest')
    root_par = {a: par[a]['root_ms'] / 1000 for a in range(n)}
    root_oct = {a: octo[a]['root_ms'] / 1000 for a in range(n)}
    tp, to = sum(root_par.values()) / 3600, sum(root_oct.values()) / 3600
    R.put('FourRootOctH', fx(to, 2), ['OCT_ATT'], 'sum root_ms, h')
    R.put('FourRootParH', fx(tp, 2), ['P4A_PAR'], 'sum root_ms, h')
    R.put('FourRootRatio', fx(to / tp, 2), ['OCT_ATT', 'P4A_PAR'], 'October total / parallel total')
    och_ = sum(r['capture_s'] for r in oprov.values()) / 3600
    R.put('FourOctRootShare', fx(100 * to / (to + och_), 1), ['OCT_ATT', 'OCT_PROV'], 'root share of capture + root, %')
    sp = {}
    for a, nm in ((min(ser), 'Zero'), (max(ser), 'Last')):
        s = ser[a]['root_ms'] / 1000
        sp[a] = s / root_par[a]
        R.put(f'FourSerial{nm}', fx(s, 1), ['P4A_SER'], f'serial root s, attempt {a}')
        R.put(f'FourPar{nm}', fx(root_par[a], 1), ['P4A_PAR'], f'parallel root s, attempt {a}')
        R.put(f'FourSpeedup{nm}', fx(sp[a], 2), ['P4A_SER', 'P4A_PAR'], f'serial / parallel, attempt {a}')
        R.put(f'FourOctOver{nm}', fx(100 * (root_oct[a] / s - 1), 1), ['OCT_ATT', 'P4A_SER'],
              f'October root above same-session serial, attempt {a}, %')
        R.put(f'FourAttempt{nm}', a, ['P4A_FREEZE'], 'serial attempt index')
    R.put('FourSpeedupSame', fx(statistics.fmean(sp.values()), 1), ['P4A_SER', 'P4A_PAR'], 'mean of the two')
    rp = sorted(root_par.values())
    R.put('FourParMin', fx(rp[0], 1), ['P4A_PAR'], 'per-attempt parallel root min, s')
    R.put('FourParMedian', fx(median(rp), 1), ['P4A_PAR'], 'per-attempt parallel root median, s')
    R.put('FourParMax', fx(rp[-1], 1), ['P4A_PAR'], 'per-attempt parallel root max, s')
    ro = sorted(root_oct.values())
    R.put('FourOctMin', fx(ro[0], 1), ['OCT_ATT'], 'October per-attempt root min, s')
    R.put('FourOctMax', fx(ro[-1], 1), ['OCT_ATT'], 'October per-attempt root max, s')
    rat = sorted(root_oct[a] / root_par[a] for a in range(n))
    R.put('FourRatioRange', rng(rat[0], rat[-1], 2), ['OCT_ATT', 'P4A_PAR'], 'per-attempt October / parallel')
    # Stragglers: the slowest worker far above the mean.
    slow = {}
    for a, r in par.items():
        w = r['thread_wall_ms']
        i = max(range(len(w)), key=w.__getitem__)
        slow[a] = {'pct': 100 * (max(w) / statistics.fmean(w) - 1), 'cpu': r['cpus'][i], 'cells': r['thread_cells'][i]}
    strag = sorted(a for a in slow if slow[a]['pct'] > 25)
    need(all(slow[a]['cpu'] not in P_SET for a in strag), 'straggler on a P-core')
    R.put('FourStragglerCount', len(strag), ['P4A_PAR'], 'attempts whose slowest worker is > 25 % above the mean')
    R.put('FourStragglers', ', '.join(map(str, strag)), ['P4A_PAR'], 'their attempt numbers')
    R.put('FourStragglerPct', rng(min(slow[a]['pct'] for a in strag), max(slow[a]['pct'] for a in strag), 1),
          ['P4A_PAR'], 'slowest above mean, %')
    rest = sorted((slow[a]['pct'] for a in slow if a not in strag), reverse=True)
    R.put('FourNextStraggler', fx(rest[0], 1), ['P4A_PAR'], 'largest of the other attempts, %')
    R.put('FourStraggleMedian', fx(median(s['pct'] for s in slow.values()), 1), ['P4A_PAR'], 'median over attempts, %')
    R.put('FourStragglerRoot', rng(min(root_par[a] for a in strag), max(root_par[a] for a in strag), 1), ['P4A_PAR'],
          'root s of the straggler attempts')
    R.put('FourStragglerCells', one((slow[a]['cells'] for a in strag), 'straggler cells'), ['P4A_PAR'],
          'cells run by the slowest worker')
    ecells = [c for r in par.values() for c, cpu in zip(r['thread_cells'], r['cpus']) if cpu not in P_SET]
    R.put('FourECells', fi(int(median(ecells))), ['P4A_PAR'], 'median cells per E-core worker')
    R.put('FourStragglerResidue', ', '.join(str(par[a]['residue_exact']) for a in strag), ['P4A_PAR'],
          'residue-exact counts of the straggler attempts')
    need(all(par[a]['witness_calls'] > 0 for a in strag), 'straggler without replay')
    D['p4a_strag'] = strag
    # Capture (serial) and end to end.
    cap = [prov[a]['capture_s'] for a in range(n)]
    ocap = [oprov[a]['capture_s'] for a in range(n)]
    R.put('FourCaptureMean', fx(statistics.fmean(cap), 1), ['P4A_PROV'], 'mean capture_s')
    R.put('FourCaptureMinutes', fx(statistics.fmean(cap) / 60, 1), ['P4A_PROV'], 'mean capture minutes')
    R.put('FourCaptureRange', rng(min(cap), max(cap), 1), ['P4A_PROV'], 'capture_s min--max')
    ch, och = sum(cap) / 3600, sum(ocap) / 3600
    R.put('FourCaptureH', fx(ch, 2), ['P4A_PROV'], 'sum capture_s, h')
    R.put('FourOctCaptureH', fx(och, 2), ['OCT_PROV'], 'October sum capture_s, h')
    R.put('FourEteOctH', fx(och + to, 2), ['OCT_PROV', 'OCT_ATT'], 'October capture + root, h')
    R.put('FourEteParH', fx(ch + tp, 2), ['P4A_PROV', 'P4A_PAR'], 'capture + parallel root, h')
    R.put('FourEteRatio', fx((och + to) / (ch + tp), 2), ['OCT_PROV', 'OCT_ATT', 'P4A_PROV', 'P4A_PAR'], 'ratio')
    R.put('FourCaptureShare', fx(100 * ch / (ch + tp), 1), ['P4A_PROV', 'P4A_PAR'], 'capture share of capture + root, %')
    t0 = datetime.fromisoformat(prov[0]['started'])
    t1 = datetime.fromisoformat(prov[n - 1]['finished'])
    R.put('FourCampaignH', fx((t1 - t0).total_seconds() / 3600, 2), ['P4A_PROV'], 'first start to last finish, h')
    R.put('FourSerialH', fx(sum(r['root_ms'] for r in ser.values()) / 3.6e6, 2), ['P4A_SER'], 'serial reruns root, h')
    R.put('FourFirstUTC', t0.astimezone(timezone.utc).strftime('%Y-%m-%d'), ['P4A_PROV'], 'start date (UTC)')
    R.put('FourLastUTC', t1.astimezone(timezone.utc).strftime('%Y-%m-%d'), ['P4A_PROV'], 'end date (UTC)')
    load = [r['load_ms'] / 1000 for r in par.values()]
    R.put('FourLoadRange', rng(min(load), max(load), 1), ['P4A_PAR'], 'snapshot load s, min--max')
    R.put('FourPeakParMiB', fx(max(r['peak_working_set_mib'] for r in par.values()), 1), ['P4A_PAR'], 'max peak WS')
    R.put('FourPeakSerMiB', fx(max(r['peak_working_set_mib'] for r in ser.values()), 1), ['P4A_SER'], 'max peak WS')
    st = [r['steals'] for r in par.values()]
    R.put('FourSteals', rng(min(st), max(st), 0), ['P4A_PAR'], 'steals per attempt, min--max')
    need(all(p['on_ac_after'] is True for p in prov.values()), '4a AC after')
    g = guard_stats('P4A_GUARD', r'ter_')
    need(g['ac_off_active'] == 0 and g['aff_failed'] == 0, '4a guard')
    R.put('FourGuardActive', fi(g['active']), ['P4A_GUARD'], 'guard samples while a benchmark ran')
    R.put('FourGuardForeign', fx(g['foreign_median'], 2), ['P4A_GUARD'], 'median foreign cores')
    R.put('FourGuardOverTwo', g['over2'], ['P4A_GUARD'], 'samples > FOREIGN_LIMIT foreign cores')
    R.put('ForeignThreshold', FOREIGN_LIMIT, ['P4A_GUARD'], 'foreign-core threshold for counting guard samples')
    D['p4a'] = {'n': n, 'par': root_par, 'oct': root_oct, 'cap': cap, 'ocap': ocap,
                'ser': {a: ser[a]['root_ms'] / 1000 for a in ser}, 'totals': (och, to, ch, tp)}


# ---------------------------------------------------------------- phase 5

def phase5(R: Registry, D: dict) -> None:
    rows = {g: jsonl(P5KEY[g]) for g in REGIMES}
    allr = [r for g in REGIMES for r in rows[g]]
    srcs = list(P5KEY.values())
    need(all(len(rows[g]) == 54 for g in REGIMES), 'phase 5 rows')
    need(all(r['status'] == 'Completed' and r['exact'] is True for r in allr), 'phase 5 exactness')
    R.put('PfiveRecords', len(allr), srcs, 'records')
    R.put('PfiveCommit', short(one((r['git_commit'] for r in allr), 'commit')), srcs, 'git_commit')
    need(one((r['git_dirty_at_configure'] for r in allr), 'dirty') == 0, 'phase 5 dirty')
    need(one((r['session_first_repeat'] for r in allr), 'session') == 0, 'phase 5 resumed')
    R.put('PfivePlanted', find('PLANS', r'(\d+) planted triples\. Smoke'), ['PLANS'], 'paper spec planted triples')
    R.put('PfiveRepeats', one((r['repeats_planned'] for r in allr), 'repeats'), srcs, 'repeats_planned')
    R.put('PfiveRowsPerRegime', len(rows['sparse']), srcs, 'records per regime')
    R.put('PfiveQLog', one((r['q_size'] for r in allr), 'q').bit_length() - 1, srcs, 'log2 q_size')
    R.put('PfiveXLog', one((r['x_size'] for r in allr), 'x').bit_length() - 1, srcs, 'log2 x_size')
    need(one((r['y_size'] for r in allr), 'y') == one((r['x_size'] for r in allr), 'x'), '|X| != |Y|')
    need(one((r['cells'] for r in allr), 'cells') == int(R.v('Cells').replace(',', '')), 'phase 5 cells')
    R.put('PfivePairs', fi(one((r['logical_pairs'] for r in allr), 'pairs')), srcs, 'logical pairs per pass')
    stats, ratios = {}, {}
    for g in REGIMES:
        rs = rows[g]
        b = rs[0]
        for k in ('instance_hash', 'outputs', 'executable_sha256', 'reference_ms'):
            one((r[k] for r in rs), f'{g} {k}')
        nm = RNAME[g]
        R.put(f'Pfive{nm}W', b['Q'], [P5KEY[g]], 'w')
        R.put(f'Pfive{nm}Seed', b['instance_seed'], [P5KEY[g]], 'instance_seed')
        R.put(f'Pfive{nm}Outputs', fi(b['outputs']), [P5KEY[g]], 'outputs (exact triples)')
        e = b['expected_random_outputs']
        R.put(f'Pfive{nm}Expected', fi(round(e)) if e >= 1 else sci(e, 1), [P5KEY[g]], 'expected random matches')
        R.put(f'Pfive{nm}PerPair', sci(b['outputs_per_pair'], 2), [P5KEY[g]], 'outputs / (|Q||X|)')
        R.put(f'Pfive{nm}Mult', f"{b['q_max_multiplicity']}/{b['x_max_multiplicity']}/{b['y_max_multiplicity']}",
              [P5KEY[g]], 'largest multiplicity Q / X / Y')
        R.put(f'Pfive{nm}Packets', fx(b['arwlf_packets_per_pair'], 3), [P5KEY[g]], 'arwlf_packets_per_pair')
        R.put(f'Pfive{nm}Leaves', fi(b['y_nonempty_leaves']), [P5KEY[g]], 'y_nonempty_leaves')
        R.put(f'Pfive{nm}RefS', fx(b['reference_ms'] / 1000, 1), [P5KEY[g]], 'serial frozen reference, s')
        R.put(f'Pfive{nm}Planted', fi(b['planted_triples']), [P5KEY[g]], 'planted combinations incl. specials')
        R.put(f'Pfive{nm}Witnesses', fi(b['planted_witnesses']), [P5KEY[g]], 'planted witnesses')
        R.put(f'Pfive{nm}NearMisses', b['near_misses'], [P5KEY[g]], 'near misses')
        blocks = b['x_mean_overflow_blocks'] * (1 << int(R.v('LeafBits'))) * int(R.v('Families'))
        need(abs(blocks - round(blocks)) < 1e-6, 'overflow blocks not integral')
        stats[g] = {'blocks': round(blocks), 'b': b}
        R.put(f'Pfive{nm}Blocks', fi(round(blocks)), [P5KEY[g], 'FROZEN_HPP', 'FROZEN_MR8'],
              'x_mean_overflow_blocks x leaves x families')
        med = {}
        for m in ('arwlf', 'ips2ra', 'abseil'):
            for t in (1, 8, 24):
                for mode in ('digest', 'witness'):
                    w = sorted(r['wall_ms'] / 1000 for r in rs if r['backend'] == m and r['threads'] == t
                               and r['mode'] == mode)
                    need(len(w) == 3, f'{g} {m} {t} {mode}')
                    med[m, t, mode] = (median(w), w[0], w[2])
        stats[g]['med'] = med
        for m in ('ips2ra', 'abseil'):
            for t in (1, 8, 24):
                for mode in ('digest', 'witness'):
                    ratios[g, m, t, mode] = med[m, t, mode][0] / med['arwlf', t, mode][0]
        if g == 'dense':
            R.put('PfiveDenseCluster', b['cluster_bits'], [P5KEY[g]], 'cluster_bits')
    R.put('PfiveSkewedHigh', stats['skewed']['b']['hi_bits'], ['P5_SKEWED'], 'hi_bits')
    for g in REGIMES:
        for m, mn in (('ips2ra', 'Ips'), ('abseil', 'Abseil')):
            for t in (1, 24):
                R.put(f'Pfive{RNAME[g]}{mn}{TH[t]}', fx(ratios[g, m, t, 'digest'], 2), [P5KEY[g]],
                      f'{m} / ARWLF median, digest, {t} threads')
    wins = [g for g in REGIMES if all(ratios[g, m, t, mo] > 1 for m in ('ips2ra', 'abseil') for t in (1, 8, 24)
                                      for mo in ('digest', 'witness'))]
    loses = [g for g in REGIMES if all(ratios[g, m, t, mo] < 1 for m in ('ips2ra', 'abseil') for t in (1, 8, 24)
                                       for mo in ('digest', 'witness'))]
    need(wins == ['sparse', 'moderate', 'dense'] and loses == ['skewed'], f'win/lose sets {wins} {loses}')
    R.put('PfiveRegimes', len(REGIMES), srcs, 'regimes')
    R.put('PfiveWins', len(wins), srcs, 'regimes where ARWLF wins every comparison')
    for m, mn in (('ips2ra', 'Ips'), ('abseil', 'Abseil')):
        for t in (1, 24):
            v = [ratios[g, m, t, 'digest'] for g in wins]
            R.put(f'PfiveWin{mn}{TH[t]}', rng(min(v), max(v), 2), srcs, f'{m}/ARWLF over winning regimes, digest, {t}')
        v = [ratios['skewed', m, t, mo] for t in (1, 8, 24) for mo in ('digest', 'witness')]
        R.put(f'PfiveSkew{mn}Range', rng(min(v), max(v), 2), ['P5_SKEWED'], f'{m}/ARWLF skewed, all configs')
    sk_all = [ratios['skewed', m, t, mo] for m in ('ips2ra', 'abseil') for t in (1, 8, 24) for mo in ('digest', 'witness')]
    R.put('PfiveSkewMin', fx(min(sk_all), 2), ['P5_SKEWED'], 'smallest baseline/ARWLF ratio, skewed')
    R.put('PfiveSkewMax', fx(max(sk_all), 2), ['P5_SKEWED'], 'largest baseline/ARWLF ratio, skewed')
    allwin = [ratios[g, m, t, mo] for g in wins for m in ('ips2ra', 'abseil') for t in (1, 8, 24)
              for mo in ('digest', 'witness')]
    R.put('PfiveWinMin', fx(min(allwin), 2), srcs, 'smallest baseline/ARWLF ratio in winning regimes')
    R.put('PfiveWinMax', fx(max(allwin), 2), srcs, 'largest baseline/ARWLF ratio in winning regimes')
    D['p5'] = {'stats': stats, 'ratios': ratios}
    # Dense: witness merge on the calling thread.
    dm = stats['dense']['med']
    dense = [r for r in rows['dense'] if r['mode'] == 'witness']

    def mr(m, t, k):
        return median(r[k] for r in dense if r['backend'] == m and r['threads'] == t) / 1000
    bm = [mr('ips2ra', 24, 'merge_ms'), mr('abseil', 24, 'merge_ms')]
    R.put('PfiveDenseMerge', rng(min(bm), max(bm), 1), ['P5_DENSE'], 'baselines\' 24-thread median merge_ms, s')
    R.put('PfiveDenseArwlfMerge', fx(mr('arwlf', 24, 'merge_ms'), 1), ['P5_DENSE'], 'ARWLF 24-thread merge, s')
    for m, mn in (('ips2ra', 'Ips'), ('abseil', 'Abseil')):
        v = [mr(m, t, 'run_ms') / mr('arwlf', t, 'run_ms') for t in (1, 8, 24)]
        R.put(f'PfiveDenseRun{mn}', rng(min(v), max(v), 2), ['P5_DENSE'], f'{m}/ARWLF run_ms, 1/8/24 threads')
    sc = [dm[m, 1, 'witness'][0] / dm[m, t, 'witness'][0] for m in ('ips2ra', 'abseil') for t in (8, 24)]
    R.put('PfiveDenseWitnessScale', rng(min(sc), max(sc), 1), ['P5_DENSE'], 'baseline witness speedups at 8, 24')
    sur = {g: one((r['filter_survivors'] for r in rows[g] if r['backend'] == 'arwlf'), 'survivors') for g in REGIMES}
    R.put('PfiveDenseSurvivors', fi(sur['dense']), ['P5_DENSE'], 'ARWLF filter survivors per pass')
    R.put('PfiveSparseSurvivors', fi(sur['sparse']), ['P5_SPARSE'], 'ARWLF filter survivors per pass')
    R.put('PfiveSkewedSurvivors', fi(sur['skewed']), ['P5_SKEWED'], 'ARWLF filter survivors per pass')
    # Skewed: the overflow loop.
    sk = next(r for r in rows['skewed'] if r['backend'] == 'arwlf')
    spr = next(r for r in rows['sparse'] if r['backend'] == 'arwlf')
    blocks = stats['skewed']['blocks']
    leaves = stats['skewed']['b']['y_nonempty_leaves']
    visits = leaves * blocks
    qfam = one((r['q_size'] for r in allr), 'q') / int(R.v('Families'))
    meet = qfam / (1 << int(R.v('LeafBits')))
    over = sk['rows'] - sk['main_rows']
    t_sk = stats['skewed']['med']['arwlf', 1, 'digest'][0]
    t_sp = stats['sparse']['med']['arwlf', 1, 'digest'][0]
    ns_sp = t_sp * 1e9 / spr['rows']
    main_est = sk['main_rows'] * ns_sp / 1e9
    R.put('PfiveVisits', sci(visits, 3), ['P5_SKEWED', 'FROZEN_HPP', 'FROZEN_MR8'], 'nonempty Y leaves x overflow blocks')
    R.put('PfiveQPerFamily', fi(round(qfam)), ['P5_SKEWED', 'FROZEN_MR8'], '|Q| / families')
    R.put('PfiveMeet', fx(meet, 4), ['P5_SKEWED', 'FROZEN_HPP', 'FROZEN_MR8'], 'Q entries per family / leaves')
    R.put('PfivePredicted', sci(visits * meet, 3), ['P5_SKEWED', 'FROZEN_HPP', 'FROZEN_MR8'], 'visits x meet')
    R.put('PfiveRecorded', fi(over), ['P5_SKEWED'], 'rows - main_rows')
    R.put('PfiveSkewRows', fi(sk['rows']), ['P5_SKEWED'], 'rows')
    R.put('PfiveSkewMainRows', fi(sk['main_rows']), ['P5_SKEWED'], 'main_rows')
    R.put('PfiveSparseRows', fi(spr['rows']), ['P5_SPARSE'], 'rows')
    R.put('PfiveSkewNs', fx(t_sk * 1e9 / sk['rows'], 1), ['P5_SKEWED'], 'ARWLF 1-thread digest ns per row')
    R.put('PfiveSparseNs', fx(ns_sp, 2), ['P5_SPARSE'], 'ARWLF 1-thread digest ns per row')
    dn = next(r for r in rows['dense'] if r['backend'] == 'arwlf')
    R.put('PfiveDenseNs', fx(stats['dense']['med']['arwlf', 1, 'digest'][0] * 1e9 / dn['rows'], 2), ['P5_DENSE'],
          'ARWLF 1-thread digest ns per row')
    R.put('PfiveSkewArwlfOne', fx(t_sk, 2), ['P5_SKEWED'], 'ARWLF 1-thread digest median, s')
    R.put('PfiveMainEst', fx(main_est, 2), ['P5_SKEWED', 'P5_SPARSE'], 'main rows x sparse ns per row, s')
    R.put('PfiveExtra', fx(t_sk - main_est, 1), ['P5_SKEWED', 'P5_SPARSE'], 'skewed time minus that estimate, s')
    R.put('PfiveNsVisit', fx((t_sk - main_est) * 1e9 / visits, 2), ['P5_SKEWED', 'P5_SPARSE'], 'extra / visits, ns')
    bms = median(r['sum_build_ms'] for r in rows['skewed'] if r['backend'] == 'arwlf' and r['threads'] == 1
                 and r['mode'] == 'digest') / 1000
    R.put('PfiveSkewBuild', fx(bms, 3), ['P5_SKEWED'], 'ARWLF 1-thread summed build, s')
    need(all(stats[g]['blocks'] == 0 for g in ('sparse', 'moderate', 'dense')) and blocks > 0, 'overflow blocks')
    # Baselines on skewed vs sparse.
    for m, mn in (('ips2ra', 'Ips'), ('abseil', 'Abseil')):
        R.put(f'PfiveSkewed{mn}OneS', fx(stats['skewed']['med'][m, 1, 'digest'][0], 1), ['P5_SKEWED'], 'median s')
        R.put(f'PfiveSparse{mn}OneS', fx(stats['sparse']['med'][m, 1, 'digest'][0], 1), ['P5_SPARSE'], 'median s')
    # ARWLF scaling on the short passes.
    sc = [stats[g]['med']['arwlf', 1, 'digest'][0] / stats[g]['med']['arwlf', 24, 'digest'][0]
          for g in ('sparse', 'moderate')]
    R.put('PfiveArwlfScale', rng(min(sc), max(sc), 2), ['P5_SPARSE', 'P5_MODERATE'], 'ARWLF 1->24 digest')
    R.put('PfiveSkewArwlfScale', fx(stats['skewed']['med']['arwlf', 1, 'digest'][0] /
                                    stats['skewed']['med']['arwlf', 24, 'digest'][0], 2), ['P5_SKEWED'], 'ARWLF 1->24')
    bsc = [stats[g]['med'][m, 1, 'digest'][0] / stats[g]['med'][m, 24, 'digest'][0]
           for g in ('sparse', 'moderate') for m in ('ips2ra', 'abseil')]
    R.put('PfiveBaseScale', rng(min(bsc), max(bsc), 2), ['P5_SPARSE', 'P5_MODERATE'], 'baselines 1->24 digest')
    p24 = [stats[g]['med']['arwlf', 24, 'digest'][0] for g in ('sparse', 'moderate')]
    R.put('PfiveShortPass', fx(max(p24), 2), ['P5_SPARSE', 'P5_MODERATE'], 'longest 24-thread ARWLF digest pass, s')
    g5 = guard_stats('P5_GUARD', r'ter_arwlf_generality_bench')
    need(g5['ac_off_active'] == 0 and g5['aff_failed'] == 0, 'phase 5 guard')
    last = max(r['utc'] for r in allr)
    R.put('PfiveMinutes', fx((utc(last) - utc(g5['first'])).total_seconds() / 60, 0), ['P5_GUARD'] + srcs,
          'first guard sample with the benchmark to the last record, min')
    R.put('PfiveDate', last[:10], srcs, 'date of the sweep (UTC)')
    R.put('PfiveGuardForeign', fx(g5['foreign_median'], 2), ['P5_GUARD'], 'median foreign cores')
    R.put('PfiveGuardOverTwo', g5['over2'], ['P5_GUARD'], 'samples > 2 foreign cores')
    R.put('PfiveGuardActive', g5['active'], ['P5_GUARD'], 'samples while a benchmark ran')
    iv = [float(r['interval_s']) for r in guard_rows('P5_GUARD') if r['benchmarks']]
    R.put('GuardInterval', fx(median(iv), 0), ['P5_GUARD'], 'median guard sampling interval, s')


# ---------------------------------------------------------------- tests recorded in the plan

def plan_tests(R: Registry) -> None:
    R.put('TestDriverSynthetic', find('PLANS', r'Release build; synthetic ([\d,]+)\s+checks, 0 failures'), ['PLANS'],
          'Phase 1 close-out, synthetic suite')
    R.put('TestDriverAnchor', find('PLANS', r'zero steals\); anchor ([\d,]+)\s+checks, 0 failures'), ['PLANS'],
          'Phase 1 close-out, n=72 anchor')
    R.put('TestSolve', find('PLANS', r'skips the raw reload \(([\d,]+) checks\)'), ['PLANS'], 'Phase 4a solve tests')
    R.put('TestGenerality', find('PLANS', r'ter_arwlf_generality_tests: ([\d,]+) checks, 0 failures'), ['PLANS'],
          'Phase 5 oracle suite')


# ---------------------------------------------------------------- tables

def table_scaling(D) -> str:
    out = [r'\begin{tabular}{@{}lrrrrr@{}}', r'\toprule',
           r'Configuration & Threads & Median (s) & Min--max (s) & Speedup & Efficiency \\', r'\midrule']
    for r in D['p3']:
        lab = 'Frozen serial kernel' if r['cfg'] == 'serial' else (
            'Steal, P cores' if r['cfg'].endswith(':p') else 'Steal, P and E cores')
        out.append(f"{lab} & {r['threads']} & {fx(r['med'], 1)} & {rng(r['lo'], r['hi'], 1)} & {fx(r['sp'], 3)} & "
                   f"{fx(r['eff'], 2)} \\\\")
    out += [r'\bottomrule', r'\end{tabular}']
    return '\n'.join(out)


def table_capacity(D) -> str:
    c8, c24 = D['cap'][8], D['cap'][24]
    out = [r'\begin{tabular}{@{}lrr@{}}', r'\toprule', r'Quantity (median of 3 repeats) & 8 P & 24 P+E \\', r'\midrule',
           f"P-worker row rate / solo CPU~13 rate & {fx(c8['p'], 2)} & {fx(c24['p'], 2)} \\\\",
           f"E-worker row rate / P-worker row rate & -- & {fx(c24['e'], 2)} \\\\",
           f"Capacity $C=\\sum_i r_i / r_{{\\mathrm{{solo}}}}$ & {fx(c8['cap'], 2)} & {fx(c24['cap'], 2)} \\\\",
           f"Measured speedup $S$ & {fx(c8['sp'], 2)} & {fx(c24['sp'], 2)} \\\\",
           f"Balance $S/C$ & {fx(c8['bal'], 2)} & {fx(c24['bal'], 2)} \\\\",
           f"Slowest / mean worker wall time & {fx(c8['slow'], 2)} & {fx(c24['slow'], 2)} \\\\",
           r'\bottomrule', r'\end{tabular}']
    return '\n'.join(out)


def table_pilot(D) -> str:
    out = [r'\begin{tabular}{@{}llrrr@{}}', r'\toprule', r'& & & Slowest worker & \\',
           r'Schedule & Pass & Speedup & above mean (\%) & Y builds \\', r'\midrule']
    for r in D['pilot']:
        sp = rng(*r['speedup'], 1) if r['speedup'] else '--'
        sl = rng(r['slow'][0], r['slow'][1], 1) if r['slow'] else '--'
        yb = rng(r['ybuilds'][0], r['ybuilds'][1], 0) if r['ybuilds'] else '--'
        lab = PILOT_LABEL[r['cfg']] if r['mode'] == 'digest' else ''
        out.append(f"{lab} & {r['mode']} & {sp} & {sl} & {yb} \\\\")
    out += [r'\bottomrule', r'\end{tabular}']
    return '\n'.join(out)


def table_baselines(D) -> str:
    walls, med = D['p2']['walls'], D['p2']['med']
    out = [r'\begin{tabular}{@{}lrrrrr@{}}', r'\toprule',
           r'Method & 1 thread & 8 P & 24 P+E & $\times$ARWLF (1 / 8 / 24) & Spread (\%) \\', r'\midrule']
    for m in METHODS:
        cells = [fx(med[m, t], 1) for t in (1, 8, 24)]
        rat = '--' if m == 'arwlf' else ' / '.join(fx(med[m, t] / med['arwlf', t], 1) for t in (1, 8, 24))
        spread = max((walls[m, t][2] - walls[m, t][0]) / med[m, t] * 100 for t in (1, 8, 24))
        out.append(f"{MLABEL[m]} & {' & '.join(cells)} & {rat} & {fx(spread, 1)} \\\\")
    out += [r'\bottomrule', r'\end{tabular}']
    return '\n'.join(out)


def table_duck(D) -> str:
    out = [r'\begin{tabular}{@{}rrrrrr@{}}', r'\toprule',
           r'& DuckDB join (s) & & DuckDB & ARWLF & Ratio \\',
           r'Threads & median (min--max) & CPU/wall & \multicolumn{2}{c}{G pairs/s} & (projected) \\', r'\midrule']
    for r in D['duck']:
        out.append(f"{r['t']} & {fx(r['md'], 1)} ({rng(r['w'][0], r['w'][2], 1)}) & {rng(r['u'][0], r['u'][1], 2)} & "
                   f"{fx(r['rate'], 3)} & {fx(r['arw'], 1)} & {fx(r['proj'], 0)} \\\\")
    out += [r'\bottomrule', r'\end{tabular}']
    return '\n'.join(out)


def table_roof(D) -> str:
    out = [r'\begin{tabular}{@{}rrrrr@{}}', r'\toprule',
           r'Threads & read (GB/s) & copy (GB/s) & add (GB/s) & AVX2 add/xor (G lane-ops/s) \\', r'\midrule']
    for t in (1, 2, 4, 8, 12, 16, 20, 24):
        out.append(f"{t} & " + ' & '.join(fx(D['roof'][k, t][0], 1) for k in ('read', 'copy', 'add', 'alu')) + r' \\')
    out += [r'\bottomrule', r'\end{tabular}']
    return '\n'.join(out)


def table_endtoend(R: Registry) -> str:
    v = R.v
    col = r'>{\raggedright\arraybackslash}p'
    out = [rf'\begin{{tabular}}{{@{{}}{col}{{0.39\linewidth}}{col}{{0.26\linewidth}}{col}{{0.28\linewidth}}@{{}}}}',
           r'\toprule', r'Quantity & Original run & This study \\', r'\midrule',
           f"Attempts; outcome & {v('FourAttempts')}; no witness & {v('FourAttempts')}; no witness \\\\",
           f"Root backend & serial dispatcher (ran ARWLF) & ARWLF, {v('FourThreads')} threads \\\\",
           f"Commit (dirty at configure) & {v('FourOctCommit')} ({v('FourOctDirty')}) & {v('FourCommit')} (0) \\\\",
           f"Main thread CPU & {v('FourOctCPU')} & {v('MainCPU')} \\\\",
           f"Root, total (h) & {v('FourRootOctH')} & {v('FourRootParH')} \\\\",
           f"Root per attempt (s) & {v('FourOctMin')}--{v('FourOctMax')} & {v('FourParMin')}--{v('FourParMax')} \\\\",
           f"Capture (serial), total (h) & {v('FourOctCaptureH')} & {v('FourCaptureH')} \\\\",
           f"Capture + root (h) & {v('FourEteOctH')} & {v('FourEteParH')} \\\\",
           r'\midrule',
           f"Attempt {v('FourAttemptZero')}: same-session serial / parallel root (s) & -- & {v('FourSerialZero')} / "
           f"{v('FourParZero')} ($\\times${v('FourSpeedupZero')}) \\\\",
           f"Attempt {v('FourAttemptLast')}: same-session serial / parallel root (s) & -- & {v('FourSerialLast')} / "
           f"{v('FourParLast')} ($\\times${v('FourSpeedupLast')}) \\\\",
           r'\bottomrule', r'\end{tabular}']
    return '\n'.join(out)


def table_regimes(R: Registry) -> str:
    v = R.v
    rows = [('$w$', 'W'), ('Seed', 'Seed'), ('Exact outputs', 'Outputs'), ('Expected random matches', 'Expected'),
            ('Outputs per pair', 'PerPair'), ('Max.\\ multiplicity Q/X/Y', 'Mult'),
            ('Packets per pair', 'Packets'), ('Nonempty Y leaves', 'Leaves'), ('X overflow blocks', 'Blocks'),
            ('Serial reference (s)', 'RefS')]
    out = [r'\begin{tabular}{@{}lrrrr@{}}', r'\toprule', r'& sparse & moderate & dense & skewed \\', r'\midrule']
    for lab, k in rows:
        out.append(lab + ' & ' + ' & '.join(v(f'Pfive{RNAME[g]}{k}') for g in REGIMES) + r' \\')
    out += [r'\bottomrule', r'\end{tabular}']
    return '\n'.join(out)


def table_generality(D) -> str:
    rt = D['p5']['ratios']
    out = [r'\begin{tabular}{@{}llrrrrrr@{}}', r'\toprule',
           r'& & \multicolumn{3}{c}{IPS\textsuperscript{2}Ra / ARWLF} & \multicolumn{3}{c}{Abseil / ARWLF} \\',
           r'\cmidrule(lr){3-5}\cmidrule(l){6-8}', r'Regime & Pass & 1 & 8 & 24 & 1 & 8 & 24 \\', r'\midrule']
    for g in REGIMES:
        for mode in ('digest', 'witness'):
            vals = [fx(rt[g, m, t, mode], 2) for m in ('ips2ra', 'abseil') for t in (1, 8, 24)]
            if g == 'skewed':
                vals = [r'\textbf{' + x + '}' for x in vals]
            out.append(f"{g if mode == 'digest' else ''} & {mode} & " + ' & '.join(vals) + r' \\')
    out += [r'\bottomrule', r'\end{tabular}']
    return '\n'.join(out)


def table_runs(R: Registry) -> str:
    v = R.v
    rows = [
        ('Pilot 3 (schedules)', f"$n={v('FourN')}$ root, all cells", v('PilotRecords'), v('PilotCommit') + r'$^{\dagger}$'),
        ('Phase 3 (strong scaling)', f"$n={v('FourN')}$ root, all cells", v('PthreeRecords'), v('PthreeCommit')),
        ('Phase 2 (baselines)', f"{v('PtwoCells')}-cell stratified sample", v('PtwoRecords'), v('PtwoCommit')),
        ('Phase 2b (DuckDB)', f"{v('DuckCells')}-cell sample", v('DuckRuns'), v('DuckCommit')),
        ('Phase 2b (hardware bound)', 'STREAM-style and AVX2 kernels', '32', v('RoofCommit')),
        ('Phase 4a (end to end)', f"{v('FourAttempts')} solve attempts", v('FourAttempts') + ' + 2', v('FourCommit')),
        ('Phase 5 (generality)', f"{v('PfiveRegimes')} synthetic regimes", v('PfiveRecords'), v('PfiveCommit')),
    ]
    out = [r'\begin{tabular}{@{}lllr@{}}', r'\toprule', r'Experiment & Workload & Records & Commit \\', r'\midrule']
    out += [f'{a} & {b} & {c} & {tt(d) if "$" not in d else d} \\\\' for a, b, c, d in rows]
    out += [r'\bottomrule', r'\end{tabular}']
    return '\n'.join(out)


# ---------------------------------------------------------------- figures

def figures(R: Registry, D: dict) -> None:
    import matplotlib
    matplotlib.use('Agg')
    import matplotlib.pyplot as plt
    from matplotlib.patches import Patch

    plt.rcParams.update({
        'font.family': 'DejaVu Sans', 'font.size': 8, 'axes.titlesize': 8, 'axes.labelsize': 8,
        'legend.fontsize': 7, 'xtick.labelsize': 7, 'ytick.labelsize': 7, 'axes.linewidth': 0.6,
        'lines.linewidth': 1.2, 'pdf.fonttype': 42, 'ps.fonttype': 42, 'savefig.bbox': 'tight',
        'savefig.pad_inches': 0.02, 'axes.spines.top': False, 'axes.spines.right': False,
        'svg.hashsalt': 'jpdc', 'grid.linewidth': 0.4, 'grid.color': '0.85'})
    C = {'arwlf': '#0072B2', 'ips2ra': '#E69F00', 'abseil': '#009E73', 'k2': '#CC79A7', 'hash': '#7F7F7F',
         'duck': '#D55E00', 'ideal': '0.55', 'oct': '0.45', 'e': '0.93'}
    FIG.mkdir(parents=True, exist_ok=True)

    def save(fig, name: str) -> None:
        fig.savefig(FIG / f'{name}.pdf', metadata={'CreationDate': None, 'ModDate': None, 'Creator': None,
                                                     'Producer': None})
        fig.savefig(FIG / f'{name}.png', dpi=300, metadata={'Software': None})
        plt.close(fig)

    # (a) strong scaling and efficiency
    p = [r for r in D['p3'] if r['cfg'] != 'serial']
    th = [r['threads'] for r in p]
    fig, (a, b) = plt.subplots(1, 2, figsize=(6.6, 2.5), gridspec_kw={'wspace': 0.32})
    for ax in (a, b):
        ax.axvspan(8, 25, color=C['e'], zorder=0, lw=0)
        ax.set_xlim(0, 25)
        ax.set_xticks(th)
        ax.set_xlabel('Worker threads (P cores first, then E cores)')
        ax.grid(True, axis='y')
    a.plot([1, 24], [1, 24], ls='--', color=C['ideal'], lw=0.9, label='Linear')
    a.errorbar(th, [r['sp'] for r in p], yerr=[[r['sp'] - r['sp_lo'] for r in p], [r['sp_hi'] - r['sp'] for r in p]],
               fmt='o-', color=C['arwlf'], ms=3.2, capsize=2, elinewidth=0.8, label='ARWLF, Steal (median, min\u2013max)')
    a.set_ylabel('Speedup over frozen serial kernel')
    a.set_ylim(0, 25)
    a.text(16.5, 2.0, 'E cores join', ha='center', fontsize=7, color='0.35')
    a.annotate(f"{R.v('PthreeTwentyFourSpeedup')}$\\times$", xy=(24, p[-1]['sp']), xytext=(18.5, 17),
               fontsize=7, arrowprops={'arrowstyle': '-', 'lw': 0.6, 'color': '0.3'})
    a.legend(loc='upper left', frameon=False)
    b.plot(th, [r['eff'] for r in p], 'o-', color=C['arwlf'], ms=3.2)
    b.set_ylabel('Parallel efficiency (speedup / threads)')
    b.set_ylim(0, 1.05)
    save(fig, 'fig_scaling')

    # (b) Phase 2 baselines, grouped bars, log scale
    walls, med = D['p2']['walls'], D['p2']['med']
    fig, ax = plt.subplots(figsize=(6.6, 2.7))
    width = 0.16
    for j, m in enumerate(METHODS):
        xs = [i + (j - 2) * width for i in range(3)]
        ys = [med[m, t] for t in (1, 8, 24)]
        lo = [med[m, t] - walls[m, t][0] for t in (1, 8, 24)]
        hi = [walls[m, t][2] - med[m, t] for t in (1, 8, 24)]
        ax.bar(xs, ys, width * 0.92, color=C[m], label=MPLAIN[m], yerr=[lo, hi], capsize=1.5,
               error_kw={'elinewidth': 0.6, 'capthick': 0.6})
        if m != 'arwlf':
            for x, t in zip(xs, (1, 8, 24)):
                ax.text(x, med[m, t] * 1.25, f"{med[m, t] / med['arwlf', t]:.0f}$\\times$", ha='center', va='bottom',
                        fontsize=5.8, rotation=90)
    ax.set_yscale('log')
    ax.set_xticks(range(3))
    ax.set_xticklabels(['1 thread', '8 P cores', '24 P+E cores'])
    ax.set_ylabel(f"Wall time, {R.v('PtwoCells')} cells (s, log)")
    ax.set_ylim(1, 2.5e4)
    ax.grid(True, axis='y', which='major')
    ax.legend(ncol=5, loc='upper center', bbox_to_anchor=(0.5, 1.17), frameon=False, columnspacing=1.0,
              handlelength=1.2)
    save(fig, 'fig_baselines')

    # (c) hardware bound: bandwidth and AVX2 throughput against ARWLF scaling
    T = [1, 2, 4, 8, 12, 16, 20, 24]
    fig, (a, b) = plt.subplots(1, 2, figsize=(6.6, 2.5), gridspec_kw={'wspace': 0.32})
    for k, mk in (('read', 'o'), ('copy', 's'), ('add', '^')):
        a.plot(T, [D['roof'][k, t][0] for t in T], marker=mk, ms=3, label=k)
    a.set_xlabel('Threads')
    a.set_ylabel('Memory bandwidth (GB/s, median)')
    a.set_xticks(T)
    a.set_ylim(0, 100)
    a.grid(True, axis='y')
    a.legend(frameon=False, loc='lower right')
    alu1, rd1 = D['roof']['alu', 1][0], D['roof']['read', 1][0]
    b.plot([1, 24], [1, 24], ls='--', color=C['ideal'], lw=0.9, label='Linear')
    b.plot(T, [D['roof']['alu', t][0] / alu1 for t in T], 'D-', ms=3, color=C['duck'], label='AVX2 add/xor throughput')
    p3 = {r['threads']: r['sp'] for r in D['p3'] if r['cfg'] != 'serial'}
    b.plot(T, [p3[t] for t in T], 'o-', ms=3, color=C['arwlf'], label='ARWLF speedup (full root)')
    b.plot(T, [D['roof']['read', t][0] / rd1 for t in T], 's-', ms=3, color='0.4', label='Read bandwidth')
    b.set_xlabel('Threads')
    b.set_ylabel('Relative to 1 thread')
    b.set_xticks(T)
    b.set_ylim(0, 25)
    b.grid(True, axis='y')
    b.legend(frameon=False, loc='upper left')
    save(fig, 'fig_roofline')

    # (d) end to end: per-attempt root time and campaign totals
    e = D['p4a']
    att = list(range(e['n']))
    fig, (a, b) = plt.subplots(1, 2, figsize=(6.6, 2.6), gridspec_kw={'width_ratios': [3.2, 1], 'wspace': 0.35})
    a.semilogy(att, [e['oct'][x] for x in att], 'o', ms=3, color=C['oct'], mfc='white', label='October, serial (CPU 23)')
    a.semilogy(att, [e['par'][x] for x in att], 's', ms=3, color=C['arwlf'], label='This study, 24 threads')
    sa = sorted(e['ser'])
    a.semilogy(sa, [e['ser'][x] for x in sa], '*', ms=7, color=C['duck'], label='Same-session serial (CPU 13)')
    for x in D['p4a_strag']:
        a.annotate(str(x), (x, e['par'][x]), xytext=(0, 4), textcoords='offset points', ha='center', fontsize=6)
    a.set_xlabel('Attempt')
    a.set_ylabel('Root time per attempt (s, log)')
    a.set_xticks(range(0, e['n'], 4))
    a.set_ylim(300, 3e4)
    a.grid(True, axis='y', which='major')
    a.legend(frameon=False, loc='upper center', ncol=3, bbox_to_anchor=(0.5, 1.15), handlelength=1)
    och, to, ch, tp = e['totals']
    b.bar([0, 1], [och, ch], 0.6, color='#56B4E9', label='Capture (serial)')
    b.bar([0, 1], [to, tp], 0.6, bottom=[och, ch], color=C['arwlf'], label='Root')
    for x, tot in ((0, och + to), (1, ch + tp)):
        b.text(x, tot + 1.2, f'{tot:.2f} h', ha='center', fontsize=7)
    b.set_xticks([0, 1])
    b.set_xticklabels(['October', 'This study'])
    b.set_ylabel(f"Total over {e['n']} attempts (h)")
    b.set_ylim(0, 72)
    b.legend(frameon=False, loc='upper center', bbox_to_anchor=(0.5, -0.17), fontsize=6.5)
    save(fig, 'fig_endtoend')

    # (e) generality: baseline time / ARWLF time per regime, digest pass
    rt = D['p5']['ratios']
    fig, axes = plt.subplots(1, 2, figsize=(6.6, 2.5), sharey=True, gridspec_kw={'wspace': 0.08})
    shades = {1: '0.80', 8: '0.55', 24: '0.25'}
    for ax, (m, lab) in zip(axes, (('ips2ra', 'IPS²Ra sort-merge / ARWLF'), ('abseil', 'Abseil hash join / ARWLF'))):
        for j, t in enumerate((1, 8, 24)):
            xs = [i + (j - 1) * 0.26 for i in range(len(REGIMES))]
            ys = [rt[g, m, t, 'digest'] for g in REGIMES]
            bars = ax.bar(xs, ys, 0.24, color=[C['duck'] if g == 'skewed' else C[m] for g in REGIMES],
                          alpha=1.0, edgecolor='black', linewidth=0.3, hatch=None)
            for bar_, g in zip(bars, REGIMES):
                bar_.set_alpha({1: 0.45, 8: 0.7, 24: 1.0}[t])
                ax.text(bar_.get_x() + bar_.get_width() / 2, bar_.get_height() * (1.06 if g != 'skewed' else 0.94),
                        f'{rt[g, m, t, "digest"]:.2f}', ha='center', va='bottom' if g != 'skewed' else 'top',
                        fontsize=5.3, rotation=90)
        ax.axhline(1, color='black', lw=0.8)
        ax.set_yscale('log')
        ax.set_ylim(0.3, 40)
        ax.set_xticks(range(len(REGIMES)))
        ax.set_xticklabels(REGIMES)
        ax.set_title(lab)
        ax.grid(True, axis='y', which='major')
        ax.text(3, 1.6, 'ARWLF\nslower', ha='center', fontsize=6.5, color=C['duck'])
    axes[0].set_ylabel('Baseline time / ARWLF time\n(digest pass, log; > 1: ARWLF faster)')
    handles = [Patch(facecolor='0.3', alpha=a_, label=f"{t} thread{'s' if t > 1 else ''}")
               for t, a_ in ((1, 0.45), (8, 0.7), (24, 1.0))]
    axes[1].legend(handles=handles, frameon=False, loc='upper right')
    save(fig, 'fig_generality')


# ---------------------------------------------------------------- companions

def highlights(R: Registry) -> list[str]:
    v = R.v
    return [
        f"Exact parallel three-list modular join: {v('PthreeTwentyFourSpeedup')}x on {v('LogicalCPUs')} hybrid "
        f"P/E cores",
        f"At {v('LogicalCPUs')} threads: {v('PtwoIpsRatioTwentyFour')}x faster than IPS2Ra, "
        f"{v('PtwoAbseilRatioTwentyFour')}x "
        f"faster than Abseil",
        f"Root time of a {v('FourAttempts')}-attempt n={v('FourN')} solve: {v('FourRootOctH')} h to "
        f"{v('FourRootParH')} h; {v('FourSpeedupSame')}x same-session",
        f"Wins {v('PfiveWins')} of {v('PfiveRegimes')} non-TER join regimes; loses key skew, traced to one loop",
        "All numbers generated from the recorded runs and checked by an audit script",
    ]


def cover_letter(R: Registry) -> str:
    """One line per paragraph, so the submission portal wraps the text."""
    v = R.v
    paras = [
        'Dear Editor,',
        f'Please consider the enclosed manuscript, "{TITLE[0].upper() + TITLE[1:]}", for publication as a research '
        'paper in the Journal of Parallel and Distributed Computing.',
        'The paper presents and evaluates a parallel exact three-list modular join: report every index triple with '
        'Q[a] + X[b] = Y[c] (mod 2^w), keeping multiplicities. The kernel, ARWLF, rejects candidate pairs with '
        'byte-occupancy filters evaluated sixteen lanes at a time. A work-stealing driver runs the unmodified serial '
        f"kernel over {v('Cells')} family cells, merges outputs deterministically and pins workers on a hybrid "
        f"processor with {v('PCores')} performance and {v('ECores')} efficiency cores. Beyond strong scaling, the "
        'evaluation answers three questions: does the parallel join beat published parallel baselines, does it '
        'generalise beyond its original workload, and does it speed up a complete solver?',
        f"- Scaling: on a complete n = {v('FourN')} TER root, {v('LogicalCPUs')} threads reduce {v('PthreeSerial')} s "
        f"to {v('PthreeTwentyFour')} s ({v('PthreeTwentyFourSpeedup')}x). A throughput-capacity analysis from "
        'per-thread telemetry explains the gap to linear speedup on the hybrid cores.',
        f"- External baselines: at {v('LogicalCPUs')} threads ARWLF is {v('PtwoIpsRatioTwentyFour')}x faster than an "
        f"IPS2Ra sort-merge join and {v('PtwoAbseilRatioTwentyFour')}x faster than an Abseil flat_hash_map join on the "
        'same stratified sample. A DuckDB formulation and a measured memory-bandwidth and AVX2 bound are included.',
        f"- End to end: all {v('FourAttempts')} attempts of an n = {v('FourN')} solve were rerun. Root time fell from "
        f"{v('FourRootOctH')} h to {v('FourRootParH')} h, and same-session serial reruns give {v('FourSpeedupSame')}x. "
        'No witness was found; the outcome is an attempt limit, not a proof of unsatisfiability.',
        f"- Generality: on {v('PfiveRegimes')} synthetic non-TER regimes ARWLF wins {v('PfiveWins')} and loses the "
        'key-skewed one. The paper reports the loss in the abstract and traces it to a specific loop of the kernel.',
        'Every number in the manuscript is generated by a script from the recorded JSONL files, and a consistency '
        'audit traces each one to those files. Code, raw results, guard logs and the scripts are available from '
        f"GitHub, with an archived Zenodo version (concept DOI {v('ZenodoConcept')}) to be updated on submission. "
        'AI coding and writing assistants were used; this is declared in the manuscript as Elsevier policy requires.',
        'A shorter, serial-only precursor of this work was submitted to ACM Transactions on Algorithms and was '
        'declined before review. The present manuscript is a new parallel-systems study, and it is not under '
        'consideration elsewhere. There are no competing interests and no funding to declare.',
        'Sincerely,',
        'Naman Menasagi\nIndependent Researcher, Bengaluru, Karnataka, India\nnaman.menasagi@gmail.com\n'
        'ORCID: 0009-0003-6564-0033',
    ]
    return '\n\n'.join(paras) + '\n'


def sha256(p: Path) -> str:
    h = hashlib.sha256()
    with p.open('rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''):
            h.update(block)
    return h.hexdigest()


ZENODO_DIRS = ('results/arwlf-parallel/phase2', 'results/arwlf-parallel/phase2b', 'results/arwlf-parallel/phase3',
               'results/arwlf-parallel/phase4a', 'results/arwlf-parallel/phase5', 'results/arwlf-parallel/pilot-n108',
               'results/arwlf/full-solve-n108-s0x8001')
ZENODO_SKIP = re.compile(r'\.snap$|pilot_cells8_export/[qxy]\.csv$')


def zenodo_checklist(R: Registry) -> str:
    v = R.v
    files = []
    for d in ZENODO_DIRS:
        for p in sorted((REPO / d).rglob('*')):
            rel = p.relative_to(REPO).as_posix()
            if p.is_file() and not ZENODO_SKIP.search(rel):
                files.append((rel, p.stat().st_size, sha256(p)))
    exes = []
    for key, field, name in (('P2', 'executable_sha256', 'ter_arwlf_parallel_baselines_bench.exe (Phase 2)'),
                             ('P2B_DUCK', 'executable_sha256', 'ter_duckdb_root_bench.exe (Phase 2b)'),
                             ('P2B_CHECK', 'checker_executable_sha256', 'ter_duckdb_root_check.exe (Phase 2b)'),
                             ('P2B_ROOF', 'executable_sha256', 'ter_hw_roofline.exe (Phase 2b)'),
                             ('P5_SPARSE', 'executable_sha256', 'ter_arwlf_generality_bench.exe (Phase 5)')):
        exes.append((name, one((r[field] for r in jsonl(key)), field), SOURCES[key]))
    fr = jsonf('P4A_FREEZE')
    exes.append(('ter_root_snapshot_capture.exe (Phase 4a)', fr['capture_sha256'], SOURCES['P4A_FREEZE']))
    exes.append(('ter_arwlf_solve_attempt.exe (Phase 4a)', fr['solve_sha256'], SOURCES['P4A_FREEZE']))
    out = [
        '# Zenodo new version and Elsevier submission checklist', '',
        'Generated by `build_jpdc_artifacts.py`. Do not edit by hand; rebuild instead.', '',
        '## 1. Zenodo: new version of the existing record', '',
        f"- Open the existing record (concept DOI `{v('ZenodoConcept')}`, previous version "
        f"`{v('ZenodoPrevious')}`) and choose **New version**. Keep the {v('Licence')} licence.",
        '- Reserve the new version DOI before publishing it. Replace `XXXXXXXX` in the `\\ZenodoLink` line of the '
        '`manuscript_jpdc.tex` preamble, recompile the PDF and rerun `audit_jpdc.py`.',
        '- Upload these files to the new version:',
        '  1. `subset-sum-ter-fft-<commit>.zip`: the source tree at the Phase 6 commit (command below).',
        '  2. `subset-sum-ter-fft-<commit>.bundle`: the full-history git bundle '
        '(`reviewer/check_build_sources.py` needs the history).',
        '  3. `manuscript_jpdc.pdf`, the compiled manuscript.',
        '  4. `results-arwlf-parallel-<commit>.zip`: the result files in Section 2 (they are also inside item 1).',
        '  5. The seven executables in Section 3, if the local copies match the recorded SHA-256.',
        '  6. A `SHA256SUMS.txt` listing items 1 to 5.',
        '- Not uploaded: the n=108 snapshots (about 0.8-1.0 GB each). Their SHA-256 values are in the records; '
        'they are regenerated from the seeds with `ter_root_snapshot_capture`. The Phase 2b `q.csv`, `x.csv` '
        'and `y.csv` exports are regenerated by `ter_duckdb_export --cells=8` at commit `72e9d98` (see '
        '`results/arwlf-parallel/phase2b/README.md`).', '',
        'After the commit, run in PowerShell from the repository root (one line):', '',
        '```powershell',
        "$c = (git rev-parse --short HEAD); if ($LASTEXITCODE) { throw 'git rev-parse failed' }; "
        "git archive --format=zip -o \"subset-sum-ter-fft-$c.zip\" HEAD; if ($LASTEXITCODE) { throw 'git archive failed' }; "
        "git bundle create \"subset-sum-ter-fft-$c.bundle\" --all; if ($LASTEXITCODE) { throw 'git bundle failed' }; "
        "Get-FileHash -Algorithm SHA256 \"subset-sum-ter-fft-$c.zip\", \"subset-sum-ter-fft-$c.bundle\", "
        "'paper\\jpdc\\manuscript_jpdc.pdf' | Format-Table -AutoSize",
        '```', '',
        f'## 2. Result files ({len(files)} files; SHA-256 at generation time)', '',
        '| File | Bytes | SHA-256 |', '|---|---:|---|',
    ]
    out += [f'| `{rel}` | {size:,} | `{h}` |' for rel, size, h in files]
    out += ['', '## 3. Executables recorded by the runs', '',
            'Upload a local executable only if `Get-FileHash` gives the recorded value; otherwise state that the '
            'binary is rebuilt from the recorded commit.', '',
            '| Executable | Recorded SHA-256 | Recorded in |', '|---|---|---|']
    out += [f'| {n} | `{h}` | `{s}` |' for n, h, s in exes]
    out += ['', '## 4. Elsevier submission (JPDC), subscription route', '',
            '- [ ] Article type: research paper. Publishing option: **subscription** (no article publishing charge). '
            'Do not select open access unless you intend to pay the APC.',
            '- [ ] Manuscript: `manuscript_jpdc.pdf` plus the LaTeX source zip (`manuscript_jpdc.tex`, '
            '`references_jpdc.bib`, `generated/`, `figures/*.pdf`).',
            '- [ ] Highlights: upload `highlights.txt` as its own file, named with "highlights" (3-5 bullets, '
            'at most 85 characters each, checked by `audit_jpdc.py`).',
            '- [ ] Cover letter: `cover_letter.txt`.',
            '- [ ] Abstract: at most 250 words with no citations (checked by `audit_jpdc.py`).',
            '- [ ] Keywords: as in the manuscript (6).',
            '- [ ] Declaration of competing interest: complete the Elsevier declaration tool (none) so it matches '
            'the manuscript.',
            '- [ ] CRediT author statement, funding statement, data availability and the generative-AI declaration: '
            'present in the manuscript before the references. Confirm the AI tool names and versions are complete.',
            '- [ ] Data and code: push `main` to GitHub first (local `main` is ahead of `origin`). Then publish '
            'the Zenodo version and paste its DOI.',
            '- [ ] ORCID: link 0009-0003-6564-0033 to the Elsevier profile.',
            '- [ ] Confirm in the JPDC portal the review model (single- or double-anonymized), any page limit, '
            'and whether a graphical abstract is wanted. The JPDC guide could not be read automatically '
            '(HTTP 403); the abstract and highlights limits above were confirmed from it.',
            '- [ ] Rerun `python build_jpdc_artifacts.py --check` and `python audit_jpdc.py`; both must pass.',
            '- [ ] Read the compiled PDF in full before upload.', '']
    return '\n'.join(out)


# ---------------------------------------------------------------- output

def numbers_tex(R: Registry) -> str:
    out = ['% Generated by build_jpdc_artifacts.py from the recorded results. Do not edit.',
           '% Source and derivation of every value: provenance.json.']
    for name in sorted(R.items):
        it = R.items[name]
        out.append(f"\\newcommand{{\\{name}}}{{{it['value']}}}% {it['how']}")
    return '\n'.join(out) + '\n'


def tables_tex(R: Registry, D: dict) -> str:
    parts = {'TabRuns': table_runs(R), 'TabScaling': table_scaling(D), 'TabCapacity': table_capacity(D),
             'TabPilot': table_pilot(D), 'TabBaselines': table_baselines(D), 'TabDuck': table_duck(D),
             'TabRoof': table_roof(D), 'TabEndToEnd': table_endtoend(R), 'TabRegimes': table_regimes(R),
             'TabGenerality': table_generality(D)}
    out = ['% Generated by build_jpdc_artifacts.py from the recorded results. Do not edit.']
    for name, body in parts.items():
        out.append(f'\\newcommand{{\\{name}}}{{%\n{body}}}')
    return '\n'.join(out) + '\n'


def provenance_json(R: Registry) -> str:
    used = sorted({s for it in R.items.values() for s in it['sources']})
    doc = {'generator': 'paper/jpdc/build_jpdc_artifacts.py',
           'sources': {k: {'path': SOURCES[k], 'sha256': sha256(path(k)), 'bytes': path(k).stat().st_size}
                       for k in used},
           'macros': {k: R.items[k] for k in sorted(R.items)}}
    return json.dumps(doc, indent=1, sort_keys=False) + '\n'


def compute() -> tuple[Registry, dict]:
    R, D = Registry(), {}
    host_and_constants(R, D)
    pilot(R, D)
    phase3(R, D)
    phase2(R, D)
    phase2b(R, D)
    phase4a(R, D)
    phase5(R, D)
    plan_tests(R)
    return R, D


def outputs(R: Registry, D: dict) -> dict[Path, str]:
    hl = highlights(R)
    for h in hl:
        need(len(h) <= 85, f'highlight longer than 85 characters ({len(h)}): {h}')
    return {
        GEN / 'numbers.tex': numbers_tex(R),
        GEN / 'tables.tex': tables_tex(R, D),
        GEN / 'provenance.json': provenance_json(R),
        HERE / 'highlights.txt': '\n'.join(f'- {h}' for h in hl) + '\n',
        HERE / 'cover_letter.txt': cover_letter(R),
        HERE / 'zenodo_checklist.md': zenodo_checklist(R),
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--no-figures', action='store_true', help='skip the matplotlib figures')
    ap.add_argument('--check', action='store_true', help='compare generated text files with disk; write nothing')
    args = ap.parse_args()
    R, D = compute()
    files = outputs(R, D)
    if args.check:
        stale = [p for p, body in files.items() if not p.is_file() or p.read_text(encoding='utf-8') != body]
        for p in stale:
            print(f'stale: {p.relative_to(REPO).as_posix()}')
        print(f'{len(files) - len(stale)} of {len(files)} generated files current; {len(R.items)} values')
        return 1 if stale else 0
    GEN.mkdir(parents=True, exist_ok=True)
    written = 0
    for p, body in files.items():
        if not p.is_file() or p.read_text(encoding='utf-8') != body:  # keep unchanged files untouched
            p.write_text(body, encoding='utf-8', newline='\n')
            written += 1
    if not args.no_figures:
        figures(R, D)
    print(f'{len(R.items)} values; {written} of {len(files)} files changed'
          + ('' if args.no_figures else '; 5 figures written (PDF, PNG)'))
    return 0


if __name__ == '__main__':
    sys.exit(main())

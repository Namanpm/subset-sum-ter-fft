"""Phase 2b command-line checks on the n=72 smoke only (never the paper root).

Export, run and check a plain and a planted smoke campaign; then the refusals:
a changed table, an incomplete campaign handed to the checker, a misnamed
--duckdb, and --resume of an interrupted campaign (which must reproduce the
same run order and pass the checker).  Exit 77 when the snapshot is missing,
DuckDB is not installed, or the host is not the reference host (exit 5).
"""
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def require(ok, reason):
    if not ok:
        raise RuntimeError(reason)


class HostNotApplicable(Exception):
    """The runner exited 5: a host precondition (AC power, CPU 13 as the
    favored P-core) failed.  It can change mid-test (unplugged, or Windows
    re-ranked the favored core), so any step may hit it; that is a skip,
    not a failure, because the runner is right to refuse."""


def run(cmd, timeout=120):
    if (Path(__file__).resolve().parents[2] / 'bench.lock').exists():
        raise HostNotApplicable('bench.lock present')
    p = subprocess.run([str(c) for c in cmd], timeout=timeout, capture_output=True, text=True)
    if p.returncode == 5:
        raise HostNotApplicable(p.stderr.strip())
    return p


def check_plan(row):
    log = Path(row['log_path']).read_text(encoding='utf-8')
    before, timed = log.split('@query\n')
    settings, plan = before.split('@plan\n')
    actual = settings.split('@settings\n')[1].splitlines()[0].split('|')
    require(actual[0] == str(row['threads']) and actual[2:] == ['', 'false'], 'wrong runtime settings')
    require(before.count('Run Time (s): real ') == 4 and timed.count('Run Time (s): real ') == 2,
            'diagnostics leaked into timing')
    # A family-only join with the arithmetic in a FILTER produced 1.85 billion rows at n=72.
    root, = json.loads(plan)
    node = root
    while node['name'] in ('CREATE_TABLE_AS', 'PROJECTION'):
        node, = node['children']
    require(node['name'] == 'HASH_JOIN', 'expected final hash join')
    conditions = node['extra_info']['Conditions']
    equalities = {frozenset(part.strip() for part in cond.split('=')) for cond in conditions}
    require({frozenset(('u', 'fam')), frozenset(('target_p', 'p'))} <= equalities, 'missing composite hash key')
    build = node['children'][1]
    while build['name'] == 'PROJECTION':
        build, = build['children']
    require(build['extra_info']['Table'].split('.')[-1] == 'y', 'expected Y build')
    script = Path(row['script_path']).read_text()
    query = script.split('@query\n.timer on\n')[1].split('\n.print @export')[0]
    require('EXPLAIN (FORMAT JSON) ' + query in script, 'explained a different statement')
    require(hashlib.sha256(query.encode()).hexdigest() == row['sql_sha256'], 'wrong SQL hash')
    require(hashlib.sha256(Path(row['triples_path']).read_bytes()).hexdigest() == row['triples_sha256'],
            'wrong triples hash')


def main():
    try:
        return checks()
    except HostNotApplicable as e:
        print('SKIPPED: reference host preconditions not met: ' + str(e))
        return 77


def checks():
    export, bench, check, snap = sys.argv[1:]
    if not Path(snap).is_file():
        print('SKIPPED: n=72 snapshot missing')
        return 77
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        for name, extra in (('plain', []), ('plant', ['--plant'])):
            out = tmp / name
            p = run([export, '--snapshot=' + snap, '--out-dir=' + str(out / 'export'), '--smoke'] + extra)
            require(p.returncode == 0, name + ' export: ' + p.stderr)
            p = run([bench, '--export-dir=' + str(out / 'export'), '--out=' + str(out / 'runs.jsonl'),
                     '--run=cli-' + name, '--threads=1,8', '--repeats=1', '--shuffle=7'])
            if 'duckdb.exe not found' in p.stderr:
                print('SKIPPED: DuckDB unavailable: ' + p.stderr.strip())
                return 77
            require(p.returncode == 0, name + ' run: ' + p.stderr)
            for line in (out / 'runs.jsonl').read_text().splitlines():
                check_plan(json.loads(line))
            p = run([check, '--snapshot=' + snap, '--export-dir=' + str(out / 'export'),
                     '--runs=' + str(out / 'runs.jsonl'), '--out=' + str(out / 'check.jsonl')])
            require(p.returncode == 0, name + ' check: ' + p.stdout + p.stderr)
            rows = [json.loads(line) for line in (out / 'check.jsonl').read_text().splitlines()]
            require(len(rows) == 2 and all(r['exact'] for r in rows), name + ' check rows')
            require(all(r['triples'] == (1 if extra else 0) for r in rows), name + ' triple count')
            require(len({r['dataset_sha256'] for r in rows}) == 1, name + ' dataset id')
        plain, plant = tmp / 'plain', tmp / 'plant'
        ids = {json.loads((d / 'runs.jsonl').read_text().splitlines()[0])['dataset_sha256'] for d in (plain, plant)}
        require(len(ids) == 2, 'planted and plain exports share a dataset id')

        # A changed table is refused before any run.
        bad = tmp / 'bad'
        shutil.copytree(plain / 'export', bad / 'export')
        q = (bad / 'export' / 'q.csv').read_text().splitlines(keepends=True)
        q[1] = q[1].rstrip('\n')[:-1] + ('1' if q[1].rstrip('\n')[-1] != '1' else '2') + '\n'
        (bad / 'export' / 'q.csv').write_text(''.join(q))
        p = run([bench, '--export-dir=' + str(bad / 'export'), '--out=' + str(bad / 'runs.jsonl'),
                 '--run=cli-bad', '--threads=1', '--repeats=1'])
        require(p.returncode == 2 and not (bad / 'runs.jsonl').exists(), 'changed table accepted')

        # Correct table hash, wrong declared count. DuckDB must bail before the query.
        manifest = bad / 'export' / 'manifest.txt'
        shutil.copyfile(plain / 'export' / 'q.csv', bad / 'export' / 'q.csv')
        manifest.write_bytes(manifest.read_bytes().replace(b'q_rows=', b'q_rows=1'))
        p = run([bench, '--export-dir=' + str(bad / 'export'), '--out=' + str(bad / 'counts.jsonl'),
                 '--run=cli-counts', '--threads=1', '--repeats=1'])
        require(p.returncode == 4, 'wrong row count accepted: ' + p.stderr)
        log = (bad / 'counts.jsonl.work' / 'run_r0_t1.log').read_text(encoding='utf-8')
        require('q row count mismatch' in log and '@query' not in log, 'late row count check')

        # Keep the runner's compact JSON format and change just one field per case.
        original = [json.loads(line) for line in (plain / 'runs.jsonl').read_text().splitlines()]
        for key, value, reason in (
            ('memory_limit_mib', 42, 'rows differ'), ('order_seed', 99, 'rows differ'),
            ('position', 0, 'campaign order'), ('sql_sha256', '0' * 64, 'SQL identity'),
            ('triples_path', original[0]['triples_path'], 'reused triples path'),
            ('triples_sha256', '0' * 64, 'triples hash mismatch'),
        ):
            changed = [original[0], dict(original[1], **{key: value})]
            candidate = plain / 'changed.jsonl'
            candidate.write_bytes(b''.join((json.dumps(r, separators=(',', ':')) + '\n').encode() for r in changed))
            p = run([check, '--snapshot=' + snap, '--export-dir=' + str(plain / 'export'),
                     '--runs=' + str(candidate), '--out=' + str(plain / 'changed_check.jsonl')])
            require(p.returncode == 2 and reason in p.stderr, 'bad ' + key + ': ' + p.stderr)

        cut = plain / 'cut.jsonl'
        cut.write_bytes((plain / 'runs.jsonl').read_bytes()[:-2])
        p = run([check, '--snapshot=' + snap, '--export-dir=' + str(plain / 'export'), '--runs=' + str(cut),
                 '--out=' + str(plain / 'cut_check.jsonl')])
        require(p.returncode == 2 and 'incomplete JSONL row' in p.stderr, 'truncated row accepted')

        # The checker refuses an incomplete campaign.
        half = plain / 'half.jsonl'
        half.write_text((plain / 'runs.jsonl').read_text().splitlines(keepends=True)[0])
        p = run([check, '--snapshot=' + snap, '--export-dir=' + str(plain / 'export'), '--runs=' + str(half),
                 '--out=' + str(plain / 'half_check.jsonl')])
        require(p.returncode == 2 and 'missing run' in p.stderr, 'incomplete campaign accepted')

        # --duckdb must be named duckdb.exe (bench_guard.ps1 matches the name).
        renamed = tmp / 'db.exe'
        source = json.loads((plain / 'runs.jsonl').read_text().splitlines()[0])['duckdb_path']
        shutil.copyfile(source, renamed)
        p = run([bench, '--export-dir=' + str(plain / 'export'), '--out=' + str(tmp / 'renamed.jsonl'),
                 '--run=cli-renamed', '--threads=1', '--repeats=1', '--duckdb=' + str(renamed)])
        require(p.returncode == 2 and 'duckdb.exe' in p.stderr, 'misnamed DuckDB accepted')

        # --resume: cut a 2 x 2 campaign after its first run, resume, compare.
        res = tmp / 'resume'
        args = ['--export-dir=' + str(plain / 'export'), '--out=' + str(res / 'runs.jsonl'), '--run=cli-resume',
                '--threads=1,8', '--repeats=2', '--shuffle=3']
        res.mkdir()
        p = run([bench] + args)
        require(p.returncode == 0, 'resume source run: ' + p.stderr)
        # Simulate interruption before the initial append. Preserve the original work files.
        (res / 'runs.jsonl').rename(res / 'original.jsonl')
        p = run([bench] + args + ['--resume'])
        require(p.returncode == 0, 'row-zero resume: ' + p.stderr)
        full = (res / 'runs.jsonl').read_text().splitlines(keepends=True)
        require(len(full) == 4, 'resume source rows')
        (res / 'runs.jsonl').write_text(full[0])
        p = run([bench] + args + ['--resume', '--memory-limit-mib=8192'])
        require(p.returncode == 2 and 'memory_limit_mib' in p.stderr, 'unexpected memory-limit response: ' + p.stderr)
        p = run([bench] + args + ['--resume'])
        require(p.returncode == 0, 'resume: ' + p.stderr)
        after = [json.loads(line) for line in (res / 'runs.jsonl').read_text().splitlines()]
        before = [json.loads(line) for line in full]
        require([(r['repeat'], r['position'], r['threads']) for r in after] ==
                [(r['repeat'], r['position'], r['threads']) for r in before], 'resume order drift')
        require([r['session_first_run'] for r in after] == [0, 1, 1, 1], 'resume session')
        p = run([check, '--snapshot=' + snap, '--export-dir=' + str(plain / 'export'),
                 '--runs=' + str(res / 'runs.jsonl'), '--out=' + str(res / 'check.jsonl')])
        require(p.returncode == 0, 'resumed campaign check: ' + p.stdout + p.stderr)
        p = run([bench] + args + ['--resume'])
        require(p.returncode == 2 and 'already complete' in p.stderr, 'resume of a complete campaign: ' + p.stderr)
    print('Phase 2b CLI: plain and planted campaigns exact; plans, timing, refusals and resume retry verified')
    return 0


if __name__ == '__main__':
    sys.exit(main())

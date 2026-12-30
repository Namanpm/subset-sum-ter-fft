"""Phase 5 smoke-scale schema, pin and exactness checks. Never runs the paper scale."""
import json
import re
from pathlib import Path
import subprocess
import sys
import tempfile

P_ORDER = [13, 12, 23, 22, 11, 10, 1, 0]
WIDTH = {'sparse': 64, 'moderate': 36, 'dense': 40, 'skewed': 69}


def require(ok, reason):
    if not ok:
        raise RuntimeError(reason)


class HostNotApplicable(Exception):
    """Exit 5: a host precondition (AC, CPU 13 as the favored P-core) failed.
    It can change mid-test, so a later run may hit it; that is a skip."""


def bench(cmd, check=False, timeout=120, **kwargs):
    p = subprocess.run(cmd, timeout=timeout, **kwargs)
    if p.returncode == 5:
        raise HostNotApplicable(' '.join(cmd[1:]))
    if check and p.returncode != 0:
        raise RuntimeError('exit %d: %s' % (p.returncode, ' '.join(cmd[1:])))
    return p


def rows_of(path):
    return [json.loads(line) for line in path.read_text().splitlines()]


# Pinned to the pre-review SplitMix64 instances, including whole-value maxima.
EXPECTED = {
    'sparse': ('0xf9000f86feaf6398', 76, 2, 6, 1),
    'moderate': ('0x3e74c7d7dce598e', 58, 2, 4, 1),
    'dense': ('0xfdee8f2bc9f02840', 16298, 2, 4, 2),
    'skewed': ('0xd802bcce14015084', 528, 4, 256, 256),
}


def common(row, regime):
    require((row['instance_hash'], row['outputs'], row['q_max_multiplicity'], row['x_max_multiplicity'],
             row['y_max_multiplicity']) == EXPECTED[regime], 'instance or multiplicity drift')
    n = row['threads']
    d = row['digest']
    require(row['phase'] == '5' and row['regime'] == regime and row['scale'] == 'smoke', 'regime label')
    # Q is the join width w (the Phase 2 schema's full key bits); W = min(Q, 64) - 6.
    require(row['Q'] == WIDTH[regime] and row['W'] == min(row['Q'], 64) - 6 and row['cells'] == 4096, 'geometry')
    require(len({k.lower() for k in row}) == len(row), 'keys unique without case (PowerShell ConvertFrom-Json)')
    require(row['main_thread_cpu'] == row['cpu_start'] == row['cpu_end'] == 13, 'CPU 13')
    require(n == row['launched'] == len(row['thread_cpu']) and n in (1, 8, 24), 'launched')
    require(row['thread_cpu'] == row['thread_cpu_start'] == row['thread_cpu_end'], 'worker pins')
    require(row['thread_cpu'][:8] == P_ORDER[:n] and len(set(row['thread_cpu'])) == n, 'P order')
    require(row['exact'] and len(d) == 14 and row['status'] == 'Completed', 'acceptance')
    require(d['triples'] == d['residue'] == d['full_q'] == row['outputs'] and d['structural'] == 0,
            'join authority')
    require(row['outputs'] >= row['planted_witnesses'] > 0 and row['spot_oracle_witnesses'] > 0, 'coverage')
    require(row['logical_pairs'] == row['logical_pairs_total'] == row['q_size'] * row['x_size'], 'pairs')
    require(row['ws_before_mib'] <= row['peak_ws_sampled_mib'] <= row['process_peak_ws_mib'], 'memory')
    require(sum(row['thread_cells']) == 4096 and row['wall_ms'] >= row['run_ms'], 'timings')
    require(row['witnesses'] is None, 'no witness lists in JSONL')
    if row['mode'] == 'digest':
        require(row['witness_count'] is None and row['witness_calls'] == 0, 'replay leakage')
    else:
        require(row['witness_count'] == row['outputs'], 'witness count')


def main():
    try:
        return checks()
    except HostNotApplicable as e:
        print('SKIPPED: reference host preconditions not met during: ' + str(e))
        return 77


def checks():
    exe = sys.argv[1]
    require(sys.argv[2:] in ([], ['--single-core']), 'unknown test option')
    threads = [1] if sys.argv[2:] == ['--single-core'] else [1, 8, 24]
    thread_arg = '--threads=' + ','.join(map(str, threads))
    count = 2 * 3 * len(threads)
    with tempfile.TemporaryDirectory() as tmp:
        out = Path(tmp) / 'skewed.jsonl'
        cmd = [exe, '--regime=skewed', '--smoke', '--out=' + str(out), '--run=cli-smoke']
        # Exit 5: not the reference host. Probe before the refusal checks,
        # whose memory case would otherwise see the host refusal.
        run = subprocess.run(cmd + [thread_arg, '--repeats=2', '--shuffle=0'], timeout=180)
        if run.returncode == 5:
            print('SKIPPED: reference host preconditions not met')
            return 77
        require(run.returncode == 0, 'smoke run')
        refused = Path(tmp) / 'refused.jsonl'
        base = ['--smoke', '--out=' + str(refused), '--run=cli-smoke']
        # --witness is Phase 2's flag; Phase 5 always writes both passes.
        bad_runs = [[exe, '--regime=skewed'] + base + [bad] for bad in
                    ('--threads=6', '--threads=1,1', '--threads=24,', '--shuffle=-1', '--repeats=0',
                     '--memory-limit-mib=1', '--bad-flag', '--witness', '--regime=dense')]
        bad_runs += [[exe, '--regime=tiny'] + base, [exe] + base]
        for bad in bad_runs:
            # The memory case passes parsing and meets the host checks: exit 5 there is a skip.
            p = bench(bad, timeout=30)
            require(p.returncode == 2 and not refused.exists(), ' '.join(bad[1:]))
        rows = rows_of(out)
        require(len(rows) == 2 * count, 'row count')
        before = out.read_bytes()
        require(subprocess.run(cmd, timeout=30).returncode == 2 and out.read_bytes() == before, 'overwrite')
        require({r['backend'] for r in rows} == {'arwlf', 'ips2ra', 'abseil'}, 'method matrix')
        require(len({r['instance_hash'] for r in rows}) == 1, 'instance drift')
        require(len({json.dumps(r['digest'], sort_keys=True) for r in rows}) == 1, 'digest mismatch')
        require(len({(r['backend'], r['threads'], r['mode'], r['repeat']) for r in rows}) == 2 * count, 'duplicates')
        for rep in (0, 1):
            for mode in ('digest', 'witness'):
                positions = [r['position'] for r in rows if r['repeat'] == rep and r['mode'] == mode]
                require(positions == list(range(count // 2)), 'incomplete permutation')
        for row in rows:
            common(row, 'skewed')
            require(row['order'] == 'shuffled' and row['order_seed'] == 0, 'order seed')
            require(row['hi_bits'] == 5 and row['duplicates'] and row['value_law'] == 'uniform', 'skewed law')
            require(row['x_max_multiplicity'] >= 64 and row['q_max_multiplicity'] <= 4 and
                    row['planted_witnesses'] > row['planted_triples'], 'runs in X and Y only, planted copies')
        others = 0
        for regime in ('sparse', 'moderate', 'dense'):
            path = Path(tmp) / (regime + '.jsonl')
            bench([exe, '--regime=' + regime, '--smoke', '--out=' + str(path), '--run=cli-' + regime,
                   thread_arg, '--repeats=1', '--shuffle=0'], check=True)
            rs = rows_of(path)
            require(len(rs) == count and sorted(r['mode'] for r in rs) == ['digest'] * (count // 2) + ['witness'] * (count // 2),
                    regime + ' rows')
            require(len({json.dumps(r['digest'], sort_keys=True) for r in rs}) == 1, regime + ' digests')
            for row in rs:
                common(row, regime)
                require(not row['duplicates'] and row['value_law'] == ('top_cluster' if regime == 'dense'
                                                                        else 'uniform'), regime + ' law')
            others += len(rs)
            if regime == 'dense':
                require(rs[0]['value_law'] == 'top_cluster' and rs[0]['outputs'] > 10000, 'dense volume')
        digest = Path(tmp) / 'order.jsonl'
        bench([exe, '--regime=skewed', '--smoke', '--out=' + str(digest), '--run=cli-smoke',
               thread_arg, '--repeats=1', '--shuffle=0'], check=True)
        require([r['config'] for r in rows_of(digest) if r['mode'] == 'digest'] ==
                [r['config'] for r in rows if r['repeat'] == 0 and r['mode'] == 'digest'], 'shuffle drift')
        # --resume: cut a two-repeat file back to its first repeat, resume, and
        # require the same second-repeat order and digests as the uncut run.
        full, cut = Path(tmp) / 'full.jsonl', Path(tmp) / 'cut.jsonl'
        resume_cmd = [exe, '--regime=dense', '--smoke', '--run=cli-resume', thread_arg,
                      '--repeats=2', '--shuffle=0']
        bench(resume_cmd + ['--out=' + str(full)], check=True)
        whole = full.read_text().splitlines(keepends=True)
        require(len(whole) == 2 * count, 'resume source rows')
        cut.write_text(''.join(whole[:count]) + whole[count][:40])
        require(bench(resume_cmd + ['--out=' + str(cut), '--resume'], timeout=30).returncode == 2,
                'resume accepted a partial row')
        cut.write_text(''.join(whole[:count + 2]))
        p = bench(resume_cmd + ['--out=' + str(cut), '--resume'], timeout=30, capture_output=True, text=True)
        require(p.returncode == 2 and 'partial repeat' in p.stderr, 'final repeat cut short reported as complete')
        bad_rows = [whole[:count - 1], [whole[1], *whole[1:count]], [*whole[2:count], *whole[:2]]]
        for old, new in [('"exact":true', '"exact":false'), ('"triples":16298', '"triples":16299'),
                         ('"witness_count":null', '"witness_count":0'), ('"threads":1,', '"threads":3,'),
                         ('"position":0', '"position":1'), ('"phase":"5"', '"phase":"4"')]:
            changed = [row.replace(old, new) for row in whole[:count]]
            require(changed != whole[:count], 'ineffective mutation ' + old)
            bad_rows.append(changed)
        for old, new in [('"outputs":16298', '"outputs":16299'), ('"triples":16298', '"triples":16299'),
                         ('"exact":true', '"exact":true,"exact":false'), ('"run_ms":', '"bad":'),
                         ('"cpu_start":13', '"cpu_start":12')]:
            first = whole[0].replace(old, new, 1)
            require(first != whole[0], 'ineffective first-row mutation ' + old)
            bad_rows.append([first, *whole[1:count]])
        for pattern, value in [
                (r'"session_first_repeat":0', '"session_first_repeat":1'),
                (r'"units":4096', '"units":18446744073709551616'),
                (r'"witness_calls":0', '"witness_calls":1'),
                (r'"thread_cells":\[[0-9,]+\]', '"thread_cells":[' + ','.join(['0'] * len(threads)) + ']'),
                (r'"thread_pairs":\[[0-9,]+\]', '"thread_pairs":[' + ','.join(['0'] * len(threads)) + ']'),
                (r'"wall_ms":[0-9.]+', '"wall_ms":0.000000'),
                (r'"reference_ms":[0-9.]+', '"reference_ms":0.001'),
                (r'"process_peak_ws_mib":[0-9.]+', '"process_peak_ws_mib":16385.000'),
                (r'"peak_ws_sampled_mib":[0-9.]+', '"peak_ws_sampled_mib":0.000'),
                (r'"utc":"[^"]+"', '"utc":"2026-02-30T25:00:00Z"')]:
            first = re.sub(pattern, value, whole[0], count=1)
            require(first != whole[0], 'ineffective counter mutation ' + pattern)
            bad_rows.append([first, *whole[1:count]])
        # A one-nanosecond difference must be visible without floating-point summation.
        def add_ns(match):
            whole_ms, fraction = match.group(1).split('.')
            ns = int(whole_ms) * 1000000 + int(fraction) + 1
            return '"sum_thread_ms":%d.%06d' % divmod(ns, 1000000)

        first = re.sub(r'"sum_thread_ms":([0-9]+\.[0-9]{6})', add_ns, whole[0], count=1)
        require(first != whole[0], 'ineffective nanosecond mutation')
        bad_rows.append([first, *whole[1:count]])
        first = whole[1].replace('"session_first_repeat":0', '"session_first_repeat":1')
        bad_rows.append([whole[0], first, *whole[2:count]])
        for rows_bad in bad_rows:
            cut.write_text(''.join(rows_bad))
            original = cut.read_bytes()
            require(bench(resume_cmd + ['--out=' + str(cut), '--resume'], timeout=30).returncode == 2 and
                    cut.read_bytes() == original, 'accepted or changed invalid repeat')
        cut.write_text(''.join(whole[:count]))
        bench(resume_cmd + ['--out=' + str(cut), '--resume'], check=True)
        a = rows_of(full)
        b = rows_of(cut)
        require([(r['repeat'], r['config'], r['mode'], json.dumps(r['digest'], sort_keys=True)) for r in a] ==
                [(r['repeat'], r['config'], r['mode'], json.dumps(r['digest'], sort_keys=True)) for r in b],
                'resume drift')
        require([r['session_first_repeat'] for r in b] == [0] * count + [1] * count, 'resume session')
        require(bench(resume_cmd + ['--out=' + str(cut), '--resume'], timeout=30).returncode == 2,
                'resume of a complete run')
        require(bench(resume_cmd + ['--out=' + str(Path(tmp) / 'none.jsonl'), '--resume'],
                      timeout=30).returncode == 2, 'resume without output')
        # Exercise native LF rows without shuffling as well as the CRLF case above.
        given = Path(tmp) / 'given.jsonl'
        plain = [exe, '--regime=sparse', '--smoke', '--run=given', '--threads=1',
                 '--repeats=3', '--out=' + str(given)]
        bench(plain, check=True)
        original = given.read_bytes().splitlines(keepends=True)
        given.write_bytes(b''.join(original[:6]))
        bench(plain + ['--resume'], check=True)
        resumed = given.read_bytes().splitlines(keepends=True)
        given.write_bytes(b''.join(resumed[:12]))
        bench(plain + ['--resume'], check=True)
        require([r['session_first_repeat'] for r in rows_of(given)] == [0] * 6 + [1] * 6 + [2] * 6,
                'given order resume across three sessions')
        missing = Path(tmp) / 'missing' / 'out.jsonl'
        require(bench(resume_cmd + ['--out=' + str(missing)]).returncode == 6 and not missing.exists(),
                'invalid destination must fail without output')
        print('%d skewed and %d other-regime smoke records validated; shuffle and resume replays equal; '
              '%d refusals, %d resume refusals' % (len(rows), others, len(bad_runs) + 1, 4 + len(bad_rows)))
    return 0


if __name__ == '__main__':
    sys.exit(main())

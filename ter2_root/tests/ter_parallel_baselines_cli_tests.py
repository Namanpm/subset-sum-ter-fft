"""Small n=72 schema and pin checks. Never dispatch the paper sample."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile


def require(ok, reason):
    if not ok:
        raise RuntimeError(reason)


class HostNotApplicable(Exception):
    """Exit 5: a host precondition (AC, CPU 13 as the favored P-core) failed.
    It can change mid-test, so a later run may hit it; that is a skip."""


def bench(cmd, check=False, timeout=30):
    p = subprocess.run(cmd, timeout=timeout)
    if p.returncode == 5:
        raise HostNotApplicable(' '.join(cmd[2:]))
    if check and p.returncode != 0:
        raise RuntimeError('exit %d: %s' % (p.returncode, ' '.join(cmd[2:])))
    return p


def main():
    try:
        return checks()
    except HostNotApplicable as e:
        print('SKIPPED: reference host preconditions not met during: ' + str(e))
        return 77


def checks():
    exe, snap = sys.argv[1:]
    if not Path(snap).is_file():
        return 77
    with tempfile.TemporaryDirectory() as tmp:
        out = Path(tmp) / 'smoke.jsonl'
        cmd = [exe, '--snapshot=' + snap, '--out=' + str(out), '--run=cli-smoke', '--smoke']
        # Exit 5: not the reference host (battery, CPU layout). Probe before the
        # refusal checks, whose memory case would otherwise see the host refusal.
        run = subprocess.run(cmd + ['--threads=1,8,24', '--witness', '--repeats=2', '--shuffle=0'],
                             timeout=65)
        if run.returncode == 5:
            print('SKIPPED: reference host preconditions not met')
            return 77
        require(run.returncode == 0, 'smoke run')
        refused = Path(tmp) / 'refused.jsonl'
        bad_cmd = [exe, '--snapshot=' + snap, '--out=' + str(refused), '--run=cli-smoke', '--smoke']
        for bad in ('--threads=6', '--threads=1,1', '--threads=24,', '--shuffle=-1',
                    '--repeats=0', '--sample-seed=5', '--memory-limit-mib=1', '--bad-flag'):
            p = subprocess.run(bad_cmd + [bad], timeout=10)
            require(p.returncode == 2 and not refused.exists(), bad)
        rows = [json.loads(line) for line in out.read_text().splitlines()]
        require(len(rows) == 60, 'row count')
        before = out.read_bytes()
        require(subprocess.run(cmd, timeout=10).returncode == 2 and out.read_bytes() == before, 'overwrite')
        require({r['backend'] for r in rows} == {'arwlf','k2','hash','abseil','ips2ra'}, 'backend matrix')
        require(len({r['sample_id'] for r in rows}) == 1, 'sample ID drift')
        for rep in (0, 1):
            for mode in ('digest', 'witness'):
                positions = [r['position'] for r in rows if r['repeat'] == rep and r['mode'] == mode]
                require(positions == list(range(15)), 'incomplete permutation')
        for stage in ('frozen_k2', 'frozen_arwlf'):
            digests = {json.dumps(r['digest'], sort_keys=True) for r in rows if r['reference'] == stage}
            require(len(digests) == 1, 'native digest mismatch')
        require(len({(r['backend'], r['threads'], r['mode'], r['repeat']) for r in rows}) == 60, 'duplicates')
        require(len({tuple(r['sample_cells']) for r in rows}) == 1, 'sample drift')
        require(len({r['snapshot_sha256'] for r in rows}) == 1, 'snapshot drift')
        require(len({tuple(map(tuple, r['witnesses'])) for r in rows if r['mode'] == 'witness'}) == 1, 'IDs')
        for row in rows:
            n = row['threads']
            require(row['main_thread_cpu'] == row['cpu_start'] == row['cpu_end'] == 13, 'CPU 13')
            require(n == row['launched'] == len(row['thread_cpu']), 'launched')
            require(row['thread_cpu'] == row['thread_cpu_start'] == row['thread_cpu_end'], 'worker pins')
            require(row['thread_cpu'][:8] == [13,12,23,22,11,10,1,0][:n], 'P order')
            require(len(set(row['thread_cpu'])) == n and n in (1, 8, 24), 'unique pins')
            require(row['order'] == 'shuffled' and row['order_seed'] == 0, 'order seed')
            require(row['n'] == 72 and row['sample_kind'] == 'smoke' and row['cells'] == 24, 'smoke')
            require(row['exact'] and len(row['digest']) == 14 and row['status'] == 'Completed', 'acceptance')
            require(row['ws_before_mib'] <= row['peak_ws_sampled_mib'] <= row['process_peak_ws_mib'], 'memory')
            require(sum(row['thread_cells']) == 24 and row['wall_ms'] >= row['run_ms'], 'timings')
            if row['mode'] == 'digest':
                require(row['witnesses'] is None and row['witness_calls'] == 0, 'replay leakage')
        second = Path(tmp) / 'digest.jsonl'
        cmd[2] = '--out=' + str(second)
        bench(cmd + ['--threads=1,8,24', '--repeats=1', '--shuffle=0'], check=True, timeout=20)
        digest = [json.loads(line) for line in second.read_text().splitlines()]
        require(len(digest) == 15 and all(r['mode'] == 'digest' for r in digest), 'digest-only mode')
        require([r['config'] for r in digest] ==
                [r['config'] for r in rows if r['repeat'] == 0 and r['mode'] == 'digest'], 'shuffle drift')
        # --resume: cut a two-repeat file back to its first repeat, resume, and
        # require the same second-repeat order and digests as the uncut run.
        full, cut = Path(tmp) / 'full.jsonl', Path(tmp) / 'cut.jsonl'
        base_cmd = [exe, '--snapshot=' + snap, '--run=cli-resume', '--smoke', '--threads=1,8,24',
                    '--repeats=2', '--shuffle=0']
        bench(base_cmd + ['--out=' + str(full)], check=True, timeout=30)
        whole = full.read_text().splitlines(keepends=True)
        require(len(whole) == 30, 'resume source rows')
        cut.write_text(''.join(whole[:15]) + whole[15][:40])
        require(bench(base_cmd + ['--out=' + str(cut), '--resume'], timeout=10).returncode == 2,
                'resume accepted a partial row')
        cut.write_text(''.join(whole[:15]))
        bench(base_cmd + ['--out=' + str(cut), '--resume'], check=True, timeout=30)
        a = [json.loads(line) for line in whole]
        b = [json.loads(line) for line in cut.read_text().splitlines()]
        require([(r['repeat'], r['config'], json.dumps(r['digest'], sort_keys=True)) for r in a] ==
                [(r['repeat'], r['config'], json.dumps(r['digest'], sort_keys=True)) for r in b], 'resume drift')
        require([r['session_first_repeat'] for r in b] == [0] * 15 + [1] * 15, 'resume session')
        require(bench(base_cmd + ['--out=' + str(cut), '--resume'], timeout=10).returncode == 2,
                'resume of a complete run')
        require(bench(base_cmd + ['--out=' + str(Path(tmp) / 'none.jsonl'), '--resume'],
                               timeout=10).returncode == 2, 'resume without output')
        print('105 validated n=72 records, 9 refusal checks, 3 resume refusals')
    return 0


if __name__ == '__main__':
    sys.exit(main())

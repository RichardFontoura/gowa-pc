#!/usr/bin/env python3
import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
from pathlib import Path

PORT = Path(__file__).resolve().parents[1]
TOOLKIT = Path(os.environ.get('PS3RECOMP_DIR') or sys.exit('error: PS3RECOMP_DIR is not set; source gowa-env.sh')).resolve()
FLAGS = ['-std=gnu17', '-O2', '-fno-inline', '-march=x86-64-v3', '-ffp-contract=off', '-DSPU_LS_NO_PROBES', '-w']
SUMMARY = re.compile(r'SUMMARY pairs=(\d+) trials=\d+ failed=(\d+) crashed=(\d+) inconclusive_runs=(\d+)')


def check_image(image, work, trials, seed, mode):
    exe = work / image.name
    inc = ['-I', str(TOOLKIT / 'include'), '-I', str(TOOLKIT / 'runtime/spu'), '-I', str(image)]
    sources = [str(PORT / 'tests' / 'rc_equiv_harness.c'), str(image / 'spu_recomp.c'), str(image / 'spu_recomp_rc.c')]
    build = subprocess.run(['clang', *FLAGS, *inc, '-o', str(exe), *sources], capture_output=True, text=True)
    if build.returncode != 0:
        return image.name, None, build.stderr[-2000:]
    result = subprocess.run([str(exe), str(trials), str(seed), mode], capture_output=True, text=True)
    return image.name, result.returncode, result.stdout


def main():
    parser = argparse.ArgumentParser(description='Run every lifted SPU function and its register-cached twin '
                                     '(spu_recomp_rc.c) on the same random states and compare the results.')
    parser.add_argument('--spu', type=Path, default=PORT / 'spu')
    parser.add_argument('--work', type=Path, default=PORT / 'scratch' / 'rc-equiv')
    parser.add_argument('--trials', type=int, default=8)
    parser.add_argument('--seed', type=lambda x: int(x, 0), default=0x5EED)
    parser.add_argument('--jobs', type=int, default=max(1, (os.cpu_count() or 2) // 2))
    parser.add_argument('--only', action='append', default=[])
    parser.add_argument('--mode', choices=('raw', 'tame'), default='raw',
                        help='raw uses unconstrained random bits; tame keeps random floats within 2^32')
    args = parser.parse_args()
    images = sorted(p.parent for p in args.spu.glob('*/spu_recomp_rc.c') if not args.only or p.parent.name in args.only)
    if not images:
        sys.exit('no register-cached twins under %s; run tools/spu_regcache.py first' % args.spu)
    args.work.mkdir(parents=True, exist_ok=True)
    totals = [0, 0, 0, 0]
    bad = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        futures = [pool.submit(check_image, image, args.work, args.trials, args.seed, args.mode) for image in images]
        for future in concurrent.futures.as_completed(futures):
            name, code, output = future.result()
            if code is None:
                bad.append(name)
                print('%-32s BUILD FAILED\n%s' % (name, output))
                continue
            m = SUMMARY.search(output)
            if not m:
                bad.append(name)
                print('%-32s NO SUMMARY (exit %d)\n%s' % (name, code, output[-2000:]))
                continue
            values = [int(x) for x in m.groups()]
            totals = [a + b for a, b in zip(totals, values)]
            status = 'ok' if code == 0 else 'FAIL'
            print('%-32s %-4s pairs=%d failed=%d crashed=%d inconclusive_runs=%d' % (name, status, *values))
            if code != 0:
                bad.append(name)
                for line in output.splitlines():
                    if line.startswith('MISMATCH'):
                        print('    ' + line)
    print('TOTAL images=%d pairs=%d failed=%d crashed=%d inconclusive_runs=%d' % (len(images), *totals))
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()

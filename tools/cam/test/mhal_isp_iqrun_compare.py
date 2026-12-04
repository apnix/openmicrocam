#!/usr/bin/env python3
"""Compare the ISP IQ per-IP runner on ARM32, our full mhal.ko against the vendor's.

Usage: mhal_isp_iqrun_compare.py [--ours KO] [--vendor KO]
"""

import argparse
from pathlib import Path
import random

from isp_world import words
from isp_world import OURS
from mhal_isp_iq_compare import IQ_FILE, VENDOR, IqRun, compare_cases, engine_cases

IP_COUNT = 50
API_TABLES = (0x1ce40, 0x36d54)
ALSC_API = 0x2070d          # stock's ALSC API rows, 3 x 0xb0e; grid - 1 at +0x0a and +0x0c
ITP_SWITCHES = (0x53964, 0x53970, 0x538f6, 0x53b70)   # LSC, ALSC, BNR and YCUVM10 interpolation on/off


class RunnerRun(IqRun):
    def call(self, name, *args):
        return self.world.call(name, (self.ctx, *args))


def setting(run, rng, frame):
    """One frame's inputs: gain, colour temperature, ALSC step and the IPs' modes."""
    run.put(0x55bfc, words(frame))
    run.put(0x5377c, words(rng.choice((1024, 1500, 3072, 6000, 40000, 2 ** 20))))
    run.put(0x537a4, words(rng.choice((2000, 2800, 3500, 4100, 5000, 6500, 9000))))
    run.put(0x537ec, words(2800, 4100, 6500))
    run.put(0x53798, words(rng.randrange(3)))
    run.put(0x54738, words(*(rng.choice((1, 2, 3)) for _ in range(IP_COUNT))))
    for switch in ITP_SWITCHES:
        run.put(switch, bytes((rng.randrange(2),)))


def runner_cases(run):
    for pipe in (0, 4, 5):
        rng = random.Random(0x4952 + pipe)
        yield f'IQ init pipe {pipe}', run.initialize(pipe)
        run.put(API_TABLES[0], rng.randbytes(API_TABLES[1] - API_TABLES[0]))
        # The ALSC API rows' grid within 27 x 17: ours bounds a larger one, stock writes past its tables.
        for row in range(3):
            run.put(ALSC_API + row * 0xb0e + 0x0a, bytes((rng.randrange(27), 0, rng.randrange(17))))
        for step in range(6):
            frame = (0, 7, 8, 8, 0, 9)[step]
            setting(run, rng, frame)
            for ip in range(IP_COUNT):
                mode = (2, 3, 1, 3, 4, 2)[step]
                iso = rng.randrange(16)
                label = f'pipe {pipe} frame {frame} IP {ip} mode {mode} ISO {iso}'
                yield label, (run.call('hal_IQ_Set_ALL', ip, iso, mode), run.snapshot())

        run.put(0x544ce, bytes((1,)))
        run.put(0x544d1, bytes((42,)))
        run.put(0x538e4, rng.randbytes(0x29c))
        yield f'pipe {pipe} runner start', (run.call('hal_IQ_Set_INIT'), run.snapshot())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--ours', type=Path, default=OURS, help='our full mhal.ko')
    parser.add_argument('--vendor', type=Path, default=VENDOR)
    args = parser.parse_args()
    data = IQ_FILE.read_bytes()
    count = compare_cases(engine_cases(IqRun(args.vendor, data), api=True),
                          engine_cases(IqRun(args.ours, data), api=True), 'IQ')
    count += compare_cases(runner_cases(RunnerRun(args.vendor, data)),
                           runner_cases(RunnerRun(args.ours, data)), 'runner')
    print(f'ours: {count}/{count} IQ runner cases passed', flush=True)


if __name__ == '__main__':
    main()

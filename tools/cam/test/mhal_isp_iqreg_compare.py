#!/usr/bin/env python3
"""Compare the ISP register writers and the shadow apply on ARM32.

Usage: mhal_isp_iqreg_compare.py [--ours KO] [--vendor KO] [--seed N]
"""

import argparse
from pathlib import Path
import random
import struct

from isp_world import (OURS, IQ_FILE, STOCK_SHADOW_SIZE, VENDOR, IspWorld, item_info, shadow_at, shadow_image,
                       shadow_read, words)
from mhal_isp_hal_compare import WRITER, bringup
from mhal_isp_iq_compare import SHADOW_SIZE, IqRun, compare_cases, engine_cases
from mhal_isp_iqcolor_compare import ColorRun, halfwords

# The writers with an output block, and the one without.
WRITERS = (
    'DECOMP', 'BNR', 'NR3D', 'OBC', 'OBC_P1', 'LSC', 'ALSC', 'HDR', 'GAMA_16to12', 'DPC', 'ANTICT',
    'RGBIR', 'WDRLOC', 'SpikeNR', 'SDC', 'DM', 'CCM', 'HSV', 'GAMA_C2A_ISP', 'R2Y', 'XNR', 'YEE',
    'SIIR', 'PFC', 'GNR', 'UVM', 'ADJUV', 'MXNR', 'YUVGAMA', 'YCUVM10', 'COLORTRANS',
)
SHADOW_IDS = 0x2e
BLOCK = 0x2000
OUTPUTS, OUTPUTS_SIZE = 0x1a1dc, 0x2c64


def sparse(rng, size):
    """Random bytes, half of them zero: flags and enables take both ways."""
    return bytes(value if value & 1 else 0 for value in rng.randbytes(size))


class RegRun(ColorRun):
    def prepare(self, rng, *, mirror, flip):
        self.seed(gain=rng.choice((1024, 3072, 40000)), pipe=rng.choice((0, 0, 0, 1, 4)))
        self.mem.write(self.shadows[0], shadow_image(self.mem, rng.randbytes(STOCK_SHADOW_SIZE)))
        # Some writers read their IP's output block in the context, not the one passed.
        self.put(OUTPUTS, sparse(rng, OUTPUTS_SIZE))
        self.mem.write(self.inputs[0] + 0xc, words(rng.choice((1024, rng.randrange(1, 1 << 14)))))
        # The run state the writers read: mirror, flip, picture size, exposure, ALSC grid.
        self.put(0x55bec, words(mirror, 0, flip))
        self.put(0x55bf8, halfwords(rng.choice((1920, 3840, 641)), rng.choice((1080, 2160, 481))))
        self.put(0x55bfc, words(rng.choice((0, 1, 7))))
        last = self.mem.read(self.inputs[0] + 0x14, 8)
        self.put(0x55c00, last if rng.random() < 0.3 else words(rng.randrange(1024, 1 << 17),
                                                                 rng.randrange(1, 40000)))
        # The ALSC grid within its tables (27 x 17): a larger one is turned past them, in both modules alike.
        self.put(0x55c14, bytes((rng.randrange(1, 28), rng.randrange(1, 18))))
        self.put(0x54706, bytes((rng.randrange(2),)))
        self.mem.write(self.inputs[0] + 0x3c, words(rng.choice((1920, 3000, 3001, 3840))))

    def writer(self, name, block):
        if name == 'INIT':
            return self.call_color('IspRegSetINIT')
        return self.call_color('IspRegSet' + name, self.mem.alloc(block))


def writer_cases(run, seed):
    rng = random.Random(seed)
    for round_ in range(12):
        block = (bytes, rng.randbytes, lambda size: sparse(rng, size))[round_ % 3](BLOCK)
        if round_ & 4:
            block = b'\x01' + block[1:]    # the table goes to the menuload
        # The mirror word carries mirror, flip and rotation (bits 0-2).
        mirror, flip = round_ % 8, round_ >> 1 & 1
        for name in ('INIT', *WRITERS):
            run.prepare(random.Random(f'{seed} {round_} {name}'), mirror=mirror, flip=flip)
            yield f'{name} round {round_}', (run.writer(name, block), run.color_snapshot())


def hdr_cases(run, seed):
    """The HDR luma level is kept between calls and follows the alignment values near it.

    One value 8 % above the last keeps it climbing past 0x8000 and 0xaaaa, where its
    window wraps and it falls; then 16 values near it overflow their 16-bit sum.
    """
    rng = random.Random(seed)
    for step in range(64):
        run.prepare(rng, mirror=0, flip=0)
        climb = min(int(0x400 * 1.08 ** step), 0xffff)
        run.mem.write(run.alignment, halfwords(climb, *[0] * 15) if step < 56 else halfwords(*[0x1400] * 16))
        run.mem.write(run.inputs[0] + 0x28, words(*(rng.randrange(1 << 16) for _ in range(3))))
        block = bytearray(sparse(rng, BLOCK))
        block[0xe:0x10] = halfwords(rng.choice((0, 1, 0x7ff, 0x800, rng.randrange(1 << 16))))
        yield f'HDR step {step}', (run.writer('HDR', bytes(block)), run.color_snapshot())


def write_regs_cases(run, seed, own):
    """own: ours takes the shadow alone; stock also takes its black-level banks. Both start from the same random
    fields."""
    rng = random.Random(seed)
    run.seed()
    shadow, info = run.shadows[0], run.mem.alloc(bytes(0x40))
    for param in range(0x10b, 0x40d):
        # An IP's two header items carry no value; no writer passes them.
        if struct.unpack_from('<I', item_info(run.world, run.mem, run.cfg, param, info)[1], 8)[0] == 0x16:
            continue
        run.mem.write(shadow, shadow_image(run.mem, rng.randbytes(STOCK_SHADOW_SIZE)))
        src = run.mem.alloc(rng.randbytes(0x4000))
        second = () if own else (shadow + shadow_at(run.mem, 'black_level[0]'),)
        run.world.call('WriteRegs', (run.cfg, shadow, *second, src, param))
        yield f'WriteRegs {param:#x}', shadow_read(run.mem, shadow)


def settled(events):
    """The writes without a repeat of the value a register already holds from this step."""
    last, kept = {}, []
    for event in events:
        if event[0] in ('riu', 'writer'):
            where = tuple(event[1:4] if event[0] == 'riu' else event[1:2])
            if last.get(where) == tuple(event):
                continue
            last[where] = tuple(event)
        kept.append(event)
    return kept


def apply_cases(ko, seed):
    w = IspWorld(ko, IQ_FILE.read_bytes())
    for _ in bringup(w):
        pass
    hal = w.ko.u32(w.ko.syms['g_pIspHalHandler'])
    drv = w.ko.u32(w.ko.syms['gIspDrvHandle'])
    writer = w.ko.alloc(words(
        w.callback('iqreg_w', lambda m, a: (w.rec('writer', a[1], a[2] & 0xffff), 0)[1]),
        w.callback('iqreg_wm', lambda m, a: (w.rec('writer', a[1], a[2] & 0xffff, a[3] & 0xffff), 0)[1]),
        0, 0, 0))
    rng = random.Random(seed)
    image = w.ko.alloc(bytes(SHADOW_SIZE))
    for mode, target in (('cpu', 0), ('writer', writer)):
        w.ko.write(hal + WRITER, words(target))
        for name in ('DrvIsp_ApplyShadow', 'DrvIsp_ApplySimpleBayerShadow'):
            for shadow_id in range(SHADOW_IDS + 2):
                w.ko.write(image, shadow_image(w.ko, rng.randbytes(STOCK_SHADOW_SIZE)))
                black_level = image + shadow_at(w.ko, 'black_level[0]')
                step = w.step(name, name, (drv, image, black_level, shadow_id))
                yield f'{mode} {name} {shadow_id:#x}', (step['ret'], settled(step['events']))
    step = w.step('DrvIsp_ApplyWdrEfRatio', 'DrvIsp_ApplyWdrEfRatio', ())
    yield 'DrvIsp_ApplyWdrEfRatio', (step['ret'], step['events'])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--ours', type=Path, default=OURS, help='our full mhal.ko')
    parser.add_argument('--vendor', type=Path, default=VENDOR)
    parser.add_argument('--seed', type=int, default=1)
    parser.add_argument('--only', choices=('writers', 'write', 'apply', 'engine'))
    args = parser.parse_args()
    data = IQ_FILE.read_bytes()
    count = 0
    if args.only in (None, 'writers'):
        count += compare_cases(writer_cases(RegRun(args.vendor, data), args.seed),
                               writer_cases(RegRun(args.ours, data), args.seed), 'writers')
        count += compare_cases(hdr_cases(RegRun(args.vendor, data), args.seed),
                               hdr_cases(RegRun(args.ours, data), args.seed), 'HDR')
    if args.only in (None, 'write'):
        count += compare_cases(write_regs_cases(RegRun(args.vendor, data), args.seed, False),
                               write_regs_cases(RegRun(args.ours, data), args.seed, True), 'WriteRegs')
    if args.only in (None, 'apply'):
        count += compare_cases(apply_cases(args.vendor, args.seed), apply_cases(args.ours, args.seed),
                               'apply')
    if args.only in (None, 'engine'):
        count += compare_cases(engine_cases(IqRun(args.vendor, data), api=True),
                               engine_cases(IqRun(args.ours, data), api=True), 'engine')
    print(f'ours: {count}/{count} iqreg cases passed', flush=True)


if __name__ == '__main__':
    main()

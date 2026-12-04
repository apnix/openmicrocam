#!/usr/bin/env python3
"""Compare the kernel AE of ISP 3a against the stock ARM32 module through what AE gives outside, byte for byte:
the output block and the Get handlers' payloads after AeInit, the exposure-table setters, the sensor-limit update,
every AE API handler, and DoAe frame by frame. --ours is our full mhal.ko.

Usage: python3 mhal_isp_ae_compare.py [--ours KO] [--vendor KO]
"""

import argparse
from pathlib import Path
import random
import struct

from isp_world import OURS, IQ_FILE, IspWorld, VENDOR, check

# The Get handlers that show AE's state outside: name, payload size.
SEEN = (('QueryExposureInfo', 572), ('GetFlickerInfo', 12), ('GetStrategyEXInfo', 14), ('GetHistWghtY', 520),
        ('GetDayNightInfo', 4), ('GetExposureLimit', 32), ('GetPlainExpTbl', 0x104), ('GetPlainShortExpTbl', 0x104))
TABLE_ITEMS = {0x2d: 'long', 0x2e: 'long', 0x2f: 'short', 0x30: 'short'}


def init_param(shutter=(30, 33333), gain=(1024, 0x3e000), isp_max=0x3fff, step=1,
               short_shutter=(30, 33333), short_gain=(1024, 0x3e000)):
    data = bytearray(0x5c)
    struct.pack_into('<5H', data, 0x20, 18, shutter[0], gain[0], short_shutter[0], short_gain[0])
    struct.pack_into('<12I', data, 0x2c, 0x5c, 30, 10000, step, step, 1024, 1024, isp_max,
                     shutter[1], gain[1], short_shutter[1], short_gain[1])
    return bytes(data)


INIT_PARAMS = (
    init_param(),
    init_param(shutter=(0, 1000000), gain=(0, 0x100000), isp_max=1000),
    init_param(shutter=(500, 400), gain=(4096, 2048), isp_max=0x3ffff, step=0),
    init_param(short_shutter=(10, 20), short_gain=(512, 0x7fffffff)),
)


def table(rows):
    data = bytearray(0x198)
    struct.pack_into('<H', data, 0, len(rows))
    for i, (aperture, shutter, gain, sensor_gain) in enumerate(rows):
        struct.pack_into('<HHIII', data, 0x14 + 16 * i, aperture, 0, shutter, gain, sensor_gain)
    return bytes(data)


CAMERA_ROWS = [(18, 300, 1024, 1024), (18, 10000, 1024, 1024), (18, 10000, 4096, 4096),
               (18, 33333, 4096, 4096), (18, 33333, 65536, 16384)]
TABLES = (
    CAMERA_ROWS,
    [],
    [(16, 1 + i * 2000, 1024 << (i % 6), 1024 << (i % 5)) for i in range(16)],
    [(10, 1, 0x80000, 1024), (220, 999999, 1024, 1024)],
    [(18, 500, 2048, 1024), (18, 2000000000, 2048, 1024)],
    [(18, 500, 1024, 512)],
    [(18, 500, 1024, 1024), (18, 600, 1024, 0)],
    [(18, 300, 1024, 1024)] * 3,
)


def curve(points, y, x):
    return struct.pack('<HH16i16i', points, 0, *(y + [0] * (16 - len(y))), *(x + [0] * (16 - len(x))))


def strategy_ex(rng, bright, dark):
    words = [rng.randrange(0, 3000) for _ in range(64)]
    return (struct.pack('<3IHH', 1, 2, 0, bright, 0) + struct.pack('<16i', *sorted(rng.randrange(-90000, 90000) for _ in range(16)))
            + struct.pack('<64i', *words) + struct.pack('<HH', dark, 0)
            + struct.pack('<16i', *sorted(rng.randrange(-90000, 90000) for _ in range(16)))
            + struct.pack('<64i', *(w // 2 for w in words)))


def strategy_ex_flat(enable, mode, priority, bright, dark):
    """Strategy-EX flat over BV in each half: (level, share, target, offset) each."""
    axis = struct.pack('<HH16i', 2, 0, -300000, 400000, *[0] * 14)
    half = lambda values: axis + b''.join(struct.pack('<16i', v, v, *[0] * 14) for v in values)
    return struct.pack('<3I', enable, mode, priority) + half(bright) + half(dark)


def api_cases():
    """(handler, payload): a Get gets a patterned buffer."""
    rng = random.Random(3)
    get = lambda size: bytes(rng.randrange(256) for _ in range(size))
    cases = []
    for ev, grad in ((-3 * 16384, 0), (16384, 5), (2 * 16384, 25)):
        cases += [('SetEVComp', struct.pack('<iI', ev, grad)), ('GetEVComp', get(8))]
    for mode in (0, 4, 9):
        cases += [('SetExpMode', struct.pack('<I', mode)), ('GetExpMode', get(4))]
    for side in ('', 'Short'):
        for fn, sg, dg, us in ((18, 2048, 1024, 10000), (18, 500, 1024, 10000), (5000, 4096, 3000, 33333),
                               (16, 0x3e001, 1024, 100), (22, 1024, 1024, 29)):
            cases += [(f'SetManualExpo{side}', struct.pack('<HHIII', fn, 0, sg, dg, us)),
                      (f'GetManualExpo{side}', get(16))]
    for paused in (1, 0, 1, 1, 7):
        cases += [('SetState', struct.pack('<I', paused)), ('GetState', get(4))]
    cases += [('SetTarget', curve(3, [300, 400, 500], [-20000, 0, 40000])), ('GetTarget', get(0x84))]
    for thd, x, y in (((0, 300), [100, 470, 470, 2000], [200, 120, 120, 200]),
                      ((9, 7), [1, 2, 3, 4], [1024, 5, 6, 1025]), ((5, 5), [1, 2, 3, 0], [9, 9, 9, 9]),
                      ((5, 5), [1, 2, 3, 4], [0, 9, 9, 9]), ((200, 1), [10, 20, 30, 40], [1024, 1, 1, 1024])):
        cases += [('SetConverge', struct.pack('<10I', *thd, *x, *y)), ('GetConverge', get(40))]
    for limits in ((0, 2000000, 5, 300, 100, 70000, 0x3e000 * 2, 0x3ffff),
                   (300, 30000, 18, 18, 2048, 1024, 65536, 4096), (20, 10, 220, 10, 0x10400, 0x20000, 1024, 1024)):
        cases += [('SetExposureLimit', struct.pack('<8I', *limits)), ('GetExposureLimit', get(32))]
    for rows in (TABLES[2], CAMERA_ROWS * 3 + CAMERA_ROWS[:1]):
        api = struct.pack('<I', len(rows)) + table(rows)[0x14:0x114]
        for side in ('', 'Short'):
            cases += [(f'SetPlain{side}ExpTbl', api), (f'GetPlain{side}ExpTbl', get(0x104))]
        cases += [('SetExposureLimit', struct.pack('<8I', 30, 30000, 10, 220, 1024, 1024, 4096, 4096)),
                  ('GetExposureLimit', get(32))]
    for metering in (0, 1, 5):
        cases += [('SetWinWgtType', struct.pack('<I', metering)), ('GetWinWgtType', get(4))]
    cases += [('SetWinWgt', struct.pack('<I', 1) + get(3072)), ('GetWinWgt', get(3076))]
    for flicker in (1, 2, 3, 0, 4, 2):
        cases += [('SetFlicker', struct.pack('<I', flicker)), ('GetFlicker', get(4))]
    for ex in ((2, 5, 0, 150, 0, 20, 7), (1, 0, 50, 50, 3, 2, 0), (0, 1, 100, 1, 10, 1, 1)):
        cases += [('SetFlickerEX', struct.pack('<IIBBBBI', *ex)), ('GetFlickerEX', get(16))]
    cases += [('GetFlickerInfo', get(12))]
    upper, lower = curve(3, [1, 2, 3], [4, 5, 6]), curve(2, [7, 8], [9, 10])
    for strategy in (struct.pack('<II', 1, 50) + upper + curve(0, [], []) + bytes(24),
                     struct.pack('<II', 2, 70) + upper + lower + struct.pack('<6I', *range(1, 7))):
        cases += [('SetStrategy', strategy), ('GetStrategy', get(0x128))]
    for bright, dark in ((5, 3), (16, 1), (0, 0)):
        cases += [('SetStrategyEX', strategy_ex(rng, bright, dark)), ('GetStrategyEX', get(660))]
    cases += [('GetStrategyEXInfo', get(14))]
    for rgbir in ((1, 2400, 2500), (0, 7, 9)):
        cases += [('SetRGBIRAE', struct.pack('<IHH', *rgbir)), ('GetRGBIRAE', get(8))]
    cases += [('SetAEHDR', curve(4, [1, 2, 3, 4], [5, 6, 7, 8])[:2] + b'\x99\x99' + curve(4, [1, 2, 3, 4], [5, 6, 7, 8])[4:]),
              ('GetAEHDR', get(0x84))]
    for stabilizer in ((5, 30, 200), (0, 4, 50)):
        cases += [('SetStabilizer', struct.pack('<IHH', *stabilizer)), ('GetStabilizer', get(8))]
    cases += [('SetDayNightDetection', struct.pack('<3I', 1, 0x7fffffff, 600)), ('GetDayNightDetection', get(12))]
    for night, threshold in ((1, 0x7fffffff), (1, -0x7fffffff), (0, 0x7fffffff)):
        cases += [('SetDayNightDetection', struct.pack('<Ii', night, threshold) + struct.pack('<I', 600)),
                  ('QueryExposureInfo', get(572)), ('GetDayNightInfo', get(4))]
    cases += [('GetHistWghtY', get(520))]
    return cases


class AeWorld:
    """One module with a loaded IQ configuration, or with the IQ items given by the test."""

    def __init__(self, ko, items=None):
        self.w = IspWorld(ko, b'')
        if items is None:
            slot = self.w.ko.alloc(bytes(4))
            self.w.call('Cfg_InitDbgBuf', (slot,), limit=50_000_000)
            self.cfg = struct.unpack('<I', self.w.ko.read(slot, 4))[0]
            self.w.call('cfg_InitBinInfo', (self.cfg, self.w.ko.alloc(IQ_FILE.read_bytes())),
                        limit=500_000_000)
        else:
            self.cfg = 0x5a5a0000
            self.w.replace('cfg_getcfgbyenum', 3, lambda m, a: self._item(items, a))

    def _item(self, items, args):
        data = items.get(args[1])
        if data is not None:
            self.w.ko.write(args[2], data)
        return 0

    def init(self, param, blocks=0):
        attr = self.w.ko.alloc(param)
        stats = self.w.ko.alloc(struct.pack('<4I2I', 0x58, 0, 0, 0, blocks, blocks).ljust(0x58, b'\0'))
        out = self.w.ko.alloc(bytes(0x90))
        handle = self.w.call('AeInit', (self.cfg, attr, stats, out), limit=50_000_000)
        return handle, attr, out

    def seen(self, handle, out=None):
        """What AE shows outside: the output block and the payloads of the state Get handlers."""
        pattern = bytes(range(256)) * 3
        payloads = []
        for name, size in SEEN:
            buf = self.w.ko.alloc(pattern[:size])
            status = self.w.call(f'DrvAlgo_IF_AE_{name}', (handle, buf), limit=5_000_000)
            payloads.append((name, status, self.w.ko.read(buf, size)))
        return self._mask_dark_count(handle, payloads), out and self.w.ko.read(out, 0x90)

    def _mask_dark_count(self, handle, payloads):
        """Stock counts the dark pixels up to bin level / 2 and reads past its 128-bin histogram for a dark level
        outside 0..255; ours counts the histogram only (decisions 2026-12-02 03:5x). The Strategy-EX status's dark
        count is compared only while every dark level point lies inside."""
        buf = self.w.ko.alloc(bytes(660))
        self.w.call('DrvAlgo_IF_AE_GetStrategyEX', (handle, buf), limit=5_000_000)
        ex = self.w.ko.read(buf, 660)
        points = min(struct.unpack_from('<H', ex, 336)[0], 16)
        levels = struct.unpack_from(f'<{points}i', ex, 404)
        if all(0 <= level <= 255 for level in levels):
            return payloads
        return [(name, status, data[:8] + b'\xff\xff' + data[10:] if name == 'GetStrategyEXInfo' else data)
                for name, status, data in payloads]


class Scene:
    """Blocks of a fixed reflectance whose luminance follows the exposure the AE applied: spread evenly, or a share
    of white blocks on a dark scene."""

    def __init__(self, seed, white=None):
        rng = random.Random(seed)
        if white is None:
            self.reflectance = [rng.randrange(1, 256) for _ in range(1024)]
        else:
            self.reflectance = [255 if rng.random() < white else rng.randrange(1, 16) for _ in range(1024)]

    def stats(self, level, exposure, cells):
        """Block averages and the two histograms for one frame; exposure is shutter x gain x ISP gain."""
        scale = level * exposure // (10000 << 20)
        ys = [min(255, r * scale >> 10) for r in self.reflectance[:cells]]
        blocks = b''.join(bytes((y, min(255, y + 3), max(0, y - 3), y)) for y in ys)
        hist, ir = [0] * 128, [0] * 256
        for y in ys:
            hist[y >> 1] += 32
            ir[y // 3] += 8
        return blocks, struct.pack('<128H', *hist), struct.pack('<256H', *ir)


# (label, frames, HDR, blocks per side, run switch, debug bits, fps, scene level by frame, API cases by frame[,
# share of white blocks])
API_SETS = [case for case in api_cases() if case[0].startswith('Set') and len(case) == 2]
FRAME_RUNS = (
    ('dark to bright', 40, 0, 32, 1, 0, 30, {0: 64, 15: 4096, 30: 400}, {}),
    ('HDR', 30, 1, 32, 1, 0x40, 30, {0: 900, 12: 20}, {}),
    ('16 x 16 blocks', 20, 0, 16, 1, 0, 25000, {0: 1500}, {}),
    ('processing off', 10, 0, 32, 0, 0x140, 60, {0: 300}, {}),
    ('API blocks', len(API_SETS) + 5, 0, 32, 1, 0x100, 30, {0: 700, 20: 3000},
     {i + 2: case for i, case in enumerate(API_SETS)}),
    ('pause and resume', 16, 0, 32, 1, 0, 30, {0: 500, 8: 2000},
     {4: ('SetState', struct.pack('<I', 1)), 10: ('SetState', struct.pack('<I', 0))}),
    ('HDR from the ratio curve', 20, 2, 32, 1, 0, 30, {0: 900, 10: 30}, {}),
    ('linear exposure', 30, 1, 32, 1, 0x10, 30, {0: 64, 10: 4096, 20: 300}, {}),
    ('exposure modes held', 36, 0, 32, 1, 0, 30, {0: 600, 6: 2500, 12: 90, 18: 2500, 24: 90, 30: 1200},
     {1 + 6 * mode: ('SetExpMode', struct.pack('<I', mode)) for mode in (1, 2, 3, 4, 0)}),
    ('Strategy-EX modes', 26, 0, 32, 1, 0, 30, {0: 700, 5: 3000, 10: 150, 16: 1200, 22: 60},
     {1: ('SetStrategyEX', strategy_ex_flat(1, 1, 1, (200, 20, 600, 450), (40, 100, 150, 2000))),
      7: ('SetStrategyEX', strategy_ex_flat(1, 0, 0, (230, 10, 900, 450), (20, 50, 150, 2000))),
      13: ('SetStrategyEX', strategy_ex_flat(1, 2, 1, (120, 5, 900, 450), (60, 300, 800, 2000))),
      19: ('SetStrategyEX', strategy_ex_flat(0, 1, 0, (200, 20, 1800, 300), (40, 100, 300, 400)))}),
    # Flicker detection at start, then the run-time detector and the stabilizer on a level that repeats every
    # three frames: the start-up steps see uneven changes, the run-time cycles and the motion test see the pattern.
    ('flicker and motion', 60, 0, 32, 1, 0, 30,
     {**{f: 1000 + f * 37 % 7 * 8 for f in range(16)}, **{f: 1000 + 30 * (f % 3 != 0) for f in range(16, 60)}},
     {1: ('SetFlicker', struct.pack('<I', 3)), 14: ('SetStabilizer', struct.pack('<IHH', 1, 2, 10)),
      16: ('SetFlickerEX', struct.pack('<IIBBBBI', 1, 0, 90, 100, 1, 1, 0))}),
    ('tone strategies', 24, 0, 32, 1, 0x4, 30, {0: 900, 4: 3000, 8: 120, 12: 2500, 16: 90, 20: 1200},
     {1 + 8 * mode: ('SetStrategy', struct.pack('<II', mode, 700) + curve(2, [300, 300], [-500000, 500000])
                     + curve(2, [250, 250], [-500000, 500000]) + struct.pack('<6I', 600, 300, 400, 700, 512, 512))
      for mode in (0, 1, 2)}),
    ('RGB-IR held', 16, 0, 32, 1, 0, 30, {0: 900, 8: 2500},
     {1: ('SetRGBIRAE', struct.pack('<IHH', 1, 900, 10))}),
    # The tone balance's parts on contrast: a black start, then a few, half or all white blocks on a dark scene; the
    # strategy's bounds widened so that its target is not held at the BV target.
    *((f'tone balance, {name} white', 20, 0, 32, 1, 0, 30, {0: 0, 2: 900, 8: 3000, 14: 200},
       {1: ('SetStrategy', struct.pack('<II', 2, 700) + curve(2, [2000, 2000], [-500000, 500000])
                           + curve(2, [2000, 2000], [-500000, 500000]) + struct.pack('<6I', 0, 0, 0, 0, 0, 0))},
       white) for name, white in (('few', 0.04), ('half', 0.5), ('all', 1.0))),
)


def ae_input(w, out, stats, hdr, side, run, flags, fps):
    """The DoAe input block as the frame part fills it from the last output."""
    k = w.w.ko
    o = k.read(out, 0x90)
    blocks, hist, ir = stats
    avg = k.alloc(blocks)
    data = bytearray(0x58)
    struct.pack_into('<4I2I2I', data, 0, 0x58, k.alloc(hist), 0, k.alloc(ir), side, side, avg, avg if hdr else 0)
    struct.pack_into('<H', data, 0x20, struct.unpack_from('<H', o, 0x88)[0])
    data[0x24:0x3c] = o[8:0x20]
    struct.pack_into('<2I', data, 0x3c, *struct.unpack_from('<2I', o, 0x24))
    data[0x4c] = hdr
    struct.pack_into('<2I', data, 0x50, k.alloc(struct.pack('<2I', run, flags)), fps)
    return k.alloc(bytes(data))


def zero_point_curve(call):
    """Strategy-EX curves without points: our Interp_LUT (iq, in every module under test) gives the first point, the
    stock one reads the curve's header; a decided difference on malformed input (decisions.md 2026-11-30 13:3x)."""
    name, payload = call
    return name == 'SetStrategyEX' and struct.unpack_from('<H', payload, 12)[0] == 0


def frame_runs(worlds, count):
    for label, frames, hdr, side, run, flags, fps, levels, calls, *white in FRAME_RUNS:
        states = [w.init(INIT_PARAMS[0], 32) for w in worlds]
        for w, (_, _, out) in zip(worlds, states):
            # AeInit leaves the aperture out; the frame part starts from the lens's F1.8.
            w.w.ko.write(out + 0x88, struct.pack('<H', 18))
        scene, level = Scene(len(label), *white), 0
        for frame in range(frames):
            level = levels.get(frame, level)
            results = []
            for w, (handle, _, out) in zip(worlds, states):
                if frame in calls and not zero_point_curve(calls[frame]):
                    name, payload = calls[frame]
                    w.w.call(f'DrvAlgo_IF_AE_{name}', (handle, w.w.ko.alloc(payload)), limit=5_000_000)
                shutter, gain, isp_gain = struct.unpack_from('<3I', w.w.ko.read(out, 0x14), 8)
                stats = scene.stats(level, shutter * gain * isp_gain, side * side)
                status = w.w.call('DoAe', (handle, ae_input(w, out, stats, hdr, side, run, flags, fps), out),
                                  limit=50_000_000)
                results.append((status & 0xffffffff, *w.seen(handle, out)))
            for part, a, b in zip(('status', 'handlers', 'output'), *results):
                check(b, a, f'{label} frame {frame}: {part}')
                count[0] += 1


def compare(stock, ours, label, count):
    for part, a, b in zip(('handlers', 'output'), stock, ours):
        check(b, a, f'{label}: {part}')
        count[0] += 1


def run(vendor, ours):
    count = [0]
    worlds = [AeWorld(vendor), AeWorld(ours)]
    for i, param in enumerate(INIT_PARAMS):
        states = [w.init(param) for w in worlds]
        compare(*(w.seen(h, out) for w, (h, _, out) in zip(worlds, states)), f'IQ AeInit #{i}', count)
        if i == 0:
            first = states
    for i, rows in enumerate(TABLES):
        for short, setter in enumerate(('pAE_SetPlainExpTbl', 'pAE_SetPlainShortExpTbl')):
            results = []
            for w, (handle, _, _) in zip(worlds, first):
                buf = w.w.ko.alloc(table(rows))
                # Ours sets either table with one function.
                call = (setter, (handle, buf)) if w is worlds[0] else ('ae_set_table', (handle, buf, short))
                status = w.w.call(*call, limit=5_000_000)
                results.append((status, w.w.ko.read(buf, 0x198), w.seen(handle)[0]))
            for part, a, b in zip(('status', 'table', 'handlers'), *results):
                check(b, a, f'{setter} table #{i}: {part}')
                count[0] += 1
    for i, param in enumerate(INIT_PARAMS):
        snaps = []
        for w, (handle, _, _) in zip(worlds, first):
            status = w.w.call('AeInitParamConversion', (handle, w.w.ko.alloc(param)), limit=1_000_000)
            snaps.append((status, w.seen(handle)[0]))
        check(snaps[1], snaps[0], f'AeInitParamConversion #{i}')
        count[0] += 1

    for i, (name, payload) in enumerate(api_cases()):
        results = []
        for w, (handle, _, _) in zip(worlds, first):
            buf = w.w.ko.alloc(payload)
            status = w.w.call(f'DrvAlgo_IF_AE_{name}', (handle, buf), limit=5_000_000)
            null = w.w.call(f'DrvAlgo_IF_AE_{name}', (0, buf), limit=1_000_000)
            results.append((status, null, w.w.ko.read(buf, len(payload)), w.seen(handle)[0]))
        for part, a, b in zip(('status', 'no object', 'payload', 'handlers'), *results):
            check(b, a, f'API #{i} {name}: {part}')
            count[0] += 1
    frame_runs(worlds, count)
    for w, (handle, _, _) in zip(worlds, first):
        check(w.w.call('AeRelease', (handle,), limit=1_000_000), 0, 'AeRelease')

    cases = [{}] + [{item: table(rows)[:2] if item in (0x2d, 0x2f) else table(rows)[0x14:0x114]
                     for item in TABLE_ITEMS} for rows in TABLES]
    for i, items in enumerate(cases):
        worlds = [AeWorld(vendor, items), AeWorld(ours, items)]
        for j, param in enumerate(INIT_PARAMS[:2]):
            states = [w.init(param) for w in worlds]
            compare(*(w.seen(h, out) for w, (h, _, out) in zip(worlds, states)),
                    f'items #{i} AeInit #{j}', count)
    return count[0]


def main():
    parser = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    parser.add_argument('--vendor', type=Path, default=VENDOR)
    parser.add_argument('--ours', type=Path, default=OURS, help='our full mhal.ko')
    args = parser.parse_args()
    checks = run(args.vendor, args.ours)
    print(f'{args.ours.name}: {checks}/{checks} differential checks passed', flush=True)


if __name__ == '__main__':
    main()

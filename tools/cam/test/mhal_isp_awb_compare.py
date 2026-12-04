#!/usr/bin/env python3
"""Compare kernel AWB against stock ARM32 on laptop through what AWB gives outside: the output block, the API
payloads and statuses, the IQ items it reads.

Usage: mhal_isp_awb_compare.py [--ours KO] [--vendor KO]
"""

import argparse
from pathlib import Path
import struct

from isp_world import OURS, BOOT_IQ, IQ_FILE, VENDOR, IspWorld, check, kernel_3a, words


OUTPUT_SIZE = 0x44
GRID_COLS, GRID_ROWS = 128, 90
GRID_BYTES = GRID_COLS * GRID_ROWS * 3
IQ_ITEMS = (
    (0xe5, 1), (0xe6, 1), (0xe7, 1), (0xe4, 2), (0xd8, 320), (0xd9, 20),
    (0xe0, 2), (0xe1, 2), (0xda, 360), (0xdc, 360), (0xdd, 360),
    (0xe2, 2), (0xe3, 2), (0xea, 1), (0xdb, 360), (0xeb, 2), (0xec, 2), (0xed, 2),
)


def halfwords(*values):
    return struct.pack(f'<{len(values)}H', *values)


def pattern(size):
    return (bytes(range(1, 251)) * (1 + size // 250))[:size]


def iq_config(world, data):
    slot = world.ko.alloc(bytes(4))
    world.call('Cfg_InitDbgBuf', (slot,), limit=50_000_000)
    cfg = world.ko.u32(slot)
    world.call('cfg_InitBinInfo', (cfg, world.ko.alloc(data)), limit=500_000_000)
    return cfg


def recorded_grids(vendor):
    """Capture the data the stock ISP world delivers to DoAwb during its realtime run."""
    boot_iq = BOOT_IQ.read_bytes()
    world = IspWorld(vendor, IQ_FILE.read_bytes())
    frames = []
    for step in kernel_3a(world, boot_iq):
        for e in step['events']:
            if tuple(e[:2]) != ('entry', 'DoAwb'):
                continue
            addr = e[3][1]
            data = world.ko.read(addr, 0x48)
            long, short, debug = struct.unpack_from('<3I', data, 0x3c)
            if long and world.ko.u32(debug) == 1:
                frames.append((data[:0x3c], world.ko.read(long, GRID_BYTES),
                               world.ko.read(short, GRID_BYTES) if data[0x12] == 1 else None))
    check(bool(frames), True, 'recorded AWB frames')
    return frames


def tuning():
    """IQ with ten distinct light bands and a threshold that admits three measured lights."""
    areas = []
    for i in range(10):
        left = 30 + 12 * i
        top = 170 - 10 * i
        right, bottom = left + 18, top - 24
        areas += [left, top, left, bottom, right, bottom, right, top]
    values = {
        0xd8: words(*areas), 0xd9: halfwords(*(7500 - i * 500 for i in range(10))),
        0xda: halfwords(*([100] * 180)), 0xdb: halfwords(*([15] * 180)),
        0xdc: halfwords(*([105] * 180)), 0xdd: halfwords(*([95] * 180)),
        0xe0: halfwords(1), 0xe1: halfwords(9), 0xe2: halfwords(244), 0xe3: halfwords(4),
        0xe4: halfwords(8), 0xe5: bytes([20]), 0xe6: bytes([30]), 0xe7: bytes([45]),
        0xea: bytes([10]), 0xeb: halfwords(40), 0xec: halfwords(3), 0xed: halfwords(4),
    }
    return [(item, values[item], 0) for item, _ in IQ_ITEMS]


class AwbRun:
    def __init__(self, ko):
        self.world = IspWorld(ko, b'')
        self.mem = self.world.ko
        self.input = self.mem.alloc(bytes(0x48))
        self.output = self.mem.alloc(bytes(OUTPUT_SIZE))
        self.grid = self.mem.alloc(bytes(GRID_BYTES))
        self.short = self.mem.alloc(bytes(GRID_BYTES))
        self.debug = self.mem.alloc(bytes(20))
        self.replay = False

    def init(self, data, stock_items, gains=(1024, 1024, 1024, 1024)):
        self.mem.write(self.input, (words(0x48, 0, 0, 50) + halfwords(0, 0, *gains)).ljust(0x48, b'\0'))
        self.mem.write(self.output, pattern(OUTPUT_SIZE))
        if stock_items is None:
            cfg = iq_config(self.world, data)
        else:
            cfg = self.mem.alloc(bytes(4))
            self.replay_cfg = cfg
            self.pending = {item: (body, status) for item, body, status in stock_items}
            if not self.replay:
                self.world.replace('cfg_getcfgbyenum', 3, self.read_item)
                self.replay = True
        self.handle = self.world.call('AwbInit', (cfg, self.input, self.output), limit=20_000_000)
        check(bool(self.handle), True, 'AwbInit handle')
        if stock_items is not None:
            check(sorted(self.pending), [], 'unread AWB IQ items')
        return self.snapshot()

    def read_item(self, mem, args):
        handle, item, dst = args
        check(handle, self.replay_cfg, 'AWB IQ config')
        check(item in self.pending, True, f'AWB IQ item {item:#x} read once')
        body, status = self.pending.pop(item)
        mem.write(dst, body)
        return status

    def snapshot(self):
        return self.mem.read(self.output, OUTPUT_SIZE)

    def frame(self, data, grid, short=None, run=True, level=0):
        self.mem.write(self.grid, grid)
        if short is not None:
            self.mem.write(self.short, short)
        self.mem.write(self.debug, words(run, 0, 0, 0, level))
        self.mem.write(self.input, data + words(self.grid, self.short if short is not None else 0, self.debug))
        status = self.world.call('DoAwb', (self.handle, self.input, self.output), limit=20_000_000)
        return status, self.snapshot()

    def api(self, name, data, *, prefix='DrvAlgo_IF_AWB_', route=None, no_handle=False, args=()):
        ptr = self.mem.alloc(data) if data else 0
        handle = 0 if no_handle else self.handle
        if route is None:
            status = self.world.call(prefix + name, (handle, *args, ptr), limit=20_000_000)
        else:
            op, item, size = route
            status = self.world.call('DrvAlgo_IF_Api' + op, (item, 0, handle, 0, 0, size, ptr),
                                     limit=20_000_000)
        return status, self.mem.read(ptr, len(data)) if data else b'', self.snapshot()

    def release(self):
        return self.world.call('AwbRelease', (self.handle,))


def frame_input(frame, *, hdr=False, bv=0, y=52):
    return (words(0x48, frame, bv, y) + bytes((0, 0, hdr, 0)) + halfwords(1024, 1024, 1024, 0) +
            words(8, 10, 3840, 2160) + halfwords(128, 90, 4, 6, 9, 11) + words(0))


def light_grid(*lights):
    """Alternate spatial bands to exercise the window, ties and mixed-light peaks."""
    rgbs = []
    for light in lights:
        if isinstance(light, int):
            rgbs.append(bytes((38 + 12 * light, 100, 156 - 10 * light)))
        else:
            rgbs.append(bytes(light))
    return b''.join(rgbs[min(col * len(rgbs) // GRID_COLS, len(rgbs) - 1)]
                    for col in range(GRID_COLS)) * GRID_ROWS


def attrs(mode=0, algorithm=1, advanced=0, *, state=0, speed=20, gains=(800, 1000, 1001, 1300)):
    attr = bytearray(1464)
    struct.pack_into('<2I4H4BII2B4H', attr, 0, state, mode, *gains, speed, 30, 45, 0,
                     algorithm, advanced, 128, 128, 8191, 256, 8191, 256)
    attr[0x26:0x45e] = halfwords(*([100] * (3 * 180)))
    attr[0x45e:0x472] = halfwords(0, 700, *([100] * 8))
    attr[0x474:] = words(*(4 + i % 9 for i in range(81)))
    return bytes(attr)


def extra_attrs():
    lights = ((1280, 1000, 15, 0), (1024, 900, 32, 1),
              (100, 600, 3, 0), (2048, 3000, 33, 1))
    return words(1) + b''.join(struct.pack('<HHB3xI', *spec) for spec in lights)


def multi_attrs(enabled=1):
    ccm = (512, 384, 128, 0, 1024, 0, 52, 102, 870, 870, 0x1f80, 52, 0, 1024, 0, 128, 384, 512)
    return struct.pack('<IBB18H2x', enabled, 8, 90, *ccm)


def golden_areas(first=1, last=9, *, valid=True):
    rect = [(30 + i * 11, 170 - i * 9, 22, 21) for i in range(10)]
    if not valid:
        rect[2] = (52, 169, 0, 21)
    return halfwords(first, last, *(v for r in rect for v in r))


def calibration(version, mode, *, valid=True):
    data = bytearray(72)
    data[0], data[0x1c] = version, mode
    golden = (1280, 1024, 960, 1360)
    unit = (1300, 1000, 940, 1400) if valid else (600, 1900, 1500, 1000)
    struct.pack_into('<8H', data, 0x38 if version == 3 else 0x30, *golden, *unit)
    return bytes(data)


def cases(run, data, recorded):
    yield 'init with camera IQ', run.init(data, None)
    for index, (info, long, short) in enumerate(recorded):
        yield f'recorded frame {index + 1}', run.frame(info, long, short)
    yield 'release after recorded frames', run.release()

    yield 'init with supplied gains', run.init(data, None, (761, 1015, 1640, 928))
    yield 'release after custom init', run.release()

    yield 'init with controlled light areas', run.init(None, tuning())
    light = light_grid(3, 4, 5)
    yield 'first normal frame', run.frame(frame_input(1), light)
    yield 'HDR grids at low LV', run.frame(frame_input(2, hdr=True, bv=-65536, y=15), light, light_grid(6, 8))
    yield 'rejected blocks', run.frame(frame_input(3, bv=-100000), light_grid((0, 44, 244), (253, 0, 0)))
    yield 'processing off', run.frame(frame_input(4, bv=300000), light, run=False)

    for i, (algorithm, grid) in enumerate(((0, light_grid(1, 2)), (1, light), (2, light),
                                          (3, light_grid(4, 7)))):
        yield f'set algorithm {algorithm}', run.api('SetAttr', attrs(algorithm=algorithm, advanced=1))
        yield f'get algorithm {algorithm}', run.api('GetAttr', pattern(1464))
        yield f'algorithm {algorithm} frame', run.frame(frame_input(5 + i), grid)

    yield 'set extra areas', run.api('SetAttrEx', extra_attrs())
    yield 'get extra areas', run.api('GetAttrEx', pattern(52))
    yield 'set day/night', run.api('SetDayNightDetection', words(1, -25000, 9000))
    yield 'get day/night', run.api('GetDayNightDetection', pattern(12))
    yield 'set stabilizer', run.api('SetStabilizer', words(1) + halfwords(64, 2, 150, 717))
    yield 'get stabilizer', run.api('GetStabilizer', pattern(12))
    yield 'enable mixed-light detection', run.api('SetMultiLSAttr', multi_attrs())
    yield 'get mixed-light settings', run.api('GetMultiLSAttr', pattern(44))
    for index in range(9, 24):
        grid = light_grid(4, 7, (80, 100, 99)) if index < 21 else light_grid(2, 3)
        yield f'mixed-light frame {index}', run.frame(frame_input(index, bv=index * 700), grid)
    yield 'mixed-light HDR and extra areas', run.frame(
        frame_input(24, hdr=True), light_grid(4, 7, (80, 100, 99)), light_grid(2, (80, 100, 99)))
    # Blocks at the first user area's point (80, 102), not excluded: counted in that area only.
    yield 'user-area blocks counted there only', run.frame(frame_input(25), light_grid(4, (80, 100, 102)))
    yield 'two peaks across the reference white', run.frame(frame_input(25), light_grid(2, 2, 7))
    check(run.mem.u32(run.output + 0x2c), 1, 'changed CCM is published')
    for name, size in (('QueryInfo', 24), ('GetHWStats', GRID_BYTES), ('GetCTStats', 23044),
                       ('GetGoldenLightArea', 84), ('GetCurLightArea', 80)):
        yield name, run.api(name, pattern(size))
    yield 'disable mixed-light detection', run.api('SetMultiLSAttr', multi_attrs(enabled=0))
    yield 'mixed-light CCM returns toward identity', run.frame(frame_input(26), light)
    yield 'set manual gains', run.api('SetAttr', attrs(mode=1))
    yield 'apply manual gains', run.frame(frame_input(27), light)
    yield 'hold manual gains', run.frame(frame_input(28), light_grid((255, 255, 255)))
    yield 'set manual CT mode', run.api('SetAttr', attrs(mode=2))
    for frame, ct in enumerate((5700, 9800, 1400), start=29):
        yield f'set CT {ct}', run.api('SetCTMwb', words(ct))
        yield f'get CT {ct}', run.api('GetCTMwb', pattern(4))
        yield f'apply CT {ct}', run.frame(frame_input(frame), light)
    yield 'set hold', run.api('SetAttr', attrs(state=1))
    yield 'hold frame', run.frame(frame_input(32), light)
    yield 'set auto', run.api('SetAttr', attrs())
    yield 'resume frame', run.frame(frame_input(33), light)
    yield 'reject invalid golden rectangles', run.api('SetGoldenLightArea', golden_areas(valid=False))
    yield 'set golden rectangles', run.api('SetGoldenLightArea', golden_areas())
    yield 'get golden rectangles', run.api('GetGoldenLightArea', pattern(84))
    for version, mode, valid in ((3, 1, True), (4, 2, True), (4, 2, False), (2, 1, True)):
        yield f'unit calibration {version}/{mode}/{valid}', run.api(
            'CaliApply', calibration(version, mode, valid=valid), prefix='DrvAlgo_IF_CALIv30_AWB_')
        yield 'calibrated rectangles', run.api('GetCurLightArea', pattern(80))
    yield 'calibrated frame', run.frame(frame_input(34), light)

    # Exercise the existing dispatcher with the AWB handles and stock IQ. Not 0x1808: the stock
    # dispatcher reads the day/night info from the stock object's offset, our api calls AWB's handler;
    # the api part test covers it.
    for item, size in ((0x1801, 24), (0x1802, 1464), (0x1803, 52), (0x1804, 44),
                       (0x1805, 4), (0x1806, 4), (0x1807, 12),
                       (0x1809, 12), (0x2c03, 84), (0x2c04, 23044), (0x2c05, GRID_BYTES),
                       (0x2c06, 80)):
        yield f'Get id {item:#x}', run.api('', pattern(size), route=('Get', item, size))
    for item, payload in ((0x1802, attrs()), (0x1803, extra_attrs()), (0x1804, multi_attrs()),
                          (0x1806, words(4200)), (0x1807, words(1, -20000, 600)),
                          (0x1809, words(1) + halfwords(64, 2, 150, 0)),
                          (0x240f, calibration(4, 1)), (0x2c03, golden_areas())):
        yield f'Set id {item:#x}', run.api('', payload, route=('Set', item, len(payload)))
    yield 'no AWB handle', run.api('QueryInfo', pattern(24), no_handle=True)
    yield 'no CT-statistics output', run.api('GetCTStats', b'')
    yield 'no MultiLS output', run.api('GetMultiLSAttr', b'')
    yield 'release', run.release()
    yield 'release null', run.world.call('AwbRelease', (0,))


def equal(actual, expected, label):
    if actual == expected:
        return
    if isinstance(actual, (bytes, bytearray)):
        offsets = [i for i, (a, b) in enumerate(zip(actual, expected)) if a != b]
        offset = offsets[0]
        low = offset & ~3
        raise AssertionError(f'{label}: {len(offsets)} differing bytes, first {offset:#x}: '
                             f'{actual[low:low+8].hex()} != {expected[low:low+8].hex()}')
    if isinstance(actual, tuple):
        for i, (a, b) in enumerate(zip(actual, expected, strict=True)):
            equal(a, b, f'{label}[{i}]')
    else:
        check(actual, expected, label)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--vendor', type=Path, default=VENDOR)
    parser.add_argument('--ours', type=Path, default=OURS, help='our full mhal.ko')
    args = parser.parse_args()
    data = BOOT_IQ.read_bytes()
    recorded = recorded_grids(args.vendor)
    print(f'{len(recorded)} active AWB frames captured from the stock ISP world', flush=True)
    stock = cases(AwbRun(args.vendor), data, recorded)
    ours = cases(AwbRun(args.ours), data, recorded)
    checks = 0
    for (label, expected), (actual_label, actual) in zip(stock, ours, strict=True):
        check(actual_label, label, 'AWB test case')
        equal(actual, expected, f'ours/{label}')
        checks += 1
    print(f'ours: {checks}/{checks} AWB cases passed', flush=True)

if __name__ == '__main__':
    main()

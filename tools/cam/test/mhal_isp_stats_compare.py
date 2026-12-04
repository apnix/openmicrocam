#!/usr/bin/env python3
"""Compare ISP statistics with stock under ARM32 emulation.

Usage: mhal_isp_stats_compare.py [--ours KO] [--vendor KO]
"""

import argparse
from pathlib import Path
import struct

from isp_world import (OURS, IQ_FILE, VENDOR, IspWorld, attr_record, bringup, buffer_read, channel_at, channel_read, channel_size,
                       check, cus3a_bypass, mid_at, run_frame, words)
from mhal_emu import riu_va

AREA = 0x14480
REGIONS = (0, None, 0x1000, 0x9700, 0x9900, 0x9b00, 0xb700, 0x13e00, 0x14000, 0x14200)
READS = {0x2e01: 46088, 0x2e02: 256, 0x2e03: 256, 0x2e07: 34568,
         0x2e0d: 7168, 0x2e19: 34568, 0x2e1e: 512}
BANK_SLOTS = {0: 0x1302, 3: 0x1312, 4: 0x1313, 7: 0x1318, 9: 0x131a,
              10: 0x131b, 11: 0x131c, 14: 0x1320, 65: 0x1343}


def halfwords(*values):
    return struct.pack(f'<{len(values)}H', *values)


def setup(w):
    """Give both implementations the same bank pointers and their real writer."""
    banks = [riu_va(BANK_SLOTS.get(i, 0x134f), 0) for i in range(82)]
    hal = w.ko.alloc(words(*banks, 0, 0))
    drv = w.call('DrvIsp_GetHandle')
    check(bool(drv), True, 'driver context')
    w.ko.write(drv, words(hal, *([0] * 16)))
    w.ko.write(w.ko.syms['g_pIspHalHandler'], words(hal))
    return drv, hal


def configuration(ko, width, height, hdr, rgbir, yuv, simple, tuning):
    return attr_record(ko, {
        'plane_w': width, 'plane_h': height, 'crop_w': width, 'crop_h': height,
        'in': words(0, 0, height + 16, width + 32), 'bayer_order': rgbir, 'ae': halfwords(0, 0, 32, 32),
        'awb.blocks_x': 36, 'awb.blocks_y': 24, 'af.window': words(12, 20, 900, 960), 'af_source': 4,
        'hdr_pipe': hdr, 'yuv': yuv, 'gamma_16to12': 1, 'ae_on': 1, 'awb_on': 1, 'simple_bayer': simple,
        'af_dirty': tuning})


def register_suite(w):
    drv, hal = setup(w)
    cases = []

    def run(fn, *args, ignore_return=False, base=None):
        buffers = [(index, w.ko.alloc(data), len(data)) for index, data in enumerate(args)
                   if isinstance(data, bytes)]
        argv = list(args)
        for index, address, _ in buffers:
            argv[index] = address
        step = w.step(fn, fn, argv)
        # What the hardware holds after the call, the order of writes being ours: per register the bits
        # written and their last values ('riu': bank, register, …, value; 'writer': address, value, mask).
        held = {}
        for event in step['events']:
            if event[0] == 'riu':
                held[tuple(event[:-1])] = (0xffff, event[-1])
            elif event[0] == 'writer':
                _, address, value, mask = event
                bits, old = held.get(('writer', address), (0, 0))
                held[('writer', address)] = (bits | mask, (old & ~mask) | (value & mask))
        writes = sorted(held.items())
        output = [buffer_read(w.ko, address, args[index]) for index, address, _ in buffers]
        if base is not None:
            # The null AE1 pointer and all offsets must agree across heaps.
            output = [tuple(value - base if value else None
                            for value in struct.unpack('<10I', output[0]))]
        cases.append((fn, (None if ignore_return else step['ret'], output, writes)))

    run('DrvIsp_HWBufferAllocSize')
    run('DrvIsp_GetStatisBufInfo', drv, bytes(40))

    hardware = w.ko.alloc(bytes(AREA) + bytes(16), align=16)
    run('DrvIsp_HWBufferAssign', drv, 0x02501231, hardware + 1)
    run('DrvIsp_GetStatisBufInfo', drv, bytes(40), base=hardware + 16)
    completed = w.ko.alloc(bytes(AREA), align=16)
    w.ko.write(hardware + 16, (bytes(range(1, 251)) * 333)[:AREA])
    run('DrvIsp_BufferPtrAssign', drv, completed, bytes(40), base=completed)
    pointers = w.ko.alloc(words(*(completed + off if off is not None else 0 for off in REGIONS)))
    run('DrvIsp_CopyStatisBufInfo', drv, pointers)
    cases.append(('completed DMA bytes', w.ko.read(completed, AREA)))
    for frame in (0, 1):
        run('DrvIsp_AWB_SwitchHwBuffForHdrPipe', drv, frame)
        run('DrvIsp_Histo_SwitchHwBuffForHdrPipe', drv, frame)
    run('DrvIsp_Statistics1MiuSel', drv, 1, ignore_return=True)
    run('DrvIsp_StatisticsMloadMiuSel', drv, 0, ignore_return=True)

    for values in ((3840, 2160, 0, 8, 0, 0, 0), (1920, 1080, 1, 3, 0, 0, 1),
                   (640, 480, 0, 8, 1, 1, 1), (320, 256, 0, 8, 0, 1, 0)):
        run('DrvIsp_3A_StatisticConfig', drv, configuration(w.ko, *values))
        run('DrvIsp_3A_StatisticDisable', drv)
    for width, height in ((1920, 1080), (321, 271), (319, 300), (120, 5), (119, 4)):
        crop = words(0, 0, height, width)
        run('DrvIsp_SetAeWin', drv, halfwords(0, 0, 32, 32), crop, crop)
        run('DrvIsp_SetAwbWin', drv, halfwords(128, 90, 5, 3, 10, 8, 2), crop, crop)
        run('DrvIsp_SetHistoAttr', drv, width, height, bytes(14), bytes(8))
    for window in (0, 1, 2):
        run('DrvIsp_SetHistoWins', drv, halfwords(2, 100, 5, 55), window)
        run('DrvIsp_GetHistoWins', drv, bytes(8), window)
        run('DrvIsp_Histo_StatsEnable', drv, 1, window)
        run('DrvIsp_Histo_GetStatsEnable', drv, bytes(1), window)
    for source in (0, 2, 4, 6, 7):
        run('DrvIsp_AWB_SourceSelect', drv, source)
        run('DrvIsp_AWB_GetSourceSelect', drv, bytes(4))
        run('DrvIsp_SetAfSource', drv, bytes([source]))
        run('DrvIsp_GetAfSource', drv, bytes(1))
    run('DrvIsp_AWB_StatisticConfigHDR', drv, configuration(w.ko, 1920, 1080, 1, 8, 0, 0, 0), 2)
    run('DrvIsp_Histo_StatisticConfigHDR', drv, configuration(w.ko, 1920, 1080, 1, 8, 0, 0, 0), 3, 0)
    run('DrvIsp_Histo_GetSourceSelect', drv, bytes(4))
    run('DrvIsp_AWB_StatsEnable', drv, 1)
    run('DrvIsp_AWB_GetStatsEnable', drv, bytes(1))

    ch = channel_fixture(w)
    cfg = ch + channel_at(w.ko, 'inout')
    w.ko.write(ch + channel_at(w.ko, 'mode'), words(1))
    run('DrvIsp_3A_StatisticConfig', drv, cfg)
    counter = w.ko.syms['gtIspFrameIntervalInfo'] + 0x704
    for frame in (7, 7, 8, 9, 10, 11, 12, 13, 14, 15):
        w.ko.write(counter, words(frame))
        run('CameraIspAlgo_AWB_SwitchSourceHdrPipe', 0, ch, ignore_return=True)
        cases.append(('HDR AWB and histogram transition',
                      b''.join(w.ko.read(ch + channel_at(w.ko, f), 4) for f in ('hdr_awb', 'hdr_stats_frame', 'hdr_histogram'))))
    w.ko.write(ch + channel_at(w.ko, 'plane.crop_w'), words(1920, 1080))
    for mode in (0, 2):
        w.ko.write(ch + channel_at(w.ko, 'mode'), words(mode))
        run('CameraSetAeWinBlock', 0, 32, 32)
        run('CameraSetAeWinBlockRange', 0, words(64, 32, 768, 768))
        run('CameraSetAwbWinBlock', 0, 72, 48, 2)
        run('CameraSetAwbWinBlockRange', 0, words(64, 32, 768, 768))
        run('CameraSetHistoWins', 0, halfwords(2, 100, 5, 55, 0))
        run('CameraGetHistoWins', 0, bytes(10))
        run('CameraSetAFWindow', 0, words(32, 48, 256, 512), 5)
        run('CameraGetAFWindow', 0, bytes(16), 5)
        run('CameraSetAF_ROI_Mode', 0, words(1, 4))
        run('CameraGetAF_ROI_Mode', 0, bytes(8))
        cases.append(('channel window state', channel_read(w.ko, ch, 'inout')))
    w.ko.write(cus3a_bypass(w.ko), words(0x38))
    w.ko.write(ch + channel_at(w.ko, 'mode'), words(0))
    run('CameraSetAeWinBlockRange', 0, words(0, 0, 512, 384))
    run('CameraSetAwbWinBlock', 0, 6, 5, 3)
    run('CameraSetAF_ROI_Mode', 0, words(0, 1))
    cases.append(('CUS3A bypass leaves tuning unchanged', channel_read(w.ko, ch, 'inout')))
    for mode, rows in ((0, 8), (1, 0), (1, 5), (1, 17), (2, 6)):
        run('DrvIsp_SetAfROIMode', drv, mode, rows)
        run('DrvIsp_GetAfROIMode', drv, bytes(4), bytes(4))
    run('DrvIsp_SetAfYParam', drv, 41, 114, 23)
    run('DrvIsp_GetAfYParam', drv, bytes(1), bytes(1), bytes(1))
    for index in (0, 5, 15, 16):
        run('DrvIsp_SetAfWin', drv, words(6, 10, 748, 419), index, 640, 480)
        run('DrvIsp_GetAfWin', drv, words(1, 2, 3, 4), index)
    coefficients = halfwords(*((43 * i + 19) % 1024 for i in range(42)))
    for name, payload in (
        ('FilterAttr', coefficients),
        ('FilterSq', bytes(4 * i % 256 for i in range(52))),
        ('PreFilter', bytes(range(12))),
        ('YMap', bytes(range(28))),
        ('Ldg', bytes(range(40))),
    ):
        run('DrvIsp_SetAf' + name, drv, payload)
        run('DrvIsp_GetAf' + name, drv, b'\xa5' * len(payload))

    for name, args in (
        ('ISP_AE_SetDgain', (hal, 0, 0, 1, 0x34123)),
        ('ISP_AE_SetDgain_P1', (hal, 1, 0x34123)),
        ('ISP_AE_SetDgain_Post', (hal, 1, 0x34123)),
        ('ISP_RGBIR_SetMonitorEnable', (hal,)),
        ('ISP_RGBIR_GetWins', (hal, bytes(20))),
        ('ISP_RGBIR_SetAttr', (hal, bytes(range(48)))),
        ('ISP_AE_GetWin', (hal, bytes(4))),
    ):
        run(name, *args)

    # The real HAL writer feeds the selected CMDQ adapter with masked RIU writes.
    w.call('IspSysGetRegBase')

    def write_mask(m, a):
        w.rec('writer', a[1], a[2] & 0xffff, a[3] & 0xffff)
        return 0

    writer = w.ko.alloc(words(0, w.callback('stats_test_writer', write_mask), 0, 0, 0))
    w.ko.write(hal + 0x148, words(writer))
    run('DrvIsp_3A_StatisticConfig', drv, configuration(w.ko, 3840, 2160, 0, 8, 0, 0, 1))
    run('DrvIsp_Histo_SwitchHwBuffForHdrPipe', drv, 0)
    run('DrvIsp_AWB_SwitchHwBuffForHdrPipe', drv, 1)
    check(bool(cases[-1][1][2]), True, 'AWB uses the installed writer')
    return cases


def channel_fixture(w):
    ch = w.ko.alloc(bytes(channel_size(w.ko)))
    w.ko.write(mid_at(w.ko, 'channel'), words(ch))
    w.ko.write(ch + channel_at(w.ko, 'opened'), b'\x01')
    w.ko.write(ch + channel_at(w.ko, 'inout'), configuration(w.ko, 1920, 1080, 1, 3, 0, 0, 0))
    return ch


def fe_suite(w, replacement):
    for _ in bringup(w):
        pass
    inst = w.new_instance()
    check(w.input(inst), 1, 'realtime channel for FE')
    ch = w.channel()
    pattern = bytes(range(16)) * 448
    w.ko.write(w.ko.u32(ch + channel_at(w.ko, 'stats.region[STAT_AF]')), pattern)

    def position(m, argv):
        m.write(argv[1], words(239))
        return 0

    def limits(m, argv):
        m.write(argv[1], words(11))
        m.write(argv[2], words(911))
        return 0

    w.replace('DrvVcmGetCurPos', 2, position)
    w.replace('DrvVcmGetMinMaxPos', 3, limits)

    checks = []

    def expect(name, actual, expected):
        check(actual, expected, name)
        checks.append(name)

    first, second = w.fe_open(), w.fe_open()
    expect('new FE record', w.fe_event(first, False), (0, 1, 1, 1, 0))
    for algo, channel in enumerate((7, 8, 9)):
        w.call('CameraIsp_TriggerAlgoEvent', (channel, algo, 1))
    w.call('IspmidFrameEvent', (9,))
    w.call('CameraIsp_ReopenEvent', (8,))
    event = (1 << 9, 1 | 1 << 7, 1 | 1 << 8, 1 | 1 << 9, 1 << 8)
    expect('first listener', w.fe_event(first), event)
    expect('second listener', w.fe_event(second), event)
    expect('consumed masks', w.fe_event(first, False), (0, *event[1:4], 0))
    w.call('CameraIsp_TriggerAlgoEvent', (8, 1, 0))
    expect('AF and AE remain enabled', w.fe_event(second), (0, 1 | 1 << 7, 1, 1 | 1 << 9, 0))
    expect('release first listener', w.fops('isp_fe', 'release', 0, first), 0)

    def command(mode, size=20):
        buf = w.ko.alloc(words(0, mode, 0, 0, 0))
        expect(f'FE mode {mode} write', w.fops('isp_fe', 'write', second, buf, size, 0), 0)

    def read(capacity, requested):
        out = w.ko.alloc(b'\xa5' * capacity)
        size = w.fops('isp_fe', 'read', second, out, requested, 0)
        return size, w.ko.read(out, capacity)

    command(2)
    expect('AF statistics', read(len(pattern), 1), (len(pattern), pattern))
    command(3)
    size, data = read(16, 16)
    expect('AF status length', size, 16)
    expect('AF status values', data[4:], words(11, 911, 239))
    command(2, 19)
    expect('short command leaves mode unchanged', read(16, 16)[0], 16)
    for mode in (1, 4):
        command(mode)
        expect(f'unhandled FE mode {mode}', read(16, 16), (0, b'\xa5' * 16))

    w.mload_done()
    w.call('MHalVpeIspInputClose', (inst,))
    expect('stats pool released at close', w.dma, {})

    command(0)
    w.call('CameraIsp_ReopenEvent', (9,))
    expect('FE after close', w.fe_event(second), (0, 1 << 7, 0, 1 << 9, 1 << 9))
    if replacement:
        command(2)
        expect('late FE returns cleared AF data', read(len(pattern), len(pattern)),
               (len(pattern), bytes(len(pattern))))
        command(3)
        expect('late FE returns cleared status', read(16, 16), (16, bytes(16)))
    expect('release last listener', w.fops('isp_fe', 'release', 0, second), 0)
    return len(checks)


def api_suite(w):
    for _ in bringup(w):
        pass
    inst = w.new_instance()
    check(w.input(inst), 1, 'realtime channel for statistics GET')
    w.call('MHalVpeIspEnableIrq', (0, 1, 1))
    for frame in range(1, 7):
        for _ in run_frame(w, inst, frame):
            pass
    ch = w.channel()
    area = w.ko.u32(ch + channel_at(w.ko, 'stats.region'))
    check(w.ko.read(area + 0x9700, 2), halfwords(6), 'frame worker publishes completed stats')

    def get(id_, data):
        rc, payload = w.api('Get', id_, data)
        return rc, bytes.fromhex(payload)

    # Give all consumers distinct payloads, including the short HDR plane.
    w.ko.write(ch + channel_at(w.ko, 'inout'), configuration(w.ko, 1920, 1080, 1, 3, 0, 0, 0))
    data = bytes((i // 0x80) % 251 + 1 for i in range(AREA))
    w.ko.write(area, data)
    counts = words(32, 32)
    awb_counts = words(36, 24)
    awb_bytes = 36 * 24 * 3
    expected = {
        0x2e01: counts + data[:0x1000],
        0x2e02: data[0x9700:0x9800],
        0x2e03: data[0x9900:0x9a00],
        0x2e07: awb_counts + data[0x1000:0x1000 + awb_bytes],
        0x2e0d: data[0x9b00:0xb700],
        0x2e19: awb_counts + data[0xb700:0xb700 + awb_bytes],
        0x2e1e: data[0x14000:0x14200],
    }
    checks = 0
    for id_, size in READS.items():
        result, payload = get(id_, bytes(size))
        check(result, 0, f'CUS3A {id_:#06x} status')
        value = expected[id_]
        check(payload == value + bytes(size - len(value)), True, f'CUS3A {id_:#06x} payload')
        checks += 1

    w.ko.write(ch + channel_at(w.ko, 'inout.bayer_order'), words(8))
    check(get(0x2e1e, bytes(512)), (5, bytes(512)), 'RGB-IR read on Bayer')
    return checks + 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--vendor', type=Path, default=VENDOR)
    parser.add_argument('--ours', type=Path, default=OURS, help='our full mhal.ko')
    args = parser.parse_args()
    iq = IQ_FILE.read_bytes()
    stock = register_suite(IspWorld(args.vendor, iq))
    for suite, n in (('registered FE', fe_suite(IspWorld(args.vendor, iq), False)),
                     ('CUS3A reads', api_suite(IspWorld(args.vendor, iq)))):
        print(f'stock: {n} {suite} checks passed', flush=True)
    path = args.ours
    cases = register_suite(IspWorld(path, iq))
    for expected, actual in zip(stock, cases, strict=True):
        check(actual, expected, expected[0])
    print(f'{path}: {len(cases)} register and DMA checks passed', flush=True)
    print(f'{path}: {fe_suite(IspWorld(path, iq), True)} registered FE checks passed', flush=True)
    print(f'{path}: {api_suite(IspWorld(path, iq))} CUS3A reads passed', flush=True)


if __name__ == '__main__':
    main()

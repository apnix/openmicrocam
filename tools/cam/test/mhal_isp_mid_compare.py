#!/usr/bin/env python3
"""Compare the ISP mid part with stock under ARM32 emulation.

Usage: mhal_isp_mid_compare.py [--ours KO] [--vendor KO]
"""

import argparse
from pathlib import Path
import struct

from isp_world import (OURS, IQ_FILE, VENDOR, AttrRecord, IspWorld, attr_record, bringup, buffer_read, channel_at, channel_read, channel_size, check, cus3a_bypass, skip_flags,
                       hardware_view, mid_at, mload_size, riu_banks, run_frame, words)

# The channel's fields InitChannelFmt sets.
CHANNEL_FORMAT = ('owner', 'ctrl', 'frame', 'mode', 'vif_frame', 'plane', 'sensor', 'vif', 'opened', 'inout.mode',
                  'dnr_level', 'done', 'ctx_count', 'imi')


def open_attr(width=1920, height=1080, pixel=0, bayer=0, mode=0, hdr=0, yuv_order=0, channel=0, imi=0,
              open_imi=0, sensor=0, nr3d=0, rotation=0, ack_tie=0):
    return struct.pack('<12I6I2I2i2IB3x2I64x', 0, 16, 8, width, height, pixel, bayer & 0xffffffff, mode, hdr, yuv_order, 0,
                       channel, *(0,) * 6, imi, open_imi, sensor, 0, nr3d, rotation, ack_tie, 0, 0)
WRITES = ('riu', 'writer')


def suite(w, front=True):
    """front: the registered devices and the MHAL front end, which need mid's driver registered."""
    if front:
        for _ in bringup(w):
            pass
    cases = []

    def at(path):
        return channel_at(w.ko, path)

    def run(fn, *args, out=(), norm=None):
        argv = [w.ko.alloc(a) if isinstance(a, bytes) else a for a in args]
        before = riu_banks(w)
        step = w.step(fn, fn, argv)
        ret = step['ret'] if norm is None else norm(step['ret'])
        outputs = [buffer_read(w.ko, argv[i], args[i]) if isinstance(args[i], AttrRecord) else w.ko.read(argv[i], size)
                   for i, size in out]
        writes = hardware_view(before, [tuple(e) for e in step['events'] if e[0] in WRITES])
        cases.append((f'{fn} #{len(cases)}', (ret, outputs, writes)))
        return step['ret']

    # Modes, HDR types, 3DNR levels and inputs across and past their ranges.
    for mode in range(8):
        run('IspMid_IsFrameMode', mode)
    for hdr in range(6):
        run('IspMid_IsEnableHdrPipe', hdr)
        for nr3d in range(7):
            run('IspMid_IsPost3DNR', hdr, nr3d)
            for inp in (0, 2, 3, 4):
                run('IspMid_IsGamma16to12Enable', hdr, nr3d, inp)
    for bayer in range(10):
        run('IspMid_IsRGBIRType', bayer)
    for sensor in (0, 1, 3, 4, 7, 0xffffffff):
        run('IspMid_IsSensorBindExist', sensor)
        run('CameraIsp_GetVifChBySensorId', sensor)
    for pixel in (*range(0x12), *range(0x28, 0x38), 0x40):
        run('_MHalVpeIspPixelFormatToBayerID', pixel)
        run('_MHalVpeIspPixelFormatToYuvOrder', pixel)
        for precision in range(6):
            for inp, fbc in ((1, 0), (2, 0), (2, 1), (3, 1)):
                run('_MHalVpeIspPixelFormatToBPP', pixel, precision, inp, fbc)

    # A channel's YUV flag, mode and VIF mapping.
    for pixel in (3, 4, 5, 6):
        run('IspMid_IsYUV', pixel, 0)
        for yuv, mode in ((0, 0), (0, 5), (1, 2)):
            ch = bytearray(channel_size(w.ko))
            struct.pack_into('<I', ch, at('mode'), mode)
            ch[at('inout.yuv')] = yuv
            run('IspMid_IsYUV', pixel, bytes(ch))
    for sensor, vif in ((0, 0xffffffff), (2, 0xffffffff), (0, 5)):
        ch = bytearray(channel_size(w.ko))
        struct.pack_into('<2I', ch, at('sensor'), sensor, vif)
        run('CameraIsp_GetMappingVifCh', bytes(ch))
    run('CameraIsp_GetMappingVifCh', 0)
    run('CameraIsp_ChDataOpenedCounter')

    # Opening a channel, first half: the attribute check, the channel's format and the in/out attribute.
    flags_at = skip_flags(w.ko)
    attr_out = ((0, 0xac),)
    for width in (1920, 3840, 9000):
        for channel in (0, 31, 33):  # stock takes 32 too and then indexes past its 32 slots
            run('CameraIsp_CheckOpenAttrParamValid', open_attr(width=width, channel=channel), out=attr_out)
    for rotation in range(9):
        for nr3d in (0, 1, 5):
            for pixel in (0, 4):
                run('CameraIsp_CheckOpenAttrParamValid', open_attr(rotation=rotation, nr3d=nr3d, pixel=pixel),
                    out=attr_out)
    for mode in range(6):
        for hdr in range(5):
            run('CameraIsp_CheckOpenAttrParamValid', open_attr(mode=mode, hdr=hdr), out=attr_out)

    def channel(opened=0, ctrl=0, shutter=1, sensor=0):
        ch = bytearray(channel_size(w.ko))
        struct.pack_into('<I', ch, at('ctrl'), ctrl)
        struct.pack_into('<II', ch, at('plane.shutter_delay'), shutter, 0)
        struct.pack_into('<I', ch, at('sensor'), sensor)
        ch[at('opened')] = opened
        return bytes(ch)

    setups = [dict(pixel=p) for p in range(8)] + [dict(bayer=b) for b in (-1, 1, 5, 11)]  # past 11 stock reads its stack
    setups += [dict(open_imi=1, mode=m, hdr=1, nr3d=n) for m in (0, 1, 2, 3) for n in (0, 1)]
    for flags in (0, 0x40, 0x2010):
        w.ko.write(flags_at, struct.pack('<I', flags))
        for attr in setups:
            for chan in (channel(), channel(1, 0x33, 0), channel(sensor=0xffffffff)):
                a = open_attr(**attr)
                ch = w.ko.alloc(chan)
                run('CameraIsp_InitChannelFmt', a, ch, out=((0, 0x50),))
                cases.append(('channel format', channel_read(w.ko, ch, *CHANNEL_FORMAT)))
                for yuv_order, rotation in ((0, 0), (2, 1), (1, 3), (3, 6), (0, 7)):
                    a = open_attr(**attr, yuv_order=yuv_order, rotation=rotation)
                    run('CameraIsp_InitIspAttribute', a, ch, attr_record(w.ko, {}), out=((2, None),))
                    cases.append(('attribute', channel_read(w.ko, ch, 'owner', 'ctrl', 'cus3a', 'inout') +
                                  w.ko.read(mid_at(w.ko, 'cus3a'), 4) +
                                  w.ko.read(mid_at(w.ko, 'simple_count'), 4)))
        w.ko.write(mid_at(w.ko, 'ctrl_next'), struct.pack('<I', 0x80000015))
        run('CameraIsp_InitChannelFmt', open_attr(), channel(), out=((0, 0x50),))
        cases.append(('next ctrl', w.ko.read(mid_at(w.ko, 'ctrl_next'), 4)))
    w.ko.write(flags_at, bytes(4))
    w.ko.write(mid_at(w.ko, 'simple_count'), bytes(4))
    for args in ((0, channel()), (open_attr(), 0)):
        run('CameraIsp_InitChannelFmt', *args)
        run('CameraIsp_InitIspAttribute', *args, attr_record(w.ko, {}))
    run('CameraIsp_InitIspAttribute', open_attr(), channel(), 0)

    # The user 3A switches against debug's switches and the channel's algorithms; the YUV-to-Bayer unit.
    ch = w.ko.alloc(channel())
    for id_ in (0, 31, 32):
        w.ko.write(mid_at(w.ko, 'channel') + 4 * min(id_, 31), struct.pack('<I', 0))
        run('CameraIsp_EnableChannel3A', id_, 0x1a)
    w.ko.write(mid_at(w.ko, 'channel') + 4 * 3, struct.pack('<I', ch))
    for disable in (0, 1, 2, 4, 7):
        w.ko.write(cus3a_bypass(w.ko), struct.pack('<I', disable))
        for ctrl in (0, 0x10, 0x30, 0x70):
            w.ko.write(ch + at('ctrl'), struct.pack('<I', ctrl))
            for want in (0, 2, 8, 0x10, 0x1a, 0xff):
                w.ko.write(ch + at('cus3a'), struct.pack('<I', 0xffffffe5 ^ want))
                run('CameraIsp_EnableChannel3A', 3, want)
                cases.append(('cus3a', channel_read(w.ko, ch, 'cus3a')))
    w.ko.write(cus3a_bypass(w.ko), bytes(4))
    w.ko.write(mid_at(w.ko, 'channel') + 4 * 3, bytes(4))
    for pipe, h_dn, en, width, height in ((0, 0, 1, 1920, 1080), (1, 1, 1, 3840, 2160), (16, 1, 0, 640, 480),
                                          (2, 0, 1, 0, 1080), (2, 0, 1, 1920, 0)):
        run('CameraIspScl_Yuv2B_Settle', 0, pipe, h_dn, en, width, height, 3, norm=lambda r: None)  # void

    # The buffer pool: take every slice, return out of order, take again.
    pool = run('BufPoolInit', 3, 0x100, 0x20000000, 0x30000000, 0x40000000, norm=lambda r: r != 0)
    rel = lambda r: r and r - pool
    taken = [run('BufPoolGet', pool, norm=rel) for _ in range(4)]
    run('BufPoolPut', pool, taken[1])
    run('BufPoolPut', pool, 0)
    for _ in range(2):
        buf = run('BufPoolGet', pool, norm=rel)
        if buf:
            run('BufGetVirtAddr', buf)
            run('BufGetMiuAddr', buf)
    run('BufPoolGetElmSize', pool)
    run('BufPoolGetElmSize', 0)
    run('BufPoolGetMaxUsed', pool)
    cases.append(('pool state', w.ko.read(pool, 0x14) + bytes(
        b for i in range(3) for b in w.ko.read(pool + 0x14 + 16 * i, 16))))
    run('BufPoolRelease', pool)

    # The log mask, time and the switches.
    for bits, on in ((0x40, 1), (0x4, 1), (0x1, 0), (0x44, 0), (0x1, 1)):
        run('IspLogSetEn', bits, on)
        run('IspLogGetEn')
    for unit in range(5):
        run('CameraGetCurTime', unit)
    for name in ('IspGetRiuAddrBase', 'GetMiuSelBoundry', 'CameraCheckExtWdma420'):
        run(name)
    if not front:
        return cases
    cases.append(('isproot write', w.sysfs('isproot', '/customer/iq\nrest')))
    cases.append(('isproot read', w.sysfs('isproot')))
    for text in ('1', '0', '7\n'):
        cases.append(('sclen write', w.sysfs('ispmid_sclen', text)))
        cases.append(('sclen read', w.sysfs('ispmid_sclen')))

    # The MHAL front end on an instance without an open input.
    inst = w.new_instance()
    for args in ((inst, words(3)), (0, words(1)), (inst, 0)):
        run('MHalVpeIspRotationConfig', *args)
    run('MHalVpeIspGetCaps', inst, bytes(4), out=((1, 4),))
    run('MHalVpeIspGetCaps', 0, bytes(4), out=((1, 4),))
    run('MHalVpeIspSnrEarlyInitParam', inst, words(1, 8) + bytes(range(0x40)))
    run('MHalVpeIspSnrEarlyInitParam', inst, words(1, 0) + bytes(0x40))
    run('MHalVpeIspSnrEarlyInitParam', 0, words(1, 8) + bytes(0x40))
    image = bytearray(w.ko.read(inst, 0xa4))
    check(struct.unpack_from('<5I', image, 0x20), struct.unpack('<5I', w.ko.read(w.mem, 20)), 'memory ops copied')
    image[0x20:0x34] = bytes(20)  # the emulator's callback addresses differ per module
    cases.append(('instance', bytes(image)))
    run('MHalVpeIspDbgLevel', bytes((5,)))
    run('MHalVpeIspGetIrqNum', 0, bytes(4), out=((1, 4),))
    for mode, on in ((0, 1), (1, 1), (0, 0)):
        run('MHalVpeIspEnableIrq', 0, mode, on)
        run('MHalVpeIspCheckIrq', 0, mode)
    run('MHalVpeIspClearIrq', 0, 0)
    for ch in (0, 31, 32):
        run('MHalVpeIspConfigAckTie1', inst, 1) if ch == 0 else run('CameraIspConfigAckTie1', ch, 1)
    run('MHalVpeIspDeInit')
    run('MHalVpeIspDeInit')
    run('MHalVpeIspInit')
    run('MHalVpeIspInit')
    run('MHalVpeDestroyIspInstance', inst)
    if front:
        cases.extend(opens(w))
    return cases


# The channel's fields an open sets, without its pointers.
OPEN_STATE = ('ctrl', 'mode', 'ae_init', 'cus3a', 'algo_period', 'ae_phases', 'awb_phases', 'awb_settled', 'iq_phases',
              'shutter_offset', 'gain_offset', 'dgain_offset', 'shadow_offset', 'plane', 'sensor', 'vif', 'opened', 'inout',
              'dnr_cfg', 'dnr_rot', 'dnr_motion', 'dnr_level', 'iq_slot', 'iq_history')


def opens(w):
    """MhalCameraOpen and MhalCameraClose through the MHAL front end: every open mode, reopen, a format change,
    the IQ file fallback and checksum failure, a close of a channel that has run frames, no sensor, and memory
    failures."""
    cases = []

    def allocation(event):
        """An allocation by its tag and size; MLOAD's frame buffer is the module's own layout, its size a name."""
        event = tuple(event[:4])
        if event[2] == 'ISP_MLOAD' and event[3] == mload_size(w.ko):
            event = (*event[:3], 'MLOAD frame buffer')
        return event

    def step(label, fn, *args, unmapped=None):
        before = riu_banks(w)
        result = w.step(label, fn, args)
        ch = w.channel()
        state = [channel_read(w.ko, ch, path) for path in OPEN_STATE] if ch else None
        events = hardware_view(before, [allocation(e) if e[0] in ('alloc', 'free') else tuple(e) for e in result['events']
                                        if e[0] in WRITES + ('alloc', 'free') and not (e[0] == 'free' and e[2] == unmapped)])
        cases.append((label, (result['ret'], state, events)))
        w.mload_done()

    iq = w.iq
    for name, fmt, mode, hdr, nr in (('realtime Bayer', 0x2a, 3, 0, 0), ('realtime 3DNR', 0x2a, 3, 0, 1),
                                     ('realtime HDR', 0x2a, 3, 1, 0), ('frame Bayer', 0x2a, 2, 0, 0),
                                     ('frame YUV', 0, 1, 0, 0), ('frame HDR', 0x2a, 2, 1, 0)):
        # An HDR open on a sensor of one gain and one shutter control leaves stock's HDR mode byte unset: it reads its
        # stack (CameraIspAlgo_DoHdrLinearAeConversion), so the HDR opens are on a sensor of two of each.
        w.sensor_controls = (2, 2) if hdr else (1, 1)
        inst = w.new_instance()
        config = (inst, nr, fmt, mode, hdr, 640, 480)
        step(f'{name} open', w.input, *config)
        step(f'{name} reopen', w.input, *config)
        step(f'{name} reopen as {"YUV" if fmt else "Bayer"}', w.input, inst, 0, 0 if fmt else 0x2a, mode, 0, 640, 480)
        if mode == 3:
            for frame in range(1, 3):
                for _ in run_frame(w, inst, frame):
                    pass
        step(f'{name} close', 'MHalVpeIspInputClose', inst)
        step(f'{name} destroy', 'MHalVpeDestroyIspInstance', inst)
    w.sensor_controls = (1, 1)
    for name, file in (('no IQ file', None), ('empty IQ file', b''), ('short IQ file', iq[:14]),
                       ('IQ checksum failure', iq[:12] + bytes((iq[12] ^ 1,)) + iq[13:])):
        w.iq = file
        inst = w.new_instance()
        step(f'{name} open', w.input, inst)
        step(f'{name} close', 'MHalVpeIspInputClose', inst)
        step(f'{name} destroy', 'MHalVpeDestroyIspInstance', inst)
    w.iq = iq

    def open_close(name, config, unmapped=None):
        inst = w.new_instance()
        step(f'{name} open', w.input, inst, *config, unmapped=unmapped)
        step(f'{name} close', 'MHalVpeIspInputClose', inst)
        step(f'{name} destroy', 'MHalVpeDestroyIspInstance', inst)

    # No sensor, and a sensor that cannot answer one of the open's queries.
    for name, config in (('realtime', (0, 0x2a, 3)), ('frame', (0, 0x2a, 2))):
        w.fail_sensor = 'DrvSensorExist'
        open_close(f'{name} without a sensor', config)
    for query in ('DrvSensorGetPlaneInfoByChn', 'DrvSensorGetShutterInfo', 'DrvSensorGetAEMinMaxGain'):
        w.fail_sensor = query
        open_close(f'{query} failure', (0, 0x2a, 3))
    w.fail_sensor = None

    # Each allocation and map an open makes, failing in turn. Left out: the statistics, MLOAD and CMDQ buffers, whose
    # failure reaches BUG_ON in their own parts (the world's dma_panic). A decided difference : a
    # buffer that allocates but does not map is freed at once by ours and kept by stock, so its free is not compared.
    w.sensor_controls = (2, 2)
    for name, config in (('realtime 3DNR HDR', (1, 0x2a, 3, 1)), ('frame HDR', (0, 0x2a, 2, 1))):
        inst = w.new_instance()
        start = len(w.events)
        w.input(inst, *config)
        tags = list(dict.fromkeys(e[2] for e in w.events[start:] if e[0] == 'alloc' and e[1] is not None))
        w.mload_done()
        w.step('close', 'MHalVpeIspInputClose', (inst,))
        w.step('destroy', 'MHalVpeDestroyIspInstance', (inst,))
        for tag in tags:
            for op in ('alloc', 'map'):
                if tag in ('ISP_STATIS', 'ISP_MLOAD', 'ISP_CMDQ'):
                    continue
                w.fail_memory = (tag, op)
                open_close(f'{name}: {tag} {op} failure', config, tag if op == 'map' else None)
        w.fail_memory = None
    return cases


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--vendor', type=Path, default=VENDOR)
    parser.add_argument('--ours', type=Path, default=OURS, help='our full mhal.ko')
    args = parser.parse_args()
    iq = IQ_FILE.read_bytes()
    for front in (True, False):
        stock = suite(IspWorld(args.vendor, iq), front)
        cases = suite(IspWorld(args.ours, iq), front)
        for expected, actual in zip(stock, cases, strict=True):
            check(actual, expected, expected[0])
        print(f'{args.ours}: {len(cases)} mid part checks passed' + ('' if front else ' (no front end)'),
              flush=True)


if __name__ == '__main__':
    main()

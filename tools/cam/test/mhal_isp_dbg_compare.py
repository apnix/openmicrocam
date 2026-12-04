#!/usr/bin/env python3
"""Compare our ISP dbg part against stock mhal.ko under ARM32 emulation.

Usage: mhal_isp_dbg_compare.py [--vendor KO] [--ours KO]
"""

import argparse
import struct
import sys
from pathlib import Path

from isp_world import IQ_FILE, IspWorld, bringup, channel_at, close_channel, hardware_view, mid_at, riu_banks, words
import os  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

ROOT = Path(__file__).resolve().parents[3]
VENDOR_KO = Path(hostconf.get('MICROCAM_SYSROOT')) / 'miservice/modules/4.9.227/mhal.ko'
OURS_KO = ROOT / 'kmods/microcam-mhal/mhal.ko'


def normalize_output(step, before):
    """The register writes as the hardware sees them; unstable pointer hex values stripped from print lines."""
    events = []
    for ev in step['events']:
        kind = ev[0]
        if kind in ('riu', 'isrcb', 'irq'):
            events.append(ev)
        elif kind == 'entry':
            events.append((ev[0], ev[1], ev[2]))
        elif kind == 'print':
            # Keep exact text except raw pointer addresses in Drv_Handler / VpeCmdQHnd
            txt = ev[1]
            if 'Drv_Handler = 0x' in txt:
                txt = txt.split('Drv_Handler = 0x')[0] + 'Drv_Handler = <ptr>\n'
            elif 'VpeCmdQHnd = 0x' in txt:
                txt = txt.split('VpeCmdQHnd = 0x')[0] + 'VpeCmdQHnd = <ptr>\n'
            elif 'data:0x' in txt:
                txt = txt.split('data:0x')[0] + 'data:<ptr>\n'
            events.append((kind, txt))
    return {'ret': step['ret'], 'events': hardware_view(before, events)}


def run_suite(ko_path, iq):
    w = IspWorld(ko_path, iq)
    results = []

    def rec(name, fn, args=(), void=False, **kw):
        before = riu_banks(w)
        step = w.step(name, fn, args, **kw)
        out = normalize_output(step, before)
        if void:
            out['ret'] = None  # r0 after a void function is whatever it last held
        results.append((name, out))
        return step

    for _ in bringup(w):
        pass

    # 1. Sysfs show texts: isp_info, isp_ints, ispmid_info (empty)
    rec('sysfs isp_info initial', w.sysfs, ('isp_info',))
    rec('sysfs isp_ints initial', w.sysfs, ('isp_ints',))
    rec('sysfs ispmid_info empty', w.sysfs, ('ispmid_info',))

    # Populate registers and interrupt counters, then re-read isp_info and isp_ints
    w.riu_wr16(0x1302, 0x10, 0x0013)
    w.riu_wr16(0x1302, 0x14, 0x0301)
    w.riu_wr16(0x1302, 0x27, 0x0438)
    w.riu_wr16(0x131b, 0x08, 0x1234)
    w.riu_wr16(0x131b, 0x09, 0x0056)
    w.riu_wr16(0x131b, 0x0a, 0x2345)
    w.riu_wr16(0x131b, 0x0b, 0x0067)
    w.riu_wr16(0x131b, 0x0d, 0x0078)
    rec('sysfs isp_info populated', w.sysfs, ('isp_info',))

    if 'gtIspFrameIntervalInfo' in w.ko.syms:
        base = w.ko.syms['gtIspFrameIntervalInfo']
        w.ko.write(base + 0xa88, words(42))
        w.ko.write(base + 0x060, words(33333000))
        w.ko.write(base + 0x8f8, words(41))
        w.ko.write(base + 0x3e0, words(1234, 567890000))
        w.ko.write(base + 0x738, words(1080))
        w.ko.write(base + 0x700, struct.pack('<H', 1))
        w.ko.write(base + 0xb10, struct.pack('<H', 0x0005))
        w.ko.write(base + 0xa8c, words(10, 0, 20))
        w.ko.write(base + 0xb18, words(16600, 0, 33300))
    if 'gIspIrqLineCntStats' in w.ko.syms:
        lbase = w.ko.syms['gIspIrqLineCntStats'] + 0x300
        w.ko.write(lbase, words(*range(1, 17)))
    rec('sysfs isp_ints populated', w.sysfs, ('isp_ints',))
    # Every word of the record its own value: each row shows the event it names.
    if 'gtIspFrameIntervalInfo' in w.ko.syms:
        w.ko.write(w.ko.syms['gtIspFrameIntervalInfo'], words(*(1001 * k for k in range(1, 0xb98 // 4 + 1))))
        w.ko.write(w.ko.syms['gIspIrqLineCntStats'], words(*range(1000, 1000 + 112 * 16)))
        rec('sysfs isp_ints every word', w.sysfs, ('isp_ints',))

    # 2. /dev/isp fops: write commands, debug IRQ, ioctls
    isp_f = w.ko.alloc(bytes(0x100))
    rec('isp open', w.fops, ('isp', 'open', 0, isp_f))
    rec('isp log_en 1 0', w.debug_write, ('isp', isp_f, 'log_en 1 0'))
    rec('DrvIsp_Dump_Reg 0x1302', 'DrvIsp_Dump_Reg', (0x1302,))
    rec('isp log_en 0 0', w.debug_write, ('isp', isp_f, 'log_en 0 0'))
    rec('isp irq_mask', w.debug_write, ('isp', isp_f, 'isp_irq_mask'))
    rec('isp isr request', w.debug_write, ('isp', isp_f, 'isp_isr'))
    rec('isp debug irq fire', w.fire_irq, (0x39,))
    rec('isp isr_toggle 1', w.debug_write, ('isp', isp_f, 'isp_isr_toggle'))
    rec('isp isr_toggle 2', w.debug_write, ('isp', isp_f, 'isp_isr_toggle'))
    rec('isp ioctl bad magic', w.fops, ('isp', 'ioctl', isp_f, 0x1234, 0))
    rec('isp ioctl 0x4902 power off', w.fops, ('isp', 'ioctl', isp_f, 0x4902, 0))
    wdma_arg = w.ko.alloc(words(0, 0, 1080, 1920, 0x24000000))
    rec('isp ioctl 0x4908', w.fops, ('isp', 'ioctl', isp_f, 0x4908, wdma_arg))
    rec('isp ioctl 0x4909', w.fops, ('isp', 'ioctl', isp_f, 0x4909, w.ko.alloc(bytes(0x18))))
    rec('isp ioctl 0x4901', w.fops, ('isp', 'ioctl', isp_f, 0x4901, w.ko.alloc(bytes(0x288))))
    rec('isp release', w.fops, ('isp', 'release', 0, isp_f))

    # 3. /dev/ispmid_cusapi registered fops
    cus_f = w.ko.alloc(bytes(0x100))
    rec('cusapi open', w.fops, ('ispmid_cusapi', 'open', 0, cus_f))
    rec('cusapi poll empty', w.fops, ('ispmid_cusapi', 'poll', cus_f, 0))
    client = w.ko.u32(cus_f + w.layout['FILE_PRIVATE'])
    # struct cusapi_client: a list head, a wait queue, then pending, head and data lengths, the payload
    w.ko.write(client + 8 + w.layout['WAITQ_SIZE'], words(1, 8, 4, 0xdeadbeef))
    rec('cusapi poll ready', w.fops, ('ispmid_cusapi', 'poll', cus_f, 0))
    rbuf = w.ko.alloc(bytes(16))
    rec('cusapi read', w.fops, ('ispmid_cusapi', 'read', cus_f, rbuf, 12, 0),
        output=lambda: w.ko.read(rbuf, 12).hex())
    wbuf = w.ko.alloc(words(8, 4, 0xcafebabe))
    rec('cusapi write', w.fops, ('ispmid_cusapi', 'write', cus_f, wbuf, 12, 0))
    rec('cusapi release', w.fops, ('ispmid_cusapi', 'release', 0, cus_f))

    # 4. /dev/ispmid fops: ioctls and console commands
    mid_f = w.ko.alloc(bytes(0x100))
    rec('ispmid open', w.fops, ('ispmid', 'open', 0, mid_f))
    rec('ispmid ioctl bad magic', w.fops, ('ispmid', 'ioctl', mid_f, 0x1234, 0))

    # open-ex ioctl (y2b_pipe=8 -> ISPSCL YuvPipe + VIF pattern gen + AckTie1)
    openex = bytearray(0x38)
    struct.pack_into('<2I', openex, 0x10, 640, 480)
    struct.pack_into('<H', openex, 0x36, 0x0800)
    rec('ispmid ioctl open-ex pipe8', w.fops, ('ispmid', 'ioctl', mid_f, 0x40384906, w.ko.alloc(openex)))

    # ispmid console commands
    for cmd in (
        'skip_func 4',
        'skip_func 0',
        'isproot /tmp/iq',
        'isproot /config/iqfile',
        'vif_pat_on 640 480 0',
        'vif_pat_off',
        'vif_mask_on',
        'vif_mask_off',
        'fpga_init 0 640 480 0',
        'fpga_hdr',
        'fpga_3dnr',
        'fpga_rot 90',
        'fpga_rot 180',
        'fpga_rot 270',
        'fpga_imi',
        'fpga_tie1',
        'mhal_tie1 0 1',
        'ispscl_y2b 1 0',
        'yuv_pipe2',
        'cmdq_riu_mode',
        'cmdq_buf_mode',
        'ctlflag 0 2 1',
        'ctlflag 0 2 0',
        'dbgae 0 0 123',
        'dbgawb 0 0 456',
        'dbgaf 0 0 0',
        'dbgiq 0 0 789',
        'fps 0 30',
    ):
        rec(f'ispmid write {cmd}', w.debug_write, ('ispmid', mid_f, cmd))

    rec('sysfs isproot after write', w.sysfs, ('isproot',))
    rec('ispmid release', w.fops, ('ispmid', 'release', 0, mid_f))

    # 5. Direct dbg helpers
    rec('CameraConfig_ISP_to_SC_interface', 'CameraConfig_ISP_to_SC_interface', void=True)
    rec('MS_CAM_CaptureRawImage null', 'MS_CAM_CaptureRawImage', (0, 0))
    bad_req = w.ko.alloc(words(1, 0, 0, 0, 0, 0))
    rec('MS_CAM_EnableISPOutImage zero', 'MS_CAM_EnableISPOutImage', (0, bad_req))
    rec('MS_CAM_CaptureHdrRawImage zero', 'MS_CAM_CaptureHdrRawImage', (0, bad_req))
    rec('_MHalIspCheckExtDmaRequestFromTool null', '_MHalIspCheckExtDmaRequestFromTool', (0, 0))

    # 6. Open-channel dbg paths: ispmid_info table, debug forcing, tool ext-DMA, raw capture
    inst = w.new_instance()
    w.step('open 4K realtime', w.input, (inst,), expected=1)
    rec('sysfs ispmid_info open channel', w.sysfs, ('ispmid_info',))
    mid_f2 = w.ko.alloc(bytes(0x100))
    rec('ispmid open2', w.fops, ('ispmid', 'open', 0, mid_f2))
    for cmd in (
        'ctlflag 0 2 1',
        'ctlflag 0 2 0',
        'dbgae 0 0 123',
        'dbgae 0 9 1',
        'dbgawb 0 1 456',
        'dbgawb 0 9 1',
        'dbgiq 0 2 789',
        'dbgiq 0 99 1',
        'ae_gain 0 2048 1024 0',
        'isp_mload_read 2 4 0 0',
    ):
        rec(f'ispmid open write {cmd}', w.debug_write, ('ispmid', mid_f2, cmd))

    # Tool ext-DMA check (normal and rotated 90 deg)
    ch0 = w.ko.u32(mid_at(w.ko, 'channel'))
    port_buf = w.ko.alloc(bytes(0x48))

    def tool_request(addr):
        w.ko.write(ch0 + channel_at(w.ko, 'tool_ext_req'), b'\x01')
        w.ko.write(ch0 + channel_at(w.ko, 'tool_ext_addr'), words(addr))

    tool_request(0x06000000)
    rec('tool ext-dma normal', '_MHalIspCheckExtDmaRequestFromTool', (inst, port_buf),
        output=lambda: w.ko.read(port_buf, 0x44).hex())
    w.ko.write(inst + 0x40, words(1))
    tool_request(0x07000000)
    rec('tool ext-dma rot90', '_MHalIspCheckExtDmaRequestFromTool', (inst, port_buf),
        output=lambda: w.ko.read(port_buf, 0x44).hex())
    w.ko.write(inst + 0x40, words(0))

    # CMDQ subcommands via ispmid ioctl 0x400c4905
    for sub, label in ((1, 'on'), (2, 'kick'), (0, 'off')):
        rec(f'ispmid ioctl cmdq {label}', w.fops,
            ('ispmid', 'ioctl', mid_f2, 0x400c4905, w.ko.alloc(words(0, 0, sub))))

    rec('ispmid release2', w.fops, ('ispmid', 'release', 0, mid_f2))
    for _ in close_channel(w, inst):
        pass

    return results


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--vendor', type=Path, default=VENDOR_KO)
    ap.add_argument('--ours', type=Path, default=OURS_KO, help='our full mhal.ko')
    args = ap.parse_args()

    iq = IQ_FILE.read_bytes()
    stock = run_suite(args.vendor, iq)
    ours = run_suite(args.ours, iq)

    passed = 0
    failed = 0
    for (name_s, s), (name_m, m) in zip(stock, ours):
        assert name_s == name_m
        if s == m:
            passed += 1
        else:
            failed += 1
            print(f'FAIL {name_s}:')
            if s['ret'] != m['ret']:
                print(f'  ret: stock={s["ret"]!r} ours={m["ret"]!r}')
            if s['events'] != m['events']:
                print(f'  events: stock={len(s["events"])} ours={len(m["events"])}')
                for i, (es, em) in enumerate(zip(s['events'], m['events'])):
                    if es != em:
                        print(f'    first diff at [{i}]: stock={es!r} ours={em!r}')
                        break

    print(f'mhal_isp_dbg_compare: {passed}/{passed + failed} passed, {failed} failed')
    sys.exit(1 if failed else 0)


if __name__ == '__main__':
    main()

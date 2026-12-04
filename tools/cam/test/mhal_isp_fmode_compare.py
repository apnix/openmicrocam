#!/usr/bin/env python3
"""Compare our ISP fmode part against stock mhal.ko under ARM32 emulation.

Usage: mhal_isp_fmode_compare.py [--vendor KO] [--ours KO]
"""

import argparse
import struct
from pathlib import Path

from isp_world import (
    FRAME_US,
    IQ_FILE,
    LINE_HIT,
    VENDOR,
    VSYNC,
    IspWorld,
    bringup,
    channel_at,
    mid_at,
    words,
)

ROOT = Path(__file__).resolve().parents[3]
OURS_KO = ROOT / 'kmods/microcam-mhal/mhal.ko'


def s32(v):
    return v - 0x100000000 if v >= 0x80000000 else v


def make_ext_port(enable=1, pix=0, addr0=0x11000000, addr1=0x11200000,
                  pitch0=1280, pitch1=1280, crop=0, x=0, y=0, w=0, h=0):
    return struct.pack(
        '<B3xI3Q4IQBB4H',
        enable, pix,
        addr0, addr1, 0,
        pitch0, pitch1, 0, 0,
        0,
        crop, 0, x, y, w, h,
    )


def make_ir_port(enable=1, pix=0, addr0=0x12000000, addr1=0, pitch0=640, pitch1=0):
    return struct.pack(
        '<B3xI3Q4IQ',
        enable, pix,
        addr0, addr1, 0,
        pitch0, pitch1, 0, 0,
        0,
    )


def run_fmode_suite(ko_path, iq_bytes):
    res = {}

    # 1. Pure helpers: ring buffer, 3DNR config/block width, HDR AE conversion
    w = IspWorld(ko_path, iq_bytes)
    for _ in bringup(w):
        pass

    # Ring buffer: create(16, 4), push 5 (5th fails), status, pop 5 (5th fails), flush, release
    ring_log = []
    ring = w.call('IspFrameCtxtRingBufCreate', [16, 4])
    ring_log.append(('status0', s32(w.call('IspFrameCtxtRingBufStatus', [ring]))))
    elem = w.ko.alloc(bytes(16))
    for i in range(5):
        w.ko.write(elem, words(i + 1, 0x100 + i, 0x200 + i, 0x300 + i))
        ring_log.append((f'push{i}', s32(w.call('IspFrameCtxtRingBufPush', [ring, elem]))))
    ring_log.append(('status_full', s32(w.call('IspFrameCtxtRingBufStatus', [ring]))))
    for i in range(5):
        w.ko.write(elem, bytes(16))
        r = s32(w.call('IspFrameCtxtRingBufPop', [ring, elem]))
        ring_log.append((f'pop{i}', r, w.ko.read(elem, 16).hex() if r >= 0 else None))
    w.ko.write(elem, words(9, 8, 7, 6))
    ring_log.append(('push_after', s32(w.call('IspFrameCtxtRingBufPush', [ring, elem]))))
    w.call('IspFrameCtxtRingBufFlush', [ring])
    ring_log.append(('status_flush', s32(w.call('IspFrameCtxtRingBufStatus', [ring]))))
    w.call('IspFrameCtxtRingBufRelease', [ring])
    res['ring'] = ring_log

    # 3DNR config & block width
    dnr_log = []
    cnt_p = w.ko.alloc(bytes(4))
    cfg_p = w.ko.alloc(bytes(8))
    for lvl in (0, 1, 2, 3):
        w.call('Camera3DNR_GetConfigByLevel', [lvl, cnt_p, cfg_p])
        dnr_log.append((lvl, w.ko.u32(cnt_p), w.ko.u32(cfg_p), w.ko.u32(cfg_p + 4)))
    for dram in (0, 1, 2, 3):
        for comp in (0, 2):
            for width in (640, 1920, 3840):
                dnr_log.append((dram, comp, width, w.call('Camera3DNR_BlockWidth', [dram, 0, comp, width])))
    res['dnr_helpers'] = dnr_log

    # HDR-linear AE conversion helpers
    hdr_ae_log = []
    out_b = w.ko.alloc(bytes(4))
    for gm in (0, 1, 2):
        for sm in (0, 1, 2):
            for om in (0, 1, 2, 3):
                w.ko.write(out_b, b'\xaa\x00\x00\x00')
                r = s32(w.call('CameraIspAlgo_GetAeHdrModeBySensorGainShutter', [gm, sm, om, out_b]))
                hdr_ae_log.append((gm, sm, om, r, w.ko.read(out_b, 1)[0]))
    in_p = w.ko.alloc(bytes(0x44))
    out_p = w.ko.alloc(bytes(0x18))
    for hmode, sh, gn in ((0, 5000, 2048), (1, 5000, 2048), (1, 500, 2048), (1, 50000, 2048)):
        w.ko.write(in_p, struct.pack(
            '<16IB3x',
            18, sh, gn, 1024, 1000, 1024, 1024,
            0x2800, 20000, 1000, 4000, 200, 16384, 1024, 16384, 1024,
            hmode,
        ))
        w.ko.write(out_p, bytes(0x18))
        r = s32(w.call('CameraIspAlgo_DoHdrLinearAeConversionParam', [in_p, out_p]))
        hdr_ae_log.append((hmode, sh, gn, r, struct.unpack('<6I', w.ko.read(out_p, 0x18))))
    res['hdr_ae'] = hdr_ae_log

    # 2. Bayer, YUV, HDR 1/2/4 frame mode + active slot + VIF 64-bit count + CMDQ target restore
    modes_log = {}
    for name, fmt, mode, hdr in (
        ('Bayer', 0x2a, 2, 0),
        ('YUV', 0, 1, 0),
        ('HDR1', 0x2a, 2, 1),
        ('HDR2', 0x2a, 2, 2),
        ('HDR4', 0x2a, 2, 4),
    ):
        inst = w.new_instance()
        ok = w.input(inst, 0, fmt, mode, hdr, 640, 480)
        ch = w.channel()
        w.vif_count = (0x1234 << 32) | 0x5678
        w.now_us += FRAME_US
        w.drop_mi()
        r_proc = w.process(inst, 1, dma=True)
        target_after = w.ko.u32(mid_at(w.ko, 'target'))
        vif_snap = struct.unpack('<Q', w.ko.read(ch + channel_at(w.ko, 'vif_snap'), 8))[0]
        cmd_count = len(w.mi_kicked())
        active_slots = []
        if r_proc == 1 and cmd_count > 0:
            for ev in (VSYNC, 0x19, VSYNC):
                w.mi_cmdq.run(ev)
            w.mload_done()
            if name != 'YUV':
                w.statistics(1)
            w.irq(g1=1 << 10, g2=1 << 14, g5=LINE_HIT)
            w.workers()
            active_slots.append(w.ko.u32(ch + channel_at(w.ko, 'iq_slot')))
            # Frame 2 to check active slot advance
            w.vif_count = (0x1234 << 32) | 0x5679
            w.now_us += FRAME_US
            w.process(inst, 2, dma=True)
            w.kick_mi()
            for ev in (VSYNC, 0x19, VSYNC):
                w.mi_cmdq.run(ev)
            w.mload_done()
            if name != 'YUV':
                w.statistics(2)
            w.irq(g1=1 << 10, g2=1 << 14, g5=LINE_HIT)
            w.workers()
            active_slots.append(w.ko.u32(ch + channel_at(w.ko, 'iq_slot')))
        vif_cnt_done = struct.unpack('<Q', w.ko.read(ch + channel_at(w.ko, 'vif_frame'), 8))[0]
        modes_log[name] = {
            'open': ok,
            'proc': r_proc,
            'target_after': target_after,
            'vif_snap': hex(vif_snap),
            'vif_cnt_done': hex(vif_cnt_done),
            'cmd_count': cmd_count,
            'active_slots': active_slots,
        }
        if w.transfer:
            w.mload_done()
        w.call('MHalVpeIspInputClose', [inst])
        w.call('MHalVpeDestroyIspInstance', [inst])
    res['modes'] = modes_log

    # 3. DMA ports: ExtDma crop/pitch/format/rotation, IrDma, ImageGetResolution/Counter, realtime no-op
    dma_log = []
    inst = w.new_instance()
    w.input(inst, 0, 0x2a, 2, 0, 640, 480)
    # ExtDma cases
    ext_cases = [
        ('yuyv_ok', dict(enable=1, pix=0, pitch0=1280, pitch1=0)),
        ('yuyv_bad_pitch', dict(enable=1, pix=0, pitch0=1284, pitch1=0)),
        ('yuyv_crop_ok', dict(enable=1, pix=0, pitch0=640, crop=1, x=16, y=16, w=320, h=240)),
        ('yuyv_crop_odd', dict(enable=1, pix=0, pitch0=640, crop=1, x=16, y=16, w=319, h=240)),
        ('sp422_ok', dict(enable=1, pix=10, pitch0=640, pitch1=640)),
        ('sp422_bad_pitch', dict(enable=1, pix=10, pitch0=640, pitch1=648)),
        ('nv12_ok', dict(enable=1, pix=0xb, pitch0=640, pitch1=640)),
        ('nv12_bad_pitch', dict(enable=1, pix=0xb, pitch0=648, pitch1=640)),
        ('bad_pix', dict(enable=1, pix=7, pitch0=640, pitch1=640)),
        ('disabled', dict(enable=0, pix=0, pitch0=0, pitch1=0)),
    ]
    for label, kw in ext_cases:
        p = w.ko.alloc(make_ext_port(**kw))
        r = w.call('MHalVpeIspExtDmaPortConfig', [inst, p])
        dma_log.append((label, r))
    # Rotation 90 swap on ExtDma and IrDma
    rot_p = w.ko.alloc(words(1))
    w.call('MHalVpeIspRotationConfig', [inst, rot_p])
    p_ext = w.ko.alloc(make_ext_port(enable=1, pix=0, pitch0=960))
    dma_log.append(('ext_rot1', w.call('MHalVpeIspExtDmaPortConfig', [inst, p_ext])))
    p_ir = w.ko.alloc(make_ir_port(enable=1, pitch0=640))
    dma_log.append(('ir_rot1', w.call('MHalVpeIspIrDmaPortConfig', [inst, p_ir])))
    # ImageGetResolution & ImageStoreGetCounter
    rw, rh, rp = w.ko.alloc(bytes(4)), w.ko.alloc(bytes(4)), w.ko.alloc(bytes(4))
    for t in (0, 1, 2):
        r = s32(w.call('CameraISP_ImageGetResolution', [0, t, rw, rh, rp]))
        dma_log.append((f'res_{t}', r, w.ko.u32(rw), w.ko.u32(rh), w.ko.u32(rp)))
    cnt_out = w.ko.alloc(bytes(4))
    r = s32(w.call('CameraISP_ImageStoreGetCounter', [0, cnt_out]))
    dma_log.append(('img_cnt', r, w.ko.u32(cnt_out)))
    w.call('MHalVpeIspInputClose', [inst])
    w.call('MHalVpeDestroyIspInstance', [inst])

    # Realtime no-op (both ports disabled) + invalid pixel 4 in frame mode
    inst_rt = w.new_instance()
    w.input(inst_rt, 0, 0x2a, 3, 0, 640, 480)
    desc_empty = w.ko.alloc(bytes(0xf8))
    dma_log.append(('rt_noop', w.call('MHalVpeIspProcess', [inst_rt, w.mi_service, desc_empty])))
    if w.transfer:
        w.mload_done()
    w.call('MHalVpeIspInputClose', [inst_rt])
    w.call('MHalVpeDestroyIspInstance', [inst_rt])
    res['dma_ports'] = dma_log

    # 4. Statistics pool empty (8 frames queued & HW-completed without FrameDone IRQ, then 9th reclaims)
    w.drop_mi()
    inst_pool = w.new_instance()
    w.input(inst_pool, 0, 0x2a, 2, 0, 640, 480)
    if w.transfer:
        w.mload_done()
    ch = w.channel()
    pool_log = []

    def taken():
        return (w.ko.u32(ch + channel_at(w.ko, 'stats_get')), w.ko.u32(ch + channel_at(w.ko, 'stats_put')))

    for f in range(1, 9):
        w.now_us += FRAME_US
        r = w.process(inst_pool, f, dma=True)
        w.kick_mi()
        for ev in (VSYNC, 0x19, VSYNC):
            w.mi_cmdq.run(ev)
        w.mload_done()
        pool_log.append((f'q{f}', r, *taken()))
    w.now_us += FRAME_US
    r9 = w.process(inst_pool, 9, dma=True)
    w.kick_mi()
    for ev in (VSYNC, 0x19, VSYNC):
        w.mi_cmdq.run(ev)
    w.mload_done()
    pool_log.append(('q9_reclaim', r9, *taken()))
    w.call('MHalVpeIspInputClose', [inst_pool])
    w.call('MHalVpeDestroyIspInstance', [inst_pool])
    res['stats_pool'] = pool_log

    w.call('MHalVpeIspDeInit')
    return res


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--vendor', type=Path, default=VENDOR)
    ap.add_argument('--ours', type=Path, default=OURS_KO, help='our full mhal.ko')
    args = ap.parse_args()

    iq_bytes = IQ_FILE.read_bytes()
    stock = run_fmode_suite(args.vendor, iq_bytes)
    ours = run_fmode_suite(args.ours, iq_bytes)

    failed = 0
    total = 0
    for group in stock:
        total += 1
        if stock[group] == ours[group]:
            print(f'PASS {group}')
        else:
            failed += 1
            print(f'FAIL {group}')
            print(f'  stock: {stock[group]}')
            print(f'  ours : {ours[group]}')
    print(f'fmode compare: {total - failed}/{total} groups matched')
    raise SystemExit(1 if failed else 0)


if __name__ == '__main__':
    main()

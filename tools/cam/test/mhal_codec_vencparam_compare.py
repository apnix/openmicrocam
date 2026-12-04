#!/usr/bin/env python3
"""Compare the codec part vencparam with the vendor's encoder parameters in codec_world.

usage: mhal_codec_vencparam_compare.py [--ours KO] [-v]   (from openmicrocam/, after building our full mhal.ko; uv run
       --with-requirements tools/cam/test/requirements.txt; --ours: another build of it)
Each case runs the vendor's MHAL_MFE_ / MHAL_MHE_SetParam on a fresh instance and ours (enc_cfg_defaults, then
enc_cfg_set) with the same parameters: the return code, every field of enc_cfg against the vendor's open parameter
(codec_layout's map) and instance, the effects venc applies against what the vendor did to its instance, and
GetParam's words against enc_cfg_get's.
"""
import argparse
import os
import struct
import sys

import codec_layout as layout
import codec_world as cw
from mhal_codec_w5enc_compare import stock_cfg
from mhal_emu import MhalEmu

HERE = os.path.dirname(os.path.abspath(__file__))
OURS_KO = os.path.join(HERE, '../../../kmods/microcam-mhal/mhal.ko')
FX_RESTART, FX_VUI, FX_SEI, FX_USER = 0x01, 0x02, 0x04, 0x20
PATTERN = b'\x5a'	# GetParam's words past the ones it reads
GOP_MARK = 7			# planted in the vendor's frame count since the last I picture; zeroed = a restart
VS = cw.vstruct
R264, R265 = 0x80000000, 0x80010000

# the device limits the vendor's world sets (SetDevConfig 0x80030016 3840 x 2160 for the encoder, the decoder's
# 4096 x 2176 untouched), in struct codec_limits' order: max_w[enc, dec], max_h[enc, dec], max_area, min_w, min_h, SRAM
LIMITS = (3840, 4096, 2160, 2176, 0x2000000, 256, 128, 0, 0)


def vendor_fields(raw_open, raw_inst, codec):
    """The vendor's state as enc_cfg's fields."""
    out = stock_cfg(raw_open)
    for i in range(8):
        t, poc, qp, refs, l0, l1, tid = struct.unpack_from('<7I', raw_open, 0x164 + 28 * i)
        out.update({f'gop[{i}].{k}': v for k, v in zip(GOP_KEYS, (t, poc, qp, l0, l1, tid, refs))})
    u32 = lambda raw, o: struct.unpack_from('<I', raw, o)[0]
    for f, o in (('src_w', 0x118), ('src_h', 0x11c), ('roi_used', 0x18), ('map_on', 0x20), ('bg_src_fps', 0xe8),
                 ('bg_dst_fps', 0xec),
                 ('crop_x', 0x110), ('crop_y', 0x114)):
        out[f] = u32(raw_inst, o)
    kind, tsvc = u32(raw_open, 0x45c), u32(raw_inst, 0xab8)
    out['ref_mode'] = 3 if kind == 2 else tsvc
    out['split_rows'] = u32(raw_open, 0x494)
    out['split_ll'] = raw_inst[0x2c5]
    unit = 16 if codec == 0 else 32		# the ROI rectangle's unit
    for i in range(16):
        a, xy, wh = struct.unpack_from('<3I', raw_inst, 0x24 + 12 * i)
        on = a & 0xffff
        out[f'roi[{i}]'] = (on, (a >> 16) - 32 if on else 0, (xy & 0xffff) * unit, (xy >> 16) * unit,
                            (wh & 0xffff) * unit, (wh >> 16) * unit)
    out['vui'] = raw_inst[0xabc:0xabc + (0x164 if codec else 0x110)]	# H.265: up to the SEI block at +0xc20
    out['sei'] = raw_inst[0xc20:0xc20 + (0xd8 if codec else 0x3c)]
    for f in ('avbr_motion_resp', 'avbr_md_down_ratio', 'avbr_still_comp', 'gradient_level'):
        out[f] &= 0xff
    out['ip_qp_delta'] = struct.unpack('<b', raw_open[0x464:0x465])[0] & 0xffffffff	# a signed byte
    return out


GOP_KEYS = ('type', 'poc_offset', 'qp', 'ref_l0', 'ref_l1', 'temporal_id', 'use_multi_ref')


class Ours:
    def __init__(self, ko=OURS_KO):
        # the module parameters the part reads, at core's defaults (core/params/venc.c)
        params = {f'mhal_param_venc_{n}': struct.pack('<I', v) for n, v in (
            ('change_rc_force_i', 1), ('rc_bitrate_tol', 6), ('gradient_model_lvl', 0), ('avbr_still_comp', 0),
            ('avbr_md_down_ratio', 0), ('avbr_motion_resp', 5))}
        limits = {'codec_limits': lambda m, a: self.limits}
        self.env = MhalEmu(ko, extra_handlers=limits, extra_data=params)
        cw.stand_in(self.env, limits)
        self.ko = self.env.ko
        self.limits = self.ko.alloc(struct.pack(f'<{len(LIMITS)}I', *LIMITS))
        self.lay = layout.ours()['enc_cfg']
        self.size = (max(self.lay.values()) + 0x100) & ~3

    def off(self, f):
        return layout.field_off(self.lay, f)

    def fields(self, cfg, codec, keys):
        raw = self.ko.read(cfg, self.size)
        u32 = lambda o: struct.unpack_from('<I', raw, o)[0]
        out = {}
        for k in keys:
            if k.startswith('gop['):
                i, m = int(k[4]), k.split('.')[1]
                out[k] = u32(self.off('gop') + 28 * i + 4 * GOP_KEYS.index(m))
            elif k.startswith('roi['):
                i = int(k[4:-1])
                out[k] = struct.unpack_from('<Ii4I', raw, self.off('roi') + 24 * i)
            elif k in ('vui', 'sei'):
                out[k] = raw[self.off(k):self.off(k) + (0x164 if codec else 0x110 if k == 'vui' else 0x3c)]
                if k == 'sei' and codec:
                    out[k] = raw[self.off(k):self.off(k) + 0xd8]
            else:
                v = u32(self.off(k))
                out[k] = v & 0xff if k in ('avbr_motion_resp', 'avbr_md_down_ratio', 'avbr_still_comp',
                                           'gradient_level') else v
        return out


def signed(v):
    return v - (1 << 32) if isinstance(v, int) and v & 0x80000000 else v


class Checks:
    def __init__(self, verbose):
        self.passed = self.failed = 0
        self.verbose = verbose

    def eq(self, what, ours, stock):
        if ours == stock:
            self.passed += 1
            return
        self.failed += 1
        if isinstance(ours, int):
            ours, stock = hex(ours), hex(stock)
        print(f'FAIL {what}: ours {ours} vendor {stock}')


def run_case(chk, ours, codec, calls, title, pokes=()):
    """calls: [(id, param bytes)] on one fresh instance of each side, after pokes (poke(); '@state': the vendor's
    instance state, which ours is given with each call)."""
    w = cw.World()
    s = cw.Step(w)
    pre = 'MHAL_MFE_' if codec == 0 else 'MHAL_MHE_'
    cw.probe(w)
    dev = cw.enc_dev(w, s, pre)
    ip = w.ko.alloc(bytes(4))
    s(pre + 'CreateInstance', dev, ip, cw.CALLER_R2)
    inst = w.ko.u32(ip)
    cfg = ours.ko.alloc(bytes(ours.size))
    ours.env.call('enc_cfg_defaults', [cfg, codec])
    fxp = ours.ko.alloc(bytes(4))
    for name, value in pokes:
        if name == '@state':
            w.ko.write(inst + 0x18c, struct.pack('<I', value))
        else:
            poke(w, w.ko.u32(inst + 8), ours, cfg, name, value)

    def compare(tag):
        raw_open = w.ko.read(w.ko.u32(inst + 8), 0x498)
        raw_inst = w.ko.read(inst, 0xe48)
        stock = vendor_fields(raw_open, raw_inst, codec)
        mine = ours.fields(cfg, codec, stock.keys())
        for k in stock:
            chk.eq(f'{title} {tag} {k}', signed(mine[k]), signed(stock[k]))

    compare('defaults')
    for n, (pid, param) in enumerate(calls):
        tag = f'#{n} {pid:#x}'
        vui_va, sei_va = w.ko.u32(inst + 0x168), w.ko.u32(inst + 0x174)
        w.ko.write(inst + 0x184, struct.pack('<I', GOP_MARK))
        if vui_va:
            w.ko.write(vui_va, b'\xee' * 0x170)
        if sei_va:
            w.ko.write(sei_va, b'\xee' * 0xe0)
        users = w.ko.u32(inst + 0x4e4) if False else None
        r, _ = s(pre + 'SetParam', inst, pid, param, expect=None)
        p = ours.ko.alloc(param)
        mr = ours.env.call('enc_cfg_set', [cfg, pid, p, w.ko.u32(inst + 0x18c), fxp])
        fx = ours.ko.u32(fxp)
        chk.eq(f'{title} {tag} rc', mr, r)
        chk.eq(f'{title} {tag} fx restart', bool(fx & FX_RESTART), w.ko.u32(inst + 0x184) == 0)
        if vui_va:
            chk.eq(f'{title} {tag} fx vui', bool(fx & FX_VUI), w.ko.read(vui_va, 4) != b'\xee' * 4)
        if sei_va:
            chk.eq(f'{title} {tag} fx sei', bool(fx & FX_SEI), w.ko.read(sei_va, 0xe0) != b'\xee' * 0xe0)
        compare(tag)
        # GetParam: the same id and header, the other words a pattern, so a word either side leaves shows
        keep = 8
        if pid & 0xffff in (0x0b, 0x09) and len(param) >= 0x10:
            keep = 16	# ROI, RC advanced, SEI: the mode / type word stays
        if (pid & 0xffff) in (0x0d, 0x0f, 0x0e) or (pid >> 16 == 0x8001 and pid & 0xffff == 0xb):
            keep = 12
        q = bytes(param[:keep]) + PATTERN * (len(param) - keep)
        roi = pid & 0xffff == (0xb if codec == 0 else 9)
        if roi and struct.unpack_from('<2I', param, 8)[0] == 0 and struct.unpack_from('<2I', param, 8)[1] >= 16:
            continue	# an ROI index past the table: the vendor's GetParam reads the words after it, ours refuses
        gr, outs = s(pre + 'GetParam', inst, pid, q, expect=None)
        gp = ours.ko.alloc(q)
        mgr = ours.env.call('enc_cfg_get', [cfg, pid, gp])
        chk.eq(f'{title} {tag} get rc', mgr, gr)
        if gr == 0:
            chk.eq(f'{title} {tag} get words', ours.ko.read(gp, len(q)).hex(), outs[2].hex())


def padded(param):
    """A parameter whose version halfword is followed by a non-zero pad: the vendor reads the version as a word."""
    return param[:6] + b'\x01\x00' + param[8:]


def cases():
    """(codec, title, [(id, param)]): every per-codec id, valid and invalid."""
    out = []
    for codec, B in ((0, R264), (12, R265)):
        c = 'h264' if codec == 0 else 'h265'
        res = (B, VS(0x14, 1, 1920, 1080, 0))
        rc = 0xc if codec == 0 else 0xa
        adv = 0xd if codec == 0 else 0xb
        code = (lambda m: m) if codec == 0 else (lambda m: m + 5)
        acode = (lambda m: m) if codec == 0 else (lambda m: m + 3)
        out += [
            (codec, f'{c} resolution', [res, (B, VS(0x14, 1, 4096, 2176, 1)), (B, VS(0x14, 1, 1924, 1080, 0)),
                                        (B, VS(0x14, 1, 1920, 1081, 0)), (B, VS(0x14, 2, 640, 480, 0)),
                                        (B, VS(0x10, 1, 640, 480, 0)), (B, VS(0x14, 1, 8, 2, 2)),
                                        (B, VS(0x14, 1, 640, 360, 3)), (B, VS(0x14, 1, 640, 360, 1)),
                                        (B, VS(0x14, 1, 640, 360, 4))]),
            (codec, f'{c} crop', [res, (B + 1, VS(0x1c, 1, 1, 16, 32, 640, 480)), (B + 1, VS(0x1c, 1, 1, 8, 32, 640, 480)),
                                  (B + 1, VS(0x1c, 1, 1, 1600, 32, 640, 480)), (B + 1, VS(0x1c, 1, 0, 0, 0, 0, 0))]),
            (codec, f'{c} ref', [(B + 2, VS(0x18, 1, 1, 1, 1)), (B + 2, VS(0x18, 1, 1, 3, 1)), (B + 2, VS(0x18, 1, 1, 0, 0)),
                                 (B + 2, VS(0x18, 1, 1, 4, 0)), (B + 2, VS(0x18, 1, 2, 3, 1))]),
            (codec, f'{c} dblk', [(B + 4, VS(0x14, 1, 2, 3, -5)), (B + 4, VS(0x14, 1, 3, 0, 0)), (B + 4, VS(0x14, 1, 1, 7, 0)),
                                  (B + 4, VS(0x14, 1, 1, 1, 2)), (B + 4, VS(0x14, 1, 0, -6, 6))]),
            (codec, f'{c} trans', [(B + 6, VS(0x14, 1, 0, 0, v)) for v in (5, 13, -12, -13)] if codec == 0 else
                                  [(B + 5, VS(0x1c, 1, 0, 0, 0, cb, cr)) for cb, cr in ((5, -3), (13, 0), (-12, 12), (0, -13))]
                                  + [(B + 5, VS(0x14, 1, 0, 0, 5))]),
            (codec, f'{c} split', [res, (B + (9 if codec == 0 else 8), VS(0x14, 2, 1, 9, 1)),
                                   (B + (9 if codec == 0 else 8), VS(0x14, 2, 0x101, 300, 1))]),
            (codec, f'{c} roi', [res, (B + (0xb if codec == 0 else 9), VS(0x28, 2, 0, 3, 1, 5, 16, 32, 64, 48)),
                                 (B + (0xb if codec == 0 else 9), VS(0x28, 2, 0, 4, 0x101, 5, 16, 32, 64, 48)),
                                 (B + (0xb if codec == 0 else 9), VS(0x28, 2, 0, 5, 1, 40, 16, 32, 64, 48)),
                                 (B + (0xb if codec == 0 else 9), VS(0x28, 2, 0, 16, 1, 5, 0, 0, 16, 16)),
                                 (B + (0xb if codec == 0 else 9), VS(0x28, 2, 0, 6, 1, 5, 8, 0, 16, 16)),
                                 (B + (0xb if codec == 0 else 9), VS(0x28, 2, 0, 7, 1, -32, 1904, 1072, 16, 16)),
                                 (B + (0xb if codec == 0 else 9), VS(0x28, 2, 0, 3, 0, 5, 16, 32, 64, 48)),
                                 (B + (0xb if codec == 0 else 9), VS(0x28, 2, 1, 1)),
                                 (B + (0xb if codec == 0 else 9), VS(0x28, 2, 2, 1, 30, 15)),
                                 (B + (0xb if codec == 0 else 9), VS(0x28, 2, 3, 1)),
                                 (B + (0xb if codec == 0 else 9), VS(0x28, 1, 0, 3, 1, 5, 16, 32, 64, 48))]),
            (codec, f'{c} rc', [res, (B + rc, VS(0xb0, 2, code(1), 30, 0, 30, 1, 4000000)),
                                (B + rc, VS(0xb0, 2, code(2), 60, 0, 25, 1, 3000000, 40, 20)),
                                (B + rc, VS(0xb0, 2, code(3), 50, 0, 30000, 1001, 2000000, 50, 10)),
                                (B + rc, VS(0xb0, 2, code(4), 30, 0, 15, 1, 0, 30, 30)),
                                (B + rc, VS(0xb0, 2, code(5), 25, 25, 1, 30, 35)),
                                (B + rc, VS(0xb0, 2, code(5), 25, 25, 1, 7, 35)),
                                (B + rc, VS(0xb0, 2, code(1), 0, 0, 30, 1, 4000000)),
                                (B + rc, VS(0xb0, 2, code(2), 30, 0, 0, 1, 3000000, 40, 20)),
                                (B + rc, VS(0xb0, 2, code(1), 30, 0, 100000, 3, 4000000)),
                                (B + rc, VS(0xb0, 2, 11, 30, 0, 30, 1, 4000000)),
                                (B + rc, VS(0xb0, 1, code(1), 30, 0, 30, 1, 4000000))]),
            (codec, f'{c} rc advanced', [res, (B + rc, VS(0xb0, 2, code(1), 30, 0, 30, 1, 4000000)),
                                         (B + adv, VS(0x34, 1, acode(1), 40, 20, -3, 45, 15, 300, 0x20000000, 50000)),
                                         (B + adv, VS(0x34, 1, acode(2), 2, 50, 14, 100, 46, 70000, 30000)),
                                         (B + adv, VS(0x34, 1, acode(2), 2, 4, 14, 100, 46, 70000, 30000)),
                                         (B + adv, VS(0x34, 1, acode(3), 2, 60, 14, 100, 46, 70000, 30000, 30, 9, 50)),
                                         (B + adv, VS(0x34, 1, acode(3), 2, 60, 14, 100, 46, 70000, 30000, 30, 9, 101)),
                                         (B + adv, VS(0x34, 1, 9)),
                                         (B + rc, VS(0xb0, 2, code(5), 25, 25, 1, 30, 35)),
                                         (B + adv, VS(0x34, 1, acode(1), 40, 20, -3, 45, 15, 3, 1, 1))]),
            (codec, f'{c} version word', [res, (B, padded(VS(0x14, 1, 640, 480, 0))),
                                          (B + (9 if codec == 0 else 8), padded(VS(0x14, 2, 1, 9, 1))),
                                          (B + rc, padded(VS(0xb0, 2, code(1), 30, 0, 30, 1, 4000000)))]),
            (codec, f'{c} dblk again', [(B + 4, VS(0x14, 1, 2, 3, -5))] * 2 + [(B + 4, VS(0x14, 1, 1, 3, -5))] * 2),
            (codec, f'{c} ref pred', [(B + 2, VS(0x18, 1, 1, 1, 2)), (B + 2, VS(0x18, 1, 1, 1, 0x101)),
                                      (B + 2, VS(0x18, 1, 1, 3, 1)), (B + 2, VS(0x18, 1, 1, 4, 0)),
                                      (B + 2, VS(0x18, 1, 1, 1, 1)), (B + 2, VS(0x18, 1, 1, 0, 0))]),
            (codec, f'{c} rc repeated', [(B + rc, VS(0xb0, 2, code(5), 25, 25, 1, 30, 35)),
                                         (B + rc, VS(0xb0, 2, code(5), 25, 25, 1, 31, 35)),
                                         (B + rc, VS(0xb0, 2, code(5), 25, 25, 1, 31, 36)),
                                         (B + rc, VS(0xb0, 2, code(4), 30, 0, 15, 1, 1000, 30, 30)),
                                         (B + rc, VS(0xb0, 2, code(4), 30, 0, 15, 1, 2000, 30, 30)),
                                         (B + rc, VS(0xb0, 2, code(4), 30, 0, 20, 1, 2000, 30, 30)),
                                         (B + rc, VS(0xb0, 2, code(1), 30, 0, 30, 1, 4000000)),
                                         (B + rc, VS(0xb0, 2, code(1), 30, 0, 30, 1, 4000000)),
                                         (B + adv, VS(0x34, 1, acode(1), 40, 20, -3, 45, 15, 300, 7000, 5000)),
                                         (B + adv, VS(0x34, 1, acode(1), 40, 20, -3, 45, 15, 300, 7000, 5000)),
                                         (B + adv, VS(0x34, 1, acode(1), 40, 20, -2, 45, 15, 300, 7000, 5000)),
                                         (B + rc, VS(0xb0, 2, code(2), 60, 0, 25, 1, 3000000, 40, 20)),
                                         (B + adv, VS(0x34, 1, acode(2), 2, 50, 14, 100, 46, 70000, 30000)),
                                         (B + adv, VS(0x34, 1, acode(2), 2, 50, 14, 100, 46, 70000, 30000)),
                                         (B + adv, VS(0x34, 1, acode(2), 2, 50, 14, 100, 46, 70000, 30001)),
                                         (B + rc, VS(0xb0, 2, code(3), 50, 0, 30, 1, 2000000, 50, 10)),
                                         (B + adv, VS(0x34, 1, acode(3), 2, 60, 14, 100, 46, 70000, 30000, 30, 9, 50)),
                                         (B + adv, VS(0x34, 1, acode(3), 2, 60, 14, 100, 46, 70000, 30000, 30, 9, 50)),
                                         (B + adv, VS(0x34, 1, acode(3), 2, 60, 14, 100, 46, 70000, 30000, 30, 9, 51)),
                                         (B + rc, VS(0xb0, 2, code(1), 30, 0, 30, 1, 4000000)),
                                         (B + adv, VS(0x34, 1, acode(1), 40, 20, -3, 45, 15, 300, 7000, 5000))],
             [('@state', 5)]),
            (codec, f'{c} ref gdr', [(B + 2, VS(0x18, 1, 1, 1, 1)), (B + 2, VS(0x18, 1, 1, 0, 0))],
             [('@state', 5), ('refresh_mode', 1), ('refresh_arg', 2), ('mb_refresh_mode', 1), ('mb_refresh_arg', 2)]),
            (codec, f'{c} user data', [(B + (0xe if codec == 0 else 0xc), VS(0x10, 1, 0x1000, n)) for n in (0, 1025)]),
        ]
    vui264 = bytearray(VS(0x70, 2))
    vui264[8:0x12] = bytes([1, 2, 1, 1, 4, 0, 3, 0, 1, 1])
    struct.pack_into('<2I', vui264, 0x14, 0, 0)
    vui264[0x1c:0x23] = bytes([1, 4, 0, 1, 9, 16, 9])
    vui264[0x24:0x26] = bytes([1, 1])
    struct.pack_into('<10I', vui264, 0x28, 1, 3, 5, 6, 7, 8, 9, 10, 11, 12)
    struct.pack_into('<4B3I', vui264, 0x50, 1, 0, 1, 0, 0x3f, 20, 21)
    vui264[0x60] = 1
    vui264[0x64:0x66] = bytes([1, 1])
    struct.pack_into('<2I', vui264, 0x68, 2, 3)
    vui265 = bytearray(VS(0x120, 1))
    for i in range(8, 0x120):
        vui265[i] = (i * 7 + 3) & 0xff
    vui265[0x10] = 1
    struct.pack_into('<2I', vui265, 0x14, 0, 5)
    vui264b = bytearray(vui264)			# timing on, a tick of 1000 and the scale of 25 fps for it
    vui264b[0x10] = 1
    struct.pack_into('<2I', vui264b, 0x14, 1000, 50000)
    vui265b = bytearray(vui265)
    struct.pack_into('<2I', vui265b, 0x14, 1000, 25000)
    out += [
        (0, 'h264 entropy', [(R264 + 5, VS(0x10, 1, 0, 0)), (R264 + 5, VS(0x10, 1, 0, 1)), (R264 + 10, VS(0xc, 1, 66)),
                             (R264 + 5, VS(0x10, 1, 1, 1)), (R264 + 10, VS(0xc, 1, 77)), (R264 + 10, VS(0xc, 1, 100))]),
        (0, 'h264 vui tick', [(R264 + 3, bytes(vui264b)), (R264 + 0xc, VS(0xb0, 2, 1, 30, 0, 25, 1, 4000000)),
                              (R264 + 0xc, VS(0xb0, 2, 1, 30, 0, 30, 1, 4000000))]),
        (12, 'h265 vui tick', [(R265 + 3, bytes(vui265b)), (R265 + 0xa, VS(0xb0, 2, 6, 30, 0, 25, 1, 4000000)),
                               (R265 + 0xa, VS(0xb0, 2, 6, 30, 0, 30, 1, 4000000))]),
        (0, 'h264 vui', [(R264 + 3, bytes(vui264)), (R264 + 0xc, VS(0xb0, 2, 1, 30, 0, 25, 1, 4000000)),
                         (R264 + 2, VS(0x18, 1, 1, 3, 1)), (R264 + 3, bytes(vui264))]),
        (12, 'h265 vui', [(R265 + 3, bytes(vui265)), (R265 + 0xa, VS(0xb0, 2, 6, 30, 0, 25, 1, 4000000))]),
        (12, 'h265 unsupported', [(R265 + 0xd, VS(0x10, 1)), (R265 + 0xf, VS(0x10, 1))]),
        (0, 'h264 sei', [(R264 + 0xf, VS(0x2c, 1, 0, *range(1, 9))), (R264 + 0xf, VS(0x2c, 1, 1, 7, 8, 9)),
                         (R264 + 0xf, VS(0x2c, 1, 2)), (R264 + 0xf, VS(0x2c, 2, 0))]),
        (12, 'h265 sei', [(R265 + 0xe, VS(0x60, 1, 0, *range(1, 22))), (R265 + 0xe, VS(0x60, 1, 1, *range(31, 52))),
                          (R265 + 0xe, VS(0x60, 1, 5))]),
    ]
    return out


# the open words enc_cfg carries outside codec_layout's map; a custom GOP picture is 7 words in the vendor's order
OPEN_EXTRA = {'gop_pics': 0x160, 'split_rows': 0x494}
GOP_VENDOR = ('type', 'poc_offset', 'qp', 'use_multi_ref', 'ref_l0', 'ref_l1', 'temporal_id')
OPEN_OFF = {f: vo for f, _, vs, _, vo in layout.pairs('enc_cfg') if vs and vo is not None}


def poke(w, open_va, ours, cfg, name, value):
    """Write one setting into the vendor's open parameter and into enc_cfg alike."""
    if name.startswith('gop['):
        i, m = int(name[4]), name.split('.')[1]
        vo, mo = 0x164 + 28 * i + 4 * GOP_VENDOR.index(m), ours.off('gop') + 28 * i + 4 * GOP_KEYS.index(m)
    else:
        vo, mo = OPEN_EXTRA.get(name, OPEN_OFF.get(name)), ours.off(name)
    raw = struct.pack('<I', value & 0xffffffff)
    w.ko.write(open_va + vo, raw)
    ours.ko.write(cfg + mo, raw)


def check_case(chk, ours, codec, calls, pokes, title, decided=False):
    """The open-time check of one instance: the vendor's ProductCheckEncOpenParam on its open parameter and
    enc_cfg_check on enc_cfg, after the same SetParam calls and the same pokes; the code and every field after.
    decided: a decided difference (the vendor reads past its arrays, ours does not): both codes printed, none compared."""
    w = cw.World()
    s = cw.Step(w)
    pre = 'MHAL_MFE_' if codec == 0 else 'MHAL_MHE_'
    cw.probe(w)
    dev = cw.enc_dev(w, s, pre)
    ip = w.ko.alloc(bytes(4))
    s(pre + 'CreateInstance', dev, ip, cw.CALLER_R2)
    inst = w.ko.u32(ip)
    cfg = ours.ko.alloc(bytes(ours.size))
    ours.env.call('enc_cfg_defaults', [cfg, codec])
    fxp = ours.ko.alloc(bytes(4))
    for pid, param in calls:
        s(pre + 'SetParam', inst, pid, param, expect=None)
        ours.env.call('enc_cfg_set', [cfg, pid, ours.ko.alloc(param), 1, fxp])
    open_va = w.ko.u32(inst + 8)
    for name, value in pokes:
        poke(w, open_va, ours, cfg, name, value)
    r = w.call('ProductCheckEncOpenParam', [open_va])
    mr = ours.env.call('enc_cfg_check', [cfg, ours.limits])
    tag = ' '.join(f'{n}={v}' for n, v in pokes) or 'as set'
    if decided:
        print(f'decided {title} check {tag}: ours {mr}, vendor {r}')
        return
    chk.eq(f'{title} check {tag} rc', mr, r)
    stock = vendor_fields(w.ko.read(open_va, 0x498), w.ko.read(inst, 0xe48), codec)
    mine = ours.fields(cfg, codec, stock.keys())
    for k in stock:
        chk.eq(f'{title} check {tag} {k}', signed(mine[k]), signed(stock[k]))


def check_cases():
    """(codec, title, SetParam calls, [pokes]): each rule of the open-time check at its edges, on a stream set up as
    mi_venc sets it (RESOLUTION, RC), then on custom GOPs, slices, refresh and I_SPLIT."""
    out = []
    edges = lambda f, lo, hi: [[(f, v)] for v in (lo - 1, lo, hi, hi + 1)]
    for codec, B in ((0, R264), (12, R265)):
        c = 'h264' if codec == 0 else 'h265'
        base = [(B, VS(0x14, 1, 1920, 1080, 0)),
                (B + (0xc if codec == 0 else 0xa), VS(0xb0, 2, 1 if codec == 0 else 6, 30, 0, 30, 1, 4000000))]
        pk = [[]]
        for f, lo, hi in (('width', 256, 8192), ('height', 128, 8192), ('refresh_type', 0, 2), ('const_intra', 0, 1), ('refresh_mode', 0, 4),
                          ('indep_slice_mode', 0, 1), ('lossless', 0, 1), ('intra_qp', 0, 63), ('rc_on', 0, 1),
                          ('profile', 1, 3), ('intra_nxn', 0, 1), ('skip_intra_trans', 0, 1), ('scaling_list_on', 0, 1),
                          ('tmvp', 0, 1), ('wpp', 0, 1), ('dblk_off', 0, 1), ('max_merge', 0, 3), ('lf_cross_slice', 0, 1),
                          ('dblk_beta', -6, 6), ('dblk_alpha', -6, 6), ('qp_min_i', 0, 63), ('qp_max_i', 0, 63),
                          ('qp_min_p', 0, 63), ('qp_max_p', 0, 63), ('qp_min_b', 0, 63), ('qp_max_b', 0, 63),
                          ('cu_rc', 0, 1), ('hvs_qp', 0, 1), ('vbv_size', 10, 25000), ('cb_qp_offset', -12, 12),
                          ('cr_qp_offset', -12, 12), ('nr_on[0]', 0, 1), ('nr_on[2]', 0, 1), ('nr_est', 0, 1),
                          ('nr_sigma[1]', 0, 255), ('nr_intra_w[0]', 0, 31), ('nr_inter_w[2]', 0, 31),
                          ('bitrate', 31, 700000000), ('gop_pics', 1, 8), ('dep_slice_mode', 0, 2),
                          ('bit_depth', 8, 8), ('cu_size_mode', 1, 7)):
            pk += edges(f, lo, hi)
        pk += [[('fps_info', 0)], [('bit_depth', 10)], [('bit_depth', 10), ('profile', 2)], [('lambda_on', 1)],
               [('recommend', 1), ('tmvp', 5)], [('recommend', 3), ('max_merge', 9)], [('recommend', 4), ('wpp', 3)],
               [('dblk_off', 1), ('dblk_beta', 9)], [('dblk_off', 1), ('sao', 0), ('lf_cross_slice', 3)],
               [('dblk_off', 1), ('sao', 1), ('lf_cross_slice', 3)], [('hvs_qp', 1), ('hvs_max_delta', 52)],
               [('hvs_qp', 0), ('hvs_max_delta', 52)], [('rc_on', 0), ('vbv_size', 3)],
               [('packed_fmt', 1), ('cbcr_interleave', 1)], [('packed_fmt', 1), ('cbcr_interleave', 0), ('nv21', 1)],
               [('packed_fmt', 1), ('cbcr_interleave', 0), ('nv21', 0)],
               [('qp_min_p', 40), ('qp_max_p', 30)], [('qp_min_b', 40), ('qp_max_b', 30)], [('bitrate', 30)],
               [('fps_info', 30 | 1 << 16), ('bitrate', 15)], [('fps_info', 30 | 1 << 16), ('bitrate', 16)],
               [('refresh_mode', 3), ('refresh_arg', 0)], [('lossless', 1), ('nr_on[1]', 1)],
               [('lossless', 1), ('rc_on', 0)], [('lossless', 1), ('rc_on', 0), ('skip_intra_trans', 1)],
               [('lossless', 1), ('rc_on', 0), ('skip_intra_trans', 1), ('roi_on', 1)],
               [('lossless', 1), ('rc_on', 0), ('skip_intra_trans', 1), ('bg_detect', 1)],
               [('conf_win[0]', 3)], [('conf_win[3]', 1)], [('conf_win[2]', 2)],
               [('width', 1928), ('cu_size_mode', 0)], [('width', 1928), ('cu_size_mode', 1)],
               [('width', 1928), ('cu_size_mode', 3)], [('width', 1928), ('cu_size_mode', 7)],
               [('width', 1928), ('cu_size_mode', 6)], [('width', 1928), ('recommend', 2), ('cu_size_mode', 1)],
               [('width', 1936), ('cu_size_mode', 5)], [('width', 1936), ('cu_size_mode', 1)],
               [('indep_slice_mode', 1), ('indep_slice_arg', 0x10000)], [('indep_slice_mode', 1), ('indep_slice_arg', 60)],
               [('indep_slice_mode', 0), ('dep_slice_mode', 1)], [('dep_slice_mode', 1), ('indep_slice_mode', 1),
                                                                  ('indep_slice_arg', 4), ('dep_slice_arg', 8)],
               [('dep_slice_mode', 1), ('indep_slice_mode', 1), ('indep_slice_arg', 8), ('dep_slice_arg', 4)],
               [('dep_slice_mode', 1), ('indep_slice_mode', 1), ('dep_slice_arg', 0x10000), ('indep_slice_arg', 0x20000)],
               [('wpp', 1), ('indep_slice_mode', 1), ('indep_slice_arg', 60)],
               [('wpp', 1), ('indep_slice_mode', 1), ('indep_slice_arg', 61)],
               [('wpp', 1), ('indep_slice_mode', 1), ('indep_slice_arg', 30), ('dep_slice_mode', 1)],
               [('intra_period', 31), ('refresh_type', 0)], [('intra_period', 30), ('refresh_type', 1)]]
        for mode, limit in ((1, 34 if codec == 0 else 17), (2, 120 if codec == 0 else 30),
                            (3, 120 * 68 if codec == 0 else 510), (4, 120 * 68 if codec == 0 else 510)):
            pk += [[('refresh_mode', mode), ('refresh_arg', v)] for v in (-1, 0, 1, limit, limit + 1)]
        pk += [[('refresh_mode', 4), ('refresh_arg', 5), ('roi_on', 1)],
               [('refresh_mode', 4), ('refresh_arg', 5), ('lossless', 1), ('rc_on', 0), ('skip_intra_trans', 1)]]
        rows = 68 if codec == 0 else 34
        for v in (1, 5, rows - 1, rows, rows + 1, 2 * rows):
            pk += [[('split_rows', v), ('avc_slice_mode', 1), ('indep_slice_mode', 1 if codec else 0)]]
        out += [(codec, f'{c} open', base, p) for p in pk]
        # custom GOPs: a valid IPPP and a valid hierarchy of 4, then each reference rule broken
        def gop(pics):
            p = [('gop_preset', 0), ('gop_pics', len(pics))]
            for i, (t, poc, l0, l1, tid) in enumerate(pics):
                p += [(f'gop[{i}].type', t), (f'gop[{i}].poc_offset', poc), (f'gop[{i}].ref_l0', l0),
                      (f'gop[{i}].ref_l1', l1), (f'gop[{i}].temporal_id', tid), (f'gop[{i}].qp', 30)]
            return p
        h4 = [(2, 4, 0, 0, 0), (2, 2, 0, 4, 1), (2, 1, 0, 2, 2), (2, 3, 2, 4, 2)]
        for pics in ([(1, 1, 0, 0, 0)], [(1, 1, 0, 0, 0), (1, 2, 1, 0, 0)], h4,
                     [(1, 2, 0, 0, 0), (1, 1, 0, 0, 0)], [(1, 1, 0, 0, 7)], [(1, 1, 0, 0, -1)], [(1, 0, 0, 0, 0)],
                     [(1, 3, 0, 0, 0), (1, 2, 1, 0, 0)], [(1, 1, 1, 0, 0)], [(1, 1, 2, 0, 0)],
                     [(1, 1, 0, 0, 0), (1, 2, 1, 0, 1), (1, 3, 2, 0, 0)], [(2, 1, 0, 1, 0)], [(2, 1, 0, 0, 0)],
                     [(0, 1, 0, 0, 0)], [(0, 1, 0, 1, 0)], [(3, 1, 0, 0, 0)],
                     [(2, 4, 0, 0, 0), (2, 2, 0, 4, 0), (2, 1, 0, 2, 2), (2, 3, 2, 4, 1)],
                     [(2, 4, 0, 0, 0), (2, 2, 0, 3, 1), (2, 1, 0, 2, 2), (2, 3, 2, 4, 2)],
                     [(1, 1, 0, 0, 0), (1, 3, 1, 0, 0), (1, 2, 1, 0, 0)]):
            for extra in ([], [('intra_period', 9)], [('intra_period', 9), ('refresh_type', 1)]):
                out.append((codec, f'{c} gop', base, gop(pics) + extra))
        for preset in (1, 4, 5, 8):
            for ip in (8, 9, 10):
                for rt in (0, 1):
                    out.append((codec, f'{c} preset', base, [('gop_preset', preset), ('intra_period', ip),
                                                             ('refresh_type', rt)]))
        # decided differences: a preset past the table, a first-round POC or reference outside the layer table
        for p in ([('gop_preset', 9), ('intra_period', 9)],
                  gop([(1, 20, 0, 0, 0), (1, 2, 1, 0, 0)]), gop([(1, 1, 0, 0, 0), (1, 2, 30, 0, 0)])):
            out.append((codec, f'{c} decided', base, p, True))
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--ours', default=OURS_KO, help='our full mhal.ko')
    ap.add_argument('-v', action='store_true')
    args = ap.parse_args()
    chk = Checks(args.v)
    ours = Ours(args.ours)
    for codec, title, calls, *pokes in cases():
        run_case(chk, ours, codec, calls, title, *pokes)
    for codec, title, calls, pokes, *decided in check_cases():
        check_case(chk, ours, codec, calls, pokes, title, *decided)
    # no parameter at all
    chk.eq('check NULL rc', ours.env.call('enc_cfg_check', [0, ours.limits]),
           cw.World().call('ProductCheckEncOpenParam', [0]))
    print(f'vencparam: {chk.passed} passed, {chk.failed} failed')
    return 1 if chk.failed else 0


if __name__ == '__main__':
    sys.exit(main())

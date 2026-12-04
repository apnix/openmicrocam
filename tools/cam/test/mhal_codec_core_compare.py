#!/usr/bin/env python3
"""The codec part "core" (blocks/codec/core/, in our full mhal.ko) against the vendor's mhal.ko under codec_world.py.

Each case runs the same consumer calls on both (drv_venc_init, probe, the device exports of both sides in mi_venc's /
mi_vdec's order, destroy in either order, the pre- / post-reset from either side with an instance on the other,
answered and not) and compares what crosses core's border: the consumer callbacks (MMA, flush, heap name, MIU
protect, reset records), the clock operations and the core voltage, the bridge 1629 writes, the firmware file calls,
the window writes of core's own (the command-window clear), the seams into w5 (VPU init with w5_mem against the
vendor's device info translated by codec_layout.py, VPU deinit, the firmware queries), the exports' returns and the
structures they fill, the class device's files, /proc/mhe's entries with their texts, and the buffer dumps' file calls.
Ours runs with its neighbours answered here: w5 by a table of instances and the calls recorded, venc / vdec by
recorded calls; the vendor's own venc / vdec buffers (ven_*, vde_*) are left out of the comparison.

usage: mhal_codec_core_compare.py [--ours KO] [-v]
  from openmicrocam/: uv run --with-requirements tools/cam/test/requirements.txt python3 tools/cam/test/mhal_codec_core_compare.py
  Exits 0 when every check passes."""
import argparse
import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import codec_layout  # noqa: E402
import codec_world as cw  # noqa: E402
import klayout  # noqa: E402
from koload import STACK, STACK_SZ  # noqa: E402
from mhal_emu import riu_va  # noqa: E402

OURS_KO = os.path.normpath(os.path.join(HERE, '../../../kmods/microcam-mhal/mhal.ko'))
CORE_BUFS = ('vcodec_dev',)
LONG = int(os.environ.get('LONG', 300))
FILE_CALLS = ('CamFsOpen', 'CamFsSeek', 'CamFsRead', 'CamFsClose')
# On 7.3 the pads are pinctrl's and the firmware UART's are not wired: the stock's write of them is not ours to make
PADS_BY_PINCTRL = False
FW_UART_PADS = (0x101E, 0x54)


class BW(cw.World):
    """A world that records core's border in one canonical list."""

    def __init__(self, ko, extra=None):
        self.trace = []
        self.stock = ko == cw.STOCK_KO
        self.insts = {}				# ours: the w5 instance table the test plays
        h = dict(extra or {})
        h['set_core_voltage'] = lambda m, a: self.trace.append(('voltage', m.cstr(a[0]).decode(), a[1], a[2])) or 0
        h['remove_proc_entry'] = lambda m, a: self.trace.append(
            ('proc_rm', m.cstr(a[0]).decode(), self.proc.get(a[1], {}).get('name'))) or 0
        super().__init__(ko, extra_handlers=h)
        env = self.env
        for name in FILE_CALLS:
            self._wrap(name)
        for lo, hi in ((riu_va(cw.BRIDGE, 0), riu_va(cw.BRIDGE, 0x80)), (riu_va(0x101E, 0), riu_va(0x101E, 0x80))):
            env.on_mmio_write_range(lo, hi, self._riu)
        env.clk_ops = self.clk = []

    def _wrap(self, name):
        fn = self.ko.h[name]

        def f(m, a):
            r = fn(m, a)
            arg = m.cstr(a[1]).decode() if name == 'CamFsOpen' else list(a[1:3]) if name != 'CamFsClose' else ()
            if name == 'CamFsRead' and STACK <= arg[0] < STACK + STACK_SZ:
                arg[0] = 'stack'		# a buffer on the stack: its address is the module's own
            elif name == 'CamFsRead':
                arg[0] = self.norm(arg[0])
            self.trace.append(('fs', name, arg, r if name != 'CamFsRead' else r))
            return r
        self.ko.h[name] = f

    def _riu(self, env, addr, size, val):
        bank, reg = (addr - 0xFD000000) >> 9, (addr >> 2) & 0x7f
        if self.stock and PADS_BY_PINCTRL and (bank, reg) == FW_UART_PADS:
            return
        self.trace.append(('riu', hex(bank), reg, val & 0xffff))

    def border(self):
        """The trace with the consumer records and the clock operations merged in log order."""
        out = []
        for e in self.log:
            if e[0] in ('proc_mkdir', 'proc_create'):
                out.append(e[:1] + e[2:])
                continue
            if e[0] in ('mma_alloc', 'mma_free', 'mma_map', 'flush', 'heap_name', 'miu_protect', 'reset_cb', 'event'):
                if e[0] in ('mma_alloc',) and e[4] not in CORE_BUFS:
                    continue
                if e[0] in ('mma_free', 'mma_map', 'flush') and not any(str(x).startswith(CORE_BUFS) for x in e[2:]):
                    continue
                if e[0] == 'reset_cb':	# words 0 and 1 are not written on any path [R run]: the stack's
                    e = e[:4] + (['-', '-'] + e[4][2:],)
                out.append(tuple(x for i, x in enumerate(e) if i != 1 and not (e[0] == 'mma_free' and i == 4)))
        return out


class Vendor:
    def __init__(self):
        self.w = w = BW(cw.STOCK_KO)
        orig = w._vpu_write

        def wr(env, addr, size, val):
            # core's window writes: fw_info's selects. Left out, decided: codec3_init's
            # clear of the command window, which w5's VPU init clears again after its reset before any command, and
            # the select of VCPU register 20, which fw_info reads and does not show
            if any(f[0] == 'VencProcShowFwInfo' for f in w._frames) and val != 0x214:
                w.trace.append(('win', addr - cw.VPU_VA, val))
            return orig(env, addr, size, val)
        w.env._write_range_cbs = [(a, b, wr if cb == orig else cb) for a, b, cb in w.env._write_range_cbs]

    def seams(self):
        out = []
        for e in self.w.log:
            if e[0] == 'call' and e[2] in ('Wave5VpuFlush', 'Wave5VpuQueryStatus'):
                out.append(('w5', 'query', 0x63 if e[2] == 'Wave5VpuFlush' else 0x60))
            if e[0] == 'call' and e[2] in ('VPU_InitWithBitcode', 'VPU_DeInit', 'VPU_SWReset'):
                out.append(('w5', {'VPU_InitWithBitcode': 'init', 'VPU_DeInit': 'deinit', 'VPU_SWReset': 'reset'}
                            [e[2]]))
        return out

    def mem(self):
        d = self.w.call('codec3_get_device_info', [0])
        return codec_layout.translate('w5_mem', lambda vs, vo: self.w.ko.u32(d + vo))

    def in_reset(self):
        return self.w.ko.read(self.w.call('codec3_get_device_info', [0]) + 0x11c, 1)[0]


class Ours:
    def __init__(self, ko):
        self.calls = []
        self.mems = []
        self.w = None
        h = {}
        for name in ('w5_vpu_deinit', 'w5_sw_reset', 'vdec_dev_open', 'vdec_dev_close', 'vdec_reset_done', 'jpe_probe',
                     'jpe_remove', 'w5_op_begin', 'w5_op_end'):
            h[name] = self._rec(name)
        h['w5_vpu_init'] = self._init
        self.vlc_ret = 0		# vdec_dev_open's return (case_create_fails)
        h['vdec_dev_open'] = lambda m, a: self.calls.append(('vdec_dev_open', list(a))) or self.vlc_ret
        self.reset_mark = 0
        h['w5_reset_begin'] = lambda m, a: setattr(self, 'reset_mark', 1) or 0
        h['w5_in_reset'] = lambda m, a: self.reset_mark
        h['w5_vpu_on'] = lambda m, a: int(self.w.vpu(cw.R_PC) != 0)
        h['w5_wr'] = lambda m, a: self.w.trace.append(('win', a[0], a[1])) or self.w.vpu_set(a[0], a[1]) or 0
        h['w5_inst_owner'] = self._owner
        h['venc_busy'] = h['vdec_busy'] = lambda m, a: 0
        h['w5_bridge_pulse'] = self._pulse
        h['w5_rd'] = lambda m, a: self.w.vpu(a[0])
        h['w5_fw_query'] = self._rec('w5_fw_query')
        for name in ('venc_proc_dev_show', 'vdec_proc_dev_show', 'venc_proc_ctx_show', 'vdec_proc_ctx_show',
                     'venc_fw_dump', 'vdec_fw_dump'):
            h[name] = self._rec(name)
        h['venc_dump_set'], h['vdec_dump_set'] = self._dump_set('enc'), self._dump_set('dec')
        self.chn = {}			# the channel each side has an instance on (case_dump)
        h['sysfs_remove_link'] = lambda m, a: 0
        h['__clk_get_hw'] = lambda m, a: self.w.ko.h['__CamClkGetHw'](m, a)
        h['clk_hw_get_parent_by_index'] = lambda m, a: self.w.ko.h['CamClkGetParentByIndex'](m, a)
        h['clk_hw_get_rate'] = lambda m, a: self.w.ko.h['CamClkGetRate'](m, [m.u32(a[0] + 4)])
        self.w = BW(ko, h)
        cw.stand_in(self.w.env, h)

    def _pulse(self, m, a):
        """w5's pulse on bridge 0x23 bit 0, as the device sees it"""
        self.calls.append(('w5_bridge_pulse', []))
        r = riu_va(cw.BRIDGE, 0x23)
        v = struct.unpack('<H', m.read(r, 2))[0]
        for x in (v | 1, v & ~1):
            self.w.trace.append(('riu', hex(cw.BRIDGE), 0x23, x))
            m.write(r, struct.pack('<H', x))
        return 0

    def _rec(self, name, ret=0):
        def f(m, a):
            self.calls.append((name, list(a)))
            return ret
        return f

    def _dump_set(self, side):
        """venc / vdec's half of dump_dbg: the request kept when the side has an instance on the channel"""
        def f(m, a):
            if self.chn.get(side) != a[0]:
                return 0
            self.calls.append(('dump_set', [side, a[0], a[1], m.read(a[2], 0x88)]))
            return 1
        return f

    def _init(self, m, a):
        our = codec_layout.ours()['w5_mem']
        vals = {}
        for f, off, vs, vf, vo in codec_layout.pairs('w5_mem'):
            if vs:
                vals[f] = m.u32(a[0] + off)
        self.mems.append(vals)
        self.uart_div = m.u32(a[0] + dict((f, off) for f, off, *_ in codec_layout.pairs('w5_mem'))['uart_div'])
        self.calls.append(('w5_vpu_init', []))
        self.reset_mark = 0
        self.w.vpu_set(cw.R_PC, 1)	# the VCPU runs after INIT_VPU, as the world's model of the vendor's init leaves it
        return 0

    def _owner(self, m, a):
        ent = self.insts.get(a[0])
        if ent is None:
            return 0
        if a[1]:
            m.write(a[1], struct.pack('<I', ent[0]))
        return ent[1]

    @property
    def insts(self):
        return self.w.insts if self.w else {}

    def in_reset(self):
        return self.reset_mark

    def seams(self):
        names = {'w5_vpu_init': 'init', 'w5_vpu_deinit': 'deinit', 'w5_sw_reset': 'reset'}
        return [('w5', names[n]) if n in names else ('w5', 'query', a[0]) for n, a in self.calls
                if n in names or n == 'w5_fw_query']


class Checks:
    def __init__(self, verbose):
        self.ok = self.bad = 0
        self.verbose = verbose

    def eq(self, name, vendor, ours):
        if vendor == ours:
            self.ok += 1
            if self.verbose:
                print(f'ok   {name}')
            return
        self.bad += 1
        print(f'FAIL {name}')
        if isinstance(vendor, list) and isinstance(ours, list):
            for i in range(max(len(vendor), len(ours))):
                a = vendor[i] if i < len(vendor) else None
                b = ours[i] if i < len(ours) else None
                if a != b:
                    print(f'     first difference at {i}:\n       vendor {str(a)[:240]}\n       ours   {str(b)[:240]}')
                    break
            print(f'     lengths vendor {len(vendor)} ours {len(ours)}')
        else:
            print(f'     vendor {str(vendor)[:LONG]}\n     ours   {str(ours)[:LONG]}')


def canonical(trace, vendor):
    """The trace as the device and the files see it. Decided: the
    vendor's second read of the version tag (0x1008, 0x18 bytes) goes, ours checks the image it loaded; the pad-table
    reads (no side effect) go; in a run of RIU writes the UART pads' bank (101E) follows the bridge's, which the
    firmware that prints on it needs only at its start; a dump's unmap and its file's close are independent."""
    out, skip = [], False
    for e in trace:
        if vendor and e[:3] == ('fs', 'CamFsSeek', [0x1008, 0]):
            skip = True
            continue
        if skip and e[:2] == ('fs', 'CamFsRead'):
            skip = False
            continue
        if e[0] != 'pad':
            out.append(e)
    run = lambda e: e[0] == 'riu'
    i = 0
    while i < len(out):
        j = i
        while j < len(out) and run(out[j]):
            j += 1
        out[i:j] = sorted(out[i:j], key=lambda e: e[1] == '0x101e')
        i = j + 1
    return [e for e in out if e[0] != 'unmap'] + [e for e in out if e[0] == 'unmap']


def run(s, fn):
    """fn(side, world) from a clean trace: its return, the border, the clock operations, the seams into w5."""
    w = s.w
    w.trace, w.log[:], w.clk[:] = [], [], []
    n_seam = len(s.seams())
    r = fn(s, w)
    return r, canonical(w.trace, isinstance(s, Vendor)), w.border(), list(w.clk), s.seams()[n_seam:]


def step(c, label, sides, fn):
    """Run fn(side, world) on both from a clean trace; compare the border, the clock operations, the returns."""
    compare_run(c, label, *(run(s, fn) for s in sides))


def compare_run(c, label, vendor, ours):
    (vr, vt, vb, vk, vs), (orr, ot, ob, ok, os_) = vendor, ours
    c.eq(f'{label}: returns', vr, orr)
    c.eq(f'{label}: bridge, window, files, voltage', vt, ot)
    c.eq(f'{label}: consumer callbacks', vb, ob)
    c.eq(f'{label}: clocks', vk, ok)
    c.eq(f'{label}: seams into w5', vs, os_)


def export(w, fn, *args):
    """An export call with its byte-string arguments placed in memory; returns (ret, the filled structures)."""
    conv, bufs = [], {}
    for i, a in enumerate(args):
        if isinstance(a, (bytes, bytearray)):
            p = w.ko.alloc(a)
            bufs[i] = (p, len(a))
            conv.append(p)
        else:
            conv.append(a)
    r = w.call(fn, conv, limit=200_000_000)
    if 'SetDevConfig' in fn:		# the structure is the consumer's input (callback addresses differ per world)
        return r
    return r, {i: w.ko.read(p, n).hex() for i, (p, n) in bufs.items()}


def destroy_both(c, label, v, o, first, second, between=None, common='enc'):
    """Both devices destroyed, first then second, each (export prefix, the world's device attribute). Decided, not
    stock: the vendor shuts the shared core down at the first destroy, under the other side's live device, whose next
    instance then meets a core that is off (2026-12-04: a bus hang on 7.3). Ours keeps the core while the other side's
    device is up: its first destroy crosses nothing, its second makes the vendor's shut-down there, the MIU protect
    released through the callbacks of the side that goes last, the common buffer freed through the encoder's while it
    has them, else through those it was allocated with (common: 'dec' when the decoder's device came up first).
    between() runs after the first destroy."""
    def destroy(pre, attr):
        return lambda s, w: export(w, f'MHAL_{pre}_DestroyDevice', getattr(w, attr))[0]
    v1, o1 = run(v, destroy(*first)), run(o, destroy(*first))
    if between:
        between()
    v2, o2 = run(v, destroy(*second)), run(o, destroy(*second))
    side = 'dec' if second[0] == 'VDEC' else 'enc'
    free = 'enc' if side == 'enc' else common
    down = [(e[0], side) + e[2:] if e[0] in ('miu_protect', 'heap_name') else
            (e[0], free) + e[2:] if e[0] == 'mma_free' else e for e in v1[2]]
    compare_run(c, f'{label}: destroy {first[0]}, the core kept', (v1[0], [], [], [], []), o1)
    compare_run(c, f'{label}: destroy {second[0]}, the core shut down',
                (v2[0], v1[1] + v2[1], down + v2[2], v1[3] + v2[3], v1[4] + v2[4]), o2)


V = cw.vstruct


def enc_cfg(w):
    """mi_venc's device bring-up (codec_world.enc_dev) with every return and filled structure kept."""
    c = w.consumer['enc']
    out = [export(w, 'MHAL_MFE_GetDevConfig', 0, 0x80030024, V(0xc, 1)),
           export(w, 'MHAL_MFE_GetDevConfig', 0, 0x80030003, V(100, 2)),
           export(w, 'MHAL_MFE_GetDevConfig', 0, 0x8003000e, V(0x18, 1)),
           export(w, 'MHAL_MFE_SetDevConfig', 0, 0x80030014, struct.pack('<7I', *c['mma'])),
           export(w, 'MHAL_MFE_SetDevConfig', 0, 0x80030016, V(0x14, 1, 3840, 2160, 0))]
    devp = w.ko.alloc(bytes(4))
    out.append(export(w, 'MHAL_MFE_CreateDevice', 0, devp)[0])
    w.edev = dev = w.ko.u32(devp)
    for key, size, ver in ((0x80030023, 0xc, 1), (0x8003001a, 0x18, 2), (0x8003001e, 0x18, 1),
                           (0x80030001, 0xc, 1)):
        out.append(export(w, 'MHAL_MFE_GetDevConfig', dev, key, V(size, ver)))
    out.append(export(w, 'MHAL_MFE_SetDevConfig', dev, 0x8003001c, V(0xc, 1, c['event'])))
    out.append(export(w, 'MHAL_MFE_SetDevConfig', dev, 0x80030021, V(0xc, 1, c['reset'])))
    return out


def dec_cfg(w):
    c = w.consumer['dec']
    out = [export(w, 'MHAL_VDEC_SetDevConfig', 0, 0x80020003, V(0x24, 2, *c['mma']))]
    devp = w.ko.alloc(bytes(4))
    out.append(export(w, 'MHAL_VDEC_CreateDevice', 0, devp)[0])
    w.ddev = dev = w.ko.u32(devp)
    out.append(export(w, 'MHAL_VDEC_GetDevConfig', dev, 0x8002000d, V(0xc, 1)))
    out.append(export(w, 'MHAL_VDEC_SetDevConfig', dev, 0x80020008, V(0xc, 1, c['event'])))
    out.append(export(w, 'MHAL_VDEC_SetDevConfig', dev, 0x8002000c, V(0xc, 1, c['reset'])))
    return out


def probe(w):
    """codec_world.probe, through the probe of the platform driver drv_venc_init registered."""
    pdev = w.env.make_dt_pdev('sstar,venc')
    w.ko.write(pdev, struct.pack('<I', w.ko.alloc(b'1f345200.venc\0')))
    w.pdev = pdev
    return w.call(w.ko.u32(w.env.platform_drivers[-1]), [pdev])


def bring_up(c, label, v, o):
    step(c, f'{label} drv_venc_init', (v, o), lambda s, w: w.call('drv_venc_init'))
    step(c, f'{label} probe', (v, o), lambda s, w: probe(w))


def case_devices(c, order):
    v, o = Vendor(), Ours(OURS_KO)
    bring_up(c, f'devices {order}', v, o)
    step(c, 'encoder device', (v, o), lambda s, w: enc_cfg(w))
    vm, om = v.mem(), o.mems[-1] if o.mems else None
    c.eq('encoder device: w5_mem at VPU init', vm, om)
    step(c, 'decoder device', (v, o), lambda s, w: dec_cfg(w))
    # the devices in the order they came up, the encoder first; mem_cnt as each side counts it
    step(c, f'dev_info, both devices ({order} destroyed first)', (v, o), lambda s, w: proc_show(w, 'dev_info'))
    first, second = (('VDEC', 'ddev'), ('MFE', 'edev')) if order == 'dec' else (('MFE', 'edev'), ('VDEC', 'ddev'))
    destroy_both(c, f'{order} first', v, o, first, second,
                 lambda: step(c, f'dev_info, {second[0]} left', (v, o), lambda s, w: proc_show(w, 'dev_info')))
    step(c, f'drv_venc_exit ({order})', (v, o), lambda s, w: w.call('drv_venc_exit'))


def case_odd(c):
    """Arguments the consumer does not send: wrong size or version, NULL, unknown ids, a late max resolution."""
    v, o = Vendor(), Ours(OURS_KO)
    bring_up(c, 'odd', v, o)
    calls = [('MHAL_MFE_GetDevConfig', 0, 0x80030024, V(0x10, 1)), ('MHAL_MHE_GetDevConfig', 0, 0x80030024, V(0xc, 2)),
             ('MHAL_MHE_GetDevConfig', 0, 0x80030024, None), ('MHAL_MFE_GetDevConfig', 0, 0x80030023, V(0xc, 1)),
             ('MHAL_MFE_GetDevConfig', 0, 0x80030099, V(0xc, 1)), ('MHAL_MFE_SetDevConfig', 0, 0x80030099, V(0xc, 1)),
             ('MHAL_MFE_SetDevConfig', 0, 0x80030016, V(0x14, 1, 9000, 100, 0)),
             ('MHAL_MFE_SetDevConfig', 0, 0x80030016, V(0x14, 1, 8192, 8192, 0)),
             ('MHAL_VDEC_SetDevConfig', 0, 0x80020005, V(0x14, 1, 4097, 16, 0)),
             ('MHAL_VDEC_SetDevConfig', 0, 0x80020005, V(0x14, 1, 4096, 2176, 0)),
             ('MHAL_VDEC_SetDevConfig', 0, 0x80020006, V(0xc, 1)), ('MHAL_VDEC_SetDevConfig', 0, 0x80020010, V(0xc, 1)),
             ('MHAL_VDEC_GetDevConfig', 0, 0x8002000e, V(0xc, 1)), ('MHAL_VDEC_GetDevConfig', 0, 0x80020010, V(0xc, 1)),
             ('MHAL_VDEC_SetDevConfig', 0, 0x80020003, V(0x24, 1)),
             ('MHAL_MFE_CreateDevice', 0, None), ('MHAL_VDEC_CreateDevice', 0, bytes(4))]
    for fn, *args in calls:
        args = [0 if a is None else a for a in args]
        step(c, f'odd {fn} {args[1] if len(args) > 1 else ""}', (v, o), lambda s, w, fn=fn, args=args: export(w, fn, *args))
    step(c, 'odd encoder device', (v, o), lambda s, w: enc_cfg(w))
    step(c, 'odd late max resolution', (v, o),
         lambda s, w: export(w, 'MHAL_MFE_SetDevConfig', w.edev, 0x80030016, V(0x14, 1, 1920, 1080, 0)))


def case_reset(c, side, answer):
    """codec_world.reset_flow's setting: both devices up, an instance on the other side (the vendor's own
    CreateInstance; ours an entry in the w5 table with the same handle), the side's pre- and post-reset."""
    v, o = Vendor(), Ours(OURS_KO)
    bring_up(c, f'reset {side} {answer}', v, o)
    for s in (v, o):
        enc_cfg(s.w)
        dec_cfg(s.w)
    other = 'enc' if side == 'dec' else 'dec'
    instp = v.w.ko.alloc(bytes(4))
    if side == 'dec':
        cw.Step(v.w)('MHAL_MFE_CreateInstance', v.w.edev, instp, 0)
    else:
        cw.Step(v.w)('MHAL_VDEC_CreateInstance', v.w.ddev, 0, instp)
    o.w.insts[0] = (0 if other == 'enc' else 1, v.w.ko.u32(instp))
    pre, keys = ('MHAL_VDEC_SetDevConfig', (0x8002000b, 0x80020009)) if side == 'dec' else \
        ('MHAL_MFE_SetDevConfig', (0x8003001f, 0x8003001d))
    for s in (v, o):
        s.w.consumer[other]['reset_answer'] = answer
    vlc = v.w.ko.syms['g_codec_fw_path'] + 0x128	# the vendor's three VLC entries (20 B: buffer, state, owner)
    held = [i for i in range(3) if v.w.ko.u32(vlc + 20 * i)]
    for key, name in zip(keys, ('pre', 'post')):
        if name == 'post':		# each buffer held by a picture of instance i
            for i in held:
                v.w.ko.write(vlc + 20 * i + 12, struct.pack('<IB', 1, i))
        step(c, f'reset {side} {name}, answer {answer}', (v, o),
             lambda s, w, key=key: export(w, pre, w.ddev if side == 'dec' else w.edev, key, V(0xc, 1)))
    c.eq(f'reset {side} post, answer {answer}: the VLC buffers given back (vendor: its entries; ours: vdec_reset_done)',
         bool(held) and all(v.w.ko.read(vlc + 20 * i + 12, 5) == struct.pack('<IB', 0, 0x40) for i in held),
         any(n == 'vdec_reset_done' for n, _ in o.calls))


def queue_done(c, owner):
    """Reason 0x1000 on an instance of the owner's side, both devices up (the vendor's own streaming instance; ours an
    entry in the w5 table, w5's interrupt pass and the owner part's kind-8 record played here); the worlds after it."""
    v, o = Vendor(), Ours(OURS_KO)
    bring_up(c, f'queue done {owner}', v, o)
    for s in (v, o):
        enc_cfg(s.w)
        dec_cfg(s.w)
    st = cw.Step(v.w)
    instp = v.w.ko.alloc(bytes(4))
    if owner == 'enc':
        st('MHAL_MFE_CreateInstance', v.w.edev, instp, 0)
        inst = v.w.ko.u32(instp)
        for key, p in ((0x80000000, V(0x14, 1, 1920, 1088, 0)), (0x8000000c, V(0xb0, 2, 1, 30, 0, 30, 1, 4000000)),
                       (0x80030004, V(0x100, 1))):
            st('MHAL_MFE_SetParam', inst, key, p)
    else:
        st('MHAL_VDEC_CreateInstance', v.w.ddev, 0, instp)
        inst = v.w.ko.u32(instp)
        es = v.w.mma_alloc('vdec_es', 0x200000)
        st('MHAL_VDEC_StreamOn', inst, V(0x40, 2, 0, 0, es, 0, 0x200000, 0, 0, 0, 0, 0, 0, 4, 3, 0))
    idx = v.w.inst_index()
    o.w.insts[idx] = (0 if owner == 'enc' else 1, inst)
    taken = []

    def take(m, a):
        if taken:
            return 0
        taken.append(1)
        m.write(a[0], struct.pack('<5I2i', 1, 0x1000, 0x1000, 0x1e8, 1 << 24 | idx, 0, idx))
        return 1

    def on_irq(m, a):			# the owner part's record: kind 8 and the instance (codec.h struct codec_event)
        m.write(a[2], struct.pack('<I', 8))
        m.write(a[2] + 0x28, struct.pack('<I', a[0]))
        return 0
    o.w.ko.h.update({'w5_irq_take': take, 'w5_irq_ack': lambda m, a: 0, 'w5_irq_done': lambda m, a: 0,
                     'venc_on_irq': on_irq, 'vdec_on_irq': on_irq})
    for s in (v, o):
        s.w.log[:] = []
        s.w.raise_irq(0x1000, (idx,))
    v.inst = inst
    return v, o


def case_probe_irq(c):
    """The interrupt refused at probe: both undo the probe; the vendor's returns 0 with the driver bound on nothing,
    ours fails it, decided."""
    v, o = Vendor(), Ours(OURS_KO)
    for s in (v, o):
        s.w.ko.h['request_threaded_irq'] = lambda m, a: (1 << 32) - 16
        s.w.call('drv_venc_init')
    vr, our_r = (s32(probe(s.w)) for s in (v, o))
    c.eq('probe, interrupt refused: returns (vendor 0, ours -EBUSY), decided', (0, -16), (vr, our_r))
    c.eq('probe, interrupt refused: no class device files', sorted(attrs(v.w)), sorted(attrs(o.w)))


def case_vlc_close(c):
    """follow stock: the decoder device destroyed while the encoder has an instance: the VPU stays up, the decoder's
    VLC buffers (vde_tmp_*) go with its device."""
    v, o = queue_done(c, 'enc')
    for s in (v, o):
        s.w.log[:] = []
    n0, seams = len(o.calls), [len(s.seams()) for s in (v, o)]
    for s in (v, o):
        export(s.w, 'MHAL_VDEC_DestroyDevice', s.w.ddev)
    vlc = any(e[0] == 'mma_free' and any(str(x).startswith('vde_tmp') for x in e[2:]) for e in v.w.log)
    c.eq('decoder destroyed, encoder instance left: VLC buffers freed', (True, True),
         (vlc, 'vdec_dev_close' in [n for n, _ in o.calls[n0:]]))
    c.eq('decoder destroyed, encoder instance left: no VPU deinit', ([], []),
         tuple(s.seams()[k:] for s, k in zip((v, o), seams)))


def case_create_fails(c, cause):
    """Ours: the decoder device refused (cause 'firmware': no firmware file; 'vlc': its VLC buffers), then the
    encoder device: the refusal leaves nothing up, so the encoder's bring-up crosses what the vendor's first device
    does in a fresh world."""
    v, o = Vendor(), Ours(OURS_KO)
    bring_up(c, f'create fails ({cause})', v, o)
    fw = o.w.fw
    if cause == 'firmware':
        o.w.fw = {}
    else:
        o.vlc_ret = -12
    r = dec_cfg(o.w)[1]
    o.w.fw, o.vlc_ret = fw, 0
    c.eq(f'create fails ({cause}): the decoder device refused', True, r != 0)
    # the common buffer the refused device got and gave back took the world's first name
    again = lambda x: x.replace('vcodec_dev#1', 'vcodec_dev#0') if isinstance(x, str) else \
        type(x)(again(y) for y in x) if isinstance(x, (list, tuple)) else x
    compare_run(c, f'create fails ({cause}): encoder device after it',
                run(v, lambda s, w: enc_cfg(w)), again(run(o, lambda s, w: enc_cfg(w))))


def case_queue_done(c, owner):
    """The reset records reason 0x1000 hands the consumers, in their order."""
    v, o = queue_done(c, owner)
    c.eq(f'queue done, {owner} owner: reset records', v.w.border(), o.w.border())


def reset_step(w, side, phase):
    """The pre- or post-reset of a side; its return and the out word."""
    fn, keys = ('MHAL_VDEC_SetDevConfig', (0x8002000b, 0x80020009)) if side == 'dec' else \
        ('MHAL_MFE_SetDevConfig', (0x8003001f, 0x8003001d))
    p = w.ko.alloc(V(0xc, 1))
    r = w.call(fn, [w.ddev if side == 'dec' else w.edev, keys[phase == 'post'], p], limit=200_000_000)
    return r, w.ko.u32(p + 8)


def case_queue_done_reset(c, owner, pre):
    """Reason 0x1000, then the owner side's post-reset, a pre-reset between them or not: the firmware's request is
    answered by resuming the VPU unless a pre-reset took it down; the reset mark, the out words, dev_info's counts."""
    v, o = queue_done(c, owner)
    label = f'queue done {owner}, {"pre- and " if pre else ""}post-reset'
    for phase in ('pre', 'post') if pre else ('post',):
        step(c, f'{label}: {phase}', (v, o), lambda s, w, phase=phase: reset_step(w, owner, phase))
        c.eq(f'{label}: {phase}: reset mark', v.in_reset(), o.in_reset())
        if phase == 'pre':	# the consumer stops its instances between the two (mi_venc.md §10.2); ours has none
            if owner == 'enc':
                cw.Step(v.w)('MHAL_MFE_SetParam', v.inst, 0x80030005, V(0xc, 1))
            else:
                cw.Step(v.w)('MHAL_VDEC_StreamOff', v.inst)
    counts = [re.findall(r'(VENC|VDEC) DevNum:\d+ mem_cnt:\d+ \w+:(\d+)  fw_reset:(\d+)', proc_show(s.w, 'dev_info')[1])
              for s in (v, o)]
    c.eq(f'{label}: dev_info counts', *[sorted(x) for x in counts])


def s32(x):
    return x - (1 << 32) if x >> 31 else x


def attrs(w):
    """The files of the class device "venc": name -> (device, attribute, show, store)."""
    out = {}
    for dev, a in w.env.dev_files:
        out[w.ko.cstr(w.ko.u32(a)).decode()] = (dev, a, w.ko.u32(a + 8), w.ko.u32(a + 12))
    return out


def sys_show(w, name):
    dev, a, show, _ = attrs(w)[name]
    buf = w.ko.alloc(bytes(4096))
    r = s32(w.call(show, [dev, a, buf], limit=50_000_000))
    return r, w.ko.read(buf, max(r, 0)).decode('latin1')


def sys_store(w, name, text):
    dev, a, _, store = attrs(w)[name]
    b = w.ko.alloc(text.encode() + b'\0')
    return s32(w.call(store, [dev, a, b, len(text)], limit=50_000_000))


SHOWN = ('log_ctrl', 'fw_log_ctrl', 'ven_clock', 'ven_clock_2nd', 'ven_clock_axi')
STORES = [('log_ctrl', 'dbg:3'), ('log_ctrl', 'all:2'), ('log_ctrl', 'xx:1'), ('log_ctrl', 'mhe:9'), ('log_ctrl', 'junk'),
          ('log_ctrl', 'vdec:-2'), ('log_ctrl', 'mf:3'), ('log_ctrl', 'mfex:3'), ('log_ctrl', 'vcodec:4x'),
          ('ven_clock', '300'), ('ven_clock', '480000000'), ('ven_clock', '999999999'), ('ven_clock', 'abc'),
          ('ven_clock', '0'), ('ven_clock_axi', '420000000'), ('ven_clock_2nd', '12'), ('ven_clock_2nd', '216000000'),
          ('fw_log_ctrl', 'abc'), ('fw_log_ctrl', '0'), ('fw_log_ctrl', '5'), ('fw_log_ctrl', '1')]


def case_sysfs(c):
    """The class device's files: their names and modes, each show, each store with the show after it, the UART
    divisor the next VPU init gets, a clock store refused while the encoder device is up, the files after remove."""
    v, o = Vendor(), Ours(OURS_KO)
    for s in (v, o):
        s.w.pads = {}
        for name in ('mdrv_padmux_getpad', 'mdrv_padmux_getmode'):
            s.w.ko.h[name] = (lambda w, name: lambda m, a: w.trace.append(('pad', name, a[0])) or
                              (w.pads.get(a[0], 0) if name.endswith('pad') else 0x73 * bool(w.pads)))(s.w, name)
    bring_up(c, 'sysfs', v, o)
    # decided: the files in an order of ours; a reader opens each by its name
    c.eq('sysfs files', sorted((n, oct(v.w.ko.u32(x[1] + 4) & 0xffff)) for n, x in attrs(v.w).items()),
         sorted((n, oct(o.w.ko.u32(x[1] + 4) & 0xffff)) for n, x in attrs(o.w).items()))
    for n in SHOWN:
        step(c, f'sysfs show {n}', (v, o), lambda s, w, n=n: sys_show(w, n))
    for n, text in STORES:
        step(c, f'sysfs store {n} {text!r}', (v, o), lambda s, w, n=n, text=text: (sys_store(w, n, text), sys_show(w, n)))
    for s in (v, o):
        s.w.pads = {0x70020: 4, 0x70021: 5}
    step(c, 'sysfs store fw_log_ctrl 1, pads routed', (v, o), lambda s, w: sys_store(w, 'fw_log_ctrl', '1'))
    step(c, 'sysfs encoder device after the stores', (v, o), lambda s, w: enc_cfg(w))
    c.eq('sysfs: the UART divisor at VPU init', v.w.vpu(0x12c) >> 16, o.uart_div)
    step(c, 'sysfs store ven_clock with the device up', (v, o),
         lambda s, w: (sys_store(w, 'ven_clock', '320000000'), sys_show(w, 'ven_clock')))
    step(c, 'sysfs encoder device destroyed', (v, o), lambda s, w: export(w, 'MHAL_MFE_DestroyDevice', w.edev)[0])
    step(c, 'sysfs remove', (v, o), lambda s, w: w.call(w.ko.u32(w.env.platform_drivers[-1] + 4), [w.pdev]))
    c.eq('sysfs files after remove', sorted(attrs(v.w)), sorted(attrs(o.w)))


class PollComplete(Exception):
    """Pause the emulated worker at its sleep after one pass."""


def case_ramlog(c):
    v, o = Vendor(), Ours(OURS_KO)
    for side in (v, o):
        w = side.w
        w.ramlog_events = []
        w.ramlog_thread = None
        orig = w.ko.h['CamOsThreadCreate']

        def create(m, a, w=w, orig=orig):
            # the thread's attributes are the module's own (ours names its thread): its argument is compared
            w.ramlog_events.append(('create', a[3]))
            w.ramlog_thread = a[2]
            r = orig(m, a)
            w.ramlog_handle = m.u32(a[0])
            return r

        def wake(m, a, w=w):
            # CamOs's create runs the thread: a wake right after it is no event (ours, kthread_run, makes none)
            if not (w.ramlog_events and w.ramlog_events[-1][0] == 'create'):
                w.ramlog_events.append(('wake', bool(a[0])))
            return 0

        def message(m, a, w=w):
            fmt = m.cstr(a[0])
            if fmt in (b'%d:%s\n', b'%u:%s\n'):
                w.ramlog_events.append(('record', a[1], m.cstr(a[2], 32)))
            elif fmt.startswith((b'print retry ', b'codec: firmware log header ')):
                w.ramlog_events.append(('header', *a[1:4], m.stack_arg(0), m.stack_arg(1)))
            elif fmt in (b'buf data err\n', b'err buf data0\n', b'err buf data\n',
                         b'codec: invalid firmware log record\n'):
                w.ramlog_events.append(('invalid',))
            return 0

        w.ko.h.update(
            CamOsThreadCreate=create,
            CamOsThreadWakeUp=wake,
            CamOsPrintf=message,
            CamOsHexdump=lambda m, a, w=w: w.ramlog_events.append(('dump', m.read(a[0], a[1]))) or 0,
            CamOsMsSleep=lambda m, a, w=w: w.ramlog_events.append(('sleep', a[0])) or 0,
            msleep=lambda m, a, w=w: w.ramlog_events.append(('sleep', a[0])) or 0,
        )
    bring_up(c, 'ramlog', v, o)

    def compare(label, op):
        results = []
        for side in (v, o):
            side.w.ramlog_events.clear()
            result = op(side, side.w)
            results.append((result, list(side.w.ramlog_events)))
        c.eq(label, *results)

    def show(side, w):
        return sys_show(w, 'ramlog')

    compare('ramlog: read before device', show)
    compare('ramlog: start worker before device', lambda s, w: sys_store(w, 'ramlog', '1'))
    stops = []
    o.w.ko.h['CamOsThreadStop'] = lambda m, a: stops.append(a[0]) or 0

    def second_store(side, w):
        # follow stock: a second write stops the worker. The vendor's sees its flag cleared at its next pass and
        # returns; ours is stopped (joined) by the write.
        r = sys_store(w, 'ramlog', '0')
        if side is v:
            return r, w.call(w.ramlog_thread, [0], limit=50_000) == 1
        return r, stops == [w.ramlog_handle]
    compare('ramlog: a second store stops the worker', second_store)

    def ring_address(side):
        if side is v:
            info = v.w.call('codec3_get_device_info', [0])
            return v.w.ko.u32(info + 0xfc)
        return o.mems[-1]['ramlog.va']

    for side in (v, o):
        enc_cfg(side.w)
        side.w.ramlog_va = ring_address(side)
    compare('ramlog: store with the device up', lambda s, w: sys_store(w, 'ramlog', '0'))

    def invalid_image(marker):
        return marker.ljust(0x2000, b'\0')

    def write_image(image):
        for side in (v, o):
            side.w.ko.write(side.w.ramlog_va, image)

    write_image(invalid_image(b'first snapshot'))
    compare('ramlog: raw snapshot when the header is invalid', show)

    image = bytearray(0x2000)
    for offset, value in {0x08: 0x34, 0x14: len(image), 0x20: 0x20, 0x24: 0xaa55, 0x30: 2,
                          0x54: 1, 0x58: 0x20, 0x5c: 0x40, 0x74: 2, 0x78: 0x20, 0x7c: 0x60, 0x94: 3, 0x98: 0x20}.items():
        struct.pack_into('<I', image, offset, value)
    image[0x64:0x6b] = b'first!\0'
    image[0x84:0x8c] = b'second!\0'
    write_image(bytes(image))
    compare('ramlog: decode linked records up to an invalid sequence', show)
    # follow stock (the print_records defect): the VCPU writes its own address of the log at 0x00 and the record
    # area's at 0x08 (mhal-vcodec.md §2.8); the links are offsets into the area, 0xffffffff after the newest,
    # and a ring that wrapped links back to offset 0
    vcpu = bytearray(0x2000)
    self_at = 0x8a0e8000
    for offset, value in {0x00: self_at, 0x08: self_at + 0x40, 0x14: len(vcpu), 0x20: 0x100, 0x24: 0xaa55,
                          0x30: 7}.items():
        struct.pack_into('<I', vcpu, offset, value)
    for link, number, nxt, text in ((0x100, 5, 0, b'oldest'), (0, 6, 0x40, b'wrapped'), (0x40, 7, 0xffffffff, b'newest')):
        struct.pack_into('<III', vcpu, 0x40 + link, number, 0x30, nxt)
        vcpu[0x40 + link + 0x10:0x40 + link + 0x10 + len(text) + 1] = text + b'\0'
    write_image(bytes(vcpu))
    compare('ramlog: a log as the VCPU lays it out, its ring wrapped', show)
    write_image(bytes(image))
    struct.pack_into('<I', image, 0x10, 1)
    write_image(bytes(image))
    compare('ramlog: retry a write in progress before dumping', show)
    struct.pack_into('<I', image, 0x10, 0)
    write_image(bytes(image))

    def poll(side, w):
        def sleep(m, a):
            w.ramlog_events.append(('sleep', a[0]))
            raise PollComplete

        old = {n: w.ko.h.get(n) for n in ('CamOsMsSleep', 'msleep', 'kthread_should_stop')}
        try:
            w.ko.h.update(CamOsMsSleep=sleep, msleep=sleep,
                          kthread_should_stop=lambda m, a: 0)   # ours, a kernel thread, asks before each pass
            w.call(w.ramlog_thread, [0], limit=50_000)
        except PollComplete:
            return
        finally:
            w.ko.h.update(old)
        raise AssertionError('ramlog worker did not reach its sleep')

    compare('ramlog: the worker reads and prints a snapshot', poll)
    write_image(invalid_image(b'last snapshot before close'))
    compare('ramlog: destroy device', lambda s, w: export(w, 'MHAL_MFE_DestroyDevice', w.edev)[0])
    write_image(invalid_image(b'old firmware region reused'))
    compare('ramlog: read the saved snapshot after destroy', show)

    stopped = []
    o.w.ko.h['CamOsThreadStop'] = lambda m, a: stopped.append(a[0]) or 0
    o.w.call(o.w.ko.u32(o.w.env.platform_drivers[-1] + 4), [o.w.pdev])
    # The replacement joins its worker on removal. The reference leaves it running.
    if stopped != [o.w.ramlog_handle]:
        raise AssertionError('ramlog worker was not stopped on remove')


def proc_entries(w):
    return {v['name']: v['fops'] for v in w.proc.values() if 'fops' in v}


def proc_show(w, name):
    """open (single_open) and the show it registered; the text seq_printf made."""
    fops = proc_entries(w)[name]
    w.call(w.ko.u32(fops + w.layout['PROC_OPEN']), [w.ko.alloc(bytes(512)), w.ko.alloc(bytes(256))])
    show = [e for e in w.log if e[0] == 'k' and e[2] == 'single_open'][-1][3][1]
    seq = w.ko.alloc(bytes(256))
    r = s32(w.call(show, [seq, 0], limit=200_000_000))
    return r, ''.join(w.seq_text.get(seq, []))


def proc_write(w, name, text):
    fops = proc_entries(w)[name]
    b = w.ko.alloc(text.encode() + b'\0')
    return s32(w.call(w.ko.u32(fops + w.layout['PROC_WRITE']), [w.ko.alloc(bytes(256)), b, len(text), w.ko.alloc(bytes(8))],
                      limit=200_000_000))


PROC_WRITES = [('fw_info', '1'), ('fw_info', '12'), ('fw_info', 'abc'), ('fw_dbg', '1'), ('fw_dbg', '2 /tmp/x'),
               ('fw_dbg', '3'), ('fw_dbg', '0'), ('fw_dbg', 'x'), ('fw_dbg', '3 /mnt'), ('fw_dbg', '3  /mnt/a/b'),
               ('dump_dbg', 'vencin 0 1 5 /mnt'), ('dump_dbg', 'vdecout 0 0 1 /b'), ('dump_dbg', 'jpein 0 3 4 /c'),
               ('dump_dbg', 'bogus 0 0 1 /e'), ('dump_dbg', 'vencin 0 0')]
# (size, the physical offset in the test buffer or None for no path, the kernel address's offset or 0, span); a span of 0
# maps no bytes, so its map fails: the case of a failed map in case_proc
DUMPS = [(0x100, 0xff0, 0, 0x1000), (0x100, 0, 0x40, 0x1000), (0, 0xff0, 0, 0x1000), (0x20, 0x1000, 0, 0x10),
         (0x20, 0x1000, 0, 0x1ff0), (0x20, 0x1123, 0, 0x2000), (0x10, None, 0, 0x10)]


def case_proc(c):
    """/proc/mhe: made at the first device of either side, each entry's show, the writes with the show after them,
    the files fw_dbg 3 writes; VcodecDumpBuffer from a kernel address and from a mapped one, its failures; the entries
    gone with the last device."""
    v, o = Vendor(), Ours(OURS_KO)
    bring_up(c, 'proc', v, o)
    for s in (v, o):
        w = s.w
        w.files = []
        w.buf = (w.ko.alloc(bytes(range(256)) * 64) + 0xfff) & ~0xfff	# page-aligned in both worlds
        w.fw['/mnt/dump.bin'] = w.fw['/mnt/fw_code_buffer.data'] = w.fw['/mnt/fw_ramlog_buffer.data'] = b''
        w.fw['/mnt/a/b/fw_code_buffer.data'] = w.fw['/mnt/a/b/fw_ramlog_buffer.data'] = b''
        rel = (lambda w: lambda a: f'buf+{a - w.buf:#x}' if w.buf <= a < w.buf + 0x3000 else w.norm(a))(w)
        w.ko.h['CamFsWrite'] = (lambda w, rel: lambda m, a: w.trace.append(('fs', 'CamFsWrite', rel(a[1]), a[2])) or a[2])(w, rel)
        # a map of no bytes maps nothing and answers NULL, as the vendor's CamOsMemMap does
        w.ko.h['CamOsMemMap'] = (lambda w, rel: lambda m, a: a[2] and (w.trace.append(('map', rel(a[0]), a[1], a[2], a[3])) or a[0]))(w, rel)
        # CamOsMemUnmap's size is unused (vunmap of the page): ours gives none
        w.ko.h['CamOsMemUnmap'] = (lambda w, rel: lambda m, a: w.trace.append(('unmap', rel(a[0]))) or 0)(w, rel)
    step(c, 'proc decoder device first', (v, o), lambda s, w: dec_cfg(w))
    step(c, 'proc encoder device', (v, o), lambda s, w: enc_cfg(w))
    for s in (v, o):
        for off in range(0, 0x200, 4):
            if off != cw.R_BUSY:
                s.w.vpu_set(off, 0x1000000 + off)	# a distinct value in every window register fw_info reads
    blk = v.mem()['blk.va']
    oblk = o.mems[-1].get('blk.va') if o.mems else None
    for w, b in ((v.w, blk), (o.w, oblk)):
        w.ko.write(b, struct.pack('<I', 384000000) + b'fw said this\n\0'.ljust(0x80, b'\0') + struct.pack('<I', 7))
    v.w.log[:] = []
    proc_show(v.w, 'ctx_info')
    n0 = len(o.calls)
    proc_show(o.w, 'ctx_info')
    c.eq("proc show ctx_info: the encoder's instances shown once", sum(e[0] == 'call' and e[2] == 'VencProcShowCtxInfo' for e in v.w.log),
         [n for n, _ in o.calls[n0:]].count('venc_proc_ctx_show'))
    # decided: dump_dbg's usage lists only the kinds it takes. The kinds the vendor's usage
    # lists and its write refuses («Wrong tag»; device 0, a channel it has not, so nothing is set) come from its run.
    tags = lambda text: re.findall(r'^echo (\w+)', text, re.M)
    vtags = tags(proc_show(v.w, 'dump_dbg')[1])
    refused = []
    for t in vtags:
        n0 = len(v.w.env.logs)
        proc_write(v.w, 'dump_dbg', f'{t} 0 7 0 /x')
        if any('Wrong tag' in ln for ln in v.w.env.logs[n0:]):
            refused.append(t)
    c.eq("dump_dbg: the vendor's usage lists kinds its write refuses", True, bool(refused))
    c.eq('dump_dbg: ours lists the kinds the vendor takes, decided', [t for t in vtags if t not in refused],
         tags(proc_show(o.w, 'dump_dbg')[1]))

    def show(s, w, n):
        r, text = proc_show(w, n)
        if s is v and n == 'dump_dbg':
            text = ''.join(ln for ln in text.splitlines(True) if not any(ln.startswith(f'echo {t} ') for t in refused))
        return r, text
    for n in ('dev_info', 'fw_info', 'fw_dbg', 'dump_dbg'):
        step(c, f'proc show {n}', (v, o), lambda s, w, n=n: show(s, w, n))
    for n, text in PROC_WRITES:
        step(c, f'proc write {n} {text!r}', (v, o), lambda s, w, n=n, text=text: (proc_write(w, n, text), show(s, w, n)))
    step(c, 'proc write ctx_info', (v, o), lambda s, w: proc_write(w, 'ctx_info', '0 0'))
    # decided: a text longer than the 127 bytes ours holds is refused whole, nothing copied.
    # The vendor's dump_dbg copies the whole text into its stack buffer; its other writes copy a part (the run gives
    # how much). ctx_info is left out: the vendor's parser of the copied part is the test's stand-in.
    for s in (v, o):
        s.copies = []
        s.w.ko.h['CamOsCopyFromUpperLayer'] = (lambda old, cp: lambda m, a: cp.append(a[2]) or old(m, a))(
            s.w.ko.h['CamOsCopyFromUpperLayer'], s.copies)
    text = '1 ' + 'a' * 198
    for n in ('fw_info', 'fw_dbg', 'dump_dbg'):
        got = []
        for s in (v, o):
            s.copies[:] = []
            got.append((proc_write(s.w, n, text), list(s.copies)))
        (vr, vc), (our_r, oc) = got
        if n == 'dump_dbg':
            c.eq(f'proc write {n} 200 bytes: the vendor copies the whole text', [len(text)], vc)
        else:
            c.eq(f'proc write {n} 200 bytes: the vendor copies a part and says so', (True, vc[:1]),
                 (len(vc) == 1 and vc[0] < len(text), [vr]))
        c.eq(f'proc write {n} 200 bytes: ours refuses it whole, decided', (-22, []), (our_r, oc))
    for size, lead, va, span in DUMPS:
        def dump(s, w, size=size, lead=lead, va=va, span=span):
            path = w.ko.alloc(b'/mnt/dump.bin\0') if lead is not None else 0
            phys = w.buf + (lead or 0)
            # decided: ours returns 0 or a negative errno; the vendor's leaves the last call's r0 on
            # a failure, and no caller reads it
            return s32(w.call('VcodecDumpBuffer', [path, size, phys, 0, w.buf + va if va else 0, span],
                              limit=50_000_000)) == 0
        step(c, f'VcodecDumpBuffer {size:#x} {lead} {va:#x} {span:#x}', (v, o), dump)
    # decided: a map that fails closes the file; the vendor's returns with it open
    got = []
    for s in (v, o):
        w = s.w
        w.trace = []
        old = w.ko.h['CamOsMemMap']
        w.ko.h['CamOsMemMap'] = lambda m, a, w=w: w.trace.append(('map', a[1])) or 0
        r = s32(w.call('VcodecDumpBuffer', [w.ko.alloc(b'/mnt/dump.bin\0'), 0x20, w.buf, 0, 0, 0x20],
                       limit=50_000_000))
        w.ko.h['CamOsMemMap'] = old
        got.append((r, [e[1] for e in w.trace if e[0] in ('fs', 'map')]))
    (vr, vt), (our_r, ot) = got
    c.eq('VcodecDumpBuffer, the map fails: returns a failure', (True, True), (vr != 0, our_r < 0))
    c.eq('VcodecDumpBuffer, the map fails: the vendor leaves the file open',
         (True, False), ('CamFsOpen' in vt, 'CamFsClose' in vt))
    c.eq('VcodecDumpBuffer, the map fails: ours closes it, decided', vt + ['CamFsClose'], ot)
    for s in (v, o):
        s.w.fw.pop('/mnt/dump.bin')
    step(c, 'VcodecDumpBuffer, the file not opened', (v, o),
         lambda s, w: s32(w.call('VcodecDumpBuffer', [w.ko.alloc(b'/mnt/dump.bin\0'), 0x10, w.buf, 0, 0, 0x10])) == 0)
    destroy_both(c, 'proc', v, o, ('MFE', 'edev'), ('VDEC', 'ddev'), common='dec')
    step(c, 'proc entries left, no device', (v, o), lambda s, w: sorted(n for n in (v['name'] for v in w.proc.values())))


def limits(s, w):
    """the largest picture each side takes: encoder W, H, decoder W, H (vendor: dev_info +0xb8 / +0xbc, +0xc0 / +0xc4;
    ours: struct codec_limits' max_w[2], max_h[2])"""
    if isinstance(s, Vendor):
        info = w.call('codec3_get_device_info', [0])
        return [w.ko.u32(info + off) for off in (0xb8, 0xbc, 0xc0, 0xc4)]
    lim = w.call('codec_limits', [])
    return [w.ko.u32(lim + off) for off in (0, 8, 4, 12)]


FN_ZERO = struct.pack('<7I', 0x100, 0x104, 0, 0x10c, 0x110, 0, 0)	# an MMA set without its map callback
EXPORT_CALLS = [		# (export, dev 0 or the device, id, parameter); None: NULL
    ('MHAL_MFE_SetDevConfig', 0, 0x80030013, None), ('MHAL_MFE_SetDevConfig', 0, 0x80030017, None),
    ('MHAL_MFE_SetDevConfig', 0, 0x80030020, None), ('MHAL_MFE_SetDevConfig', 0, 0x80030099, None),
    ('MHAL_MFE_SetDevConfig', 0, 0x80030014, None), ('MHAL_MFE_SetDevConfig', 0, 0x80030014, FN_ZERO),
    ('MHAL_MFE_SetDevConfig', 0, 0x80030016, None), ('MHAL_MFE_SetDevConfig', 0, 0x80030016, V(0x10, 2, 1920, 1080)),
    ('MHAL_MFE_SetDevConfig', 0, 0x80030016, V(0x14, 1, 8200, 16)),
    ('MHAL_MFE_SetDevConfig', 0, 0x80030016, V(0x14, 1, 0, 1080)), ('MHAL_MFE_SetDevConfig', 0, 0x80030019, None),
    ('MHAL_MFE_SetDevConfig', 0, 0x80030019, b'/x/' + b'a' * 0x90 + b'\0'),
    ('MHAL_MFE_SetDevConfig', 0, 0x8003001c, None), ('MHAL_MFE_SetDevConfig', 0, 0x8003001c, V(0xc, 2, 0x1234)),
    ('MHAL_MFE_SetDevConfig', 0, 0x8003001c, V(0xc, 1, 0x1234)), ('MHAL_MFE_SetDevConfig', 0, 0x80030021, None),
    ('MHAL_MFE_SetDevConfig', 0, 0x80030021, V(0xc, 1, 0x1234)), ('MHAL_MFE_SetDevConfig', 0, 0x8003001d, V(0x10, 1)),
    ('MHAL_MFE_SetDevConfig', 0, 0x8003001f, V(0xc, 1)[:6] + b'\1\0' + bytes(4)),	# version 0x10001
    ('MHAL_MFE_GetDevConfig', 0, 0x80030013, None), ('MHAL_MFE_GetDevConfig', 0, 0x80030020, None),
    ('MHAL_MFE_GetDevConfig', 0, 0x80030001, V(0xc, 1)), ('MHAL_MFE_GetDevConfig', 0, 0x80030001, None),
    ('MHAL_MFE_GetDevConfig', 0, 0x80030003, V(100, 1)), ('MHAL_MFE_GetDevConfig', 0, 0x80030003, None),
    ('MHAL_MFE_GetDevConfig', 0, 0x8003000e, V(0x18, 2)), ('MHAL_MFE_GetDevConfig', 0, 0x8003001a, V(0x18, 1)),
    ('MHAL_MFE_GetDevConfig', 0, 0x8003001e, V(0x18, 2)), ('MHAL_MFE_GetDevConfig', 0, 0x8003001e, None),
    ('MHAL_MFE_GetDevConfig', 0, 0x80030023, None), ('MHAL_MFE_GetDevConfig', 0, 0x80030023, V(0xc, 2)),
    ('MHAL_MFE_GetDevConfig', 0, 0x80030099, None),
    ('MHAL_VDEC_SetDevConfig', 0, 0x80020003, None), ('MHAL_VDEC_SetDevConfig', 0, 0x80020003, V(0x24, 1)),
    ('MHAL_VDEC_SetDevConfig', 0, 0x80020003, V(0x24, 2, *struct.unpack('<7I', FN_ZERO))), ('MHAL_VDEC_SetDevConfig', 0, 0x80020005, None),
    ('MHAL_VDEC_SetDevConfig', 0, 0x80020005, V(0x14, 2, 1920, 1080)),
    ('MHAL_VDEC_SetDevConfig', 0, 0x80020005, V(0x14, 1, 4000, 4000)),
    ('MHAL_VDEC_SetDevConfig', 0, 0x80020005, V(0x14, 1, 1920, 1088)),
    ('MHAL_VDEC_SetDevConfig', 0, 0x80020008, V(0xc, 1, 0x1234)), ('MHAL_VDEC_SetDevConfig', 0, 0x80020008, None),
    ('MHAL_VDEC_SetDevConfig', 0, 0x80020009, V(0xc, 1)), ('MHAL_VDEC_SetDevConfig', 0, 0x8002000b, None),
    ('MHAL_VDEC_SetDevConfig', 0, 0x8002000b, V(0xc, 2)), ('MHAL_VDEC_SetDevConfig', 0, 0x8002000c, None),
    ('MHAL_VDEC_SetDevConfig', 0, 0x8002000c, V(0x10, 1, 0x1234)),
    ('MHAL_VDEC_SetDevConfig', 0, 0x8002000c, V(0xc, 1, 0x1234)), ('MHAL_VDEC_SetDevConfig', 0, 0x80020099, None),
    ('MHAL_VDEC_GetDevConfig', 0, 0x8002000d, None), ('MHAL_VDEC_GetDevConfig', 0, 0x8002000d, V(0xc, 1)),
    ('MHAL_VDEC_GetDevConfig', 0, 0x8002000e, V(0xc, 2)), ('MHAL_VDEC_GetDevConfig', 0, 0x8002000f, None),
    ('MHAL_VDEC_GetDevConfig', 0, 0x80020099, None)]
EXPORT_CALLS_UP = [
    ('MHAL_MFE_SetDevConfig', 'e', 0x80030016, V(0x14, 1, 1280, 720)),
    ('MHAL_MFE_SetDevConfig', 'e', 0x8003001c, V(0x10, 1, 0x1234)),
    ('MHAL_MFE_GetDevConfig', 'e', 0x80030023, V(0xc, 2)), ('MHAL_MFE_GetDevConfig', 'e', 0x80030001, None),
    ('MHAL_VDEC_SetDevConfig', 'd', 0x80020005, V(0x14, 1, 1280, 720)),
    ('MHAL_VDEC_SetDevConfig', 'd', 0x80020005, V(0x14, 2, 1280, 720)),
    ('MHAL_VDEC_GetDevConfig', 'd', 0x8002000d, V(0xc, 2)), ('MHAL_VDEC_GetDevConfig', 'd', 0x8002000d, V(0xc, 1))]


def case_exports(c):
    """The device exports' checks, export by export, as stock: NULL, a wrong size or version, no device named,
    each before and after the devices are up; the largest picture each side keeps; the callbacks gone with the last
    device, so a new one needs them again."""
    v, o = Vendor(), Ours(OURS_KO)
    bring_up(c, 'exports', v, o)
    run = lambda fn, dev, key, p: lambda s, w: export(w, fn, dev, key, 0 if p is None else p)
    for fn, dev, key, p in EXPORT_CALLS:
        step(c, f'exports {fn} {key:#x} {p and p[:8].hex()}', (v, o), run(fn, dev, key, p))
    step(c, 'exports encoder device', (v, o), lambda s, w: enc_cfg(w))
    step(c, 'exports decoder device', (v, o), lambda s, w: dec_cfg(w))
    # the vendor's limits are 0 until its VPU comes up, which gives a zero W or H 4096 x 2176
    step(c, 'exports, devices up: the largest pictures', (v, o), limits)
    for fn, side, key, p in EXPORT_CALLS_UP:
        step(c, f'exports, devices up: {fn} {key:#x} {p and p[:8].hex()}', (v, o),
             lambda s, w, fn=fn, side=side, key=key, p=p: (run(fn, w.edev if side == 'e' else w.ddev, key, p)(s, w),
                                                           limits(s, w)))
    destroy_both(c, 'exports', v, o, ('MFE', 'edev'), ('VDEC', 'ddev'))
    for fn in ('MHAL_MFE_CreateDevice', 'MHAL_VDEC_CreateDevice'):
        step(c, f'exports {fn} again, no callbacks handed in', (v, o), lambda s, w, fn=fn: export(w, fn, 0, bytes(4)))


DUMP_WRITES = ['vencin 0 {e} 3 /mnt/x', 'vencout 0 {e} 5 /o', 'vencin 0 {e} 7 /mnt/y', 'vdecin 0 {d} 2 /d',
               'vdecout 0 {d} -1 /p', 'vencin 1 {e} 1 /x', 'vencin 0 64 1 /x', 'vencin 0 -1 1 /x', 'vencin 0 9 1 /x',
               'vencin 0 {e} 1', 'vencin 0 {e} 1 /x more', 'jpein 0 {e} 1 /x', 'vencin 1 {e} 1 /x\0zz',
               'vencin 0 {e} 4 /x\0zz']


def case_dump(c, first):
    """dump_dbg as the lead decided, follow stock: the request goes into the instance the channel names on the first
    device (DevId 0), a later one of the same kind replaces it; the refusals and what each write returns. The vendor's
    instances are its own (the request at +0xd1c / +0xda4, +0x2928 / +0x29b0); ours are venc / vdec's half, stood in
    for by Ours._dump_set."""
    v, o = Vendor(), Ours(OURS_KO)
    bring_up(c, f'dump {first} first', v, o)
    for s in (v, o):
        for cfg in ((dec_cfg, enc_cfg) if first == 'dec' else (enc_cfg, dec_cfg)):
            cfg(s.w)
    st = cw.Step(v.w)
    ep, dp = v.w.ko.alloc(bytes(4)), v.w.ko.alloc(bytes(4))
    st('MHAL_MFE_CreateInstance', v.w.edev, ep, 0)
    st('MHAL_VDEC_CreateInstance', v.w.ddev, 0, dp)
    inst = {'enc': v.w.ko.u32(ep), 'dec': v.w.ko.u32(dp)}
    places = {}				# the vendor's request fields: (side, out) -> address
    for side, fn, offs in (('enc', 'MHAL_VENC_Get_GDev', (0xd1c, 0xda4)), ('dec', 'MHAL_VDEC_Get_GDev', (0x2928, 0x29b0))):
        gdev = v.w.call(fn, [0])
        o.chn[side] = next(i for i in range(64) if v.w.ko.u32(gdev + 4 * (i + 2)) == inst[side])
        for out, off in enumerate(offs):
            places[side, out] = inst[side] + off
    vsnap = lambda: {k: v.w.ko.read(a, 0x88) for k, a in places.items()}
    for text in DUMP_WRITES:
        text = text.format(e=o.chn['enc'], d=o.chn['dec'])
        before = vsnap()
        vr = proc_write(v.w, 'dump_dbg', text)
        after = vsnap()
        vset = [[k[0], o.chn[k[0]], k[1], after[k]] for k in places if after[k] != before[k]]
        n0 = len(o.calls)
        our_r = proc_write(o.w, 'dump_dbg', text)
        oset = [a for n, a in o.calls[n0:] if n == 'dump_set']
        c.eq(f'dump {first} first {text!r}: returns, where the request went', (vr, vset), (our_r, oset))


def main():
    global OURS_KO, PADS_BY_PINCTRL
    ap = argparse.ArgumentParser()
    ap.add_argument('--ours', default=OURS_KO)
    ap.add_argument('-v', action='store_true')
    a = ap.parse_args()
    OURS_KO = a.ours
    PADS_BY_PINCTRL = klayout.release(OURS_KO) != '4.9.227'
    c = Checks(a.v)
    case_devices(c, 'dec')
    case_devices(c, 'enc')
    case_odd(c)
    case_exports(c)
    case_probe_irq(c)
    case_vlc_close(c)
    for cause in ('firmware', 'vlc'):
        case_create_fails(c, cause)
    case_sysfs(c)
    case_ramlog(c)
    case_proc(c)
    for first in ('dec', 'enc'):
        case_dump(c, first)
    for side in ('dec', 'enc'):
        for answer in (4, None):
            case_reset(c, side, answer)
    for owner in ('enc', 'dec'):
        case_queue_done(c, owner)
        for pre in (False, True):
            case_queue_done_reset(c, owner, pre)
    print(f'{c.ok} passed, {c.bad} failed')
    return 1 if c.bad else 0


if __name__ == '__main__':
    sys.exit(main())

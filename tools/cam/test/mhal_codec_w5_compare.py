#!/usr/bin/env python3
"""The codec part "w5" (blocks/codec/w5/, in our full mhal.ko) against the vendor's mhal.ko under codec_world.py.

Each case gives the same start state to both and compares what crosses the hardware border: every write to the VPU
host window and its FIO door, in order, with the register window's contents at each command trigger; the bridge
pulse; and what each side returns or reports. The vendor runs from its own exports (probe, CreateDevice) and its
VPU_* seam functions; ours from the w5.h functions, fed the vendor's device info translated by codec_layout.py, with
the test playing core's part of an interrupt pass (codec.h «interrupt»). Reads of the window are not compared: the
number of polls is free.

usage: mhal_codec_w5_compare.py [--ours KO] [-v]
  from openmicrocam/: uv run --with-requirements tools/cam/test/requirements.txt python3 tools/cam/test/mhal_codec_w5_compare.py
  Exits 0 when every check passes."""
import argparse
import os
import re
import struct
import sys

from unicorn import UC_HOOK_MEM_READ

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import codec_layout  # noqa: E402
import codec_world as cw  # noqa: E402
from mhal_emu import riu_va  # noqa: E402

OURS_KO = os.path.normpath(os.path.join(HERE, '../../../kmods/microcam-mhal/mhal.ko'))
BRIDGE_REG = riu_va(cw.BRIDGE, 0x23)
# the window registers whose write is an action, compared in order; the rest is compared as contents at a trigger
ACTIONS = {0x000, 0x030, 0x034, 0x038, 0x03c, 0x050, 0x06c, 0x1e4, 0x1e8, 0x1f0, 0x1fc}
TRIGGERS = {0x038, 0x06c}
ENC, DEC = 0, 1


class TW(cw.World):
    """A world that records the border: window writes as actions and trigger snapshots, FIO operations, the bridge."""

    def __init__(self, ko, **kw):
        self.trace = None
        self.shadow = {}
        self.locks = []			# the window lock's takes and releases, and the delays, in order
        # a run of delays is one entry of its microseconds: the vendor waits in CamOsMsDelay, ours in mdelay's steps
        def delay(us):
            if self.locks and isinstance(self.locks[-1], tuple):
                self.locks[-1] = ('delay us', self.locks[-1][1] + us)
            else:
                self.locks.append(('delay us', us))
        self.log_level = 1		# the level of the log table's "dbg" entry (index 10), as core holds it
        handlers = {'_raw_spin_lock_irqsave': lambda m, a: self.locks.append('lock') or 0,
                    '_raw_spin_unlock_irqrestore': lambda m, a: self.locks.append('unlock') or 0,
                    'CamOsSpinLockIrqSave': lambda m, a: self.locks.append('lock') or 0,
                    'CamOsSpinUnlockIrqRestore': lambda m, a: self.locks.append('unlock') or 0,
                    'CamOsMsDelay': lambda m, a: delay(a[0] * 1000) or self.env._msleep(m, a),
                    '__emu_const_udelay': lambda m, a: delay(max(round(a[0] / self.env.UDELAY_MULT), 1))
                    or self.env._const_udelay(m, a),
                    'codec_log_on': lambda m, a: int(a[0] == 10 and self.log_level >= a[1])}
        super().__init__(ko, extra_handlers=handlers, **kw)
        self.env.on_mmio_write_range(BRIDGE_REG, BRIDGE_REG + 4, self._bridge)

    def _bridge(self, env, addr, size, val):
        if self.trace is not None:
            self.trace.append(('bridge', val & 1))

    def _vpu_write(self, env, addr, size, val):
        off = addr - cw.VPU_VA
        if self.trace is not None:
            v = self.norm(val)
            if off == cw.R_FIO_CTRL:
                self.trace.append(('fio_w' if val & 0x10000 else 'fio_r', val & 0xffff,
                                   self.norm(self.vpu(cw.R_FIO_DATA)) if val & 0x10000 else None))
            elif off in ACTIONS:
                self.trace.append(('w', off, v))
            if off in TRIGGERS and val & 1:
                self.trace.append(('at', off, tuple(sorted(self.shadow.items()))))
            if off not in (cw.R_FIO_CTRL, cw.R_FIO_DATA) and off not in ACTIONS:
                self.shadow[off] = v
        super()._vpu_write(env, addr, size, val)

    def begin(self):
        self.trace, self.shadow, self.locks = [], {}, []


class Checks:
    def __init__(self, verbose):
        self.ok = self.bad = 0
        self.verbose = verbose

    def eq(self, name, vendor, ours):
        if vendor == ours:
            self.ok += 1
            if self.verbose:
                print(f'ok   {name}')
            return True
        self.bad += 1
        print(f'FAIL {name}')
        if isinstance(vendor, list) and isinstance(ours, list):
            for i, (a, b) in enumerate(zip(vendor + [None] * len(ours), ours + [None] * len(vendor))):
                if a != b:
                    print(f'     first difference at {i}:\n       vendor {str(a)[:300]}\n       ours   {str(b)[:300]}')
                    break
            print(f'     lengths vendor {len(vendor)} ours {len(ours)}')
        else:
            print(f'     vendor {str(vendor)[:300]}\n     ours   {str(ours)[:300]}')
        return False


# ---- the two sides ----------------------------------------------------------------------------------------------
class Vendor:
    def __init__(self, cfg0=0, cfg1=0):
        self.w = w = TW(cw.STOCK_KO)
        w.vpu_set(0x98, cfg0)
        w.vpu_set(0x9c, cfg1)
        cw.probe(w)
        self.s = cw.Step(w)
        self.init_trace = None
        # VPU init runs inside CreateDevice; the window clear of codec3_init is core's, the rest w5's
        orig = w._vpu_write

        def wr(env, addr, size, val):
            if any(f[0] == 'codec3_init' for f in w._frames):
                return cw.World._vpu_write(w, env, addr, size, val)
            return orig(env, addr, size, val)
        w._vpu_write = wr
        w.env._write_range_cbs = [(a, b, wr if cb == orig else cb) for a, b, cb in w.env._write_range_cbs]
        self.wr_hook = wr

    def create_device(self):
        w = self.w
        w.begin()
        try:
            self.dev = cw.enc_dev(w, self.s, 'MHAL_MFE_')
            r = 0
        except RuntimeError as e:
            r = str(e).split(' returned ')[1].split(',')[0] if ' returned ' in str(e) else str(e)
        call = next((e for e in w.log if e[0] == 'call' and e[2] == 'VPU_InitWithBitcode'), None)
        ret = next((e for e in w.log if e[0] == 'ret' and e[2] == 'VPU_InitWithBitcode'), None)
        self.init_args = call[5] if call else None
        return (ret[3] if ret else r), w.trace

    def devinfo(self):
        return self.w.call('codec3_get_device_info', [0])

    def call(self, fn, args):
        w = self.w
        w.begin()
        r = w.call(fn, args, limit=200_000_000)
        return r, w.trace


class Ours:
    def __init__(self, ko, cfg0=0, cfg1=0):
        self.w = w = TW(ko)
        cw.stand_in(w.env, {'codec_log_on': w.ko.h['codec_log_on']})	# core's log table
        w.vpu_set(0x98, cfg0)
        w.vpu_set(0x9c, cfg1)
        self.mem = None

    def call(self, fn, args):
        w = self.w
        w.begin()
        r = w.call(fn, args, limit=200_000_000)
        return r, w.trace

    def make_mem(self, vendor):
        """w5_mem from the vendor's device info after its own setup ran (codec_layout's map), the buffers at the
        same addresses in this world; the fields the map gives no vendor word are core's constants (§2.5, §4.2)."""
        vw, w = vendor.w, self.w
        dinfo = vendor.devinfo()
        for base, (name, n, size, live) in sorted(vw.mma.items()):
            if name == 'vcodec_dev':
                assert w.mma_alloc(name, size) == base
        vals = codec_layout.translate('w5_mem', lambda vs, vo: vw.ko.u32(dinfo + vo))
        consts = {'task_count': 3, 'task_size': 0x18000, 'vlc_size': 0, 'cinfo_size': 0, 'features': 0x10,
                  'uart_div': 0}
        our = codec_layout.ours()['w5_mem']
        size = max(codec_layout.field_off(our, f) for f, *_ in codec_layout.pairs('w5_mem')) + 8
        buf = bytearray(size)
        for f, off, vs, vf, vo in codec_layout.pairs('w5_mem'):
            v = vals[f] if vs else consts[f]
            if f.endswith('.vpu'):
                struct.pack_into('<Q', buf, off, v)
            else:
                struct.pack_into('<I', buf, off, v)
        self.mem = w.ko.alloc(bytes(buf))
        self.vals = vals
        return self.mem


def s32(v):
    return v - (1 << 32) if v & 0x80000000 else v


# ---- the cases --------------------------------------------------------------------------------------------------
def case_init(c, ko, cfg0=0, cfg1=0, fail=None, label=''):
    """CreateDevice's VPU init against w5_vpu_init; fail: (command key, reason) scripted on both."""
    v, o = Vendor(cfg0, cfg1), Ours(ko, cfg0, cfg1)
    if fail:
        v.w.fail[fail[0]] = [fail[1]]
    vr, vt = v.create_device()
    if fail:
        v.w.fail.clear()
    mem = o.make_mem(v)
    if fail:
        o.w.fail[fail[0]] = [fail[1]]
    our_r, ot = o.call('w5_vpu_init', [mem])
    name = f'init{label} cfg0={cfg0:#x} cfg1={cfg1:#x}' + (f' fail {fail}' if fail else '')
    c.eq(f'{name}: window', vt, ot)
    c.eq(f'{name}: returns (vendor VPU_InitWithBitcode)', vr, our_r)
    c.eq(f'{name}: lock balanced', o.w.locks.count('lock'), o.w.locks.count('unlock'))
    return v, o


def case_reinit(c, v, o):
    """A second init while the VCPU runs: the vendor's VPU_InitWithBitcode with its own arguments, ours."""
    v.w._files[v.init_args[1]] = [cw.FW_PATHS[0], 0]	# the firmware file core opened, open again
    vr, vt = v.call('VPU_InitWithBitcode', v.init_args[:3])
    our_r, ot = o.call('w5_vpu_init', [o.mem])
    c.eq('init again: window', vt, ot)
    c.eq('init again: returns', vr, our_r)


def case_vpu_calls(c, v, o, label=''):
    for name, vfn, vargs, ofn, oargs in (
            ('vpu on', 'VPU_IsInit', [0], 'w5_vpu_on', []),
            ('sleep', 'VPU_SleepWake', [0, 1], 'w5_sleep_wake', [0, 0]),
            ('wake', 'VPU_SleepWake', [0, 0], 'w5_sleep_wake', [1, 0]),
            ('sw reset', 'VPU_SWReset', [0, 0, 0], 'w5_sw_reset', []),
    ):
        vr, vt = v.call(vfn, vargs)
        our_r, ot = o.call(ofn, oargs)
        c.eq(f'{name}{label}: window', vt, ot)
        if name == 'vpu on':
            c.eq(f'{name}{label}: returns', bool(vr), bool(our_r & 0xff))
        else:
            c.eq(f'{name}{label}: returns', s32(vr), s32(our_r))


def case_fail(c, ko, what, key, reason, n=1):
    v, o = case_init(c, ko)
    for w in (v.w, o.w):
        w.fail[key] = [reason] * n
    fn = {'sleep': (('VPU_SleepWake', [0, 1]), ('w5_sleep_wake', [0, 0])),
          'wake': (('VPU_SleepWake', [0, 0]), ('w5_sleep_wake', [1, 0])),
          'reset': (('VPU_SWReset', [0, 0, 0]), ('w5_sw_reset', []))}[what]
    vr, vt = v.call(*fn[0])
    our_r, ot = o.call(*fn[1])
    c.eq(f'{what} fail {reason:#x} x{n}: window', vt, ot)
    c.eq(f'{what} fail {reason:#x} x{n}: returns', s32(vr), s32(our_r))


def case_bus_never_quiet(c, ko):
    """SW reset whose bus status word never reads quiet. The vendor's wait has no bound: its run is stopped by the
    world after 2000 polls of 6 ms, 12 s, still waiting. Decided: ours gives up after its 10 s
    with W5_TIMEOUT and leaves the bus released."""
    v, o = case_init(c, ko)
    res = []
    for w, fn, args in ((v.w, 'VPU_SWReset', [0, 0, 0]), (o.w, 'w5_sw_reset', [])):
        for k in cw.FIO_DEFAULTS:
            w.fio[k] = 0

        def slow(env, addr, size, w=w):
            w.env.now_us += 6000
        w.env.on_mmio_read_range(cw.VPU_VA + cw.R_FIO_DATA, cw.VPU_VA + cw.R_FIO_DATA + 4, slow)
        t0 = w.env.now_us
        w.begin()
        try:
            r = s32(w.call(fn, args))
        except RuntimeError as e:
            r = 'still waiting' if 'polled 2000 times' in str(e) else str(e)
        res.append((r, (w.env.now_us - t0) / 1e6, w.trace))
    (vr, vs, _), (our_r, os_, ot) = res
    c.eq('bus never quiet: the vendor still waits past 10 s', ('still waiting', True), (vr, vs > 10))
    c.eq('bus never quiet: ours W5_TIMEOUT (16) after 10 s, decided', (16, 10), (our_r, round(os_)))
    c.eq('bus never quiet: ours releases the bus it asked for', ('fio_w', 0xfe10, 0), ot[-1])


def case_timeout(c, ko):
    """The busy flag never clears: each side waits its bound on the one clock, then gives up."""
    v, o = case_init(c, ko)
    res = []
    for w, fn, args in ((v.w, 'VPU_SleepWake', [0, 1]), (o.w, 'w5_sleep_wake', [0, 0])):
        w.busy_polls = 1 << 40

        def slow(env, addr, size, w=w):
            w.env.now_us += 99		# a poll of the busy flag costs 100 us here, so 10 s is 100 000 polls
        w.env.on_mmio_read_range(cw.VPU_VA + cw.R_BUSY, cw.VPU_VA + cw.R_BUSY + 4, slow)
        t0, n0, s0 = w.env.now_us, len(w.env.logs), len(w.env.lock_sleeps)
        w.begin()
        r = w.call(fn, args, limit=400_000_000)
        lines = w.env.logs[n0:]
        res.append((s32(r), round((w.env.now_us - t0) / 1e6), w.trace,
                    vendor_values(lines) if fn == 'VPU_SleepWake' else our_values(lines), w.locks, w.env.lock_sleeps[s0:]))
    c.eq('sleep timeout: returns', res[0][0], res[1][0])
    c.eq('sleep timeout: seconds waited', res[0][1], res[1][1])
    c.eq('sleep timeout: window', res[0][2], res[1][2])
    c.eq('sleep timeout: values shown', res[0][3], res[1][3])
    # the samples after the bound are busy delays inside the window lock; a call that may sleep there is the
    # kernel's «scheduling while atomic»
    c.eq('sleep timeout: lock and delays in order', res[0][4], res[1][4])
    c.eq('sleep timeout: calls that may sleep under a spinlock', res[0][5], res[1][5])


INFO_REGS = (0x118, 0x11c, 0x120, 0x124, 0x128, 0x12c, 0x130, 0x134, 0x138, 0x140)


def case_info(c, ko):
    """GET_VPU_INFO with a distinct value in every register the host reads: the vendor's product info against
    w5_info, and the version query."""
    answer = {r: 0x51000000 | r << 4 | i for i, r in enumerate(INFO_REGS)}
    v, o = Vendor(), Ours(ko)
    v.w.script[(0x4000, 0)] = [dict(answer), dict(answer)]
    v.create_device()
    o.make_mem(v)
    o.w.script[(0x4000, 0)] = [dict(answer)]
    o.call('w5_vpu_init', [o.mem])
    buf = v.w.ko.alloc(bytes(0x400))
    vr, _ = v.call('VPU_GetProductInfo', [0, buf])
    vwords = struct.unpack('<256I', v.w.ko.read(buf, 0x400))
    p, _ = o.call('w5_info', [])
    owords = struct.unpack('<12I', o.w.ko.read(p, 48)) if p else ()
    # our fields in w5.h order: product_code, product_id, then the registers in INFO_REGS order; a register whose
    # answer the vendor's product info does not hold is not compared.
    for i, reg in enumerate(INFO_REGS):
        if answer[reg] in vwords:
            c.eq(f'info: register {reg:#x}', answer[reg], owords[i + 2] if owords else None)
    c.eq('info: product id', vwords[0] if vr == 0 else None, owords[1] if owords else None)
    # the name's four letters, the first in the register's top byte (as stock, lead 2026-12-02)
    name = struct.pack('>I', answer[0x11c])
    c.eq('info: name, the first letter from the top byte', name if name in v.w.ko.read(buf, 0x400) else None,
         o.w.ko.read(p + 12, 4) if p else None)
    b = v.w.ko.alloc(bytes(16))
    v.w.script[(0x4000, 0)] = [{0x118: 0x0123abcd}]
    o.w.script[(0x4000, 0)] = [{0x118: 0x0123abcd}]
    vr, vt = v.call('VPU_GetVersionInfo', [0, b, b + 4, b + 8])
    our_r, ot = o.call('w5_fw_version', [])
    c.eq('version: window', vt, ot)
    c.eq('version: value (the vendor\'s revision out)', v.w.ko.u32(b + 4) if vr == 0 else None, our_r)


def case_inst(c, ko):
    """The one table: get, get, get, put the middle one, get; then the whole table and one more."""
    v, o = Vendor(), Ours(ko)
    v.create_device()
    pp = v.w.ko.alloc(bytes(4))

    def vget():
        r = v.w.call('Vpu_GetCodecInstance', [pp, 0])
        return v.w.ko.u32(pp) if r == 0 else None

    def vidx(inst):
        return v.w.ko.u32(inst + 4)

    def oget(owner):
        return s32(o.w.call('w5_inst_get', [ENC, owner]))

    got_v, got_o, held_v = [], [], []
    for step in ('get', 'get', 'get', 'put1', 'get'):
        if step == 'get':
            inst = vget()
            held_v.append(inst)
            got_v.append(vidx(inst))
            got_o.append(oget(0x1000 + len(got_o)))
        else:
            v.w.call('Vpu_ReleaseCodecInstance', [held_v[1]])
            o.w.call('w5_inst_put', [1])
    c.eq('instances: indexes after get/get/get/put/get', got_v, got_o)
    nv = no = 0
    while vget() is not None and nv < 80:
        nv += 1
    while oget(0x2000) >= 0 and no < 80:
        no += 1
    c.eq('instances: how many more until the table is full', nv, no)
    kind = o.w.ko.alloc(bytes(4))
    owner = o.w.call('w5_inst_owner', [1, kind])
    c.eq('instances: owner and side of a reused index', (0x1000 + 3, ENC), (owner, o.w.ko.u32(kind)))


REASONS = (0x8000, 0x800, 0x1000, 0x40, 0x100, 0x200, 0x2000, 0x10, 0x8100, 0x1040, 0x2200)
SLOT_SETS = ((0,), (None, 0), (None, None, 0), (0, 5), (5, 0), (None, 5, 0), (None, None, None), (5,))


INST_REGS = (0x1e4, 0x1e8, 0x1f0, 0x1fc)


def inst_reads(w):
    """Record the reads of the four instance registers until the hook is taken away."""
    seen = []
    h = w.u.hook_add(UC_HOOK_MEM_READ, lambda u, acc, a, sz, val, _: seen.append(a - cw.VPU_VA),
                     begin=cw.VPU_VA + 0x1e4, end=cw.VPU_VA + 0x1ff)
    return seen, h


def irq_vendor(v, reason, slots):
    """One interrupt into the vendor's codec_isr: the border trace, and the index it looked up (the first read of the
    VENC device's 64-entry instance table)."""
    w = v.w
    gdev = w.call('MHAL_VENC_Get_GDev', [0])
    looked = []

    def rd(u, access, addr, size, value, _):
        if not looked:
            looked.append((addr - gdev - 8) // 4)
    h = w.u.hook_add(UC_HOOK_MEM_READ, rd, begin=gdev + 8, end=gdev + 8 + 4 * 64 - 1)
    w.begin()
    seen, h2 = inst_reads(w)
    w.raise_irq(reason, slots, inst_reg=None)
    w.u.hook_del(h)
    w.u.hook_del(h2)
    return looked[0] if looked else None, [t for t in w.trace if t[0] == 'bridge' or t[1] in (
        0x034, 0x03c, 0x1e4, 0x1e8, 0x1f0, 0x1fc)], sorted(x for x in seen if x in INST_REGS)


def irq_ours(o, reason, slots):
    """The same interrupt into ours, the test in core's place (codec.h «interrupt» steps 1, 2, 3, 5)."""
    w = o.w
    w.raise_irq(reason, slots, fire=False)
    w.begin()
    q = w.ko.alloc(bytes(28))
    w.call('w5_bridge_pulse', [])
    w.call('w5_op_begin', [0xffffffff])
    seen, h = inst_reads(w)
    took = w.call('w5_irq_take', [q])
    w.u.hook_del(h)
    idx = s32(w.ko.u32(q + 24))
    looked = None
    if took and 0 <= idx < 64:
        looked = idx
        if w.call('w5_inst_owner', [idx, 0]):
            w.call('w5_irq_ack', [q])
            w.call('w5_irq_done', [q])
    w.call('w5_op_end', [])
    # the pending state the firmware would see afterwards
    w.vpu_set(cw.R_INT_STS, 0)
    return looked, [t for t in w.trace if t[0] == 'bridge' or t[1] in (0x034, 0x03c, 0x1e4, 0x1e8, 0x1f0, 0x1fc)], \
        sorted(x for x in seen if x in INST_REGS)


def case_irq(c, ko):
    v, o = Vendor(), Ours(ko)
    v.create_device()
    instp = v.w.ko.alloc(bytes(4))
    v.s('MHAL_MFE_CreateInstance', v.dev, instp, 0)	# index 0 is a live encoder instance
    o.w.call('w5_inst_get', [ENC, 0x7000])
    for reason in REASONS:
        for slots in SLOT_SETS:
            # the instance registers start clear on both, so a pass reads only what this interrupt put there
            for w in (v.w, o.w):
                for r in (0x1e4, 0x1e8, 0x1f0, 0x1fc):
                    w.vpu_set(r, 0)
                w.vpu_set(cw.R_REASON, 0)
            vi, vt, vr = irq_vendor(v, reason, slots)
            oi, ot, or_ = irq_ours(o, reason, slots)
            name = f'irq {reason:#06x} slots {slots}'
            c.eq(f'{name}: instance index looked up', vi, oi)
            c.eq(f'{name}: instance registers read (all four, as stock)', vr, or_)
            c.eq(f'{name}: bridge, slot acknowledge, reason clear', vt, ot)


def case_geom(c, ko):
    """The stride and the frame size of both frame kinds against the vendor's CalcStride and
    ProductCalculateFrameBufSize with the format the clients pass (8-bit 4:2:0, Cb / Cr interleaved)."""
    v, o = Vendor(), Ours(ko)
    v.create_device()
    for kind, vmap in ((0, 0), (1, 0x11)):
        got_v, got_o = [], []
        for width in (0, 1, 16, 100, 720, 1280, 1920, 1921, 2000, 3840, 4096, 8192, 0xffffffff):
            got_v.append(v.w.call('CalcStride', [width, 1088, 0, 1, vmap, 0]))
            got_o.append(o.w.call('w5_stride', [width, kind]))
        c.eq(f'stride kind {kind}', got_v, got_o)
        got_v, got_o = [], []
        for stride in (0x10, 0x20, 0x790, 0x7a0, 0x780, 0xf00, 0x1000):
            for height in (0, 1, 3, 16, 101, 1080, 1081, 1088, 2160):
                got_v.append(v.w.call('ProductCalculateFrameBufSize', [0, 6, stride, height, vmap, 0, 1, 0]))
                got_o.append(o.w.call('w5_fb_size', [stride, height, kind]))
        c.eq(f'frame size kind {kind}', got_v, got_o)
    # the chroma plane: the vendor's ProductVpuAllocateFramebuffer on frames whose Cb word is all ones, as the clients
    # call it (format 0, interleave 1); its Cr word (map 0) is not carried, mhal's SET_FB sends none
    fb_size = 0x54
    for kind, vmap in ((0, 0), (1, 0x11)):
        got_v, got_o = [], []
        for stride, height in ((0x780, 0x440), (0x7a0, 0x441), (0xf00, 0x870), (0x20, 1), (0x10, 0)):
            lumas = (0x100000, 0x2fe000, 0x7ffff000)
            fb = v.w.ko.alloc(b''.join(struct.pack('<II', y, 0xffffffff) + b'\xff' * (fb_size - 8) for y in lumas))
            ret = v.w.call('ProductVpuAllocateFramebuffer', [v.w.ko.alloc(bytes(0x1000)), fb, vmap, len(lumas), stride, height, 0, 1, 0, 0])
            got_v.append((ret, [v.w.ko.u32(fb + i * fb_size + 4) for i in range(len(lumas))]))
            got_o.append((0, [o.w.call('w5_fb_chroma', [y, 0, stride, height]) for y in lumas]))
        c.eq(f'chroma plane kind {kind}', got_v, got_o)


# the vendor's secondary-AXI structure: the four line buffers' use words, the encoder's three (ask, address)
SA_USE, SA_WANT, SA_EADDR = (0x04, 0x00, 0x08, 0x0c), (0x24, 0x28, 0x2c), (0x30, 0x34, 0x38)
W5_SA_ENC = 1 << 4


def case_secaxi(c, ko):
    """ConfigSecAXIWave as the clients call it, the encoder asking for its three buffers and the decoder for none,
    against w5_secaxi with the same window: every standard, widths, windows from empty to roomy. Compared: the line
    buffers that fit, and for an encoder whether its buffer 1 got a non-zero address (the encoder's 0x124 bit 15)."""
    v, o = Vendor(), Ours(ko)
    v.create_device()
    dinfo = v.devinfo()
    bad = 0
    for size, base in ((0x1d000, 0x26800), (0x8000, 0x1000), (0x2000, 0), (0, 0x26800)):
        v.w.ko.write(dinfo + 0x34, struct.pack('<2I', size, base))
        for std in range(4):
            enc = std & 1
            for width in (0, 16, 720, 1280, 1920, 1921, 2560, 3840, 4096):
                sa = v.w.ko.alloc(bytes(0x48))
                for a_ in SA_WANT:
                    v.w.ko.write(sa + a_, struct.pack('<I', enc))
                v.w.call('ConfigSecAXIWave', [0, std, sa, width, 1088, 1, 0])
                u32 = lambda a_: v.w.ko.u32(sa + a_)
                vend = sum(1 << i for i, a_ in enumerate(SA_USE) if u32(a_)) | (W5_SA_ENC if enc and u32(SA_EADDR[1]) else 0)
                ours = o.w.call('w5_secaxi', [std, width, base, size])
                if not c.eq(f'secaxi std {std} width {width} window {size:#x}@{base:#x}', vend, ours):
                    bad += 1
                    if bad > 5:
                        return


def case_fw_query(c, ko):
    """The proc fw-debug writer's two queries, answered and failed, against Wave5VpuQueryStatus and Wave5VpuFlush."""
    for fail in (None, 0x1):
        v, o = case_init(c, ko)
        for vfn, opt in (('Wave5VpuQueryStatus', 0x60), ('Wave5VpuFlush', 0x63)):
            if fail:
                v.w.fail[(0x4000, opt)] = [fail]
                o.w.fail[(0x4000, opt)] = [fail]
            vr, vt = v.call(vfn, [0, 0, 0, 0])
            _, ot = o.call('w5_fw_query', [opt])
            c.eq(f'fw query {opt:#x} fail {fail}: window', vt, ot)


class DumpFio(dict):
    """FIO answers for the dump: every word its own value; the IRB ready on the third poll after its address; a VCE
    word comes (status 1) unless its index is a multiple of 3."""
    def __init__(self, base):
        super().__init__(base)
        self.polls = 0

    def __setitem__(self, k, v):
        if k == 0x8074:
            self.polls = 0
        super().__setitem__(k, v)

    def get(self, k, d=None):
        if k == 0x807c:
            self.polls += 1
            return 0x5a00807c | (self.polls >= 3)
        if k == 0x8308:
            return 1 if dict.get(self, 0x8300, 0) % 3 else 0x5a008300
        if k == 0x8304:
            return 0x7ce00000 | dict.get(self, 0x8300, 0) & 0xfff
        return 0x5a000000 | k


def dump_run(side, fn, args, level):
    """One dump: every window write in order, and the lines printed. The VCPU register port answers the register
    selected, the PC register a new value at each read."""
    w = side.w
    if side.__class__ is Vendor:
        w.ko.write(w.ko.syms['ven_log_filters'] + 12 * 10 + 8, struct.pack('<I', level))
    w.log_level = level
    w.fio = DumpFio(w.fio)
    pc = [0]

    def sel(env, addr, size, val):
        w.vpu_set(0x1c, 0xc0de0000 | val & 0xfff)

    def rd_pc(env, addr, size):
        pc[0] += 1
        w.vpu_set(0x4, 0x4000 + pc[0])
    w.env.on_mmio_write_range(cw.VPU_VA + 0x14, cw.VPU_VA + 0x18, sel)
    w.env.on_mmio_read_range(cw.VPU_VA + 0x4, cw.VPU_VA + 0x8, rd_pc)
    writes = []
    from unicorn import UC_HOOK_MEM_WRITE
    h = w.u.hook_add(UC_HOOK_MEM_WRITE, lambda u, acc, a, sz, val, _: writes.append((a - cw.VPU_VA, val)),
                     begin=cw.VPU_VA, end=cw.VPU_VA + 0x3ff)
    n0 = len(w.env.logs)
    w.call(fn, args, limit=200_000_000)
    w.u.hook_del(h)
    return writes, w.env.logs[n0:]


HEX = re.compile(r'0x([0-9a-f]+)')


def vendor_values(lines):
    """What the vendor's dump shows, in order: (what, word…) for every value it printed."""
    out = []
    for line in lines:
        t = line[line.index(']', 7) + 2:]
        nums = [int(x, 16) for x in HEX.findall(t)]
        if 'wait_vpu_busy timeout' in t:
            out.append(('stuck pc', nums[0]))
        elif t.startswith('stack['):			# the vendor prints the stack word as the index of its line
            out.append(('stack', int(t[6:t.index(']')])))
        elif t.startswith('failed to read VCE'):
            out.append(('vce none', nums[0]))
        elif t[:2] == '0x' and 'h:' in t:
            out.append(('row', *nums))
        elif t.startswith(('PC=', 'BITPC', 'BIT_BUSY')):
            out.append((t.split('=')[0].strip(), nums[0]))
        elif t.startswith('MIB'):
            out.append(('mib', *nums))
        elif nums:					# the VCPU registers, the general ones and the named ones
            out.append(('vcpu', nums[0]))
    return out


def our_values(lines):
    """The same from ours: its lines carry several words each."""
    out = []
    for line in lines:
        if line.startswith('w5: register'):
            out.append(('stuck pc', int(line.split()[-1], 16)))
            continue
        t = line[len('w5 dump: '):].rstrip()
        head, _, words = t.partition(':')
        v = [int(x, 16) for x in words.split()]
        if t.startswith('vce word'):
            out.append(('vce none', int(t.split()[2], 16)))
        elif t.startswith('vcpu cr0') or t.startswith('vcpu lr'):
            out += [('vcpu', int(x, 16)) for x in t.split()[2::2]]
        elif t.startswith('bit busy'):
            w = t.split()
            out += [('BIT_BUSY Core0', int(w[2], 16)), ('stack', int(w[4], 16)), ('stack', int(w[5], 16))]
        elif head.startswith('vcpu gpr'):
            out += [('vcpu', x) for x in v]
        elif head.startswith('vcpu pc'):
            out += [('PC', x) for x in v]
        elif head.startswith('bit pc'):
            out += [('BITPC', x) for x in v]
        elif head.startswith(('bpu', 'vce')):
            out.append(('row', int(head.split()[1], 16), *v))
        elif head.startswith('mib'):
            out += [('mib', int(head.split()[1], 16) + i, x) for i, x in enumerate(v)]
    return out


def dump_once(seq, level, is_pc, is_irb_first, is_bit_word, is_vcpu_sel=None):
    """The vendor's dump in the shape decided for ours: the VCPU's registers
    selected only when wide and register 20 not at all; the bit processor shown once, its busy and stack words before
    the MIB, the second PC run and the second MIB and VCE reads gone."""
    if is_vcpu_sel:
        seq = [x for x in seq if not is_vcpu_sel(x) or (level >= 3 and x[1] != 0x200 | 20)]
    runs = [i for i in range(len(seq)) if all(is_pc(x) for x in seq[i:i + 20]) and len(seq[i:i + 20]) == 20]
    second = next(i for i in runs if i >= runs[0] + 20)	# the PC's second run of 20 (its address is in the file too)
    mib = next(i for i, x in enumerate(seq) if is_irb_first(x))
    words = [x for x in seq[second:] if is_bit_word(x)]
    return seq[:mib] + words + seq[mib:second]


def case_dump(c, ko):
    """The VPU state dump core prints after an error, at the default level and at the wide one: the vendor's
    codec3_print_vpu_status against w5_dump. The vendor's index is the core's; the SoC has one, and its callers pass 0."""
    for level in (1, 2, 3, 5):
        for idx in (0,):
            v, o = Vendor(), Ours(ko)
            v.create_device()
            vw, vl = dump_run(v, 'codec3_print_vpu_status', [idx], level)
            ow, ol = dump_run(o, 'w5_dump', [], level)
            vw1 = dump_once(vw, level, lambda x: x == (0x20, 0x8018), lambda x: x == (0x24, 0x110110),
                            lambda x: x in ((0x20, 0x8030), (0x20, 0x8080), (0x20, 0x8084)), lambda x: x[0] == 0x14)
            vv1 = dump_once(vendor_values(vl), level, lambda x: x[0] == 'BITPC', lambda x: x[0] == 'mib',
                            lambda x: x[0] in ('BIT_BUSY Core0', 'stack'))
            c.eq(f'dump level {level} index {idx}: window writes, each block once, decided', vw1, ow)
            c.eq(f'dump level {level} index {idx}: values shown, in order, each block once, decided', vv1, our_values(ol))
            # decided: the vendor's stack lines carry the word read in the index's place and
            # no value (a missing argument); ours shows the two words
            words = [o.w.fio.get(a) for a in (0x8080, 0x8084)]
            vstack = [(int(t[t.index('[') + 1:t.index(']')]), int(HEX.findall(t)[-1], 16))
                      for t in (ln[ln.index(']', 7) + 2:] for ln in vl) if t.startswith('stack[')]
            c.eq(f'dump level {level}: the vendor\'s stack lines, index = the word, value not the word',
                 [(wd, True) for wd in words], [(i, val != wd) for (i, val), wd in zip(vstack, words)])
            c.eq(f'dump level {level}: ours shows the stack words, decided', words,
                 [x[1] for x in our_values(ol) if x[0] == 'stack'])


def case_reset_stuck(c, ko):
    """SW reset whose reset status never clears: the wait's PC samples, then the state dump, on both."""
    res = []
    for side, fn, args in ((Vendor(), 'VPU_SWReset', [0, 0, 0]), (None, 'w5_sw_reset', [])):
        if side is None:
            side = Ours(ko)
            side.make_mem(v)
            side.call('w5_vpu_init', [side.mem])
        else:
            side.create_device()
            v = side
        w = side.w
        w.fio[0x807c] = 1

        def stuck(env, addr, size, w=w):
            w.env.now_us += 999
            w.vpu_set(0x54, 1)
        w.env.on_mmio_read_range(cw.VPU_VA + 0x54, cw.VPU_VA + 0x58, stuck)
        n0 = len(w.env.logs)
        r, t = side.call(fn, args)
        L = w.env.logs[n0:]
        res.append((s32(r), t, vendor_values(L) if fn == 'VPU_SWReset' else our_values(L)))
    vt = dump_once(res[0][1], 1, lambda x: x == ('fio_r', 0x8018, None), lambda x: x == ('fio_w', 0x8074, 0x110110),
                   lambda x: x[:2] in (('fio_r', 0x8030), ('fio_r', 0x8080), ('fio_r', 0x8084)))
    ot = res[1][1]
    hold, release = ('fio_w', 0xfe10, 7), ('fio_w', 0xfe10, 0)
    c.eq('reset stuck: returns', res[0][0], res[1][0])
    c.eq('reset stuck: window up to the bus release', vt, ot[:len(vt)])
    # decided: the vendor returns with the bus held; ours releases it last
    c.eq('reset stuck: the vendor leaves the bus held', (True, False), (hold in vt, release in vt[vt.index(hold):]))
    c.eq('reset stuck: ours releases the bus, decided', [release], ot[len(vt):])
    c.eq('reset stuck: values shown, in order, the dump\'s blocks once', dump_once(
        res[0][2], 1, lambda x: x[0] == 'BITPC', lambda x: x[0] == 'mib', lambda x: x[0] in ('BIT_BUSY Core0', 'stack')),
        res[1][2])


def case_mib_silent(c, ko):
    """A state dump whose IRB never says ready. The vendor's MIB wait has no bound: the world stops it after 2000
    polls. Decided: ours gives each MIB word up after its bound, shows it as not answered, and
    ends the dump."""
    res = []
    for side, fn in ((Vendor(), 'codec3_print_vpu_status'), (Ours(ko), 'w5_dump')):
        if fn == 'codec3_print_vpu_status':
            side.create_device()
        w = side.w
        w.fio[0x807c] = 0

        def slow(env, addr, size, w=w):
            w.env.now_us += 100
        w.env.on_mmio_read_range(cw.VPU_VA + cw.R_FIO_DATA, cw.VPU_VA + cw.R_FIO_DATA + 4, slow)
        n0 = len(w.env.logs)
        try:
            w.call(fn, [0], limit=200_000_000)
            r = 'returned'
        except RuntimeError as e:
            r = 'still waiting' if 'FIO 0x807c polled 2000 times' in str(e) else str(e)
        res.append((r, w.env.logs[n0:]))
    (vr, _), (our_r, ol) = res
    silent = [ln for ln in ol if 'gave no answer' in ln and 'mib' in ln]
    c.eq('mib silent: the vendor still waits on the first word', 'still waiting', vr)
    c.eq('mib silent: ours ends the dump, decided', ('returned', True), (our_r, ol[-1].startswith('w5 dump: end')))
    c.eq('mib silent: ours shows each of the 8 words as not answered, the MIB read once', 8, len(silent))


def case_fio_stuck(c, ko):
    """An FIO door that never says done: a read gives up after 10 000 looks at the control word and answers all ones,
    a write gives up after as many (as stock, lead 2026-12-02); codec3_fio_*_register against w5_fio_*."""
    v, o = Vendor(), Ours(ko)
    v.create_device()
    res = []
    for side, rd, wr, core in ((v, 'codec3_fio_read_register', 'codec3_fio_write_register', [0]),
                               (o, 'w5_fio_rd', 'w5_fio_wr', [])):
        w = side.w
        looks = [0]

        def never(env, addr, size, val, w=w):
            w._fio_done = False

        def look(env, addr, size):
            looks[0] += 1
        w.env.on_mmio_write_range(cw.VPU_VA + cw.R_FIO_CTRL, cw.VPU_VA + cw.R_FIO_CTRL + 4, never)
        w.env.on_mmio_read_range(cw.VPU_VA + cw.R_FIO_CTRL, cw.VPU_VA + cw.R_FIO_CTRL + 4, look)
        r, _ = side.call(rd, core + [0xfe14])
        n_rd, looks[0] = looks[0], 0
        _, t = side.call(wr, core + [0xfe10, 7])
        res.append((r & 0xffffffff, n_rd, looks[0], t))
    c.eq('fio stuck: read answers all ones', res[0][0], res[1][0])
    c.eq('fio stuck: read looks at the door 10 000 times', (10000, res[0][1]), (10000, res[1][1]))
    c.eq('fio stuck: write looks at the door as often', res[0][2], res[1][2])
    c.eq('fio stuck: write window', res[0][3], res[1][3])


def case_retry_timeout(c, ko, stuck_cmd):
    """SW reset whose SLEEP_VPU (4) or WAKEUP_VPU (2) never ends: each try waits the busy flag's bound and is tried
    again 10 ms later until the tries run out, as on a refusal (as stock, lead 2026-12-02). A look at the busy flag
    costs 10 s of the one clock here once that command is out."""
    res = []
    for side, fn, args in ((Vendor(), 'VPU_SWReset', [0, 0, 0]), (None, 'w5_sw_reset', [])):
        if side is None:
            side = Ours(ko)
            side.make_mem(v)
            side.call('w5_vpu_init', [side.mem])
        else:
            side.create_device()
            v = side
        w = side.w

        def slow(env, addr, size, w=w):
            if w.cmds and w.cmds[-1][0] == stuck_cmd:
                w._busy = 1 << 40
                w.env.now_us += 10_001_000
        w.env.on_mmio_read_range(cw.VPU_VA + cw.R_BUSY, cw.VPU_VA + cw.R_BUSY + 4, slow)
        w.begin()
        r = w.call(fn, args, limit=400_000_000)
        res.append((s32(r), w.trace, [x for x in w.locks if x != 'lock' and x != 'unlock'],
                    sum(1 for x in w.cmds if x[0] == stuck_cmd)))
    name = {4: 'sleep', 2: 'wake'}[stuck_cmd]
    c.eq(f'reset, {name} never ends: returns', res[0][0], res[1][0])
    c.eq(f'reset, {name} never ends: commands issued', res[0][3], res[1][3])
    c.eq(f'reset, {name} never ends: window', res[0][1], res[1][1])
    c.eq(f'reset, {name} never ends: delays in order', res[0][2], res[1][2])


def case_wake_stuck(c, ko):
    """A wake whose reset status never clears: the wait's PC samples and no state dump, on both (as stock, lead
    2026-12-02)."""
    res = []
    for side, fn, args in ((Vendor(), 'VPU_SleepWake', [0, 0]), (None, 'w5_sleep_wake', [1, 0])):
        if side is None:
            side = Ours(ko)
            side.make_mem(v)
            side.call('w5_vpu_init', [side.mem])
        else:
            side.create_device()
            v = side
        w = side.w

        def stuck(env, addr, size, w=w):
            w.env.now_us += 999
            w.vpu_set(0x54, 1)
        w.env.on_mmio_read_range(cw.VPU_VA + 0x54, cw.VPU_VA + 0x58, stuck)
        n0 = len(w.env.logs)
        r, t = side.call(fn, args)
        L = w.env.logs[n0:]
        res.append((s32(r), t, vendor_values(L) if fn == 'VPU_SleepWake' else our_values(L)))
    c.eq('wake stuck: returns', res[0][0], res[1][0])
    c.eq('wake stuck: window', res[0][1], res[1][1])
    c.eq('wake stuck: values shown, no dump', res[0][2], res[1][2])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--ours', default=OURS_KO)
    ap.add_argument('-v', action='store_true')
    a = ap.parse_args()
    c = Checks(a.v)
    v, o = case_init(c, a.ours)
    case_vpu_calls(c, v, o)
    case_reinit(c, v, o)
    for cfg0, cfg1 in ((1 << 16, 0), (0, 1 << 26), (1 << 16, 1 << 26), (0xffffffff, 0xffffffff)):
        v, o = case_init(c, a.ours, cfg0, cfg1)
        case_vpu_calls(c, v, o, f' cfg0={cfg0:#x} cfg1={cfg1:#x}')
    for key, reason in ((1, 0x80), ((0x4000, 0), 0x2)):
        case_init(c, a.ours, fail=(key, reason))
    for what, key, reason, n in (('sleep', 4, 0x1, 1), ('wake', 2, 0x40, 1), ('reset', 4, 0x800, 1),
                                 ('reset', 4, 0x800, 30), ('reset', 2, 0x40, 1), ('reset', 4, 0x1, 150),
                                 ('reset', 2, 0x40, 8)):
        case_fail(c, a.ours, what, key, reason, n)
    case_bus_never_quiet(c, a.ours)
    case_timeout(c, a.ours)
    case_info(c, a.ours)
    case_inst(c, a.ours)
    case_irq(c, a.ours)
    case_geom(c, a.ours)
    case_secaxi(c, a.ours)
    case_fw_query(c, a.ours)
    case_dump(c, a.ours)
    case_reset_stuck(c, a.ours)
    case_mib_silent(c, a.ours)
    case_fio_stuck(c, a.ours)
    for cmd in (4, 2):
        case_retry_timeout(c, a.ours, cmd)
    case_wake_stuck(c, a.ours)
    print(f'{c.ok} passed, {c.bad} failed')
    sys.exit(1 if c.bad else 0)


if __name__ == '__main__':
    main()

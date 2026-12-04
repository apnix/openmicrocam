#!/usr/bin/env python3
"""Compare microcam-mhal's GE block against vendor mhal.ko under Unicorn.

Both modules get the same calls, inputs and start state: the GE register bank (RIU bank 0x1409) and the clock and MIU
words the block touches, with a GE engine model: after each command STAT shows the second-level queue draining, then
the engine busy, then idle, so every wait is really spun. Compared per call: the return value, the output buffers, the
whole GE bank at each command trigger (CMD 0x60) and at the end, the ordered writes of the registers the engine acts
on at the write (every write of the VCMDQ base / size, the fence-arm pair and the CLUT port; the values CFG, TAG and the
interrupt word take, a write of the value a register already holds left out), the
clock calls, whether the engine is left draining, busy or idle, and that ours reads a running engine's registers no
more often than the vendor's (the counts follow the number of writes, which is not the hardware's). Every one
of the 81 exports is called after init on a path the vendor's module runs (checked), plus the module init and exit and
the geclk sysfs file.

usage: mhal_ge_compare.py [--vendor KO] [--ours KO] [-v]
  needs: uv run --with-requirements tools/cam/test/requirements.txt (the pinned unicorn, pyelftools).
  Exits 0 when all checks pass, 1 on any mismatch."""
import argparse
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
from mhal_emu import MhalEmu, riu_va, read_elf_exports, elf_section_bounds  # noqa: E402
from unicorn.arm_const import UC_ARM_REG_R4  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

SYSROOT = hostconf.get('MICROCAM_SYSROOT')
DEF_VENDOR = os.path.join(SYSROOT, 'miservice/modules/4.9.227/mhal.ko')
DEF_OURS = os.path.join(REPO, 'kmods/microcam-mhal/mhal.ko')

GE_BANK = 0x1409
GE_VA = riu_va(GE_BANK, 0)
CLK_WORD = riu_va(0x000B, 0x48)      # the HAL's clock bit (gfx-ge.md §4.8)
MIU_WORD = riu_va(0x0006, 0x7D)      # the MIU client select word (§4.8)
R_CFG, R_TH, R_VQSTAT, R_BIST, R_STAT = 0x01, 0x03, 0x04, 0x05, 0x07
R_INT, R_TAG, R_CMD = 0x1E, 0x32, 0x60
# Registers the engine acts on at the write, compared in one ordered stream. Every write of the queue base and size
# (the base is latched by repetition), the fence-arm pair and the CLUT port; for CFG, TAG and the interrupt word the
# values they take: a write of the value the register holds changes nothing the engine sees [I]. EN and TH are state
# the engine reads at a command: compared in the bank at each command and at the end.
EVERY_WRITE = {0x24, 0x25, 0x28, 0x29, 0x2A, 0x2D, 0x2E, 0x2F}
ON_CHANGE = {R_CFG, R_TAG, R_INT}


def reg_of(va):
    off = va - GE_VA
    return off >> 2 if 0 <= off < 0x200 and off % 4 == 0 else None


class GeEngine:
    """The GE as the driver sees it. After each command, STAT reads first show the second-level queue draining
    (busy, FIFO nearly full) for `busy_reads` reads, then the queue empty but the engine still busy for as many,
    then idle with the FIFO free; a wait the driver skips leaves the engine in a different phase than the vendor's."""

    def __init__(self, env, busy_reads=20):
        self.env = env
        self.busy_reads = busy_reads
        self.draining = 0
        self.busy = 0
        self.triggers = []           # register image at every CMD write
        self.ordered = []            # (reg, value) of the registers the engine acts on at the write, in order
        self.busy_reads_seen = 0     # reads of engine registers while a command still runs
        env.wr16(riu_va(GE_BANK, R_STAT), 0x8080)
        env.on_mmio_read(riu_va(GE_BANK, R_STAT), self._stat)
        env.on_mmio_read_range(GE_VA, GE_VA + 0x200, self._read)
        env.on_mmio_write_range(GE_VA, GE_VA + 0x200, self._write)

    # polled while waiting: status, queue level, and the two words the FIFO wait reads
    POLLED = {R_STAT, R_VQSTAT, R_BIST, R_CFG, 0x2A}

    def _read(self, env, va, size):
        r = reg_of(va)
        if r is not None and r not in self.POLLED and (self.draining or self.busy):
            self.busy_reads_seen += 1

    def _stat(self, env, va, size):
        if self.draining > 0:
            self.draining -= 1
            env.wr16(va, 0x0001 | (0x08 << 3) | (0x02 << 11))
        elif self.busy > 0:
            self.busy -= 1
            env.wr16(va, 0x0001 | (0x10 << 3) | (0x10 << 11))
        else:
            env.wr16(va, (0x10 << 3) | (0x10 << 11))

    def _write(self, env, va, size, val):
        r = reg_of(va)
        if r is None:
            return
        val &= 0xFFFF
        # the hook runs before the write lands: the bank still holds the register's value
        if r in EVERY_WRITE or (r in ON_CHANGE and env.rd16(va) != val):
            self.ordered.append((r, val))
        if r == R_CMD:
            self.draining = self.busy = self.busy_reads
            self.triggers.append(self.image())

    @property
    def phase(self):
        return (self.draining, self.busy)

    @phase.setter
    def phase(self, v):
        self.draining, self.busy = v

    def image(self):
        return bytes(self.env.u.mem_read(GE_VA, 0x200))


def ge_handlers():
    """Imports the GE block needs beyond the frame's emulator."""
    def do_div64(m, a):
        n = a[0] | (a[1] << 32)
        d = m.u.reg_read(UC_ARM_REG_R4) or 1
        q, r = divmod(n, d)
        return (a[0], r & 0xFFFFFFFF, q & 0xFFFFFFFF, q >> 32)

    def strtol(m, a):
        s = m.cstr(a[0]).decode('latin1')
        base = a[2] or 10
        i = 0
        while i < len(s) and s[i] in ' \t':
            i += 1
        j = i + (1 if i < len(s) and s[i] in '+-' else 0)
        digits = '0123456789abcdefghijklmnopqrstuvwxyz'[:base]
        k = j
        while k < len(s) and s[k].lower() in digits:
            k += 1
        v = int(s[i:k], base) if k > j else 0
        if a[1]:
            m.write(a[1], struct.pack('<I', a[0] + k))
        return v & 0xFFFFFFFF

    def strsep(m, a):
        sp = m.u32(a[0])
        if not sp:
            return 0
        delim = m.cstr(a[1])
        s = m.cstr(sp)
        for i, ch in enumerate(s):
            if ch in delim:
                m.write(sp + i, b'\0')
                m.write(a[0], struct.pack('<I', sp + i + 1))
                return sp
        m.write(a[0], struct.pack('<I', 0))
        return sp

    return {
        '__do_div64': do_div64,
        'CamOsStrtol': strtol,
        'strsep': strsep,
        '__stack_chk_fail': lambda m, a: 0,
        'CamOsTimerInit': lambda m, a: 0,
        'CamOsTimerAdd': lambda m, a: 0,
    }


def clk_handlers(env):
    """Parent lookup through the common clock framework, for a block that uses it in place of CamClk*."""
    def get_hw(m, a):
        return a[0]

    def parent_by_index(m, a):
        hw = m.alloc(bytes(12))
        m.write(hw + 4, struct.pack('<I', env._alloc_clk('parent%d' % a[1])))
        return hw

    def sscanf(m, a):
        s = m.cstr(a[0]).decode('latin1')
        fmt = m.cstr(a[1]).decode('latin1')
        if fmt != '%u clk=%u':
            raise RuntimeError('sscanf format ' + fmt)
        parts = s.split()
        got = 0
        try:
            m.write(a[2], struct.pack('<I', int(parts[0]) & 0xFFFFFFFF))
            got = 1
            if parts[1].startswith('clk='):
                m.write(a[3], struct.pack('<I', int(parts[1][4:]) & 0xFFFFFFFF))
                got = 2
        except (IndexError, ValueError):
            pass
        return got

    def pdrv_unregister(m, a):
        env.pdrv_unregs += 1
        return 0

    return {'__clk_get_hw': get_hw, 'clk_hw_get_parent_by_index': parent_by_index, 'sscanf': sscanf,
            'platform_driver_unregister': pdrv_unregister, 'CamPlatformDriverUnregister': pdrv_unregister}


def make_env(ko, busy_reads=20, regs=None):
    handlers = ge_handlers()
    for name in ('__clk_get_hw', 'clk_hw_get_parent_by_index', 'sscanf'):
        handlers[name] = None
    env = MhalEmu(ko, extra_handlers=handlers)
    env.pdrv_unregs = 0
    env.ko.h.update(clk_handlers(env))
    for r, v in (regs or {}).items():
        env.wr16(riu_va(GE_BANK, r), v)
    env.engine = GeEngine(env, busy_reads)
    return env


class Runner:
    def __init__(self, verbose=False):
        self.verbose = verbose
        self.passed = 0
        self.failed = 0
        self.vendor_faults = []
        self.compared = set()    # functions compared with the vendor's run at least once

    def decided(self, name, why, stock, ours, want_stock, want_ours):
        """A case ours answers otherwise on purpose: the vendor's answer as recorded, ours as decided."""
        self.eq(f'{name} [decided: {why}]', (stock, ours), (want_stock, want_ours))

    def eq(self, name, got, want):
        if got == want:
            self.passed += 1
            if self.verbose:
                print(f'PASS {name}')
        else:
            self.failed += 1
            print(f'FAIL {name}:\n  ours   = {short(got)}\n  vendor = {short(want)}')


def short(v):
    s = repr(v)
    return s if len(s) < 600 else s[:600] + '…'


def image_diff(a, b):
    """The registers two bank images disagree on, as {reg: (ours, vendor)}. STAT is left out: it is the engine
    model's phase, which moves with the number of FIFO waits, not with what the driver programmed."""
    out = {}
    for r in range(0x80):
        if r == R_STAT:
            continue
        x = struct.unpack_from('<H', a, 4 * r)[0]
        y = struct.unpack_from('<H', b, 4 * r)[0]
        if x != y:
            out[f'{r:#04x}'] = (hex(x), hex(y))
    return out


# ---- one call on both modules ----

class Buf:
    """A buffer argument: allocated in each module's memory, passed by address, read back after the call."""
    def __init__(self, data, back=None):
        self.data = bytes(data)
        self.back = len(self.data) if back is None else back


def run_call(env, fn, args, in_irq=False):
    regs, bufs = [], []
    for a in args:
        if isinstance(a, Buf):
            p = env.ko.alloc(a.data)
            bufs.append((p, a.back))
            regs.append(p)
        else:
            regs.append(a & 0xFFFFFFFF)
    target = fn if isinstance(fn, str) else fn(env)
    r = (env.call_in_irq if in_irq else env.call)(target, regs)
    return r, [env.ko.read(p, n) for p, n in bufs]


def observe(env):
    e = env.engine
    return {
        'cmds': list(e.triggers), 'seq': list(e.ordered), 'bank': e.image(),
        'clkword': env.rd16(CLK_WORD), 'miuword': env.rd16(MIU_WORD),
        'clkops': [(op, name) for op, name, _ in env.clk_ops],
        'phase': 'draining' if e.draining else 'busy' if e.busy else 'idle',
        'busyreads': e.busy_reads_seen,
    }


def reset_obs(env):
    env.engine.busy_reads_seen = 0
    env.engine.triggers.clear()
    env.engine.ordered.clear()
    env.clk_ops.clear()


def both(res, tag, pair, fn, args, ret_mask=0xFFFFFFFF, check_ret=True, in_irq=False):
    """Run one call on the vendor's module and on ours from the same state; compare what each did."""
    v, o = pair
    out = []
    for env in (v, o):
        reset_obs(env)
        try:
            r, bufs = run_call(env, fn, args, in_irq)
            out.append((r & ret_mask, bufs, observe(env)))
        except RuntimeError as x:
            out.append((('fault', str(x)[:80]), [], observe(env)))
    (rv, bv, ov), (ro, bo, oo) = out
    if isinstance(rv, tuple):
        res.vendor_faults.append(f'{tag}: {rv[1]}')
        return None
    if isinstance(fn, str):
        res.compared.add(fn)
    if check_ret:
        res.eq(f'{tag}:ret', ro, rv)
    if bv:
        res.eq(f'{tag}:out', bo, bv)
    res.eq(f'{tag}:commands', len(oo['cmds']), len(ov['cmds']))
    for i, (a, b) in enumerate(zip(oo['cmds'], ov['cmds'])):
        res.eq(f'{tag}:command {i} registers', image_diff(a, b), {})
    res.eq(f'{tag}:ordered writes', oo['seq'], ov['seq'])
    res.eq(f'{tag}:bank', image_diff(oo['bank'], ov['bank']), {})
    res.eq(f'{tag}:clock and MIU words', (oo['clkword'], oo['miuword']), (ov['clkword'], ov['miuword']))
    res.eq(f'{tag}:clock calls', oo['clkops'], ov['clkops'])
    res.eq(f'{tag}:engine left draining / busy', oo['phase'], ov['phase'])
    res.eq(f'{tag}:engine registers read while busy, not more than the vendor', oo['busyreads'] <= ov['busyreads'], True)
    return ro


# ---- scenario helpers ----

VQ_ADDR = 0x21000000


def cfg_bytes(vq_bytes=0x20000, vq_addr=VQ_ADDR, hk=1, compat=1, miu=0, dither=0):
    return bytes([miu, dither]) + struct.pack('<IQ', vq_bytes, vq_addr) + bytes([hk, compat])


def buf_info(addr, w, h, pitch, fmt):
    return struct.pack('<QIIII', addr, w, h, pitch, fmt)


def pt(x, y):
    return struct.pack('<HH', x, y)


def pair_of(kos, regs=None, busy=20):
    return [make_env(k, busy, regs) for k in kos]


def opened(res, tag, kos, regs=None, busy=20, **cfg):
    p = pair_of(kos, regs, busy)
    both(res, f'{tag}:module init', p, '_DrvGeModuleInit', [])
    both(res, f'{tag}:init', p, 'MApi_GFX_Init', [Buf(cfg_bytes(**cfg))], check_ret=False)
    return p


def surfaces(res, tag, p, fmt=8, sfmt=None, dst=0x21100000, src=0x21200000, w=64, h=32, pitch=128,
             clip=(0, 0, 63, 31)):
    both(res, f'{tag}:dst', p, 'MApi_GFX_SetDstBufferInfo', [Buf(buf_info(dst, w, h, pitch, fmt)), 0])
    both(res, f'{tag}:src', p, 'MApi_GFX_SetSrcBufferInfo',
         [Buf(buf_info(src, w, h, pitch, fmt if sfmt is None else sfmt)), 0])
    both(res, f'{tag}:clip', p, 'MApi_GFX_SetClip', [Buf(pt(*clip[:2])), Buf(pt(*clip[2:]))])


def fill(x, y, w, h, fmt=8, c0=0x11223344, c1=0x55667788, flag=0):
    return Buf(struct.pack('<HHHHIIIII', x, y, w, h, 0, fmt, c0, c1, flag))


def line(x0, y0, x1, y1, fmt=8, c0=0x8040c020, c1=0x10204080, width=1, flag=0):
    return Buf(struct.pack('<HHHHIIIII', x0, y0, x1, y1, fmt, c0, c1, width, flag))


def blit_rect(src, dst):
    return Buf(struct.pack('<4H', *src) + struct.pack('<6H', *(tuple(dst) + (0,) * (6 - len(dst)))))


# ---- the suites ----

def numbers(text):
    import re
    return [int(x) for x in re.findall(rb'\d{6,}', text)]


def suite_module(res, kos, tag):
    p = pair_of(kos)
    both(res, f'{tag}:module init', p, '_DrvGeModuleInit', [])
    v, o = p
    res.eq(f'{tag}:devices', sorted((d['name'], d['devt'], d['class_name']) for d in o.devices.values()),
           sorted((d['name'], d['devt'], d['class_name']) for d in v.devices.values()))
    res.eq(f'{tag}:sysfs files', len(o.dev_files), len(v.dev_files))
    both(res, f'{tag}:irq number', p, 'MAPI_GE_GetIrqNum', [Buf(bytes(4))], check_ret=False)

    def attr_fn(off):
        return lambda env: env.ko.u32(env.dev_files[0][1] + off)

    def dev(env):
        return env.dev_files[0][0]

    for env in p:
        env.page = env.ko.alloc(bytes(4096))
    shown = [numbers(env.ko.read(env.page, env.call(attr_fn(8)(env), [dev(env), env.dev_files[0][1], env.page])))
             for env in p]
    res.eq(f'{tag}:geclk show', shown[1], shown[0])
    for text in (b'1 clk=320000000\n', b'bad\n', b'0 clk=0\n', b'3 clk=172800000'):
        for env in p:
            env.clk_ops.clear()
        rets = [env.call(attr_fn(12)(env), [dev(env), env.dev_files[0][1], env.ko.alloc(text + b'\0'), len(text)])
                for env in p]
        res.eq(f'{tag}:geclk store {text!r} ret', rets[1], rets[0])
        res.eq(f'{tag}:geclk store {text!r} clock', [(a, b, c) for a, b, c in p[1].clk_ops],
               [(a, b, c) for a, b, c in p[0].clk_ops])
        shown = [numbers(env.ko.read(env.page, env.call(attr_fn(8)(env), [dev(env), env.dev_files[0][1], env.page])))
                 for env in p]
        res.eq(f'{tag}:geclk show after {text!r}', shown[1], shown[0])
    up = [sorted(env.devices) for env in p]
    both(res, f'{tag}:module exit', p, 'DrvGeModuleExit', [], check_ret=False)
    # stock unregisters a platform driver it never registered and leaves mge + geclk; ours skips it and removes both
    res.decided(f'{tag}:exit platform driver unregister', 'skip unregistered platform driver',
                p[0].pdrv_unregs, p[1].pdrv_unregs, 1, 0)
    res.decided(f'{tag}:exit devices', 'remove geclk and mge on exit',
                (sorted(p[0].devices), len(p[0].dev_files)), (sorted(p[1].devices), len(p[1].dev_files)),
                (up[0], 1), ([], 0))
    # exit without init: stock still unregisters the unregistered platform driver; ours is a clean no-op
    p2 = pair_of(kos)
    both(res, f'{tag}:exit without init', p2, 'DrvGeModuleExit', [], check_ret=False)
    res.decided(f'{tag}:exit without init platform driver unregister', 'skip unregistered driver',
                p2[0].pdrv_unregs, p2[1].pdrv_unregs, 1, 0)


# every export with plain arguments, before MApi_GFX_Init
PRE_INIT = [
    ('MApi_GFX_SetSrcBufferInfo', lambda: [Buf(buf_info(0x21000000, 8, 8, 16, 8)), 0]),
    ('MApi_GFX_SetDstBufferInfo', lambda: [Buf(buf_info(0x21000000, 8, 8, 16, 8)), 0]),
    ('MApi_GFX_GetBufferInfo', lambda: [Buf(bytes(24)), Buf(bytes(24))]),
    ('MApi_GFX_SetClip', lambda: [Buf(pt(0, 0)), Buf(pt(7, 7))]),
    ('MApi_GFX_GetClip', lambda: [Buf(bytes(4)), Buf(bytes(4))]),
    ('MApi_GFX_SetSrcColorKey', lambda: [1, 0, 8, Buf(bytes(4)), Buf(bytes(4))]),
    ('MApi_GFX_SetDstColorKey', lambda: [1, 0, 8, Buf(bytes(4)), Buf(bytes(4))]),
    ('MApi_GFX_EnableDFBBlending', lambda: [1]), ('MApi_GFX_SetDFBBldFlags', lambda: [3]),
    ('MApi_GFX_SetDFBBldOP', lambda: [1, 0]), ('MApi_GFX_SetDFBBldConstColor', lambda: [0xff000000]),
    ('MApi_GFX_EnableAlphaBlending', lambda: [1]), ('MApi_GFX_SetAlphaSrcFrom', lambda: [1]),
    ('MApi_GFX_SetAlphaBlending', lambda: [2, 0x80]), ('MApi_GFX_SetAlpha', lambda: [1, 2, 1, 0x40]),
    ('MApi_GFX_SetAlphaCmp', lambda: [1, 1]), ('MApi_GFX_SetMirror', lambda: [1, 0]),
    ('MApi_GFX_SetDstMirror', lambda: [0, 1]), ('MApi_GFX_SetRotate', lambda: [1]),
    ('MApi_GFX_SetDC_CSC_FMT', lambda: [0, 0, 0, 1, 1]), ('MApi_GFX_SetDither', lambda: [1]),
    ('MApi_GFX_RectFill', lambda: [fill(0, 0, 4, 4)]), ('MApi_GFX_DrawLine', lambda: [line(0, 0, 4, 4)]),
    ('MApi_GFX_BitBlt', lambda: [blit_rect((0, 0, 4, 4), (0, 0, 4, 4)), 0]),
    ('MApi_GFX_BitBltEx', lambda: [blit_rect((0, 0, 4, 4), (0, 0, 4, 4)), 0, Buf(bytes(16))]),
    ('MApi_GFX_BitbltByTwoSourceBuffer', lambda: [Buf(buf_info(0x21000000, 8, 8, 16, 8)), Buf(bytes(24)), 0]),
    ('MApi_GFX_DrawOval', lambda: [Buf(bytes(20))]), ('MApi_GFX_FlushQueue', lambda: []),
    ('MApi_GFX_PowerOn', lambda: []), ('MApi_GFX_PowerOff', lambda: []), ('MApi_GFX_SetOnePixelMode', lambda: [1]),
    ('MApi_GFX_SetIntensity', lambda: [0, 8, Buf(bytes(4))]), ('MApi_GFX_GetIntensity', lambda: [0, Buf(bytes(4))]),
    ('MApi_GFX_SetROP2', lambda: [1, 3]), ('MApi_GFX_SetItalic', lambda: [1, 1, 2, 3]),
    ('MApi_GFX_SetPaletteOpt', lambda: [Buf(bytes(8)), 0, 1]),
    ('MApi_GFX_WriteProtect', lambda: [0, 0, 0x1000, 0, 0x2000, 0, 0]),
    ('MApi_GFX_SetConfig', lambda: [0, Buf(struct.pack('<II', 1, 16)), 8]),
    ('MApi_GFX_SetTAGID', lambda: [5]), ('MApi_GFX_GetTAGID', lambda: [Buf(bytes(2))]),
    ('MApi_GFX_SetNextTAGID', lambda: []), ('MApi_GFX_GetNextTAGID', lambda: [1]),
    ('MApi_GFX_WaitForTAGID', lambda: [3]), ('MApi_GFX_EnableVCmdQueue', lambda: [1]),
    ('MApi_GFX_SetVCmdBuffer', lambda: [VQ_ADDR, 0, 5]), ('MApi_GE_SetVCmd_R_Thread', lambda: [2]),
    ('MApi_GE_SetVCmd_W_Thread', lambda: [2]), ('MApi_GFX_SetAlpha_ARGB1555', lambda: [0x80]),
    ('MApi_GFX_GetAlpha_ARGB1555', lambda: [Buf(bytes(1))]), ('MApi_GFX_SetAlphaThr_ARGB1555', lambda: [1]),
    ('MApi_GFX_GetAlphaThr_ARGB1555', lambda: [Buf(bytes(1))]), ('MApi_GFX_SetScallingCoeff', lambda: [400]),
    ('MApi_GFX_GetScallingCoeff', lambda: [Buf(bytes(2))]), ('MApi_GFX_SetTLBMode', lambda: [1]),
    ('MApi_GFX_SetTLBBaseADDR', lambda: [0x1000, 0, 0x2000, 0]), ('MApi_GFX_SetTLBFlushTable', lambda: [1]),
    ('MApi_GFX_SetTLBTag', lambda: [1]), ('MApi_GFX_GetGECaps', lambda: [2, Buf(bytes(4)), 2]),
    ('MApi_GFX_GetAlignCaps', lambda: [Buf(bytes(16))]), ('MApi_GFX_QueryDFBBldCaps', lambda: [Buf(bytes(2))]),
    ('MApi_GFX_GetInfo', lambda: [Buf(bytes(0x124))]), ('MApi_GFX_GetStatus', lambda: [Buf(bytes(1))]),
    ('MApi_GE_SupportInterrupt', lambda: []), ('MAPI_GE_GetIrqNum', lambda: [Buf(bytes(4))]),
    ('MApi_GE_EnableInterrupt', lambda: []), ('MApi_GE_DisableInterrupt', lambda: []),
    ('MApi_GE_ClearInterrupt', lambda: []), ('MApi_GE_TagIsFinish', lambda: [1]),
    ('MApi_GFX_SetStrBltSckType', lambda: [1, Buf(bytes(4))]),
    ('MApi_GFX_GetConfig', lambda: [0, Buf(bytes(16)), 16]),
    ('MApi_GFX_BeginDraw', lambda: []), ('MApi_GFX_EndDraw', lambda: []),
    ('MApi_GFX_Line_Pattern_Reset', lambda: []), ('MApi_GFX_Set_Line_Pattern', lambda: [1, 0x15, 1]),
    ('MApi_GFX_SetDbgLevel', lambda: [1]), ('MApi_GFX_SetHK', lambda: [1]), ('MApi_GFX_GetHK', lambda: [Buf(bytes(1))]),
    ('MApi_GE_Exit', lambda: []),
]
VOID_RET = {'MApi_GFX_Init', 'MApi_GE_Exit', 'MApi_GFX_SetDbgLevel', 'DrvGeModuleExit'}
U16_RET = {'MApi_GFX_SetNextTAGID', 'MApi_GFX_GetNextTAGID'}


def call_both(res, tag, p, fn, args):
    mask = 0xFFFF if fn in U16_RET else 0xFFFFFFFF
    return both(res, f'{tag}:{fn}', p, fn, args, ret_mask=mask, check_ret=fn not in VOID_RET)


PRE_INIT_STOCK_FAULTS = {
    'MApi_GE_SupportInterrupt', 'MApi_GE_TagIsFinish', 'MApi_GFX_BeginDraw', 'MApi_GFX_EndDraw',
    'MApi_GFX_Line_Pattern_Reset', 'MApi_GFX_Set_Line_Pattern', 'MApi_GFX_SetDbgLevel',
    'MApi_GFX_SetHK', 'MApi_GFX_GetHK', 'MApi_GE_Exit',
}


def check_stock_faults(res, tag, p, fn, args, why):
    """Decided guard: stock faults reading address 0; ours refuses with 0x104 (or clean void)
    and touches nothing."""
    v, o = p
    pre_bank = o.engine.image()
    pre_bufs = [a.data[:a.back] for a in args if isinstance(a, Buf)]
    for env in (v, o):
        reset_obs(env)
    try:
        run_call(v, fn, args)
        v_state = 'no-fault'
    except RuntimeError as x:
        v_state = 'fault' if 'UC_ERR_READ_UNMAPPED' in str(x) else str(x)[:80]
    try:
        ro, bo = run_call(o, fn, args)
        oo = observe(o)
        o_ret = 'void' if fn in VOID_RET else ro
        o_clean = (image_diff(oo['bank'], pre_bank) == {} and oo['cmds'] == [] and oo['seq'] == [] and
                   oo['clkops'] == [] and bo == pre_bufs)
        o_state = (o_ret, o_clean)
    except RuntimeError as x:
        o_state = ('fault', str(x)[:80])
    want_ours = ('void' if fn in VOID_RET else 0x104, True)
    res.decided(f'{tag}:{fn}', why, v_state, o_state, 'fault', want_ours)


def suite_pre_init(res, kos, tag):
    for fn, args in PRE_INIT:
        p = pair_of(kos)
        both(res, f'{tag}:module init', p, '_DrvGeModuleInit', [])
        if fn in PRE_INIT_STOCK_FAULTS:
            check_stock_faults(res, tag, p, fn, args(), '0x104 before init where stock faults')
        else:
            call_both(res, f'{tag}', p, fn, args())


def suite_after_exit(res, kos, tag):
    """After MApi_GE_Exit (and after Exit + GetConfig): stock dereferences NULL; ours refuses with 0x104."""
    pre_map = dict(PRE_INIT)
    for fn in sorted(PRE_INIT_STOCK_FAULTS):
        p = opened(res, f'{tag}:exit {fn}', kos)
        both(res, f'{tag}:exit {fn}:exit', p, 'MApi_GE_Exit', [], check_ret=False)
        check_stock_faults(res, f'{tag}:after exit', p, fn, pre_map[fn](),
                           '0x104 after exit where stock faults')
    post_getcfg = [
        ('MApi_GFX_RectFill', lambda: [fill(0, 0, 4, 4)]),
        ('MApi_GFX_DrawLine', lambda: [line(0, 0, 4, 4)]),
        ('MApi_GFX_BitBlt', lambda: [blit_rect((0, 0, 4, 4), (0, 0, 4, 4)), 0]),
        ('MApi_GFX_BitBltEx', lambda: [blit_rect((0, 0, 4, 4), (0, 0, 4, 4)), 0, Buf(bytes(16))]),
        ('MApi_GFX_BitbltByTwoSourceBuffer', lambda: [Buf(buf_info(0x21000000, 8, 8, 16, 8)), Buf(bytes(24)), 0]),
        ('MApi_GFX_DrawOval', lambda: [Buf(struct.pack('<4HIII', 10, 4, 20, 12, 8, 0x80402010, 1))]),
        ('MApi_GFX_FlushQueue', lambda: []),
        ('MApi_GFX_BeginDraw', lambda: []),
        ('MApi_GE_TagIsFinish', lambda: [1]),
    ]
    for fn, mk in post_getcfg:
        p = opened(res, f'{tag}:exit+getcfg {fn}', kos)
        both(res, f'{tag}:exit+getcfg {fn}:exit', p, 'MApi_GE_Exit', [], check_ret=False)
        both(res, f'{tag}:exit+getcfg {fn}:getcfg', p, 'MApi_GFX_GetConfig', [0, Buf(bytes(16)), 16])
        check_stock_faults(res, f'{tag}:after exit+GetConfig', p, fn, mk(),
                           '0x104 after exit+GetConfig where stock faults')


def suite_init(res, kos, tag):
    for name, regs, cfg in (
            ('queue 128K', None, {}),
            ('queue 8K', None, {'vq_bytes': 0x2000}),
            ('queue 4K (not enabled)', None, {'vq_bytes': 0x1000}),
            ('queue 1M at MIU1', None, {'vq_bytes': 0x100000, 'vq_addr': 0x80400000}),
            ('queue at MIU2', None, {'vq_addr': 0xC0100000}),
            ('queue already on', {R_CFG: 0x0003, 0x2a: 0x0004}, {}),
            ('engine state left', {0x00: 0x4001, 0x10: 0x0005, 0x11: 0x1234, 0x34: 0x0808, 0x59: 0x0041,
                                   0x1e: 0x00e0, 0x62: 0x0100, R_TH: 0x0044}, {}),
            ('not compatible, no hk', None, {'compat': 0, 'hk': 0}),
            ('engine busy', None, {}),
    ):
        busy = 200 if name == 'engine busy' else 20
        t = f'{tag}:{name}'
        p = opened(res, t, kos, regs, busy, **cfg)
        both(res, f'{t}:init again', p, 'MApi_GFX_Init', [Buf(cfg_bytes(**cfg))], check_ret=False)
        both(res, f'{t}:config', p, 'MApi_GFX_GetConfig', [0, Buf(bytes(16)), 16])
        both(res, f'{t}:config bad length', p, 'MApi_GFX_GetConfig', [0, Buf(bytes(16)), 15])
        both(res, f'{t}:config bad type', p, 'MApi_GFX_GetConfig', [1, Buf(bytes(16)), 16])
        both(res, f'{t}:exit', p, 'MApi_GE_Exit', [], check_ret=False)
        both(res, f'{t}:config after exit', p, 'MApi_GFX_GetConfig', [0, Buf(bytes(16)), 16])
        both(res, f'{t}:re-init', p, 'MApi_GFX_Init', [Buf(cfg_bytes(vq_bytes=0x4000))], check_ret=False)
        both(res, f'{t}:fill after re-init', p, 'MApi_GFX_RectFill', [fill(0, 0, 4, 4)])


def suite_fill_line(res, kos, tag):
    for fmt in (8, 9, 0xa, 0xf, 0x10, 0x11, 0x1f, 4, 6, 7, 0xe, 0x1d, 0xc, 3):
        t = f'{tag}:fmt {fmt:#x}'
        p = opened(res, t, kos)
        surfaces(res, t, p, fmt=fmt)
        for flag in (0, 1, 2, 3):
            call_both(res, f'{t}:fill flag {flag}', p, 'MApi_GFX_RectFill',
                      [fill(2, 3, 10, 8, fmt, 0x80ff4020, 0x10204080, flag)])
        for i, (c0, c1) in enumerate(((0x5a3c8e17, 0xa5c371e8), (0x0006a1b2, 0x0019c4d3), (0x00113355, 0x00080000))):
            call_both(res, f'{t}:fill colours {i}', p, 'MApi_GFX_RectFill', [fill(2, 3, 10, 8, fmt, c0, c1, 3)])
            call_both(res, f'{t}:line colours {i}', p, 'MApi_GFX_DrawLine', [line(1, 2, 30, 9, fmt, c0, c1, 1, 1)])
            for side in ('Src', 'Dst'):
                call_both(res, f'{t}:{side} key colours {i}', p, f'MApi_GFX_Set{side}ColorKey',
                          [1, i, fmt, Buf(struct.pack('<I', c0)), Buf(struct.pack('<I', c1))])
            call_both(res, f'{t}:intensity colours {i}', p, 'MApi_GFX_SetIntensity', [i, fmt, Buf(struct.pack('<I', c0))])
            call_both(res, f'{t}:keyed fill {i}', p, 'MApi_GFX_RectFill', [fill(2, 3, 10, 8, fmt, c0, c1, 0)])
        call_both(res, f'{t}:line', p, 'MApi_GFX_DrawLine', [line(1, 2, 30, 9, fmt, 0x80ff4020, 0x00102030)])
        call_both(res, f'{t}:line gradient', p, 'MApi_GFX_DrawLine',
                  [line(1, 2, 30, 9, fmt, 0x80ff4020, 0x00102030, 1, 1)])
    p = opened(res, f'{tag}:geometry', kos)
    surfaces(res, f'{tag}:geometry', p)
    for i, (x, y, w, h, flag) in enumerate(((0, 0, 1, 1, 3), (60, 30, 10, 10, 0), (70, 0, 4, 4, 0),
                                            (0, 40, 4, 4, 0), (5, 5, 0, 4, 0), (5, 5, 4, 0, 0),
                                            (0, 0, 64, 32, 3), (63, 31, 1, 1, 1), (10, 0, 1, 20, 2))):
        call_both(res, f'{tag}:fill {i}', p, 'MApi_GFX_RectFill', [fill(x, y, w, h, 8, 0x01020304, 0xf0e0d0c0, flag)])
    for i, (x0, y0, x1, y1, w) in enumerate(((0, 0, 63, 31, 1), (2, 30, 60, 3, 3), (0, 0, 64, 32, 1),
                                             (5, 5, 5, 20, 1), (20, 5, 5, 5, 2), (5, 5, 5, 5, 1), (40, 1, 1, 30, 0),
                                             (1, 30, 40, 1, 1), (100, 100, 120, 110, 1), (100, 100, 120, 110, 2),
                                             (0, 1, 1, 0, 1), (3, 0, 0, 2, 1))):
        call_both(res, f'{tag}:line {i}', p, 'MApi_GFX_DrawLine', [line(x0, y0, x1, y1, 8, 0xff000000, 0x00ffffff, w, 1)])


def suite_blit(res, kos, tag):
    def run(t, regs=None, cfg=None, setup=(), calls=(), fmt=8, sfmt=None, same=False):
        p = opened(res, t, kos, regs, **(cfg or {}))
        surfaces(res, t, p, fmt=fmt, sfmt=sfmt, src=0x21100000 if same else 0x21200000)
        for fn, args in setup:
            call_both(res, f'{t}:{fn}', p, fn, args)
        for i, (fn, args) in enumerate(calls):
            call_both(res, f'{t}:{i} {fn}', p, fn, args)
        return p

    plain = [('MApi_GFX_BitBlt', [blit_rect((0, 0, 16, 8), (4, 4, 16, 8)), 0])]
    run(f'{tag}:plain', calls=plain + [('MApi_GFX_BitBlt', [blit_rect((0, 0, 16, 8), (4, 4, 17, 8)), 0])])
    run(f'{tag}:overlap', same=True, calls=[
        ('MApi_GFX_BitBlt', [blit_rect((4, 4, 16, 8), (0, 0, 16, 8)), 0]),
        ('MApi_GFX_BitBlt', [blit_rect((0, 0, 16, 8), (4, 4, 16, 8)), 0]),
        ('MApi_GFX_BitBlt', [blit_rect((0, 0, 8, 8), (30, 20, 8, 8)), 0])])
    for d in ((8, 4), (32, 16), (2, 1), (1, 1), (60, 30), (16, 8), (4, 32)):
        run(f'{tag}:stretch to {d}', calls=[('MApi_GFX_BitBlt', [blit_rect((0, 0, 16, 8), (1, 2) + d), 1])])
    for compat in (0, 1):
        run(f'{tag}:shrink past 1/32 compat {compat}', cfg={'compat': compat},
            calls=[('MApi_GFX_BitBlt', [blit_rect((0, 0, 64, 32), (1, 1, 1, 1)), 1]),
                   ('MApi_GFX_BitBlt', [blit_rect((0, 0, 64, 2), (1, 1, 2, 2)), 1])])
    for coeff in (1, 250, 999, 0, 1200):
        run(f'{tag}:coefficient {coeff}', setup=[('MApi_GFX_SetScallingCoeff', [coeff]),
                                                 ('MApi_GFX_GetScallingCoeff', [Buf(bytes(2))])],
            calls=[('MApi_GFX_BitBlt', [blit_rect((0, 0, 16, 8), (1, 2, 40, 13)), 1]),
                   ('MApi_GFX_BitBlt', [blit_rect((0, 0, 50, 30), (1, 2, 11, 7)), 1])])
    run(f'{tag}:own steps', calls=[
        ('MApi_GFX_BitBltEx', [blit_rect((0, 0, 16, 8), (4, 4, 8, 4)), 1, Buf(struct.pack('<4I', 0x2000, 0x2000, 0x100, 0x1100))]),
        ('MApi_GFX_BitBltEx', [blit_rect((0, 0, 16, 8), (4, 4, 8, 4)), 0, Buf(struct.pack('<4I', 0x2000, 0, 5, 6))]),
        ('MApi_GFX_BitBltEx', [blit_rect((0, 0, 16, 8), (4, 4, 16, 8)), 0, Buf(struct.pack('<4I', 0x1000, 0x1000, 0, 0))]),
        ('MApi_GFX_BitBltEx', [blit_rect((0, 0, 16, 8), (4, 4, 8, 4)), 1, Buf(struct.pack('<4I', 0x1ffff, 0x18000, 0x1fff, 0))])])
    for mx, my in ((1, 0), (0, 1), (1, 1)):
        run(f'{tag}:mirror {mx}{my}', setup=[('MApi_GFX_SetMirror', [mx, my])], calls=plain + [
            ('MApi_GFX_BitBlt', [blit_rect((0, 0, 16, 8), (4, 4, 32, 16)), 1])])
        run(f'{tag}:dst mirror {mx}{my}', setup=[('MApi_GFX_SetDstMirror', [mx, my])], calls=plain + [
            ('MApi_GFX_BitBlt', [blit_rect((0, 0, 16, 8), (4, 4, 32, 16)), 1])])
    for angle in (1, 2, 3, 4):
        run(f'{tag}:rotate {angle}', setup=[('MApi_GFX_SetRotate', [angle])], calls=plain + [
            ('MApi_GFX_BitBlt', [blit_rect((0, 0, 16, 8), (70, 40, 8, 16)), 0]),
            ('MApi_GFX_BitBlt', [blit_rect((0, 0, 16, 8), (4, 4, 32, 16)), 1])])
    run(f'{tag}:rotate and mirror', setup=[('MApi_GFX_SetRotate', [1]), ('MApi_GFX_SetMirror', [1, 0])], calls=plain)
    run(f'{tag}:outside clip', calls=[('MApi_GFX_BitBlt', [blit_rect((0, 0, 16, 8), (80, 40, 16, 8)), 0]),
                                      ('MApi_GFX_BitBlt', [blit_rect((0, 0, 0, 8), (4, 4, 0, 8)), 0])])
    run(f'{tag}:formats differ', fmt=0xf, sfmt=9, setup=[('MApi_GFX_SetDither', [1])], calls=plain)
    run(f'{tag}:formats 1555 pair', fmt=0xc, sfmt=9, setup=[('MApi_GFX_SetDither', [1])], calls=plain)
    run(f'{tag}:same format dither', fmt=8, setup=[('MApi_GFX_SetDither', [1])], calls=plain)
    pal = Buf(b''.join(struct.pack('<I', 0x11000000 * (i & 0xf) + 0x010203 * i) for i in range(8)))
    run(f'{tag}:indexed source', fmt=8, sfmt=4, setup=[('MApi_GFX_SetPaletteOpt', [pal, 2, 9])],
        calls=plain + plain + [('MApi_GFX_SetPaletteOpt', [pal, 250, 257])] + plain +
        [('MApi_GFX_SetHK', [0])] + plain + plain + [('MApi_GFX_GetHK', [Buf(bytes(1))]), ('MApi_GFX_SetHK', [1])] + plain)
    run(f'{tag}:indexed both', fmt=4, sfmt=4, setup=[('MApi_GFX_SetPaletteOpt', [pal, 0, 7])], calls=plain)
    # trapezoids: drawflag 4 (row-wise) and 8 (column-wise), with scaling (1) and parallelograms without it
    traps = [((0, 0, 16, 8), (4, 2, 2, 12, 10, 6), 5), ((0, 0, 16, 8), (4, 2, 8, 12, 10, 14), 5),
             ((0, 0, 16, 8), (20, 2, 6, 6, 10, 4), 9), ((0, 0, 16, 8), (20, 8, 6, 2, 4, 10), 9),
             ((0, 0, 16, 8), (4, 2, 2, 2, 10, 6), 5), ((0, 0, 16, 8), (4, 2, 2, 12, 0, 6), 5),
             ((0, 0, 16, 8), (90, 50, 92, 60, 4, 4), 5),
             ((0, 0, 11, 8), (4, 2, 2, 12, 10, 10), 4), ((0, 10, 16, 8), (20, 2, 6, 6, 7, 7), 8),
             ((0, 0, 4, 2), (30, 20, 10, 3, 2, 3), 9), ((0, 0, 16, 8), (40, 1, 45, 30, 3, 20), 5),
             ((0, 0, 16, 8), (4, 2, 2, 12, 10, 6), 13)]
    for i, (s, tr, fl) in enumerate(traps):
        run(f'{tag}:trapezoid {i}', calls=[('MApi_GFX_BitBlt', [blit_rect(s, tr), fl])])
        run(f'{tag}:trapezoid {i} mirrored', setup=[('MApi_GFX_SetMirror', [1, 1])],
            calls=[('MApi_GFX_BitBlt', [blit_rect(s, tr), fl])])
    # unstretched trapezoid blits where strips need scaling: stock returns 1, ours fails (0, 0 cmds)
    trap_noscale = [
        ('row mismatch', False, False, (0, 0, 16, 8), (4, 2, 2, 12, 10, 6), 4, 0),
        ('row mismatch mirrored', False, True, (0, 0, 16, 8), (4, 2, 2, 12, 10, 6), 4, 0),
        ('col mismatch', False, False, (0, 10, 16, 8), (20, 2, 6, 6, 10, 4), 8, 0),
        ('col mismatch mirrored', False, True, (0, 0, 16, 8), (20, 2, 6, 6, 10, 4), 8, 0),
        ('row partial match', False, False, (0, 0, 11, 8), (4, 2, 2, 12, 10, 6), 4, 2),
        ('col partial match mirrored', False, True, (0, 0, 16, 8), (20, 2, 6, 6, 7, 4), 8, 4),
        ('no-overlap right', True, False, (40, 0, 4, 4), (4, 2, 2, 12, 10, 6), 4, 0),
        ('no-overlap top', True, False, (0, 0, 8, 4), (4, 2, 2, 12, 10, 6), 4, 2),
    ]
    for cname, same, mir, s, tr, fl, stock_cmds in trap_noscale:
        t = f'{tag}:trapezoid no-scale {cname}'
        p = opened(res, t, kos)
        surfaces(res, t, p, src=0x21100000 if same else 0x21200000)
        if mir:
            call_both(res, f'{t}:mirror', p, 'MApi_GFX_SetMirror', [1, 1])
        outs = []
        for env in p:
            reset_obs(env)
            r, _ = run_call(env, 'MApi_GFX_BitBlt', [blit_rect(s, tr), fl])
            outs.append((r, len(env.engine.triggers)))
        res.decided(t, 'trapezoid needing scale without scale bit fails',
                    outs[0], outs[1], (1, stock_cmds), (0, 0))
    run(f'{tag}:trapezoid own steps', calls=[
        ('MApi_GFX_BitBltEx', [blit_rect((0, 0, 16, 8), (4, 2, 2, 12, 10, 6)), 5, Buf(struct.pack('<4I', 0x3000, 0x900, 0, 0))]),
        ('MApi_GFX_BitBltEx', [blit_rect((0, 0, 16, 8), (20, 2, 6, 6, 10, 4)), 9, Buf(struct.pack('<4I', 0x3000, 0x900, 7, 9))])])
    run(f'{tag}:trapezoid overlap', same=True, calls=[
        ('MApi_GFX_BitBlt', [blit_rect((0, 0, 16, 16), (4, 2, 2, 12, 10, 6)), 4]),
        ('MApi_GFX_BitBlt', [blit_rect((40, 0, 11, 4), (4, 2, 2, 12, 10, 10)), 4])])
    run(f'{tag}:two sources', calls=[
        ('MApi_GFX_BitbltByTwoSourceBuffer', [Buf(buf_info(0x21300000, 64, 32, 128, 8)),
                                              Buf(struct.pack('<12H', 0, 0, 8, 8, 2, 2, 8, 8, 4, 4, 8, 8)), 1])])
    for i, (x, y, w, h, lw) in enumerate(((10, 4, 30, 20, 0), (10, 4, 31, 21, 1), (0, 0, 6, 4, 0),
                                          (50, 20, 40, 30, 2), (2, 2, 3, 3, 0))):
        run(f'{tag}:oval {i}', calls=[('MApi_GFX_DrawOval', [Buf(struct.pack('<4HIII', x, y, w, h, 8, 0x80402010, lw))])])


def suite_state(res, kos, tag):
    """Each recorded setter, then a fill and a blit that apply it."""
    k = lambda v: Buf(struct.pack('<I', v))
    after = [('MApi_GFX_RectFill', [fill(2, 3, 10, 8)]),
             ('MApi_GFX_BitBlt', [blit_rect((0, 0, 16, 8), (4, 4, 16, 8)), 0])]
    cases = [
        ('dfb', [('MApi_GFX_EnableDFBBlending', [1]), ('MApi_GFX_SetDFBBldOP', [3, 10]),
                 ('MApi_GFX_SetDFBBldFlags', [0x3ff]), ('MApi_GFX_SetDFBBldConstColor', [0x80c04020])]),
        ('dfb wide ops', [('MApi_GFX_SetDFBBldOP', [0x13, 0x1f]), ('MApi_GFX_EnableDFBBlending', [0])]),
        ('alpha', [('MApi_GFX_EnableAlphaBlending', [1]), ('MApi_GFX_SetAlphaSrcFrom', [5]),
                   ('MApi_GFX_SetAlphaBlending', [6, 0x33])]),
    ] + [(f'alpha coef {c}', [('MApi_GFX_SetAlpha', [1, c, c, 0x10 + c])]) for c in range(0, 17, 1)] + [
        ('alpha off', [('MApi_GFX_SetAlpha', [0, 3, 2, 0x44])]),
        ('alpha bad from', [('MApi_GFX_SetAlpha', [1, 3, 16, 0x44])]),
    ] + [(f'key {side} op {op} on {on}', [(f'MApi_GFX_Set{side}ColorKey', [on, op, fmt, k(0x80402010), k(0xff8040c0)])])
         for side in ('Src', 'Dst') for op in range(7) for on in (1, 0) for fmt in (8,)] + [
        (f'key fmt {fmt:#x}', [('MApi_GFX_SetSrcColorKey', [1, 0, fmt, k(0x8a4b2c1d), k(0x00f0e0d0)]),
                               ('MApi_GFX_SetDstColorKey', [1, 1, fmt, k(0x8a4b2c1d), k(0x00f0e0d0)])])
        for fmt in (8, 0x10, 9, 0x11, 0xa, 0x1f, 0xf, 4, 7, 6, 0xe, 0x1d)] + [
        ('key null', [('MApi_GFX_SetSrcColorKey', [1, 0, 8, 0, k(1)])]),
        ('acmp', [('MApi_GFX_SetAlphaCmp', [1, 1])]), ('acmp off', [('MApi_GFX_SetAlphaCmp', [0, 0])]),
        ('acmp bad', [('MApi_GFX_SetAlphaCmp', [1, 2])]),
        ('csc', [('MApi_GFX_SetDC_CSC_FMT', [1, 1, 1, 2, 3])]), ('csc bad', [('MApi_GFX_SetDC_CSC_FMT', [1, 1, 1, 4, 3])]),
        ('csc bad mode', [('MApi_GFX_SetDC_CSC_FMT', [2, 0, 0, 0, 0])]),
        ('stretch key', [('MApi_GFX_SetStrBltSckType', [2, k(0x12345678)])]),
        ('stretch key bad', [('MApi_GFX_SetStrBltSckType', [3, k(0x12345678)])]),
        ('dither', [('MApi_GFX_SetDither', [1])]), ('dither off', [('MApi_GFX_SetDither', [0])]),
        ('clip', [('MApi_GFX_SetClip', [Buf(pt(3, 2)), Buf(pt(40, 20))])]),
        ('clip null', [('MApi_GFX_SetClip', [0, Buf(pt(40, 20))])]),
        ('buffers MIU1', [('MApi_GFX_SetDstBufferInfo', [Buf(buf_info(0x80100000, 8, 8, 64, 8)), 0]),
                          ('MApi_GFX_SetSrcBufferInfo', [Buf(buf_info(0xC0100000, 8, 8, 64, 8)), 0])]),
        ('buffers misaligned', [('MApi_GFX_SetDstBufferInfo', [Buf(buf_info(0x21100001, 8, 8, 64, 8)), 0]),
                                ('MApi_GFX_SetSrcBufferInfo', [Buf(buf_info(0x21100002, 8, 8, 63, 0xf)), 0])]),
        ('buffers bad format', [('MApi_GFX_SetDstBufferInfo', [Buf(buf_info(0x21100000, 8, 8, 64, 3)), 0]),
                                ('MApi_GFX_SetSrcBufferInfo', [Buf(buf_info(0x21100000, 8, 8, 64, 0xc)), 0x01000000])]),
        ('buffers null', [('MApi_GFX_SetDstBufferInfo', [0, 0])]),
        ('buffers high', [('MApi_GFX_SetDstBufferInfo', [Buf(buf_info(0x1_2010_0000, 8, 8, 64, 8)), 0])]),
    ]
    for name, setup in cases:
        t = f'{tag}:{name}'
        p = opened(res, t, kos)
        surfaces(res, t, p)
        for fn, args in setup:
            call_both(res, f'{t}', p, fn, args)
        both(res, f'{t}:buffer info', p, 'MApi_GFX_GetBufferInfo', [Buf(bytes(24)), Buf(bytes(24))])
        both(res, f'{t}:clip info', p, 'MApi_GFX_GetClip', [Buf(bytes(4)), Buf(bytes(4))])
        for fn, args in after:
            call_both(res, f'{t}', p, fn, args)
    # the record is cleared by a draw: a second draw applies nothing
    p = opened(res, f'{tag}:record cleared', kos)
    surfaces(res, f'{tag}:record cleared', p)
    call_both(res, f'{tag}:record cleared', p, 'MApi_GFX_SetDFBBldConstColor', [0x11223344])
    for fn, args in after + after:
        call_both(res, f'{tag}:record cleared', p, fn, args)


def suite_engine(res, kos, tag):
    p = opened(res, tag, kos)
    surfaces(res, tag, p)
    calls = [
        ('MApi_GFX_FlushQueue', []), ('MApi_GFX_PowerOff', []), ('MApi_GFX_PowerOn', []),
        ('MApi_GFX_SetOnePixelMode', [1]), ('MApi_GFX_SetOnePixelMode', [0]),
        ('MApi_GFX_SetIntensity', [3, 8, Buf(struct.pack('<I', 0x80402010))]),
        ('MApi_GFX_SetIntensity', [15, 0x1f, Buf(struct.pack('<I', 0x80402010))]),
        ('MApi_GFX_SetIntensity', [16, 8, Buf(struct.pack('<I', 0x80402010))]),
        ('MApi_GFX_SetIntensity', [1, 8, 0]),
        ('MApi_GFX_GetIntensity', [3, Buf(bytes(4))]), ('MApi_GFX_GetIntensity', [15, Buf(bytes(4))]),
        ('MApi_GFX_GetIntensity', [16, Buf(b'\xaa' * 4)]), ('MApi_GFX_GetIntensity', [1, 0]),
        ('MApi_GFX_SetROP2', [1, 6]), ('MApi_GFX_SetROP2', [1, 16]), ('MApi_GFX_SetROP2', [0, 2]),
        ('MApi_GFX_Line_Pattern_Reset', []), ('MApi_GFX_Set_Line_Pattern', [1, 0x2a, 3]),
        ('MApi_GFX_Set_Line_Pattern', [1, 0xff, 7]), ('MApi_GFX_Line_Pattern_Reset', []),
        ('MApi_GFX_Set_Line_Pattern', [0, 0x2a, 3]),
        ('MApi_GFX_SetItalic', [1, 3, 5, 0x27]), ('MApi_GFX_SetItalic', [0, 0xff, 0x80, 1]),
        ('MApi_GFX_WriteProtect', [0, 0, 0x21000000, 0, 0x21100000, 0, 0]),
        ('MApi_GFX_WriteProtect', [1, 0, 0x81000000, 0, 0x81100000, 0, 1]),
        ('MApi_GFX_WriteProtect', [2, 0, 0x1000, 0, 0x2000, 0, 1]),
        ('MApi_GFX_WriteProtect', [3, 0, 0x1000, 0, 0x2000, 0, 1]),
        ('MApi_GFX_WriteProtect', [0, 0, 0x3000, 0, 0x2000, 0, 0]),
        ('MApi_GFX_WriteProtect', [0, 0, 0x1000, 0, 0x2000, 0, 2]),
        ('MApi_GFX_WriteProtect', [1, 0, 0x1000, 0, 0x2000, 0, 0xff]),
        ('MApi_GFX_SetConfig', [0, Buf(struct.pack('<II', 1, 16)), 8]),
        ('MApi_GFX_SetConfig', [0, Buf(struct.pack('<II', 0, 40)), 8]),
        ('MApi_GFX_SetConfig', [0, Buf(struct.pack('<II', 1, 16)), 4]),
        ('MApi_GFX_SetConfig', [1, Buf(struct.pack('<II', 1, 16)), 8]),
        ('MApi_GFX_SetAlpha_ARGB1555', [0x40]), ('MApi_GFX_GetAlpha_ARGB1555', [Buf(bytes(1))]),
        ('MApi_GFX_SetAlpha_ARGB1555', [0x03]), ('MApi_GFX_GetAlpha_ARGB1555', [Buf(bytes(1))]),
        ('MApi_GFX_GetAlpha_ARGB1555', [0]),
        ('MApi_GFX_SetAlphaThr_ARGB1555', [0x7f]), ('MApi_GFX_GetAlphaThr_ARGB1555', [Buf(bytes(1))]),
        ('MApi_GFX_GetAlphaThr_ARGB1555', [0]),
        ('MApi_GFX_SetScallingCoeff', [0]), ('MApi_GFX_GetScallingCoeff', [Buf(bytes(2))]),
        ('MApi_GFX_SetScallingCoeff', [999]), ('MApi_GFX_GetScallingCoeff', [Buf(bytes(2))]),
        ('MApi_GFX_SetScallingCoeff', [1000]), ('MApi_GFX_GetScallingCoeff', [Buf(bytes(2))]),
        ('MApi_GFX_SetTLBMode', [3]), ('MApi_GFX_SetTLBBaseADDR', [0x1000, 0, 0x2000, 0]),
        ('MApi_GFX_SetTLBFlushTable', [1]), ('MApi_GFX_SetTLBTag', [7]),
        ('MApi_GFX_RectFill', [fill(2, 3, 10, 8)]), ('MApi_GFX_SetTLBFlushTable', [0]),
        ('MApi_GFX_SetDbgLevel', [3]), ('MApi_GFX_SetHK', [0]), ('MApi_GFX_GetHK', [Buf(bytes(1))]),
        ('MApi_GFX_SetHK', [1]), ('MApi_GFX_GetHK', [Buf(bytes(1))]),
        ('MApi_GFX_BeginDraw', []), ('MApi_GFX_BeginDraw', []), ('MApi_GFX_RectFill', [fill(2, 3, 10, 8)]),
        ('MApi_GFX_EndDraw', []), ('MApi_GFX_EndDraw', []), ('MApi_GFX_EndDraw', []),
        ('MApi_GFX_GetStatus', [Buf(bytes(1))]),
        ('MApi_GFX_GetInfo', [Buf(bytes(0x124))]), ('MApi_GFX_GetInfo', [0]),
        ('MApi_GFX_QueryDFBBldCaps', [Buf(b'\xaa' * 4)]), ('MApi_GFX_QueryDFBBldCaps', [0]),
    ]
    for cap in range(6):
        for size in (0, 1, 2, 3, 4, 14, 16):
            calls.append(('MApi_GFX_GetGECaps', [cap, Buf(b'\xaa' * 16), size]))
    calls.append(('MApi_GFX_GetGECaps', [0, 0, 3]))
    for fmt in (0, 2, 4, 6, 8, 0xa, 0xc, 0xe, 0xf, 0x10, 0x11, 0x1d, 0x1e, 0x1f, 3, 0x20):
        for side in (0, 1):
            for kind in (0, 1, 2):
                calls.append(('MApi_GFX_GetAlignCaps', [Buf(struct.pack('<III', fmt, side, kind) + b'\xaa' * 4)]))
    for i, (fn, args) in enumerate(calls):
        call_both(res, f'{tag}:{i}', p, fn, args)
    # waits right after a command: the engine is still busy when each of these starts
    draw = ('MApi_GFX_RectFill', [fill(2, 3, 10, 8)])
    blit = ('MApi_GFX_BitBlt', [blit_rect((0, 0, 16, 8), (4, 4, 16, 8)), 0])
    for i, step in enumerate((
            draw, ('MApi_GFX_FlushQueue', []), draw, ('MApi_GFX_PowerOff', []), ('MApi_GFX_PowerOn', []),
            draw, ('MApi_GE_SetVCmd_R_Thread', [3]), blit, ('MApi_GFX_EnableVCmdQueue', [1]),
            draw, ('MApi_GFX_SetStrBltSckType', [1, Buf(struct.pack('<I', 0x00ff00ff))]), blit,
            blit, ('MApi_GE_TagIsFinish', [2]),
            draw, ('MApi_GFX_SetNextTAGID', []), ('MApi_GE_TagIsFinish', [2]),
            ('MApi_GFX_BitBlt', [blit_rect((0, 0, 16, 8), (4, 2, 2, 12, 10, 6)), 5]), ('MApi_GFX_FlushQueue', []),
            ('MApi_GFX_DrawOval', [Buf(struct.pack('<4HIII', 10, 4, 30, 20, 8, 0x80402010, 1))]),
            ('MApi_GFX_GetInfo', [Buf(bytes(0x124))]), ('MApi_GE_Exit', []))):
        call_both(res, f'{tag}:busy {i}', p, *step)


def suite_fence_queue_irq(res, kos, tag):
    p = opened(res, tag, kos)
    v, o = p
    tag_va = riu_va(GE_BANK, R_TAG)
    def check_get_tag(name, want_tag):
        res.compared.add('MApi_GFX_GetTAGID')
        outs = []
        for env in p:
            reset_obs(env)
            r, bufs = run_call(env, 'MApi_GFX_GetTAGID', [Buf(b'\xaa\xaa')])
            outs.append((r, bufs[0], observe(env)))
        (rv, bv, ov), (ro, bo, oo) = outs
        res.eq(f'{tag}:{name}:ret', ro, rv)
        res.eq(f'{tag}:{name}:bank', image_diff(oo['bank'], ov['bank']), {})
        res.eq(f'{tag}:{name}:ordered writes', oo['seq'], ov['seq'])
        res.decided(f'{tag}:{name}:tag out', 'GetTAGID writes the engine tag',
                    bv, bo, b'\xaa\xaa', struct.pack('<H', want_tag))

    call_both(res, f'{tag}:fence get null', p, 'MApi_GFX_GetTAGID', [0])
    check_get_tag('fence get init', v.rd16(tag_va))
    call_both(res, f'{tag}:fence set 0x1234', p, 'MApi_GFX_SetTAGID', [0x1234])
    check_get_tag('fence get 0x1234', 0x1234)
    for i, (fn, args) in enumerate((
            ('MApi_GFX_GetNextTAGID', [0]), ('MApi_GFX_GetNextTAGID', [1]),
            ('MApi_GFX_SetNextTAGID', []), ('MApi_GFX_SetNextTAGID', []))):
        call_both(res, f'{tag}:fence {i}', p, fn, args)
    check_get_tag('fence get after SetNextTAGID', v.rd16(tag_va))
    for i, (hwtag, want, busy) in enumerate(((5, 3, 0), (3, 5, 0), (5, 5, 0), (0xfff0, 0x0010, 0),
                                             (0x0010, 0xfff0, 0), (3, 5, 1), (0x8005, 5, 0), (5, 0x8006, 1))):
        for env in p:
            env.wr16(tag_va, hwtag)
            env.engine.phase = (0, 10) if busy else (0, 0)
        call_both(res, f'{tag}:finish {i}', p, 'MApi_GE_TagIsFinish', [want])
    # WaitForTAGID when already past target (no wrap): both return 1 with 0 writes and 0 sleeps
    for i, (hwtag, want) in enumerate(((5, 3), (5, 5))):
        for env in p:
            env.wr16(tag_va, hwtag)
            env.engine.phase = (0, 0)
        call_both(res, f'{tag}:wait already done {i}', p, 'MApi_GFX_WaitForTAGID', [want])

    # WaitForTAGID decided cases: bounded wait without holding the GE lock
    def run_wait_case(cname, hwtag, want, busy_cnt, advance_at=None, advance_to=None, after_draw=False):
        pw = opened(res, f'{tag}:{cname}', kos)
        if after_draw:
            surfaces(res, f'{tag}:{cname}', pw)
            call_both(res, f'{tag}:{cname}:draw', pw, 'MApi_GFX_RectFill', [fill(2, 3, 10, 8)])
        rets, seqs, sleeps, locks_at_sleep, mops, end_tags, phases, elapsed = [], [], [], [], [], [], [], []
        for env in pw:
            if not after_draw:
                env.wr16(tag_va, hwtag)
                env.engine.phase = (0, busy_cnt)
            reset_obs(env)
            env.sleeps.clear()
            env.mutex_ops.clear()
            t0 = env.now_us
            held = []

            def on_sleep(e, kind, amt, _held=held):
                bal = sum(1 for op, _ in e.mutex_ops if op == 'lock') - sum(1 for op, _ in e.mutex_ops if op == 'unlock')
                _held.append(bal)
                if advance_at is not None and len(e.sleeps) == advance_at:
                    e.wr16(tag_va, advance_to)

            env.on_sleep_cb = on_sleep
            r, _ = run_call(env, 'MApi_GFX_WaitForTAGID', [want])
            env.on_sleep_cb = None
            rets.append(r)
            seqs.append(list(env.engine.ordered))
            sleeps.append(len(env.sleeps))
            locks_at_sleep.append(max(held) if held else 0)
            mops.append(len(env.mutex_ops))
            end_tags.append(env.rd16(tag_va))
            phases.append(env.engine.phase)
            elapsed.append(env.now_us - t0)
        return rets, seqs, sleeps, locks_at_sleep, mops, end_tags, phases, elapsed

    # (a) tag advances on sleep #3 while engine remains busy: stock arms & returns at once; ours waits unlocked
    rets, seqs, sleeps, held, mops, tags, _, _ = run_wait_case('wait advances', 3, 5, 1000, advance_at=3, advance_to=5)
    res.decided(f'{tag}:wait advances', 'waits for tag unlocked',
                (rets[0], (0x25, 5) in seqs[0], sleeps[0], tags[0], mops[0] > 0),
                (rets[1], seqs[1], sleeps[1], tags[1], held[1], mops[1]),
                (1, True, 0, 3, True),
                (1, [], 3, 5, 0, 0))
    # (b) 16-bit wrap: hwtag 0xfff0 -> target 0x0010 on sleep #4
    rets, seqs, sleeps, held, mops, tags, _, _ = run_wait_case('wait wrap', 0xfff0, 0x0010, 1000, advance_at=4, advance_to=0x0010)
    res.decided(f'{tag}:wait wrap', '16-bit serial wrap wait unlocked',
                (rets[0], seqs[0], sleeps[0], tags[0]),
                (rets[1], seqs[1], sleeps[1], tags[1], held[1], mops[1]),
                (1, [], 0, 0xfff0),
                (1, [], 4, 0x0010, 0, 0))
    # (c) already wrapped past target: hwtag 0x0010, target 0xfff0, busy
    rets, seqs, sleeps, held, mops, _, _, _ = run_wait_case('wait already wrapped', 0x0010, 0xfff0, 1000)
    res.decided(f'{tag}:wait already wrapped', 'wrapped tag already done without arming',
                (rets[0], (0x25, 0xfff0) in seqs[0], sleeps[0]),
                (rets[1], seqs[1], sleeps[1], mops[1]),
                (1, True, 0),
                (1, [], 0, 0))
    # (d) right after draw: waits until engine drains to idle (stock arms 11 writes -> still draining/busy (9,20))
    rets, seqs, sleeps, held, mops, _, phases, _ = run_wait_case('wait after draw', 0, 9, 0, after_draw=True)
    res.decided(f'{tag}:wait after draw', 'waits until busy draw drains unlocked',
                (rets[0], (0x25, 9) in seqs[0], sleeps[0], phases[0]),
                (rets[1], seqs[1], sleeps[1] > 0, phases[1], held[1], mops[1]),
                (1, True, 0, (9, 20)),
                (1, [], True, (0, 0), 0, 0))
    # (e) stuck engine timeout: returns 0 (API_FAIL) after bounded wait (>= 200 ms)
    rets, seqs, sleeps, held, mops, _, _, elapsed = run_wait_case('wait timeout', 3, 5, 10000)
    res.decided(f'{tag}:wait timeout', 'reports timeout (0) after bounded wait unlocked',
                (rets[0], (0x25, 5) in seqs[0], sleeps[0]),
                (rets[1], seqs[1], sleeps[1] > 0, elapsed[1] >= 200_000, held[1], mops[1]),
                (1, True, 0),
                (0, [], True, True, 0, 0))
    # (f) idle engine with hwtag < want: stock arms; ours sees idle and returns 1 with 0 writes / 0 sleeps
    rets, seqs, sleeps, held, mops, _, _, _ = run_wait_case('wait idle behind tag', 3, 5, 0)
    res.decided(f'{tag}:wait idle behind tag', 'idle engine returns 1 without arming',
                (rets[0], (0x25, 5) in seqs[0], sleeps[0]),
                (rets[1], seqs[1], sleeps[1], mops[1]),
                (1, True, 0),
                (1, [], 0, 0))
    for i, (fn, args) in enumerate((
            ('MApi_GE_EnableInterrupt', []), ('MApi_GE_ClearInterrupt', []), ('MApi_GE_DisableInterrupt', []),
            ('MApi_GE_EnableInterrupt', []), ('MApi_GE_SupportInterrupt', []), ('MAPI_GE_GetIrqNum', [Buf(bytes(4))]))):
        call_both(res, f'{tag}:irq {i}', p, fn, args)
    # mi_gfx's interrupt handler clears the interrupt: nothing in that call may sleep
    for fn, args in (('MApi_GE_ClearInterrupt', []), ('MApi_GE_TagIsFinish', [1])):
        for env in p:
            env.irq_sleeps.clear()
        both(res, f'{tag}:{fn} in interrupt', p, fn, args, in_irq=True)
        res.eq(f'{tag}:{fn} in interrupt:calls that may sleep', o.irq_sleeps, v.irq_sleeps)
    # the command queue the way mi_gfx opens it, then each setter with its range
    for i, (fn, args) in enumerate((
            ('MApi_GFX_SetVCmdBuffer', [0x21800000, 0, 5]), ('MApi_GFX_EnableVCmdQueue', [1]),
            ('MApi_GE_SetVCmd_R_Thread', [4]), ('MApi_GE_SetVCmd_W_Thread', [0x1f]),
            ('MApi_GE_SetVCmd_R_Thread', [0xff]), ('MApi_GFX_EnableVCmdQueue', [0]),
            ('MApi_GFX_SetVCmdBuffer', [0x80800000, 0, 8]), ('MApi_GFX_SetVCmdBuffer', [0x80800000, 0, 9]),
            ('MApi_GFX_SetVCmdBuffer', [0xC0800000, 0, 1]), ('MApi_GFX_SetVCmdBuffer', [0x00800000, 1, 2]),
            ('MApi_GFX_SetVCmdBuffer', [0x21800000, 0, 0]), ('MApi_GFX_EnableVCmdQueue', [1]),
            ('MApi_GFX_RectFill', [fill(2, 3, 10, 8)]))):
        call_both(res, f'{tag}:queue {i}', p, fn, args)
    both(res, f'{tag}:exit', p, 'MApi_GE_Exit', [], check_ret=False)


def run_ge_suite(res, vendor_ko, ours_ko, tag):
    kos = (vendor_ko, ours_ko)
    suite_module(res, kos, f'{tag}:module')
    suite_pre_init(res, kos, f'{tag}:before init')
    suite_after_exit(res, kos, f'{tag}:after exit')
    suite_init(res, kos, f'{tag}:init')
    suite_fill_line(res, kos, f'{tag}:draw')
    suite_blit(res, kos, f'{tag}:blit')
    suite_state(res, kos, f'{tag}:state')
    suite_engine(res, kos, f'{tag}:engine')
    suite_fence_queue_irq(res, kos, f'{tag}:fence')


GE_EXPORTS = [  # the block's exports in the vendor mhal.ko
    'DrvGeModuleExit', '_DrvGeModuleInit', 'MApi_GE_ClearInterrupt', 'MApi_GE_DisableInterrupt',
    'MApi_GE_EnableInterrupt', 'MApi_GE_Exit', 'MAPI_GE_GetIrqNum', 'MApi_GE_SetVCmd_R_Thread',
    'MApi_GE_SetVCmd_W_Thread', 'MApi_GE_SupportInterrupt', 'MApi_GE_TagIsFinish', 'MApi_GFX_BeginDraw',
    'MApi_GFX_BitBlt', 'MApi_GFX_BitbltByTwoSourceBuffer', 'MApi_GFX_BitBltEx', 'MApi_GFX_DrawLine',
    'MApi_GFX_DrawOval', 'MApi_GFX_EnableAlphaBlending', 'MApi_GFX_EnableDFBBlending', 'MApi_GFX_EnableVCmdQueue',
    'MApi_GFX_EndDraw', 'MApi_GFX_FlushQueue', 'MApi_GFX_GetAlignCaps', 'MApi_GFX_GetAlpha_ARGB1555',
    'MApi_GFX_GetAlphaThr_ARGB1555', 'MApi_GFX_GetBufferInfo', 'MApi_GFX_GetClip', 'MApi_GFX_GetConfig',
    'MApi_GFX_GetGECaps', 'MApi_GFX_GetHK', 'MApi_GFX_GetInfo', 'MApi_GFX_GetIntensity', 'MApi_GFX_GetNextTAGID',
    'MApi_GFX_GetScallingCoeff', 'MApi_GFX_GetStatus', 'MApi_GFX_GetTAGID', 'MApi_GFX_Init',
    'MApi_GFX_Line_Pattern_Reset', 'MApi_GFX_PowerOff', 'MApi_GFX_PowerOn', 'MApi_GFX_QueryDFBBldCaps',
    'MApi_GFX_RectFill', 'MApi_GFX_SetAlpha', 'MApi_GFX_SetAlpha_ARGB1555', 'MApi_GFX_SetAlphaBlending',
    'MApi_GFX_SetAlphaCmp', 'MApi_GFX_SetAlphaSrcFrom', 'MApi_GFX_SetAlphaThr_ARGB1555', 'MApi_GFX_SetClip',
    'MApi_GFX_SetConfig', 'MApi_GFX_SetDbgLevel', 'MApi_GFX_SetDC_CSC_FMT', 'MApi_GFX_SetDFBBldConstColor',
    'MApi_GFX_SetDFBBldFlags', 'MApi_GFX_SetDFBBldOP', 'MApi_GFX_SetDither', 'MApi_GFX_SetDstBufferInfo',
    'MApi_GFX_SetDstColorKey', 'MApi_GFX_SetDstMirror', 'MApi_GFX_SetHK', 'MApi_GFX_SetIntensity',
    'MApi_GFX_SetItalic', 'MApi_GFX_Set_Line_Pattern', 'MApi_GFX_SetMirror', 'MApi_GFX_SetNextTAGID',
    'MApi_GFX_SetOnePixelMode', 'MApi_GFX_SetPaletteOpt', 'MApi_GFX_SetROP2', 'MApi_GFX_SetRotate',
    'MApi_GFX_SetScallingCoeff', 'MApi_GFX_SetSrcBufferInfo', 'MApi_GFX_SetSrcColorKey',
    'MApi_GFX_SetStrBltSckType', 'MApi_GFX_SetTAGID', 'MApi_GFX_SetTLBBaseADDR', 'MApi_GFX_SetTLBFlushTable',
    'MApi_GFX_SetTLBMode', 'MApi_GFX_SetTLBTag', 'MApi_GFX_SetVCmdBuffer', 'MApi_GFX_WaitForTAGID',
    'MApi_GFX_WriteProtect',
]


def main():
    ap = argparse.ArgumentParser(description='Compare microcam-mhal GE block against vendor mhal.ko')
    ap.add_argument('--vendor', default=DEF_VENDOR)
    ap.add_argument('--ours', default=DEF_OURS, help='our full mhal.ko')
    ap.add_argument('-v', '--verbose', action='store_true')
    args = ap.parse_args()
    res = Runner(args.verbose)
    names = GE_EXPORTS
    missing = sorted(set(names) - set(read_elf_exports(args.ours)))
    res.eq(f'mhal:all {len(names)} GE exports present', missing, [])
    run_ge_suite(res, args.vendor, args.ours, 'mhal')
    res.eq('mhal:every export compared on a call the vendor runs', sorted(set(names) - res.compared), [])
    if res.vendor_faults:
        print(f'calls the vendor module faults on (not compared): {len(res.vendor_faults)}')
        for f in res.vendor_faults:
            print('  ' + f)
    print(f'summary: {res.passed} passed, {res.failed} failed')
    sys.exit(1 if res.failed else 0)


if __name__ == '__main__':
    main()

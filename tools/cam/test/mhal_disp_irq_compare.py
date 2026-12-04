#!/usr/bin/env python3
"""The irq part of mhal's DISP, ours against the vendor's, under the emulator on disp_world.py.

The same calls on the vendor's mhal.ko and on our full mhal.ko (every part real), at debug level 0 and with the part's four debug bits, and once
more with a DT that lacks three of the six lines, once with device 0's time-zone line refused to our request: the 13 Get / Enable / Flag / Clear exports and GetDevIrqById for
each source over the registers' states and the caller's structures, the DMA's before a bind and bound from each
device; the time-zone interrupt fired on its line, shared with a foreign handler, at each edge state with the clock
moved, DeviceGetTimeZone after each, DeviceSetTimeZoneConfig; the frame-lock monitor through its states (§9.5) frame
by frame; dbgmg after the interrupts; the devices destroyed and the line given back. The flag and clear exports and
the interrupt run in interrupt context. Compared per step: the return value; the caller's structure; the RIU writes
to irq's registers, per register in order; the prints of the irq part (the debug lines by whether a step prints any); the IRQ requests, disable / enable calls and
the handlers left on every line; the calls that may sleep made in interrupt context; and that ours writes nothing,
in any bank, that the vendor's step did not write. Set-up runs on both sides; no state is copied.

usage: mhal_disp_irq_compare.py [--vendor KO] [--ours KO] [-k STEP-SUBSTR] [-v]"""
import argparse
import difflib
import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from disp_world import DispWorld, REPO, owners, panel_3840x2160_30, JOIN  # noqa: E402
from mhal_disp_core_compare import Side as CoreSide  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

OTHER_PRINTS = ('MHAL_DISP_', '_DrvDispIf', 'DrvDispIf', 'HalDispIfQuery', '_DrvDispCtx', 'disp: ', '_HalDispIf', 'Acess Mode', 'Bank:', '_HalDispUtility', 'HalDispUtility')
DT_SHORT = [0x63, 0, 0x64, 0, 0x6A]      # lines 1, 3 and 5 missing
FOREIGN = 0xF0E1                          # dev_id of the other driver's handler on the time-zone line


def mine(bank, reg, mask=0xFFFF):
    return 'irq' in owners(bank, reg, mask)


class Side:
    def __init__(self, ko, dt=None, refuse=False):
        h = {'strsep': CoreSide._strsep, 'kstrtouint': CoreSide._kstrtouint, 'mdrv_padmux_active': lambda m, a: 0,
             'CamOsChipRevision': lambda m, a: 1, 'foreign_isr': lambda m, a: 0}
        self.w = DispWorld(ko, extra_handlers=h)
        if dt:
            self.w.dt['sstar,disp']['interrupts'] = dt
        if refuse:                      # device 0's time-zone line refuses our request (another driver holds it)
            self.w.refuse_irq.add(0x64)
        self.foreign = self.w.ko.add_stub('foreign_isr')


def scenario(s, level, dt):
    """Yield steps (name, what, args, out (pointer, size) or None, set-up before the step); the same on both sides.
    what: an export's name, ('irq', virq) to fire a line, ('sysfs', name)."""
    w = s.w
    mem, out = w.mem(bytes(8)), w.mem(bytes(4))
    h = {}

    def regs(*pairs):
        return lambda: [w.riu_wr16(b, r, v) for b, r, v in pairs]

    def ret_ptr(n=4):
        p = w.mem(b'\xee' * n)
        return p, (p, n)

    yield 'module init', '_DrvDispModuleInit', [], None, None
    yield 'panel table', 'MHAL_DISP_InitPanelConfig', [w.mem(panel_3840x2160_30()), 1], None, None
    yield 'debug level', 'MHAL_DISP_DbgLevel', [w.mem(struct.pack('<I', level))], None, None
    # the other driver on device 0's time-zone line (WBC shares it on the camera)
    w._irq_add(0x64, {'handler': s.foreign, 'thread_fn': 0, 'flags': 0x80, 'name': 'foreign', 'dev_id': FOREIGN})
    for d in (0, 1):
        yield (f'dev{d} create', 'MHAL_DISP_DeviceCreateInstance', [mem, d, out], None,
               regs((0x1150 + 0x10 * d, 0x03, 0xFFFF)))
        h[d] = w.u32(out)
    dev = lambda d: (lambda: h[d])        # noqa: E731

    # the lines
    for d in (0, 1):
        for fam in ('Dev', 'Lcd'):
            p, o = ret_ptr()
            yield f'dev{d} get {fam}', f'MHAL_DISP_Get{fam}Irq', [dev(d), p], o, None
        p, o = ret_ptr()
        yield f'dev{d} get Dev, no handle', 'MHAL_DISP_GetDevIrq', [0, p], o, None
    for d in (0, 1, 2, 5):
        p, o = ret_ptr()
        yield f'by id {d}', 'MHAL_DISP_GetDevIrqById', [d, p], o, None

    # masks
    for d in (0, 1):
        mop, lcd = 0x1170 + 5 * d, 0x1154
        for virq in (0x63, 0x67, 0x64, 0x6C, 0):
            for v in (0x0000, 0xFFFE, 0xFFFF):
                for on in (1, 0):
                    yield (f'dev{d} enable Dev {virq:x} {on} mask {v:04x}', 'MHAL_DISP_EnableDevIrq', [dev(d), virq, on],
                           None, regs((mop, 0x0C, v)))
                    yield (f'dev{d} enable Lcd {virq:x} {on} mask {v:04x}', 'MHAL_DISP_EnableLcdIrq', [dev(d), virq, on],
                           None, regs((lcd, 0x08, v)))

    # flags and clears (in interrupt context)
    states = ((0, 0), (0xFFFF, 0), (0x0001, 0xFFFF), (0xFFFE, 0x0001), (0x0207, 0x0000), (0x0005, 0x0002))
    structs = ((0xAAAA, 0xBBBB), (0xFFFFFFFF, 0xFFFFFFFF), (1, 0), (0, 1), (1, 1), (2, 2), (4, 4), (7, 7), (6, 0xFFFF),
               (0x200, 0x200), (0x203, 0x207), (0x4000, 0x4000), (0x8000, 0xFFFF), (0xC000, 0xC000), (0x400, 0x400),
               (0x800, 0x800), (0x1000, 0x1000), (0x2000, 0x2000))
    for d in (0, 1):
        mop = 0x1170 + 5 * d
        for fam, flag, mask in (('Dev', (mop, 0x02), (mop, 0x0C)), ('Lcd', (0x1154, 0x0B), (0x1154, 0x08))):
            for fv, mv in states:
                p, o = ret_ptr(8)
                yield (f'dev{d} flag {fam} {fv:04x}/{mv:04x}', f'MHAL_DISP_Get{fam}IrqFlag', [dev(d), p], o,
                       regs(flag + (fv,), mask + (mv,)))
            clear = 'ClearDevInterrupt' if fam == 'Dev' else 'ClearLcdInterrupt'
            for fv, mv in states[:4]:
                for a, b in structs:
                    p = w.mem(struct.pack('<II', a, b))
                    yield (f'dev{d} clear {fam} {a:x}/{b:x} regs {fv:04x}/{mv:04x}', f'MHAL_DISP_{clear}', [dev(d), p],
                           (p, 8), regs(flag + (fv,), mask + (mv,), (0x1154, 0x0D, 0), (0x1171, 0x1F, 0x100)))

    # the DMA: before a bind, then bound from each device
    yield 'dma create', 'MHAL_DISP_DmaCreateInstance', [mem, 0, out], None, None
    h['dma'] = w.u32(out)
    dma = lambda: h['dma']                 # noqa: E731

    def dma_calls(tag, bound_dev):
        p, o = ret_ptr()
        yield f'{tag} get', 'MHAL_DISP_GetDmaIrq', [dma, p], o, None
        if bound_dev is None:
            yield f'{tag} enable invalid', 'MHAL_DISP_EnableDmaIrq', [dma, 0x64, 1], None, None
        else:
            lines = dt or s.w.dt['sstar,disp']['interrupts']
            virq = lines[2 + bound_dev] if 2 + bound_dev < len(lines) else 0
            yield f'{tag} enable invalid', 'MHAL_DISP_EnableDmaIrq', [dma, 0x63, 1], None, None
            for v in (0x0000, 0x5555, 0xFFFF):
                for on in (1, 0):
                    yield (f'{tag} enable {on} mask {v:04x}', 'MHAL_DISP_EnableDmaIrq', [dma, virq, on], None,
                           regs((0x1150 + 0x10 * bound_dev, 0x03, v)))
        for v in (0, 0xFFFF, 0x0008, 0x0004, 0x000C):
            p, o = ret_ptr(8)
            yield (f'{tag} flag 02={v:04x}', 'MHAL_DISP_GetDmaIrqFlag', [dma, p], o,
                   regs((0x1150, 0x02, v), (0x1160, 0x02, v), (0x1150, 0x03, 0x1234), (0x1160, 0x03, 0x4321)))
        for a, b in structs:
            p = w.mem(struct.pack('<II', a, b))
            yield f'{tag} clear {a:x}/{b:x}', 'MHAL_DISP_ClearDmaInterrupt', [dma, p], (p, 8), regs((0x1150, 0x02, 0xFF),
                                                                                              (0x1160, 0x02, 0xFF))

    yield from dma_calls('dma unbound', None)
    for src, dst in ((0, 1), (1, 0)):
        bind = w.mem(struct.pack('<II', 0, 0))

        def fill(b=bind, s_=src, d_=dst):
            w.ko.write(b, struct.pack('<II', h[s_], h[d_]))
        yield f'dma bind {src}->{dst}', 'MHAL_DISP_DmaBind', [dma, bind], None, fill
        yield from dma_calls(f'dma from {src}', src)
        yield f'dma unbind {src}->{dst}', 'MHAL_DISP_DmaUnBind', [dma, bind], None, None
    yield 'dma destroy', 'MHAL_DISP_DmaDestoryInstance', [dma], None, None

    # the time zone: device 0 with a timing, its interrupt on the shared line at each edge state
    yield 'dev0 hdmi', 'MHAL_DISP_DeviceAddOutInterface', [dev(0), 1], None, None
    yield 'dev0 timing', 'MHAL_DISP_DeviceSetOutputTiming', [dev(0), 1, w.mem(struct.pack('<II', 0x1C, 0))], None, None
    for d in (0, 1):
        p, o = ret_ptr()
        yield f'dev{d} zone before', 'MHAL_DISP_DeviceGetTimeZone', [dev(d), p], o, None
    p, o = ret_ptr()
    yield 'zone, no handle', 'MHAL_DISP_DeviceGetTimeZone', [0, p], o, None
    for d in (0, 1):
        cfg = w.mem(struct.pack('<5H', 1, 2, 3, 4, 5))
        yield f'dev{d} zone config', 'MHAL_DISP_DeviceSetTimeZoneConfig', [dev(d), cfg], None, None
    for d in (0, 1):
        bank = 0x1150 + 0x10 * d
        for v02, v03 in ((0x80, 0), (0x40, 0), (0x20, 0), (0x10, 0), (0xF0, 0), (0x0C, 0), (0, 0), (0x10, 0x10),
                         (0x10, 0xFF), (0x1C, 0xEF), (0x30, 0)):
            def edge(b=bank, a=v02, m=v03):
                w.now_us += 7000
                w.riu_wr16(b, 0x02, a)
                w.riu_wr16(b, 0x03, m)
            yield f'dev{d} irq 02={v02:02x} 03={v03:02x}', ('irq', 0x64 + 4 * d), [], None, edge
            p, o = ret_ptr()
            yield f'dev{d} zone after 02={v02:02x} 03={v03:02x}', 'MHAL_DISP_DeviceGetTimeZone', [dev(d), p], o, None
    yield 'dbgmg after the interrupts', ('sysfs', 'dbgmg'), [], None, None

    # the frame-lock monitor, frame by frame; the lock bit as the world's FPLL gives it, the sticky bit as set
    def frame(d, lock_on, aff, locked, dropped):
        def setup():
            w.now_us += 16667
            w.riu_wr16(0x1172, 0x3F, lock_on)
            w.riu_wr16(0x1150, 0x31, aff | 0xFC)
            w.riu_wr16(0x1150, 0x17, 0x4000 if dropped else 0)
            w.riu_wr16(0x1150, 0x18, 0x1111)
            w.riu_wr16(0x1150, 0x19, 0x2222)
            w.fpll_lock_us = 0 if locked else 10 ** 12
            w.fpll_since = 0
            w.riu_wr16(0x1150 + 0x10 * d, 0x02, 0x10)
        return setup
    runs = (('off', 0, 0, 1, 0, 2), ('aff3', 1, 3, 1, 0, 7), ('aff1', 1, 1, 1, 0, 3), ('good', 1, 0, 1, 0, 3),
            ('off', 0, 0, 0, 0, 1), ('aff2', 1, 2, 1, 0, 0x7A), ('good', 1, 0, 1, 0, 0x7A), ('lost', 1, 0, 0, 0, 0x11),
            ('dropped', 1, 0, 0, 1, 0x21), ('lost', 1, 0, 0, 0, 0x22), ('aff3', 1, 3, 1, 0, 0x7A),
            ('locked+dropped', 1, 0, 1, 1, 2), ('aff3 unlocked', 1, 3, 0, 0, 2), ('good', 1, 0, 1, 0, 0x7A),
            ('off', 0, 0, 0, 0, 1), ('good, muted never', 1, 0, 1, 0, 0x7A), ('aff3, dev 1 lock', 2, 3, 1, 0, 3))
    for d in (0, 1):
        for name, on, aff, locked, dropped, n in runs:
            for i in range(n):
                yield (f'dev{d} monitor {name} {i}', ('irq', 0x64 + 4 * d), [], None,
                       frame(d, on << d if on < 2 else on >> d, aff, locked, dropped))
    yield 'dbgmg after the monitor', ('sysfs', 'dbgmg'), [], None, None

    for d in (1, 0):
        yield f'dev{d} destroy', 'MHAL_DISP_DeviceDestroyInstance', [dev(d)], None, regs((0x1150 + 0x10 * d, 0x03, 0))
    yield 'module exit', '_DrvDispModuleDeInit', [], None, None


# the other parts' calls that set a scene up: their own writes are their tests' to compare
SETUP = re.compile(r'(module init|panel table|debug level|dev0 hdmi|dev0 timing|dma (create|destroy|bind|unbind))')
IN_IRQ = re.compile(r'MHAL_DISP_(Get\w*IrqFlag|Clear\w*Interrupt)$')
CLEAR_DEV = re.compile(r'dev([01]) clear Dev ([0-9a-f]+)/([0-9a-f]+) regs [0-9a-f]+/([0-9a-f]+)')
ENABLE_LCD = re.compile(r'dev[01] enable Lcd [0-9a-f]+ 1 mask ([0-9a-f]+)')


def mask_writes(step):
    """Expected per-side writes for the two decided mask operations."""
    if match := CLEAR_DEV.fullmatch(step['name']):
        dev, mask, flag, before = (int(x, 16) for x in match.groups())
        vsync = mask & flag & 1
        return f'{0x1170 + dev * 5:04X}:0C', (before | vsync, before & ~vsync), (before | vsync, before)
    if step['ret'] == 1 and (match := ENABLE_LCD.fullmatch(step['name'])):
        before = int(match[1], 16)
        return '1154:08', (), (before & ~0x201,)
    return None


def run(side, level, dt):
    w = side.w
    res = []
    for name, what, args, outp, setup in scenario(side, level, dt):
        if setup:
            setup()
        w.cur_step = name
        args = [a() if callable(a) else a for a in args]
        n0, s0 = len(w.events), len(w.irq_sleeps)
        if isinstance(what, tuple) and what[0] == 'sysfs':
            ret = w.sysfs(what[1])
        elif isinstance(what, tuple):
            try:
                ret = w.fire_irq(what[1])
            except (RuntimeError, KeyError) as ex:
                ret = f'stopped: {str(ex)[:120]}'
        elif IN_IRQ.match(what):
            w.irq_depth += 1
            try:
                ret, _ = w.step(name, what, args)
            finally:
                w.irq_depth -= 1
        else:
            ret, _ = w.step(name, what, args)
        ev = w.events[n0:]
        regs, every, irq, order = {}, set(), [], []
        for e in ev:
            if e['k'] == 'irq_ctl' or e['k'] == 'w' and e['reg'] in ('1150:03', '1160:03'):
                order.append((e['what'], e['irq']) if e['k'] == 'irq_ctl' else ('w', e['reg'], e['val']))
            if e['k'] == 'w':
                bank, reg = int(e['reg'][:4], 16), int(e['reg'][5:], 16)
                mask = (0xFF << 8 * e['byte']) if e['size'] == 1 else 0xFFFF
                every.add(('w', e['reg'], e['byte'], e['size'], e['val']))
                if mine(bank, reg, mask):
                    regs.setdefault(e['reg'], []).append((e['byte'], e['size'], e['val']))
            elif e['k'] == 'cmdq' and 'batch' in e:
                every.update(('b', a, v, m) for a, v, m in e['batch'])
                if JOIN:
                    regs.setdefault('batch', []).extend(e['batch'])
            elif e['k'] == 'irq_ctl':
                irq.append(('ctl', e['what'], e['irq']))
            elif e['k'] == 'irq_req':
                irq.append(('req', e['irq'], e['name'], e['flags']))
        prints = [p for p in (re.sub(r'\x1b\[[0-9;]*m', '', e['text']).strip() for e in ev if e['k'] == 'print')
                  if p and not p.lstrip('\x01234567').startswith(OTHER_PRINTS)]
        debug = bool([p for p in prints if p.startswith('\x01')])     # the debug lines are each side's own words:
        prints = [p for p in prints if not p.startswith('\x01')]       # compared by whether the step prints any
        lines = sorted((irq_, [i['name'] for i in line]) for irq_, line in w.irq_lines.items())
        got = w.ko.read(outp[0], outp[1]).hex() if outp else None
        res.append({'name': name, 'ret': ret, 'regs': regs, 'every': every, 'prints': prints, 'debug': debug, 'order': order, 'out': got,
                    'irq': irq, 'lines': lines, 'sleeps': w.irq_sleeps[s0:]})
    return res


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('--vendor', default=os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'miservice/modules/4.9.227/mhal.ko'))
    ap.add_argument('--ours', default=os.path.join(REPO, 'kmods/microcam-mhal/mhal.ko'))
    ap.add_argument('-k', help='report only the steps whose name holds this')
    ap.add_argument('-v', action='store_true')
    a = ap.parse_args()
    ok = bad = 0

    def check(cond, what, v=None, o=None):
        nonlocal ok, bad
        ok += bool(cond)
        bad += not cond
        if (not cond or a.v) and (not a.k or a.k in what):
            print(('  ok  ' if cond else 'FAIL  ') + what)
            if not cond and isinstance(v, list) and isinstance(o, list):
                d = list(difflib.unified_diff([str(x) for x in v], [str(x) for x in o], 'vendor', 'ours', n=1,
                                              lineterm=''))[2:]
                print('\n'.join('      ' + x for x in d[:30]))
            elif not cond and v is not None:
                print('      vendor:', str(v)[:800])
                print('      ours:  ', str(o)[:800])

    for level, dt, refuse in ((0, None, False), (0x20, None, False), (0x40, None, False), (0x800, None, False),
                              (0x1000, None, False), (0x1860, None, False), (0x1860, DT_SHORT, False), (0x40, None, True)):
        tag = f'[dbg {level:x}{", short DT" if dt else ""}{", line refused" if refuse else ""}]'
        rv = run(Side(a.vendor, dt, refuse), level, dt)
        ro = run(Side(a.ours, dt, refuse), level, dt)
        for v, o in zip(rv, ro):
            n = f"{tag} {v['name']}"
            if refuse and v['name'] == 'dev0 destroy':  # decided: ours frees only a handler it holds (Linux warns
                v['irq'] = [x for x in v['irq'] if x != ('ctl', 'free', 0x64)]     # «Trying to free already-free
                v['order'] = [x for x in v['order'] if x != ('free', 0x64)]       # IRQ»); stock frees anyway
            check(v['order'] == o['order'], f'{n}: IRQ calls and time-zone mask writes in order', v['order'], o['order'])
            invalid_dma = v['name'].startswith('dma ') and v['name'].endswith(' enable invalid')
            if invalid_dma:
                check(isinstance(v['ret'], str) and 'UC_ERR_READ_UNMAPPED' in v['ret'] and o['ret'] == 0,
                      f'{n}: vendor faults, ours refuses', v['ret'], o['ret'])
                message = 'Dma No Bind Src Device' if 'unbound' in v['name'] else 'IrqNum not match'
                check(any(message in p for p in o['prints']), f'{n}: ours reports the refusal', v['prints'], o['prints'])
                check(not v['every'] and not o['every'], f'{n}: no register writes', v['every'], o['every'])
            else:
                check(v['ret'] == o['ret'], f'{n}: return', v['ret'], o['ret'])
                check(v['prints'] == o['prints'], f'{n}: prints', v['prints'], o['prints'])
                check(v['debug'] == o['debug'], f'{n}: debug lines or none', v['debug'], o['debug'])
            if v['out'] is not None:
                check(v['out'] == o['out'], f'{n}: output', v['out'], o['out'])
            masks = mask_writes(v)
            if masks:
                reg, stock, ours = masks
                for side, result, values in (('vendor', v, stock), ('ours', o, ours)):
                    want = [(0, 2, value) for value in values]
                    check(result['regs'].get(reg, []) == want, f'{n}: {side} mask write sequence',
                          want, result['regs'].get(reg, []))
                v_regs, o_regs = ({r: writes for r, writes in step['regs'].items() if r != reg} for step in (v, o))
                check(v_regs == o_regs, f'{n}: other RIU writes of irq', v_regs, o_regs)
                allowed = v['every'] | {('w', reg, 0, 2, value) for value in ours}
            else:
                check(v['regs'] == o['regs'], f'{n}: RIU writes of irq', v['regs'], o['regs'])
                allowed = v['every']
            check(v['irq'] == o['irq'] and v['lines'] == o['lines'], f'{n}: IRQ lines', v['irq'] + v['lines'],
                  o['irq'] + o['lines'])
            check(v['sleeps'] == o['sleeps'] == [], f'{n}: nothing sleeps in interrupt context', v['sleeps'],
                  o['sleeps'])
            if SETUP.match(v['name']) and not JOIN:
                continue
            extra = o['every'] - allowed
            check(not extra, f'{n}: ours writes nothing outside the reference', sorted(allowed - o['every'])[:12],
                  sorted(extra)[:12])
    print(f'checks: {ok} passed, {bad} failed')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())

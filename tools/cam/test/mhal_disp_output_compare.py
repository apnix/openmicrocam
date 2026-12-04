#!/usr/bin/env python3
"""The output part of mhal's DISP, ours against the vendor's, under the emulator on disp_world.py.

The same export calls on the vendor's mhal.ko and on our full mhal.ko (core, regpath and output real; the entries of
mop, picture, irq and dma caught on ours and answered OK): module init / exit, both devices created and destroyed,
DeviceEnable, DeviceSetBackGroundColor, DeviceAddOutInterface for every interface bit on both devices,
DeviceSetOutputTiming for every timing id and USER on each output kind, DeviceSetConfig for every bit (also without
an instance), VideoLayerBind past two layers, DeviceSetVgaParam, sysfs clk / turndrv. The device's CMDQ table is
attached, and after every call a register flip sends what the call queued. Compared per step: the return value; the
RIU writes to output's registers (owner map of disp_world.py), per register in order; the CMDQ batch entries to
output's registers with the CMDQ calls between them, in order; the kernel clock calls; the prints; the sysfs text;
and writes to all banks. The decided differences check the vendor's observation and the expected result of our
handler. Set-up runs on both sides.

usage: mhal_disp_output_compare.py [--vendor KO] [--ours KO] [-k STEP-SUBSTR] [-v]"""
import argparse
import difflib
import os
import re
import struct
import sys

from unicorn import UC_HOOK_CODE
from unicorn.arm_const import UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_LR, UC_ARM_REG_PC

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from disp_world import DispWorld, REPO, owners, JOIN  # noqa: E402
from mhal_disp_core_compare import Side as CoreSide, part_entries  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402
import klayout  # noqa: E402

STUBBED = () if JOIN else ('disp_mop_', 'disp_pic_', 'disp_irq_', 'disp_dma_')
NOT_OURS = {(0x1150, 0x02), (0x1150, 0x03), (0x1160, 0x02), (0x1160, 0x03)}      # irq's, under output's bank rule
INTFS = [1 << i for i in range(24)] + [0x5, 0x3, 0x21]
KINDS = [0x1, 0x2, 0x4, 0x5, 0x20000, 0x10000, 0x40000, 0x400000, 0x200000]      # one per timing path
CFG_BITS = range(12)
NO_ANALOG_COLUMN = {0x2, 0x3, 0x9, 0xA, 0xF, 0x10, 0x17, 0x1B, 0x1D, 0x26}
OUT_PRINTS = ('__HalDispIfDump', '__HalDispIfGetTblId', 'HalDispClk', 'HalDispSet', 'DispClk', 'DispTurnDrv',
              '_HalDispIfSetDevice', '_HalDispIfSetInterCfg', '_HalDispIfSetDrvTurning', '__HalDispIfSetDacTrim',
              '----------------- CLK TREE', 'vga_drv', 'disp: clk: ')
REFUSALS = ('DispClkStore ', 'disp: clk: ')     # a refused sysfs clk store: the vendor's line and ours, each its own
CLOCK_BANKS = (0x1137, 0x1038)                  # gates and selects: levels, compared as the value a step leaves
OUT_BANKS = (0x1150, 0x1151, 0x1160, 0x1161, 0x145B, 0x145A, 0x1137, 0x1038, 0x1154, 0x1156, 0x1157, 0x1172, 0x103C,
             0x1459)
CLOCK_REFS = {'prepare', 'enable', 'disable', 'unprepare'}
CHIPTOP = '103C:'      # the chip-top pad registers: on 7.3 the pin controller sets the pads from the DT, never mhal
DT_CLOCKS = ('mop0', 'mop1', 'disp_432', 'disp_216')
# 7.3: decided differences of the four clocks' levels, where the stock's framework count is not its holders'
OTHER_OPEN = ('a device destroyed while the other is open: ours keeps the four clocks the open device runs on; the '
              'stock stops them and starts them at the next create')
BOOT_COUNT = ('4.9: ours keeps the count the board started the four clocks with, the stock\'s stops drop it: the file\'s '
              'tree off leaves them running on ours, a later start does not reopen a gate the file closed')
TWICE = ('the clock tree started twice: the stock counts each start, so its first stop leaves the four running; ours '
         'holds them once')


def without_pads(step):
    """A step's record without the chip-top pad registers, which the vendor writes and our 7.3 build leaves to the
    pin controller, and without the clock generator's, which on 7.3 is the clock framework's: there the clocks are
    compared by the levels each step changed (mhal_emu.clocks_changed)."""
    left = (CHIPTOP, '1038:')
    step['regs'] = {r: v for r, v in step['regs'].items() if not r.startswith(left)}
    step['every'] = {e for e in step['every'] if not (len(e) > 1 and str(e[1]).startswith(left))}
    return step


def mine(bank, reg, mask=0xFFFF):
    if JOIN:
        return True
    return bool(mask) and (bank, reg) not in NOT_OURS and 'output' in owners(bank, reg, mask)


class Side:
    _strsep = CoreSide._strsep
    _kstrtouint = CoreSide._kstrtouint

    def __init__(self, ko, ours):
        h = {'strsep': self._strsep, 'kstrtouint': self._kstrtouint, 'mdrv_padmux_active': lambda m, a: 0,
             'CamOsChipRevision': lambda m, a: 1, 'of_clk_get': self._clk_get(lambda m, a: self.w._of_clk_get(m, a)),
             'of_clk_get_by_name': self._clk_get(lambda m, a: self.w._of_clk_get_by_name(m, a))}
        self.clock_state = {}
        self.w = DispWorld(ko, extra_handlers=h)
        self.ours = ours
        self.parts = []
        if ours:
            for name in part_entries():
                if name.startswith(STUBBED) and name in self.w.ko.syms:
                    a = self.w.ko.syms[name] & ~1
                    self.w.u.hook_add(UC_HOOK_CODE, self._part(name), begin=a, end=a)

    def _clk_get(self, get):
        """A clock lookup, refused while refuse_clocks; its counts the named clock's, shared by every handle."""
        def h(m, args):
            if getattr(self, 'refuse_clocks', False):
                return -2 & 0xFFFFFFFF
            ptr = get(m, args)
            if ptr in self.w._clks:
                clock = self.w._clks[ptr]
                self.w._clks[ptr] = self.clock_state.setdefault(clock['name'], clock)
            return ptr
        return h

    def _part(self, name):
        def h(u, addr, size, _):
            args = [u.reg_read(r) for r in (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3)]
            self.parts.append((self.w.cur_step, name, args))
            u.reg_write(UC_ARM_REG_R0, int(name == 'disp_pic_pk_sram' and getattr(self, 'pk_sram', 0)))
            u.reg_write(UC_ARM_REG_PC, u.reg_read(UC_ARM_REG_LR))
        return h


def panel(tid, valid=1):
    """A PanelConfig_t entry for timing tid: a geometry that differs per id, so every TGEN field shows."""
    p = bytearray(0x74)
    hs, hb, ha, vs, vb, va = 40 + tid, 148 + 2 * tid, 640 + 32 * tid, 5 + (tid & 3), 36 + tid, 480 + 16 * tid
    ht, vt = hs + hb + ha + 88 + tid, vs + vb + va + 4 + tid
    for off, v in ((0x18, hs), (0x1A, hb), (0x1C, vs), (0x1E, vb), (0x20, hs + hb + (tid & 1)), (0x22, vs + vb),
                   (0x24, ha), (0x26, va), (0x2A, ht), (0x30, vt), (0x42, 3), (0x44, 7)):
        struct.pack_into('<H', p, off, v)
    struct.pack_into('<I', p, 0x38, ht * vt * (30 + tid % 31))
    struct.pack_into('<III', p, 0x68, tid, 1, valid)
    return bytes(p)


def scenario(s, h):
    """Yield (step name, export or action, args, kind); the same on both sides."""
    w = s.w
    mem, out = w.mem(bytes(8)), w.mem(bytes(4))
    devs = lambda d: (lambda: h[d])  # noqa: E731

    def flush(d):
        return ('MHAL_DISP_SetRegFlipConfig', [devs(d), w.mem(struct.pack('<BxxxI', 1, w.cmdq[d]))])

    yield 'module init', '_DrvDispModuleInit', [], None
    yield 'frame lock on for both devices', 'poke', [0x1172, 0x3F, 0x0003], None
    yield 'panel table', 'MHAL_DISP_InitPanelConfig', [w.mem(b''.join(panel(t) for t in range(0x26))), 0x26], None
    yield 'dbgmg after init', 'sysfs:dbgmg', [], None
    cfg = lambda bits, **v: w.mem(struct.pack('<I12B', bits, *[v.get(k, 0) for k in (  # noqa: E731
        'boot', 'cid', 'gop', 'pat', 'mop', 'disp', 'dac', 'hdmitx', 'lcd', 'aff', 'syn', 'fpll')]))
    yield 'config dev1 no instance pattern', 'MHAL_DISP_DeviceSetConfig', [1, cfg(1 << 3, pat=1)], None
    for d in (0, 1):
        yield f'dev{d} create', 'MHAL_DISP_DeviceCreateInstance', [mem, d, out], ('handle', d)
        yield f'dev{d} access cmdq', 'MHAL_DISP_SetRegAccessConfig', [devs(d), w.mem(struct.pack('<II', 1, w.cmdq[d]))], None
        yield (f'dev{d} create, flushed',) + flush(d) + (None,)
    for d in (0, 1):
        for on in (1, 0, 1):
            yield f'dev{d} enable {on}', 'MHAL_DISP_DeviceEnable', [devs(d), on], None
            yield (f'dev{d} enable {on}, flushed',) + flush(d) + (None,)
        yield f'dev{d} bgcolor', 'MHAL_DISP_DeviceSetBackGroundColor', [devs(d), 0x00123456 + d], None
        yield (f'dev{d} bgcolor, flushed',) + flush(d) + (None,)
    for d in (0, 1):
        for i in INTFS:
            yield f'dev{d} intf {i:#x}', 'MHAL_DISP_DeviceAddOutInterface', [devs(d), i], None
            yield (f'dev{d} intf {i:#x}, flushed',) + flush(d) + (None,)
    for first, a, b in ((0, 0x10000, 0x10000), (0, 0x20000, 0x20000), (0, 4, 4), (0, 5, 4), (0, 4, 5),
                        (0, 0x20000, 0x10000), (0, 0x10000, 0x20000), (0, 0x2, 0x2), (0, 0x10000, 0x4),
                        (1, 0x10000, 0x20000), (1, 1, 0x20000), (0, 0x20000, 1), (1, 0x20000, 0x20000),
                        (1, 0x20000, 0x10000), (0, 0x20000, 0x40000), (1, 0x20000, 0x400000), (0, 0x20000, 0x200000)):
        on = {first: a, 1 - first: b}       # both devices' interfaces, `first` set first
        for d in (first, 1 - first):
            yield (f'pair dev{d} {on[d]:#x} by dev{1 - d} {on[1 - d]:#x}', 'MHAL_DISP_DeviceAddOutInterface',
                   [devs(d), on[d]], None)
            yield (f'pair dev{d} {on[d]:#x} by dev{1 - d} {on[1 - d]:#x}, flushed',) + flush(d) + (None,)
    for k in () if JOIN else (0x4, 0x5):    # the DAC's copy of device 1's generator keeps the frame's DE window
        yield 'pk_sram on', 'pk_sram', [1], None
        yield f'dev1 kind {k:#x}, pk_sram', 'MHAL_DISP_DeviceAddOutInterface', [devs(1), k], None
        yield (f'dev1 kind {k:#x} timing 0x1c, pk_sram', 'MHAL_DISP_DeviceSetOutputTiming',
               [devs(1), k, w.mem(struct.pack('<II', 0x1C, 0))], None)
        yield (f'dev1 kind {k:#x} timing 0x1c, pk_sram, flushed',) + flush(1) + (None,)
        yield 'pk_sram off', 'pk_sram', [0], None
    for d in (0, 1):
        for k in KINDS:
            yield f'dev{d} kind {k:#x}', 'MHAL_DISP_DeviceAddOutInterface', [devs(d), k], None
            for t in list(range(0x27)) + [0x30]:
                ti = w.mem(struct.pack('<II', t, 0))
                if t == 0x26:
                    sync = w.mem(struct.pack('<4B14H4BI', 0, 0, 0, 0, 30, 720, 33, 10, 60, 1280, 220, 110, 0, 0, 0, 0,
                                             40, 5, 0, 0, 0, 0, 60) + bytes(8))
                    ti = w.mem(struct.pack('<II', t, sync))
                yield f'dev{d} kind {k:#x} timing {t:#x}', 'MHAL_DISP_DeviceSetOutputTiming', [devs(d), k, ti], None
                yield (f'dev{d} kind {k:#x} timing {t:#x}, flushed',) + flush(d) + (None,)
            t = 0 if k == 2 else 0x1C
            yield f'dev{d} kind {k:#x} restore timing', 'MHAL_DISP_DeviceSetOutputTiming', [
                devs(d), k, w.mem(struct.pack('<II', t, 0))], None
            yield (f'dev{d} kind {k:#x} restore timing, flushed',) + flush(d) + (None,)
        yield f'dev{d} kind hdmi again', 'MHAL_DISP_DeviceAddOutInterface', [devs(d), 1], None
    for d in (0, 1, 'none'):
        dev = 0 if d == 'none' else d
        for b in CFG_BITS:
            for v in (1, 0):
                yield (f'dev{d} config bit {b} = {v}', 'MHAL_DISP_DeviceSetConfig',
                       [dev, cfg(1 << b, **{k: v for k in ('boot', 'pat', 'mop', 'disp', 'dac', 'hdmitx', 'lcd',
                                                          'aff', 'syn', 'fpll')}, cid=v * 2, gop=v)], None)
                if d != 'none':
                    yield (f'dev{d} config bit {b} = {v}, flushed',) + flush(d) + (None,)
        if d == 1:
            for seq in ((9, 1), (10, 1), (9, 0), (11, 1), (10, 0), (11, 0)):
                yield (f'dev1 monitor bit {seq[0]} = {seq[1]}', 'MHAL_DISP_DeviceSetConfig',
                       [1, cfg(1 << seq[0], aff=seq[1], syn=seq[1], fpll=seq[1])], None)
                yield (f'dev1 monitor bit {seq[0]} = {seq[1]}, flushed',) + flush(1) + (None,)
            for v in (1, 0):            # two resets held and released in one call give the frame lock back
                yield (f'dev1 monitor bits 9, 10 = {v}', 'MHAL_DISP_DeviceSetConfig',
                       [1, cfg(3 << 9, aff=v, syn=v)], None)
                yield (f'dev1 monitor bits 9, 10 = {v}, flushed',) + flush(1) + (None,)
            yield 'dev1 frame lock after the two', 'peek', [0x1172, 0x3F], None
        if d == 1:
            yield 'dev destroy for no instance', 'MHAL_DISP_DeviceDestroyInstance', [devs(0)], None
    yield 'dev0 create again', 'MHAL_DISP_DeviceCreateInstance', [mem, 0, out], ('handle', 0)
    yield 'dev0 access cmdq again', 'MHAL_DISP_SetRegAccessConfig', [devs(0), w.mem(struct.pack('<II', 1, w.cmdq[0]))], None
    yield 'dev0 hdmi', 'MHAL_DISP_DeviceAddOutInterface', [devs(0), 1], None
    yield 'dev1 vga', 'MHAL_DISP_DeviceAddOutInterface', [devs(1), 4], None
    for i in range(4):
        yield f'layer{i} create', 'MHAL_DISP_VideoLayerCreateInstance', [mem, i, out], ('layer', i)
    for i in range(4):
        yield f'layer{i} bind dev1', 'MHAL_DISP_VideoLayerBind', [lambda i=i: h[f'l{i}'], devs(1)], None
    for i in (3, 2):
        yield f'layer{i} unbind dev1', 'MHAL_DISP_VideoLayerUnBind', [lambda i=i: h[f'l{i}'], devs(1)], None
    yield 'layer2 bind dev1 again', 'MHAL_DISP_VideoLayerBind', [lambda: h['l2'], devs(1)], None
    # past two layers ODCLK0 takes device 1's source, also for device 0's layers
    yield 'dev1 hdmi and vga', 'MHAL_DISP_DeviceAddOutInterface', [devs(1), 5], None
    yield 'layer3 bind dev1, hdmi and vga', 'MHAL_DISP_VideoLayerBind', [lambda: h['l3'], devs(1)], None
    yield 'dev1 lcd', 'MHAL_DISP_DeviceAddOutInterface', [devs(1), 0x10000], None
    for i in range(4):
        yield f'layer{i} unbind dev1 for dev0', 'MHAL_DISP_VideoLayerUnBind', [lambda i=i: h[f'l{i}'], devs(1)], None
    for i in range(3):
        yield f'layer{i} bind dev0 by dev1 lcd', 'MHAL_DISP_VideoLayerBind', [lambda i=i: h[f'l{i}'], devs(0)], None
    yield 'dev1 vga again', 'MHAL_DISP_DeviceAddOutInterface', [devs(1), 4], None
    for d in (0, 1):
        yield f'dev{d} vga param', 'MHAL_DISP_DeviceSetVgaParam', [devs(d), w.mem(struct.pack('<7I', 0, 60, 40, 50, 55, 70, 3))], None
        yield (f'dev{d} vga param, flushed',) + flush(d) + (None,)
    for text in (None, '1', '-5', '0 0', 'x', 'vga_drv 5\n', 'vga_drv -5\n', 'vga_drv 100\n', 'vga_drv -100\n',
                 'VGA_DRV 5\n', 'vga_drv 1 2\n'):
        yield f'turndrv {text!r}', 'sysfs:turndrv' + ('' if text is None else '=' + text), [], None
        yield 'turndrv show', 'sysfs:turndrv', [], None
    yield 'clk show', 'sysfs:clk', [], None
    for text in ('disp_432 0 432000000', 'disp_216 1 1', 'mop1 1 384000000 x', 'nothing', '',
                 'mop0', 'mop0 1', 'disp_216 1 216000000', 'mop0 1 320000000\n', 'mop1 0 240000000\n',
                 'disp432 0 1\n', 'disp216 1 216000000\n', 'disp432 1 432000000\n', 'mop1 1 384000000 x\n', '\n',
                 'mop0 1 1 2 3 288000000\n', 'clktree 0 0\n',
                 'clktree 1 320000000 384000000 432000000 216000000\n',
                 'clktree 1 320000000 384000000 432000000 216000000\n',
                 'clktree 0 1 2 3 4\n', 'clktree 0 0\n', 'nothing 1 2 3 4 5\n'):
        yield f'clk store {text!r}', f'sysfs:clk={text}', [], None
        yield 'clk show', 'sysfs:clk', [], None
    for d in (1, 0):
        yield f'dev{d} destroy', 'MHAL_DISP_DeviceDestroyInstance', [devs(d)], None
    yield 'module exit', '_DrvDispModuleDeInit', [], None
    yield 'module init after exit: ODCLK on again', '_DrvDispModuleInit', [], None
    yield 'module exit again', '_DrvDispModuleDeInit', [], None


def fold(before, vals):
    """One register's RIU values in a step as the device sees them: a run that moves each bit at most once is one
    write, its last value; a bit that moves again starts the next one, so a pulse stays two."""
    out, moved, cur = [], 0, before
    for v in vals:
        if (cur ^ v) & moved:
            out.append(cur)
            moved = 0
        moved |= cur ^ v
        cur = v
    return out + [cur]


def batch_image(entries):
    """CMDQ batch entries with no call between them as the image they leave, register by register in address order:
    the CMDQ runs them back to back, and every pulse of output's has a wait or a frame between its edges."""
    per = {}
    for a, v, m in entries:
        was, wm = per.get(a, (0, 0))
        per[a] = (was & ~m | v & m, wm | m)
    return [f'{a >> 8:04X}:{(a & 0xFF) >> 1:02X}={v:04x}/{m:04x}' for a, (v, m) in sorted(per.items())]


def run(side, only=None):
    w = side.w
    res = []
    h = {}
    known = {(b, r): w.riu_rd16(b, r) for b in OUT_BANKS for r in range(0x80)}
    for name, fn, args, kind in scenario(side, h):
        w.cur_step = name
        args = [a() if callable(a) else a for a in args]
        n0, c0, p0, k0 = len(w.events), len(w.clk_ops), len(side.parts), w.clock_mark()
        if fn.startswith('sysfs:'):
            attr, _, val = fn[6:].partition('=')
            try:
                ret = w.sysfs(attr, val if '=' in fn else None)
            except (RuntimeError, KeyError) as ex:
                ret = f'stopped: {str(ex)[-80:]}'
        elif fn == 'poke':
            ret = w.riu_wr16(*args)
        elif fn == 'pk_sram':          # ours asks picture (stood in); stock reads its flag
            side.pk_sram = args[0]
            if not side.ours:
                w.wr8(w.ko.syms['g_u8PkSramEn'], args[0])
            ret = 'ok'
        elif fn == 'peek':
            ret = w.riu_rd16(*args)
        else:
            ret, _ = w.step(name, fn, args)
        if kind and kind[0] == 'handle':
            h[kind[1]] = w.u32(args[2])
        elif kind and kind[0] == 'layer':
            h[f'l{kind[1]}'] = w.u32(args[2])
        ev = w.events[n0:]
        regs, seq, every, raw, touched = {}, [], set(), {}, set()
        for e in ev:
            if e['k'] == 'w':
                bank, reg = int(e['reg'][:4], 16), int(e['reg'][5:], 16)
                mask = (0xFF << 8 * e['byte']) if e['size'] == 1 else 0xFFFF
                touched.add((bank, reg))
                if mine(bank, reg, mask):
                    raw.setdefault((bank, reg, e['byte'], e['size']), []).append(e['val'])
                else:
                    every.add(('w', e['reg'], e['byte'], e['size'], e['val']))
            elif e['k'] == 'cmdq' and 'batch' in e:
                for a, v, m in e['batch']:
                    touched.add((a >> 8, (a & 0xFF) >> 1))
                    if mine(a >> 8, (a & 0xFF) >> 1, m):
                        seq.append((a, v, m))
                    else:
                        every.add(('b', a, v, m))
            elif e['k'] == 'cmdq' and e['slot'] != 'check_avail':
                args = e.get('args', [])
                seq.append(f"{e['slot']}{[hex(x) for x in args]}")
        for (bank, reg, byte, size), vals in raw.items():
            before = known.get((bank, reg), vals[0] << 8 * byte if size == 1 else vals[0])
            before = before >> 8 * byte & 0xFF if size == 1 else before
            seen = fold(before, vals)
            if bank in CLOCK_BANKS and seen == [before]:
                continue
            r = f'{bank:04X}:{reg:02X}'
            regs.setdefault(r, []).extend((byte, size, v) for v in seen)
            every.update(('w', r, byte, size, v) for v in seen)
        for b, r in touched:
            known[b, r] = w.riu_rd16(b, r)
        groups = []
        for x in seq:
            if isinstance(x, tuple) and groups and isinstance(groups[-1], list):
                groups[-1].append(x)
            else:
                groups.append([x] if isinstance(x, tuple) else x)
        seq = [y for g in groups for y in (batch_image(g) if isinstance(g, list) else [g])]
        every.update(('b', x) for x in seq if re.match(r'[0-9A-F]{4}:', x))
        while seq and not re.match(r'[0-9A-F]{4}:', seq[-1]):     # the flip's own calls after the last entry
            seq.pop()
        while seq and not re.match(r'[0-9A-F]{4}:', seq[0]):
            seq.pop(0)
        prints = [p for p in (re.sub(r'^\x01[0-7]|\x1b\[[0-9;]*m', '', e['text']).strip() for e in ev
                              if e['k'] == 'print') if p.startswith(OUT_PRINTS)]
        res.append({'name': name, 'ret': ret, 'regs': regs, 'seq': seq, 'every': every, 'clk': w.clk_ops[c0:],
                    'levels': w.clocks_changed(k0),
                    'prints': prints, 'parts': side.parts[p0:], 'store': val if fn.startswith('sysfs:') and '=' in fn else None})
    return res


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('--vendor', default=os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'miservice/modules/4.9.227/mhal.ko'))
    ap.add_argument('--ours', default=os.path.join(REPO, 'kmods/microcam-mhal/mhal.ko'))
    ap.add_argument('-k', help='report only the steps whose name holds this')
    ap.add_argument('-v', action='store_true')
    a = ap.parse_args()
    rv, ro = run(Side(a.vendor, False)), run(Side(a.ours, True))
    framework = klayout.release(a.ours) != '4.9.227'
    if framework:
        rv, ro = [without_pads(v) for v in rv], [without_pads(o) for o in ro]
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
                print('\n'.join('      ' + x for x in d[:40]))
            elif not cond and v is not None:
                print('      vendor:', str(v)[:1500])
                print('      ours:  ', str(o)[:1500])

    owned = twice = False
    vendor_steps = {v['name']: v for v in rv}
    our_steps = {o['name']: o for o in ro}
    for index, (v, o) in enumerate(zip(rv, ro)):
        n = v['name']
        timing = re.fullmatch(r'dev[01] kind (0x[0-9a-f]+) timing (0x[0-9a-f]+)(, flushed)?', n)
        if timing:
            k, t = (int(x, 16) for x in timing.groups()[:2])
            refused = k in (1, 4, 5) and t in NO_ANALOG_COLUMN or k == 2 and 2 <= t <= 0x26
            if refused:
                if not timing[3]:
                    empty = vendor_steps[n.rsplit(' ', 1)[0] + ' 0x30, flushed']
                    check(v['ret'] == 1 and bool(v['every'] or (rv[index + 1]['every'] - empty['every'])) and o['ret'] == 0
                          and not o['every'] and not o['seq'] and not o['clk'],
                          f'{n}: vendor programs missing column, ours refuses before writes', v['ret'], o['ret'])
                else:
                    empty_name = n.rsplit(' ', 2)[0] + ' 0x30, flushed'
                    empty = vendor_steps[empty_name]
                    check(empty['ret'] == o['ret'] and o['seq'] == empty['seq']
                          and o['every'] == our_steps[empty_name]['every'],
                          f'{n}: rejected timing left only the normal flush writes', empty['seq'], o['seq'])
                continue
        held = 'config bit 4' in n and 'flushed' not in n and not JOIN
        if held:                    # RSTMOP of device 0 is mop's register, reached through the stood-in mop hold (below)
            v['regs'].pop('1170:00', None)
        bad_sysfs = v['store'] is not None and v['prints'] and not v['every'] and not v['clk']
        if bad_sysfs:
            check(v['ret'] == len(v['store']) and o['ret'] == 0xFFFFFFEA,
                  f'{n}: vendor consumes malformed command, ours returns EINVAL', v['ret'], o['ret'])
        else:
            want, got, label = v['ret'], o['ret'], n
            if twice and n == 'clk show' and rv[index - 1]['name'] == "clk store 'clktree 0 1 2 3 4\\n'":
                want, label = want.replace('En:1', 'En:0'), f'{n} [decided: {TWICE}]'
            elif not framework and n == 'clk show' and want != got:
                want, got, label = re.sub(r'En:\d', 'En:-', want), re.sub(r'En:\d', 'En:-', got), f'{n} [decided: {BOOT_COUNT}]'
            check(want == got, f'{label}: return', want, got)
        check(v['regs'] == o['regs'], f'{n}: RIU writes of output', v['regs'], o['regs'])
        check(v['seq'] == o['seq'], f'{n}: CMDQ entries of output', v['seq'], o['seq'])
        if framework:           # every clock of DISP is the generator's: on 7.3 its level, the calls are the kernel's
            stopped = {c: (None, False) for c in DT_CLOCKS}
            if n in ('dev destroy for no instance', 'dev0 create again'):
                check(set(v['levels']) == set(DT_CLOCKS) and not o['levels'], f'{n}: clock levels [decided: {OTHER_OPEN}]',
                      v['levels'], o['levels'])
            elif twice and n == "clk store 'clktree 0 1 2 3 4\\n'":
                check(not v['levels'] and o['levels'] == stopped, f'{n}: clock levels [decided: {TWICE}]',
                      v['levels'], o['levels'])
            elif twice and n == "clk store 'clktree 0 0\\n'":
                check(v['levels'] == stopped and not o['levels'], f'{n}: clock levels [decided: {TWICE}]',
                      v['levels'], o['levels'])
                twice = False
            else:
                check(v['levels'] == o['levels'], f'{n}: clock levels', v['levels'], o['levels'])
            if n == "clk store 'clktree 1 320000000 384000000 432000000 216000000\\n'":
                twice = True
        else:
            expected = v['clk']
            if n.startswith("clk store 'clktree 1 "):
                if owned:
                    expected = [op for op in expected if op[0] not in CLOCK_REFS]
                else:
                    expected = [(op, clk, 1 if op in CLOCK_REFS else arg) for op, clk, arg in expected]
                owned = True
            elif n == 'dev0 create again':     # the stock starts what its destroy stopped
                expected = [op for op in expected if op[0] not in CLOCK_REFS]
            elif n.startswith("clk store 'clktree 0 ") or ' destroy' in n:
                if owned:
                    expected = [(op, clk, 0 if op in CLOCK_REFS else arg) for op, clk, arg in expected]
                else:
                    expected = [op for op in expected if op[0] not in CLOCK_REFS]
                owned = False
            check(expected == o['clk'], f'{n}: kernel clock calls and owned references', expected, o['clk'])
        refused = [[p for p in x['prints'] if p.startswith(REFUSALS)] for x in (v, o)]
        check(len(refused[0]) == len(refused[1]), f'{n}: a refused store logged', *refused)
        check([p for p in v['prints'] if not p.startswith(REFUSALS)] == [p for p in o['prints'] if not p.startswith(REFUSALS)],
              f'{n}: prints', v['prints'], o['prints'])
        extra = o['every'] - v['every']
        check(not extra, f'{n}: ours writes nothing the vendor did not', sorted(v['every'] - o['every'], key=str)[:12],
              sorted(extra, key=str)[:12])
        if held:
            hold = [p[2][1:3] for p in o['parts'] if p[1] == 'disp_mop_hold']
            check(len(hold) == 1 and hold[0][1] == int(n[-1]), f'{n}: RSTMOP through the mop hold', [[0, 0]], hold)
    # These requests exercise both swapped selects and the ceiling between the two rates.
    clocks = [Side(a.vendor, False).w, Side(a.ours, True).w]
    for w in clocks:
        w.step('clock map init', '_DrvDispModuleInit', [])
    for rate, vendor, ours in ((432000000, 480000000, 432000000),
                               (400000000, 480000000, 432000000),
                               (480000000, 432000000, 480000000),
                               (500000000, 432000000, 480000000)):
        cmd = f'mop0 1 {rate}\n'
        sels = {}
        for w, selected, label in zip(clocks, (vendor, ours), ('vendor', 'ours')):
            stored = w.sysfs('clk', cmd)
            sels[label] = [w.riu_rd16(0x1038, r) for r in (0x47, 0x48)]
            shown = w.sysfs('clk')
            expected = f'CLK_mop0           : En:1, ClkRate:{selected} '
            check(stored == len(cmd) and shown.splitlines()[0] == expected,
                  f'clock map {rate}: {label} reads selected rate', expected, shown)
        check(sels['vendor'] == sels['ours'], f'clock map {rate}: the select written as the DT clock tree',
              sels['vendor'], sels['ours'])
    for attr, cmd in (('clk', 'clktree 1 320000000\n'), ('clk', 'clktree 1 320000000 x 432000000 216000000\n'),
                      ('clk', 'mop0 -1 192000001\n'), ('clk', 'mop0 1 nope\n'), ('clk', 'mop1 0 5 6 240000000 x\n'),
                      ('turndrv', 'vga_drv nope\n'), ('turndrv', 'vga_drv 65541\n')):
        for w, label in zip(clocks, ('vendor', 'ours')):
            before = w.sysfs(attr)
            e, c = len(w.events), len(w.clk_ops)
            ret = w.sysfs(attr, cmd)
            wrote = any(op['k'] == 'w' for op in w.events[e:]) or bool(w.clk_ops[c:])
            if label == 'vendor':
                check(ret == len(cmd) and wrote, f'{attr} {cmd.strip()}: vendor consumes and writes')
            else:
                check(ret == 0xFFFFFFEA and not wrote and w.sysfs(attr) == before,
                      f'{attr} {cmd.strip()}: ours refuses without changes')
    for ko, ours in ((a.vendor, False), (a.ours, True)):
        side = Side(ko, ours)
        w = side.w
        w.step('external clock references', '_DrvDispModuleInit', [])
        names = [w.clock_board.get(n, n) for n in w.dt['sstar,disp']['clocks'][:len(DT_CLOCKS)]]   # as recorded
        side.clock_state.update((n, {'name': n, 'rate': 432000000, 'prepared': 1, 'enabled': 1}) for n in names)
        counts = lambda: [(side.clock_state[n]['prepared'], side.clock_state[n]['enabled']) for n in names]  # noqa: E731
        cmd = 'clktree 0 0\n'
        ret = w.sysfs('clk', cmd)
        got = counts()
        want = [(int(ours), int(ours))] * len(names)
        label = 'ours preserves' if ours else 'vendor drops'
        check(ret == len(cmd) and got == want, f'clktree off: {label} external references', want, got)
        cmd = 'clktree 1 320000000 384000000 432000000 216000000\n'
        ret = w.sysfs('clk', cmd)
        acquired = counts()
        want = [(1 + int(ours), 1 + int(ours))] * len(names)
        check(ret == len(cmd) and acquired == want, f'{label}: one reference acquired for each clock', want, acquired)
        w.step('exit after clock tree enable', '_DrvDispModuleDeInit', [])
        after = counts()
        check(after == [(1, 1)] * len(names),
              f'clktree module exit: {"ours releases its reference" if ours else "vendor leaves its reference"}',
              [(1, 1)] * len(names), after)
    image, trims, traced = {}, {}, {}
    for ko, ours in ((a.vendor, False), (a.ours, True)):
        side = Side(ko, ours)           # CCF refusing a device's clocks: their registers at the default rates
        w = side.w
        w.step('module init, CCF refusing', '_DrvDispModuleInit', [])
        side.refuse_clocks = True
        w.riu_wr16(0x1038, 0x47, 0x0101)
        w.riu_wr16(0x1038, 0x48, 0x1100)
        w.step('dev0 create, CCF refusing', 'MHAL_DISP_DeviceCreateInstance', [w.mem(bytes(8)), 0, w.mem(bytes(4))])
        image[ours] = [w.riu_rd16(0x1038, r) for r in (0x47, 0x48)]
        w = Side(ko, ours).w            # the drive tuning before any device moves the factory trim
        w.step('module init, factory trim', '_DrvDispModuleInit', [])
        for i, v in enumerate((0x12, 0x45, 0x07)):
            w.riu_wr16(0x145B, 0x1A + i, v)
        w.sysfs('turndrv', 'vga_drv 5\n')
        trims[ours] = [w.riu_rd16(0x145B, 0x1A + i) & 0x7F for i in range(3)]
        w = Side(ko, ours).w            # the MCU reset and a device close bypass the shadow: no trace of them
        out = w.mem(bytes(4))
        w.step('module init, trace', '_DrvDispModuleInit', [])
        w.step('dev0 create, trace', 'MHAL_DISP_DeviceCreateInstance', [w.mem(bytes(8)), 0, out])
        dev = w.u32(out)
        w.step('trace on', 'MHAL_DISP_DbgLevel', [w.mem(struct.pack('<I', 0x200))])
        e = len(w.events)
        w.step('dev0 mcu, trace', 'MHAL_DISP_DeviceAddOutInterface', [dev, 0x200000])
        w.step('dev0 destroy, trace', 'MHAL_DISP_DeviceDestroyInstance', [dev])
        traced[ours] = [x['text'] for x in w.events[e:] if x['k'] == 'print']
    if framework:
        check(image[True] == [0x0101, 0x1100] != image[False],
              'CCF refused: the stock turns the device clocks on through their registers, ours leaves the generator',
              image[False], image[True])
    else:
        check(image[True] == image[False] != [0x0101, 0x1100], 'CCF refused: the device clocks on through their registers',
              image[False], image[True])
    check(trims[True] == trims[False], 'turndrv before any device: moves the factory trim', trims[False], trims[True])
    check(len(traced[True]) == len(traced[False]), 'MCU reset and device close: the shadow trace as stock',
          traced[False], traced[True])
    print(f'checks: {ok} passed, {bad} failed')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())

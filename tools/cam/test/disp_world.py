#!/usr/bin/env python3
"""The world around mhal's DISP block under Unicorn, the same for the vendor's mhal.ko and for ours, and its proof run.

DISP's outer world: the caller's CMDQ table (a recording stub in every function slot: slot, arguments, the batch, the
caller's LR), the registers DISP waits for on one clock (1150:17 FPLL lock, 1150:42 bit 3, 1158:4D DMA frame index,
1154:0B FLM), the factory DAC trim in 145B:1A–1C, the reset state of 1170:00 and 1174:12, DT `sstar,disp` (six
interrupts, four clocks), the six IRQ lines (a shared line keeps every handler), the `mdisp` sysfs files and the
camera's PQ.bin as input. Every RIU write is recorded with the part that owns its bits (OWNERS, from the parts table of
the DISP design), every CMDQ call, print and IRQ request in one ordered event list.

The proof run plays the scenarios the parts' tests start from — the camera's path (create, HDMI, 3840x2160_30, layer,
port, flip, wait-done, the time-zone IRQ, dbgmg), layer binds past two layers, the write-back DMA between the two
devices, the register-shadow prints under dbgmg 0x200, PQ.bin hand-over — on the vendor's module, then on ours, and
says per step whether ours did the same. With --trace it writes the vendor's events per step as JSON.

The join: with DISP_JOIN=1 in the environment, every write belongs to every part, so each part's test
compares every register, and the tests stand in for no part.

usage: disp_world.py [--vendor KO] [--ours KO] [--pq PQ.bin] [--trace OUT.json] [-v]
  (as a library: w = DispWorld(ko); w.step('name', 'MHAL_DISP_…', [args]); w.events)"""
import argparse
import json
import os
import struct
import sys

from unicorn.arm_const import UC_ARM_REG_LR

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from mhal_emu import MhalEmu  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

REPO = os.path.abspath(os.path.join(HERE, '../../..'))
RIU_VA = 0xFD000000
RIU_END = RIU_VA + 0x800000
JOIN = os.environ.get('DISP_JOIN') == '1'
PARTS = ['core', 'regpath', 'output', 'mop', 'picture', 'irq', 'dma']

# ---- the register owner map: (bank, first reg, last reg, bit mask, part); every rule whose bits a write touches
# names an owner, so a register two parts write lists both ----
ALL = 0xFFFF
OWNERS = [
    # regpath: the DISP → CMDQ event clear / mask / status, the software flags in MOP dummy registers
    (0x1150, 0x40, 0x42, ALL, 'regpath'), (0x1160, 0x40, 0x42, ALL, 'regpath'),
    (0x1172, 0x0F, 0x0F, 0x0100, 'regpath'), (0x1177, 0x0F, 0x0F, 0x0100, 'regpath'),
    (0x1172, 0x1F, 0x1F, 0xFF00, 'regpath'), (0x1177, 0x1F, 0x1F, 0xFF00, 'regpath'),
    (0x1156, 0x23, 0x23, 0x0010, 'regpath'),
    # irq: masks, flags, clears; the frame-lock monitor shares its registers with output
    (0x1170, 0x0C, 0x0C, 0x0001, 'irq'), (0x1175, 0x0C, 0x0C, 0x0001, 'irq'),
    (0x1150, 0x02, 0x02, 0x0004, 'irq+dma'), (0x1150, 0x02, 0x03, 0x00FC, 'irq'), (0x1160, 0x02, 0x03, 0x00FC, 'irq'),
    (0x1150, 0x3B, 0x3B, ALL, 'irq'), (0x1150, 0x3D, 0x3D, ALL, 'irq'),
    (0x1154, 0x08, 0x08, 0x0201, 'irq+output'),     # the LCD mask bits the MCU mode sets
    (0x1154, 0x08, 0x08, ALL, 'irq'), (0x1154, 0x0D, 0x0D, ALL, 'irq'), (0x1171, 0x1F, 0x1F, ALL, 'irq'),
    (0x1150, 0x15, 0x15, ALL, 'output+irq'), (0x1150, 0x17, 0x17, ALL, 'output+irq'),
    (0x1150, 0x30, 0x30, ALL, 'output+irq'), (0x145B, 0x01, 0x01, ALL, 'output+irq'),
    (0x145B, 0x15, 0x15, ALL, 'output+irq'),
    # dma
    (0x1158, 0x00, 0x7F, ALL, 'dma'), (0x1150, 0x21, 0x21, 0x0300, 'dma'), (0x1151, 0x2B, 0x2C, ALL, 'dma'),
    (0x1160, 0x10, 0x11, ALL, 'dma'), (0x1160, 0x15, 0x15, ALL, 'dma'), (0x1160, 0x1B, 0x1D, ALL, 'dma'),
    (0x1037, 0x4C, 0x4C, ALL, 'dma'), (0x1150, 0x10, 0x11, ALL, 'output+dma'),
    # picture (the PQ bin's rows reach other banks too: 1125, 116A, 1150 — compared by the call, not the map)
    (0x1151, 0x30, 0x47, ALL, 'picture'), (0x1161, 0x30, 0x47, ALL, 'picture'), (0x1152, 0x00, 0x7F, ALL, 'picture'),
    (0x1153, 0x00, 0x7F, ALL, 'picture'), (0x1163, 0x00, 0x7F, ALL, 'picture'), (0x116F, 0x00, 0x7F, ALL, 'picture'),
    (0x1169, 0x00, 0x7F, ALL, 'picture'), (0x1125, 0x00, 0x7F, ALL, 'picture'), (0x116A, 0x00, 0x7F, ALL, 'picture'),
    # mop: banks 1170–1179 but the bits above; 1170:00 bit 0 also output's (RSTMOP through disp_mop_hold)
    (0x1172, 0x3F, 0x3F, ALL, 'output'), (0x1170, 0x00, 0x00, 0x0001, 'mop+output'),
    # mop in the device tops: the rotation engines' enable copies, and the window merge (picture's VGA brightness too)
    (0x1150, 0x20, 0x20, 0xC000, 'mop'), (0x1160, 0x20, 0x20, 0xC000, 'mop'), (0x1160, 0x20, 0x20, 0x1000, 'mop+picture'),
    *[(b, 0x00, 0x7F, ALL, 'mop') for b in range(0x1170, 0x117A)],
    # output: the device tops, OP2, DAC, HDMI-TX ATOP, clocks, LCD misc, TV encoder
    (0x1150, 0x00, 0x7F, ALL, 'output'), (0x1160, 0x00, 0x7F, ALL, 'output'),
    (0x1151, 0x00, 0x7F, ALL, 'output'), (0x1161, 0x00, 0x7F, ALL, 'output'),
    *[(b, 0x00, 0x7F, ALL, 'output') for b in (0x145B, 0x145A, 0x1137, 0x1038, 0x1154, 0x1156, 0x1157)],
    (0x1459, 0x00, 0x00, 0x0002, 'output'), (0x103C, 0x77, 0x77, ALL, 'output'),
]


def owners(bank, reg, mask=ALL):
    """The parts that own the bits a write of `mask` to bank:reg touches: the first rule naming a bit owns it
    ('a+b' = both parts write it); '?' for bits no rule names. In the join: every part."""
    return PARTS if JOIN else owners_by_map(bank, reg, mask)


def owners_by_map(bank, reg, mask=ALL):
    """owners() by the map alone, also in the join."""
    found, left = [], mask
    for b, lo, hi, m, part in OWNERS:
        if b == bank and lo <= reg <= hi and m & left:
            found += [p for p in part.split('+') if p not in found]
            left &= ~m
            if not left:
                break
    return found + (['?'] if left else [])


def va_reg(va):
    off = (va - RIU_VA) >> 1
    return off >> 8, (off & 0xFF) >> 1, va & 1     # bank, 16-bit register, byte


CMDQ_SLOTS = {0x0C: 'check_avail', 0x10: 'write_dummy', 0x14: 'read_dummy', 0x18: 'write_mask',
              0x1C: 'write_mask_multi', 0x20: 'script_mask_multi', 0x24: 'write_reg', 0x28: 'write_multi',
              0x2C: 'poll_bits', 0x30: 'add_wait', 0x34: 'abort_buf', 0x38: 'reset_eng', 0x3C: 'read_status',
              0x40: 'kick_off', 0x44: 'clear_trigger', 0x48: 'is_idle', 0x50: 'kick_by_tag', 0x54: 'cmd_delay',
              0x58: 'cur_cmd_cnt', 0x5C: 'poll_by_time', 0x60: 'app_dummy_addr', 0x64: 'set_weight',
              0x68: 'kick_script', 0x6C: 'get_cur_pos', 0x70: 'script_abort', 0x74: 'seek_pos', 0x78: 'get_used_size',
              0x7C: 'script_wait', 0x80: 'script_poll', 0x84: 'write_seq', 0x88: 'write_seq_mask', 0x90: 'reg_isr_cb',
              0x94: 'del_isr_cb'}
CMDQ_BYTES = 0x98


def slot_args(name, m, a):
    """A CMDQ slot's arguments after the table, as its C prototype types them (include/mhal/cmdq_if.h)."""
    if name in ('check_avail', 'write_dummy', 'add_wait', 'kick_by_tag', 'cmd_delay', 'set_weight', 'seek_pos'):
        return [a[1]]
    if name == 'write_mask':
        return [a[1], a[2] & 0xFFFF, a[3] & 0xFFFF]
    if name == 'write_reg':
        return [a[1], a[2] & 0xFFFF]
    if name == 'poll_bits':
        return [a[1], a[2] & 0xFFFF, a[3] & 0xFFFF, m.stack_arg(0) & 0xFF]
    if name == 'poll_by_time':
        return [a[1], a[2] & 0xFFFF, a[3] & 0xFFFF, m.stack_arg(0) & 0xFF, m.stack_arg(1)]
    return []


class DispWorld(MhalEmu):
    def __init__(self, ko_path, *, fpll_lock_us=2000, trim=(0x0011, 0x0022, 0x0033), mop_reset=(0, 0), **kw):
        self.events = []
        self.cur_step = None
        handlers = {f'__disp_cmdq_{off:x}': self._cmdq_slot(off) for off in CMDQ_SLOTS}
        handlers['CamOsGetMonotonicTime'] = self._monotonic     # {u32 sec, u32 nsec} on the world's clock
        handlers['disable_irq'] = lambda m, a: self._irq_ctl('disable', a[0])
        handlers['enable_irq'] = lambda m, a: self._irq_ctl('enable', a[0])
        handlers['disable_irq_nosync'] = lambda m, a: self._irq_ctl('disable_nosync', a[0])
        handlers['filp_open'] = lambda m, a: (-2) & 0xFFFFFFFF     # no file system: every file is missing (-ENOENT)
        handlers['free_irq'] = self._free_irq_seen
        handlers['request_threaded_irq'] = self._request_or_refuse
        self.refuse_irq = set()         # the lines whose request_threaded_irq answers -EBUSY
        super().__init__(ko_path, extra_handlers={**handlers, **kw.pop('extra_handlers', {})}, **kw)
        self.fpll_lock_us = fpll_lock_us
        self.fpll_since = 0             # the clock when 1150:15 last enabled the FPLL; locked fpll_lock_us after
        self.dma_frame = 0
        self.on_mmio_write_range(RIU_VA, RIU_END, self._riu_write)
        self.on_mmio_read(RIU_VA + (0x1150 << 9) + (0x17 << 2), self._read_lock)
        self.on_mmio_read(RIU_VA + (0x1150 << 9) + (0x42 << 2), lambda e, a, s: self._or16(a, 0x0008))
        self.on_mmio_read(RIU_VA + (0x1160 << 9) + (0x42 << 2), lambda e, a, s: self._or16(a, 0x0008))
        self.on_mmio_read(RIU_VA + (0x1154 << 9) + (0x0B << 2), lambda e, a, s: self._or16(a, 0x0200))
        self.on_mmio_read(RIU_VA + (0x1158 << 9) + (0x4D << 2), lambda e, a, s: self.wr16(a, self.dma_frame))
        for i, v in enumerate(trim):
            self.riu_wr16(0x145B, 0x1A + i, v)
        self.riu_wr16(0x1170, 0x00, mop_reset[0])
        self.riu_wr16(0x1174, 0x12, mop_reset[1])
        stubs = {off: self.ko.add_stub(f'__disp_cmdq_{off:x}') for off in CMDQ_SLOTS}
        self.cmdq = []
        for ch in range(3):             # one table per channel, each with its own filler bytes and ctx word
            p = self.ko.alloc(bytes((0x40 * ch + i) & 0xFF for i in range(CMDQ_BYTES)))
            for off, addr in stubs.items():
                self.ko.write(p + off, struct.pack('<I', addr))
            self.ko.write(p + 0x4C, struct.pack('<I', 0xC000 + ch))
            self.cmdq.append(p)

    # ---- the world's registers ----
    def _or16(self, va, bits):
        self.wr16(va & ~1, self.rd16(va & ~1) | bits)

    def _read_lock(self, e, va, size):
        v = self.rd16(va & ~1) & ~0x8000
        if self.now_us - self.fpll_since >= self.fpll_lock_us:
            v |= 0x8000
        self.wr16(va & ~1, v)

    def _riu_write(self, e, va, size, val):
        bank, reg, byte = va_reg(va)
        mask = (0xFF << (8 * byte)) if size == 1 else ALL
        if (bank, reg) == (0x1150, 0x15) and val & 0x0001:
            self.fpll_since = self.now_us
        self.events.append({'k': 'w', 'step': self.cur_step, 'reg': f'{bank:04X}:{reg:02X}', 'byte': byte,
                            'size': size, 'val': val, 'parts': owners(bank, reg, mask), 't': self.now_us})

    def _irq_ctl(self, what, irq):
        self.events.append({'k': 'irq_ctl', 'step': self.cur_step, 'what': what, 'irq': irq})
        return 0

    def _free_irq_seen(self, m, a):
        self.events.append({'k': 'irq_ctl', 'step': self.cur_step, 'what': 'free', 'irq': a[0]})
        return self._free_irq(m, a)

    def _request_or_refuse(self, m, a):
        return (-16) & 0xFFFFFFFF if a[0] in self.refuse_irq else self._request_threaded_irq(m, a)

    def _monotonic(self, m, a):
        m.write(a[0], struct.pack('<II', self.now_us // 1000000, self.now_us % 1000000 * 1000))
        return 0

    # ---- the caller's CMDQ table ----
    def _cmdq_slot(self, off):
        def h(m, a):
            tbl = next((i for i, p in enumerate(self.cmdq) if p == a[0]), -1)
            ev = {'k': 'cmdq', 'step': self.cur_step, 'slot': CMDQ_SLOTS[off], 'ch': tbl,
                  'lr': m.u.reg_read(UC_ARM_REG_LR) & ~1, 't': self.now_us}
            ret = 0
            if off == 0x1C:             # write_mask_multi(ifc, {u32 addr, u16 val, u16 mask}[n], n)
                ev['batch'] = [list(struct.unpack('<IHH', m.read(a[1] + i * 8, 8))) for i in range(a[2])]
                ret = a[2]
            elif off == 0x0C:           # check_avail: room
                ev['args'], ret = [a[1]], 1
            elif off in (0x3C, 0x48):   # read_status 0, is_idle 1
                m.write(a[1], struct.pack('<I', 0 if off == 0x3C else 1)[:4 if off == 0x3C else 1])
            else:
                ev['args'] = slot_args(CMDQ_SLOTS[off], m, a)
            self.events.append(ev)
            return ret
        return h

    def _printk(self, m, a):
        n = super()._printk(m, a)
        self.events.append({'k': 'print', 'step': self.cur_step, 'text': self.logs[-1]})
        return n

    # ---- driving ----
    def mem(self, data):
        return self.ko.alloc(bytes(data))

    def u32(self, p):
        return self.ko.u32(p)

    def step(self, name, fn, args=()):
        """One call of the scenario: its return value and the events it made."""
        self.cur_step = name
        n0, irq0 = len(self.events), {k: len(v) for k, v in self.irq_lines.items()}
        try:
            ret = self.call(fn, args) if fn in self.ko.syms else 'absent'
            if fn in VOID:
                ret = 'void'
        except (RuntimeError, KeyError) as ex:
            ret = f'stopped: {str(ex)[:120]}'
        for irq, line in self.irq_lines.items():
            for info in line[irq0.get(irq, 0):]:
                self.events.append({'k': 'irq_req', 'step': name, 'irq': irq, 'name': info['name'],
                                    'flags': info['flags']})
        return ret, self.events[n0:]

    def sysfs(self, name, data=None):
        """Show (data None) or store an mdisp attribute through its registered handler; the text or the result."""
        for dev, attr in self.dev_files:
            if self.ko.cstr(self.ko.u32(attr)).decode() == name:
                buf = self.ko.alloc(bytes(4096))
                if data is None:
                    n = self.call(self.ko.u32(attr + 8), [dev, attr, buf])
                    return self.ko.read(buf, max(0, min(n, 4096))).decode('latin1')
                self.ko.write(buf, data.encode() + b'\0')
                return self.call(self.ko.u32(attr + 12), [dev, attr, buf, len(data)])
        return 'absent'


# the stops that return nothing (include/mhal/core.h; the module's unload reads no r0)
VOID = ('_DrvDispModuleDeInit',)


# ---- the scenarios ----
TIMING_3840x2160_30 = 0x1C
INTF_HDMI = 1


def panel_3840x2160_30():
    """One MHAL_DISP_PanelConfig_t as mi_disp builds it from the SYSCFG panel record (CEA 3840x2160 at 30 Hz)."""
    p = bytearray(0x74)
    for off, v in ((0x18, 88), (0x1A, 296), (0x1C, 10), (0x1E, 72), (0x20, 384), (0x22, 82), (0x24, 3840),
                   (0x26, 2160), (0x2A, 4400), (0x30, 2250)):
        struct.pack_into('<H', p, off, v)
    struct.pack_into('<I', p, 0x38, 297000000)
    struct.pack_into('<III', p, 0x68, TIMING_3840x2160_30, INTF_HDMI, 1)
    return bytes(p)


def scenarios(w, pq=None):
    """Yield (step name, result, events) through the review's traces; the same calls on any tree."""
    mem = w.mem(bytes(8))
    out = w.mem(bytes(4))
    yield ('module init',) + w.step('module init', '_DrvDispModuleInit')
    yield ('dbgmg after init', w.sysfs('dbgmg'), [])
    yield ('panel table',) + w.step('panel table', 'MHAL_DISP_InitPanelConfig', [w.mem(panel_3840x2160_30()), 1])

    # 1. the camera's path: create, HDMI, 3840x2160_30, layer, port, flip, wait-done, the time-zone IRQ, dbgmg
    r = w.step('dev0 create', 'MHAL_DISP_DeviceCreateInstance', [mem, 0, out])
    dev0 = w.u32(out)
    yield ('dev0 create',) + r
    acc = w.mem(struct.pack('<II', 1, w.cmdq[0]))
    yield ('dev0 access cmdq',) + w.step('dev0 access cmdq', 'MHAL_DISP_SetRegAccessConfig', [dev0, acc])
    yield ('dev0 hdmi',) + w.step('dev0 hdmi', 'MHAL_DISP_DeviceAddOutInterface', [dev0, INTF_HDMI])
    tim = w.mem(struct.pack('<II', TIMING_3840x2160_30, 0))
    yield ('dev0 timing',) + w.step('dev0 timing', 'MHAL_DISP_DeviceSetOutputTiming', [dev0, INTF_HDMI, tim])
    yield ('dev0 enable',) + w.step('dev0 enable', 'MHAL_DISP_DeviceEnable', [dev0, 1])
    r = w.step('layer0 create', 'MHAL_DISP_VideoLayerCreateInstance', [mem, 0, out])
    lay0 = w.u32(out)
    yield ('layer0 create',) + r
    yield ('layer0 bind',) + w.step('layer0 bind', 'MHAL_DISP_VideoLayerBind', [lay0, dev0])
    la = w.mem(struct.pack('<HHHHIII', 0, 0, 3840, 2160, 3840, 2160, 11))
    yield ('layer0 attr',) + w.step('layer0 attr', 'MHAL_DISP_VideoLayerSetAttr', [lay0, la])
    yield ('layer0 enable',) + w.step('layer0 enable', 'MHAL_DISP_VideoLayerEnable', [lay0, 1])
    r = w.step('port0 create', 'MHAL_DISP_InputPortCreateInstance', [mem, lay0, 0, out])
    port0 = w.u32(out)
    yield ('port0 create',) + r
    pa = w.mem(struct.pack('<HHHHHH', 0, 0, 3840, 2160, 3840, 2160))
    yield ('port0 attr',) + w.step('port0 attr', 'MHAL_DISP_InputPortSetAttr', [port0, pa])
    yield ('port0 enable',) + w.step('port0 enable', 'MHAL_DISP_InputPortEnable', [port0, 1])
    fr = w.mem(struct.pack('<IIII3Q3II', 11, 0, 0, 0, 0x21000000, 0x217E9000, 0, 3840, 3840, 0, 0))
    yield ('port0 flip',) + w.step('port0 flip', 'MHAL_DISP_InputPortFlip', [port0, fr])
    fl = w.mem(struct.pack('<BxxxI', 1, w.cmdq[0]))
    yield ('dev0 regflip',) + w.step('dev0 regflip', 'MHAL_DISP_SetRegFlipConfig', [dev0, fl])
    wd = w.mem(struct.pack('<II', 0, w.cmdq[0]))
    yield ('dev0 waitdone',) + w.step('dev0 waitdone', 'MHAL_DISP_SetRegWaitDoneConfig', [dev0, wd])
    # the time-zone IRQ of device 0 (slot 2): VDE fall flagged in 1150:02 bit 4, the clock moved one frame
    virq = next((irq for irq, line in w.irq_lines.items() if any(i['name'] == 'mdisp_interisr0' for i in line)), None)
    w.now_us += 33333
    w.riu_wr16(0x1150, 0x02, 0x0010)
    w.cur_step = 'dev0 vde irq'
    n0 = len(w.events)
    try:
        res = w.fire_irq(virq) if virq is not None else 'no handler'
    except (RuntimeError, KeyError) as ex:
        res = f'stopped: {str(ex)[:120]}'
    yield ('dev0 vde irq', res, w.events[n0:])
    yield ('dbgmg after irq', w.sysfs('dbgmg'), [])
    tz = w.mem(bytes(4))
    yield ('dev0 timezone',) + w.step('dev0 timezone', 'MHAL_DISP_DeviceGetTimeZone', [dev0, tz])
    di = w.mem(bytes(0x10))
    yield ('dev0 display info',) + w.step('dev0 display info', 'MHAL_DISP_DeviceGetDisplayInfo', [dev0, di])
    yield ('display info bytes', w.ko.read(di, 0xE).hex(), [])

    # 2. the register-shadow prints: dbgmg 0x200, then a buffered write in CMDQ mode and its kick
    lvl = w.mem(struct.pack('<I', 0x200))
    yield ('dbglevel 0x200',) + w.step('dbglevel 0x200', 'MHAL_DISP_DbgLevel', [lvl])
    yield ('dev0 bgcolor (shadow)',) + w.step('dev0 bgcolor (shadow)', 'MHAL_DISP_DeviceSetBackGroundColor',
                                              [dev0, 0x00102030])
    yield ('dev0 regflip (shadow)',) + w.step('dev0 regflip (shadow)', 'MHAL_DISP_SetRegFlipConfig', [dev0, fl])
    lvl0 = w.mem(bytes(4))
    yield ('dbglevel 0',) + w.step('dbglevel 0', 'MHAL_DISP_DbgLevel', [lvl0])

    # 3. layer binds past two: layers 0..3 on device 1 (layers 2 / 3 cannot bind to device 0)
    r = w.step('dev1 create', 'MHAL_DISP_DeviceCreateInstance', [mem, 1, out])
    dev1 = w.u32(out)
    yield ('dev1 create',) + r
    lays = [lay0]
    for i in (1, 2, 3):
        r = w.step(f'layer{i} create', 'MHAL_DISP_VideoLayerCreateInstance', [mem, i, out])
        lays.append(w.u32(out))
        yield (f'layer{i} create',) + r
    yield ('layer0 unbind dev0',) + w.step('layer0 unbind dev0', 'MHAL_DISP_VideoLayerUnBind', [lay0, dev0])
    yield ('layer2 bind dev0 (refused)',) + w.step('layer2 bind dev0 (refused)', 'MHAL_DISP_VideoLayerBind',
                                                   [lays[2], dev0])
    for i in (0, 1, 2, 3):
        yield (f'layer{i} bind dev1',) + w.step(f'layer{i} bind dev1', 'MHAL_DISP_VideoLayerBind', [lays[i], dev1])
    for i in (3, 2):
        yield (f'layer{i} unbind dev1',) + w.step(f'layer{i} unbind dev1', 'MHAL_DISP_VideoLayerUnBind',
                                                  [lays[i], dev1])

    # 4. the write-back DMA from device 0 to device 1
    r = w.step('dma create', 'MHAL_DISP_DmaCreateInstance', [mem, 0, out])
    dma = w.u32(out)
    yield ('dma create',) + r
    bind = w.mem(struct.pack('<II', dev0, dev1))
    yield ('dma bind',) + w.step('dma bind', 'MHAL_DISP_DmaBind', [dma, bind])
    da = w.mem(struct.pack('<IIIHHIIIIHH', 0, 11, 0, 3840, 2160, 0, 0, 11, 0, 720, 576))
    yield ('dma attr',) + w.step('dma attr', 'MHAL_DISP_DmaSetAttr', [dma, da])
    db = w.mem(struct.pack('<B7x3Q3IHHH6x', 1, 0x22000000, 0x22065400, 0, 720, 720, 0, 576, 0, 3))
    yield ('dma buffer',) + w.step('dma buffer', 'MHAL_DISP_DmaSetBufferAttr', [dma, db])
    w.dma_frame = 3
    fl2 = w.mem(struct.pack('<BxxxI', 1, w.cmdq[2]))
    yield ('dma regflip',) + w.step('dma regflip', 'MHAL_DISP_SetRegFlipConfig', [dma, fl2])
    yield ('attach',) + w.step('attach', 'MHAL_DISP_DeviceAttach', [dev0, dev1])
    yield ('detach',) + w.step('detach', 'MHAL_DISP_DeviceDetach', [dev0, dev1])
    yield ('dma unbind',) + w.step('dma unbind', 'MHAL_DISP_DmaUnBind', [dma, bind])
    yield ('dma destroy',) + w.step('dma destroy', 'MHAL_DISP_DmaDestoryInstance', [dma])

    # 5. PQ.bin hand-over (flags 1: the bin)
    if pq:
        data = open(pq, 'rb').read()
        pqc = w.mem(struct.pack('<III', 1, len(data), w.mem(data)))
        yield ('pq bin',) + w.step('pq bin', 'MHAL_DISP_DeviceSetPqConfig', [dev0, pqc])

    # 6. the way down
    yield ('port0 destroy',) + w.step('port0 destroy', 'MHAL_DISP_InputPortDestroyInstance', [port0])
    for i in (0, 1):
        yield (f'layer{i} unbind dev1',) + w.step(f'layer{i} unbind dev1', 'MHAL_DISP_VideoLayerUnBind',
                                                  [lays[i], dev1])
    for i in range(4):
        yield (f'layer{i} destroy',) + w.step(f'layer{i} destroy', 'MHAL_DISP_VideoLayerDestoryInstance', [lays[i]])
    yield ('dev1 destroy',) + w.step('dev1 destroy', 'MHAL_DISP_DeviceDestroyInstance', [dev1])
    yield ('dev0 destroy',) + w.step('dev0 destroy', 'MHAL_DISP_DeviceDestroyInstance', [dev0])
    yield ('module exit',) + w.step('module exit', '_DrvDispModuleDeInit')


def summary(events):
    w = [e for e in events if e['k'] == 'w']
    parts = {}
    for e in w:
        for p in e['parts']:
            parts[p] = parts.get(p, 0) + 1
    cq = [e['slot'] for e in events if e['k'] == 'cmdq']
    return {'writes': len(w), 'parts': parts, 'cmdq': len(cq),
            'batch': sum(len(e.get('batch', ())) for e in events if e['k'] == 'cmdq'),
            'slots': sorted(set(cq)), 'prints': sum(e['k'] == 'print' for e in events),
            'irq_req': [e['name'] for e in events if e['k'] == 'irq_req']}


IMAGED = ('output', 'mop', 'dma')     # the parts whose writes are compared as the device is left by them (and merged())


def merged(bank, reg):
    """picture's registers compared as the device is left by them too (ours writes each once, the vendor's in parts and
    again): the colour engines' control, coefficients and brightness, the peaking bands."""
    return (bank in (0x1151, 0x1161) and 0x30 <= reg <= 0x47 or (bank, reg) == (0x1152, 0x13)
            or bank == 0x116F and 0x18 <= reg <= 0x1B)


def imaged(bank, reg, mask):
    return merged(bank, reg) or any(p in IMAGED for p in owners_by_map(bank, reg, mask))


def output_image(events, riu=True):
    """comparable()'s events of a step with the writes of output, mop and dma (IMAGED) as the device is left by them: their
    entries of a CMDQ batch as the image they leave, in address order where the first of them stood (the CMDQ runs a
    batch back to back); their RIU writes and the clock gates and selects of 1137 / 1038 as the bytes each register is
    left at, after the step's other events (a pulse is the part's own test's); with riu False, of output's RIU writes only
    those clock gates.
    The room a batch asks for follows its length, so its count is not compared."""
    out, left = [], {}
    for e in events:
        if e[0] == 'cmdq' and e[1] == 'check_avail':
            e = e[:3] + ('[room]',)
        if e[0] == 'w':
            bank, reg = int(e[1][:4], 16), int(e[1][5:], 16)
            mask = 0xFF << 8 * e[2] if e[3] == 1 else 0xFFFF
            if bank in (0x1137, 0x1038) or 'mop' in owners_by_map(bank, reg, mask) or riu and imaged(bank, reg, mask):
                lo, hi = left.get(e[1], (None, None))
                if e[3] == 2:
                    lo, hi = e[4] & 0xFF, e[4] >> 8
                elif e[2]:
                    hi = e[4]
                else:
                    lo = e[4]
                left[e[1]] = lo, hi
                continue
        if e[0] == 'cmdq' and e[3].startswith('[['):
            batch, image, at = json.loads(e[3]), {}, None
            rest = []
            for a, v, m in batch:
                if imaged(a >> 8, (a & 0xFF) >> 1, m):
                    was, wm = image.get(a, (0, 0))
                    image[a] = (was & ~m | v & m, wm | m)
                    at = len(rest) if at is None else at
                else:
                    rest.append([a, v, m])
            if image:
                rest[at:at] = [[a, v, m] for a, (v, m) in sorted(image.items())]
                e = e[:3] + (json.dumps(rest),)
        out.append(e)
    return out + [('w', r) + left[r] for r in sorted(left)]


def every_write(w, events):
    """A step's RIU writes and CMDQ entries as a set, those of output, mop and dma (IMAGED) as the device is left by them: a
    register they wrote on the RIU as its value after the step, their entries of a CMDQ batch merged per register. They
    write a register in one masked write where the vendor writes it in parts, output a clock gate only where its value
    changes."""
    out, regs = set(), set()
    for e in events:
        if e['k'] == 'w':
            bank, reg = int(e['reg'][:4], 16), int(e['reg'][5:], 16)
            if imaged(bank, reg, (0xFF << 8 * e['byte']) if e['size'] == 1 else 0xFFFF):
                regs.add((bank, reg))
            else:
                out.add(('w', e['reg'], e['byte'], e['size'], e['val']))
        elif e['k'] == 'cmdq' and 'batch' in e:
            image = {}
            for a, v, m in e['batch']:
                if imaged(a >> 8, (a & 0xFF) >> 1, m):
                    was, wm = image.get(a, (0, 0))
                    image[a] = (was & ~m | v & m, wm | m)
                else:
                    out.add(('b', a, v, m))
            out.update(('b', a, v, m) for a, (v, m) in image.items())
    return out | {('w', f'{b:04X}:{r:02X}', 0, 2, w.riu_rd16(b, r)) for b, r in regs}


def comparable(events):
    """What a step's two runs must agree on: writes (register, value), CMDQ calls (slot, args, batch), IRQ requests."""
    out = []
    for e in events:
        if e['k'] == 'w':
            out.append(('w', e['reg'], e['byte'], e['size'], e['val']))
        elif e['k'] == 'cmdq':
            out.append(('cmdq', e['slot'], e['ch'], json.dumps(e.get('batch', e.get('args')))))
        elif e['k'] == 'irq_ctl':
            out.append(('irq_ctl', e['what'], e['irq']))
        elif e['k'] == 'irq_req':
            out.append(('irq', e['irq'], e['name'], e['flags']))
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('--vendor', default=os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'miservice/modules/4.9.227/mhal.ko'))
    ap.add_argument('--ours', default=os.path.join(REPO, 'kmods/microcam-mhal/mhal.ko'))
    ap.add_argument('--pq', help="the camera's PQ.bin")
    ap.add_argument('--trace', help="write the vendor's events per step as JSON")
    ap.add_argument('-v', action='store_true')
    a = ap.parse_args()

    runs = {}
    for side, ko in (('vendor', a.vendor), ('ours', a.ours)):
        w = DispWorld(ko)
        runs[side] = [(n, r, ev) for n, r, ev in scenarios(w, a.pq)]
    same = diff = 0
    print(f'{"step":28} {"vendor":>10} {"ours":>10}  vendor: writes by part / cmdq calls (batch) / prints / irq')
    for (n, rv, ev), (_, ro, eo) in zip(runs['vendor'], runs['ours']):
        s = summary(ev)
        ok = (rv == ro and output_image(comparable(ev)) == output_image(comparable(eo)))
        same += ok
        diff += not ok
        parts = ','.join(f'{p}{c}' for p, c in sorted(s['parts'].items()))
        rvs = str(rv)[:10] if not isinstance(rv, int) else hex(rv) if rv > 9 else str(rv)
        ros = str(ro)[:10] if not isinstance(ro, int) else hex(ro) if ro > 9 else str(ro)
        print(f'{n:28} {rvs:>10} {ros:>10}  {"same" if ok else "DIFF"}  {parts or "-"} / {s["cmdq"]} '
              f'({s["batch"]}) / {s["prints"]} / {",".join(s["irq_req"]) or "-"}')
        if a.v and isinstance(rv, str) and len(rv) > 10:
            print('   vendor:', rv.replace('\n', ' | ')[:400])
    print(f'steps: {same} the same on ours, {diff} not')
    if a.trace:
        with open(a.trace, 'w') as f:
            json.dump([{'step': n, 'ret': r, 'events': ev} for n, r, ev in runs['vendor']], f)
        print('trace:', a.trace)


if __name__ == '__main__':
    main()

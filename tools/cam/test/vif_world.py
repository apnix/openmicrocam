#!/usr/bin/env python3
"""Run VIF's reference scenarios against the vendor mhal.ko under Unicorn.

Usage: vif_world.py [--vendor KO] [--trace OUT.json]
As a library: w = VifWorld(ko); w.step(name, entry, args); w.events
"""

import argparse
import json
import re
import struct
from collections import deque
from pathlib import Path

from unicorn import UC_HOOK_CODE
from unicorn.arm_const import UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_R0, UC_ARM_REG_R1
from unicorn.arm_const import UC_ARM_REG_SP

from koload import ARGS, RET, STACK, STACK_SZ
import klayout
from mhal_emu import MhalEmu, RIU_SIZE, RIU_VA, elf_section_bounds, riu_va, s32
import os  # noqa: E402
import sys  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

REPO = Path(__file__).resolve().parents[3]
VENDOR = Path(hostconf.get('MICROCAM_SYSROOT')) / 'miservice/modules/4.9.227/mhal.ko'
VIF_IRQ = 0x59
VIF_BANKS = range(0x1304, 0x1308)
WDMA_BANKS = (0x1308, 0x130b, 0x1348, 0x1349)
WDMA_DONE = (0, 1, 2, 3, 0x28, 0x29, 0x2a, 0x2b, *range(0x2c, 0x34))
FRAME_US = 33_333
ISPSCL = {
    'DrvIspScl_Yuv2B_H_DN': 4,
    'DrvIspScl_Yuv2B_H_DN_Status': 2,
    'DrvIspScl_Yuv2B_Enable': 3,
    'DrvIspScl_Yuv2B_Config': 3,
    'DrvIspScl_Yuv2B_SetRunningMode': 3,
    'DrvIspScl_YuvPipe_Settle': 4,
}
# The methods of /dev/vif the tests call: their names in the module's kernel layout (mhal_emu's layout).
FOPS = {'read': 'FOPS_READ', 'write': 'FOPS_WRITE', 'ioctl': 'FOPS_IOCTL', 'open': 'FOPS_OPEN', 'release': 'FOPS_RELEASE'}
# board.dts sstar,vif. Each row gives the pad settings in the order of PAD_KEYS.
PAD_KEYS = ('par_mode', 'par_rst_mode', 'par_pdn_mode', 'par_mclk_mode',
            'mipi_mode', 'mipi_ctrl_mode', 'mipi_rst_mode', 'mipi_pdn_mode', 'mipi_mclk_mode',
            'bt656_mode', 'bt656_mclk_mode', 'bt1120_mode')
PAD_VALUES = ((1, 1, 2, 1, 1, 1, 0, 0, 0, 8, 0, 1),
              (1, 1, 1, 1, 0, 0, 0, 0, 0, 10, 0, 9),
              (None, None, None, None, 1, 2, 0, 0, 0),
              (None, None, None, None, 1, 1, 0, 0, 0))
# On 7.3 the pads are pinctrl's, never mhal's: the stock's writes of the pad banks are left out of what is compared,
# set once a world runs a 7.3 module (ours); the state selected stands for them (MhalEmu.pad_states).
PAD_BANKS = (0x101E, 0x103C, 0x103E)
CLOCK_BANK = 0x1038             # 7.3: the clock framework's; ours sets the MCLK there through it
PADS_BY_PINCTRL = False


def check(actual, expected, what):
    if actual != expected:
        raise AssertionError(f'{what}: got {actual!r}, expected {expected!r}')


def words(*values):
    return struct.pack(f'<{len(values)}I', *values)


def frame(address, cookie, width=640, height=480):
    return (struct.pack('<4Q2I4HQ', address, 0, 0, 0, width * 2, 0, 0, 0, width, height, 0)
            + words(3, 0, cookie, 0x2a, 1, 0, 0, 0))


# The register writes the hardware acts on, kept in their order (hardware_view). In a channel bank: a flip of
# .00 [15] channel enable, [3:0] the reset, status and sensor pins; a flip of a sub-channel's input mask .08–.0b [0],
# of the TDM enable .3c [0] and of the interrupt masks .5b, .60, .64; every write to the window control .40 that
# stores a table slot ([8]; a load is seen in what the code does with the words) and to the interrupt force and clear registers .5c, .5d, .65, .6a. The
# settle writes to .3e after a window access are kept as one settle: nothing is polled, and stock's own paths differ
# in their number. In a WDMA engine block: a flip of the enable w.00 [0] or auto [4], every write to the trigger
# w.10 and the status clear w.12 / w.16. The ISP path enables 1302.05, the reset lines 1302.08 / 1302.09 and the
# FIFO reset 1302.18, the pipe resets 1342.46, and every change of a clock (113a, 1038).
CHANNEL_FLIPS = {0x00: 0x800f, 0x08: 1, 0x09: 1, 0x0a: 1, 0x0b: 1, 0x3c: 1, 0x5b: 0x1ff, 0x60: 0xffff, 0x64: 0xf}
CHANNEL_ALWAYS = {0x5c, 0x5d, 0x65, 0x6a}
ENGINE_FLIPS = {0x00: 0x11}
ENGINE_ALWAYS = {0x10, 0x12, 0x16}
OTHER_FLIPS = {(0x1302, 0x05): 0x7}
OTHER_ALWAYS = {(0x1302, 0x08), (0x1302, 0x09), (0x1302, 0x18), (0x1342, 0x46)}
CLOCK_BANKS = (0x113a, 0x1038)


def acting(bank, reg, old, new):
    if bank in VIF_BANKS:
        if reg in CHANNEL_ALWAYS or reg == 0x40 and new & 0x100:
            return True
        return bool((old ^ new) & CHANNEL_FLIPS.get(reg, 0))
    if bank in WDMA_BANKS:
        if reg % 0x20 in ENGINE_ALWAYS:
            return True
        return bool((old ^ new) & ENGINE_FLIPS.get(reg % 0x20, 0))
    if (bank, reg) in OTHER_ALWAYS:
        return True
    if bank in CLOCK_BANKS:
        return old != new
    return bool((old ^ new) & OTHER_FLIPS.get((bank, reg), 0))


def hardware_view(events):
    """The step as the hardware sees it: the acting writes and every other event in their order, each acting write
    as the register's value it leaves; between two of them, the registers the writes changed, with the values they
    left, whatever the order and the number of the writes. The interrupt's request and affinity come last: when the
    probe requests it is the implementation's choice (stock before the sources are masked, the core after)."""
    result, changed, start = [], {}, {}
    registration = [e for e in events if e[0] in ('irq-request', 'affinity')]
    for event in events:
        if event[0] in ('irq-request', 'affinity'):
            continue
        if event[0] != 'write':
            if changed:
                result.append(('state', sorted(changed.items())))
            changed, start = {}, {}
            result.append(event)
            continue
        _, bank, reg, byte, size, value, old = event
        mask = ((1 << (size * 8)) - 1) << (byte * 8) & 0xffff
        new = (old & ~mask) | (value << (byte * 8) & mask)
        if bank in VIF_BANKS and reg == 0x3e:
            if changed:
                result.append(('state', sorted(changed.items())))
            changed, start = {}, {}
            if result[-1:] != [('settle', bank, new & 1)]:
                result.append(('settle', bank, new & 1))
            continue
        if acting(bank, reg, old, new):
            if changed:
                result.append(('state', sorted(changed.items())))
            changed, start = {}, {}
            result.append(('act', bank, reg, new))
            continue
        key = (bank, reg)
        start.setdefault(key, old)
        changed[key] = new
        if new == start[key]:
            del changed[key]
            del start[key]
    if changed:
        result.append(('state', sorted(changed.items())))
    return result + registration


class VifWorld(MhalEmu):
    def __init__(self, ko, *, revision=0, package=0, ispscl_replies=None, replay_ispscl=True):
        self.events = []
        self.tables = {}
        self.armed = [deque() for _ in WDMA_DONE]
        self.landing = {}
        self.mask_deadline = None
        self.copy_limit = None
        self.alloc_error = False
        self.file_error = False
        self.allocations = {}
        self.next_miu = 0x01000000
        self.files = {}
        self.ispscl_replies = dict(ispscl_replies or {})
        self.replay_ispscl = replay_ispscl
        self.ispscl_calls = []
        self.isrcb_targets = {}
        self.isrcb_live = set()         # the handles registrations returned and no release took back
        self.boundary_calls = None
        global PADS_BY_PINCTRL
        PADS_BY_PINCTRL |= klayout.release(ko) != '4.9.227'
        dt = {f'vif_sr{pad}_{key}': [value] for pad, values in enumerate(PAD_VALUES)
              for key, value in zip(PAD_KEYS, values) if value is not None}
        handlers = {
            '_set_bit': self._set_bit,
            'CamOsIrqSetAffinityHint': self._affinity,
            'irq_set_affinity_hint': self._affinity,
            'CamOsChipRevision': lambda m, a: revision,
            'CamOsGetTimeOfDay': self._time,
            'CamOsGetMonotonicTime': self._time,
            'CamOsDirectMemMiuToPhys': lambda m, a: a[0] + 0x20000000,
            'CamOsDirectMemPhysToMiu': lambda m, a: a[0] - 0x20000000,
            'Chip_Get_Package_Type': lambda m, a: package,
            'arm_copy_from_user': self._copy_user,
            '_copy_from_user': self._copy_user,
            'sscanf': self._scan,
            'CamOsDirectMemAlloc': self._direct_alloc,
            'CamOsDirectMemRelease': self._direct_free,
            'CamOsDirectMemPhysToVirt': self._phys_to_virt,
            'filp_open': self._file_open,
            'filp_close': self._file_close,
            'vfs_write': self._file_write,
        }
        for name in ISPSCL:
            handlers[name] = self._ispscl(name)
        super().__init__(ko, dt={'sstar,vif': dt}, extra_handlers=handlers)
        self.export_entries = {}
        for name, (base, end, _) in elf_section_bounds(ko).items():
            if name in ('__ksymtab', '__ksymtab_gpl') or name.startswith(('___ksymtab+', '___ksymtab_gpl+')):
                for address in range(base, end, self.layout['KSYM_SIZE']):
                    target, string = struct.unpack('<II', self.ko.read(address, 8))
                    self.export_entries[self.ko.cstr(string).decode()] = target
        self.on_mmio_write_range(RIU_VA, RIU_VA + RIU_SIZE, self._riu_write)
        for bank in VIF_BANKS:
            self.on_mmio_read(riu_va(bank, 0x40), self._window_control_read)
            self.on_mmio_read(riu_va(bank, 0x40, 1), self._window_control_read)
        for bank in WDMA_BANKS:
            for sub in range(4):
                self.on_mmio_read(riu_va(bank, 0x10 + sub * 0x20), self._trigger_read)
        self.on_sleep_cb = self._sleep
        self.set_revision(revision)
        for name in (*ISPSCL, 'ISRCB_Proc', 'ISRCB_RegisterCallback', 'ISRCB_UnRegisterCallback'):
            address = self.ko.syms.get(name, 0) & ~1
            if address:
                self.u.hook_add(UC_HOOK_CODE, self._entry, begin=address, end=address, user_data=name)
        self.event_cb = self._callback('mi_event', self._mi_event)
        self.pts_cb = self._callback('mi_pts', self._mi_pts)
        self.mem_ops = self.ko.alloc(words(*(self._callback('mi_mem_' + name, self._mi_memory(name))
                                             for name in ('alloc', 'free', 'map', 'unmap', 'flush'))))
        # access_ok() reads thread_info.addr_limit from this emulated kernel stack.
        for address in range(STACK, STACK + STACK_SZ, 0x2000):
            self.ko.write(address + 8, words(0xbfffffff))

    def rec(self, kind, *args):
        self.events.append([kind, *args])

    def call(self, fn, args=(), limit=4_000_000_000):
        return super().call(self.export_entries.get(fn, fn), args, limit)

    def step(self, name, fn, args=(), *, expected=None, output=None, wide=False):
        start, logs = len(self.events), len(self.logs)
        try:
            result = self.call(fn, args) if isinstance(fn, (str, int)) else fn(*args)
            if wide:
                result |= self.u.reg_read(UC_ARM_REG_R1) << 32
            if expected is not None:
                check(result, expected, name)
            if output is not None:
                result = [result, output()]
        except Exception as exc:
            raise RuntimeError(f'{name}: {exc}') from exc
        return {'step': name, 'ret': result, 'events': self.events[start:], 'prints': self.logs[logs:]}

    def _callback(self, name, fn):
        self.ko.h[name] = fn
        return self.ko.add_stub(name)

    def _mi_event(self, m, a):
        ch, event, elem, context = a
        data = m.read(elem, 0x58).hex() if event == 1 and elem else None
        self.rec('mi-event', ch, event, context, data, self.irq_status(ch))
        return 0

    def _mi_pts(self, m, a):
        pts = self.now_us + (1 << 32)
        self.rec('mi-pts', pts)
        m.write(a[0], struct.pack('<Q', pts))
        return 0

    def _mi_memory(self, name):
        def record(m, a):
            self.rec('mi-memory', name, a)
            return -1
        return record

    def _ispscl(self, name):
        def invoke(m, a):
            args = a[:ISPSCL[name]]
            if name.endswith('_Config'):
                args = [*args[:2], m.read(args[2], 0x26).hex() if args[2] else None]
            result = self.ispscl_replies.get(name, -1)
            self.boundary_call(name, args, result)
            return result
        return invoke

    def expect_boundary(self, calls):
        """Install ordered (name, args, result) expectations for a partial test."""
        self.boundary_calls = deque(calls)

    def boundary_call(self, name, args, result):
        call = (name, args, result)
        self.rec('boundary', *call)
        if self.boundary_calls is not None:
            check(call, self.boundary_calls.popleft() if self.boundary_calls else None, 'boundary call')
        return result

    def check_boundary(self):
        check(list(self.boundary_calls), [], 'unconsumed boundary calls')
        self.boundary_calls = None

    def _entry(self, u, addr, size, name):
        args = [u.reg_read(reg) for reg in ARGS]
        if name in ISPSCL:
            lr = u.reg_read(UC_ARM_REG_LR)
            self.ispscl_calls.append((name, lr & ~1))
            if self.replay_ispscl:
                u.reg_write(UC_ARM_REG_R0, self._ispscl(name)(self.ko, args) & 0xffffffff)
                u.reg_write(UC_ARM_REG_PC, lr)
        elif name == 'ISRCB_RegisterCallback':
            self.rec('isrcb-register', args[0], args[2])
            self.isrcb_targets.setdefault(args[0], set()).add(args[1])
            self.on_return(u, lambda handle: self.isrcb_live.add(handle))
        elif name == 'ISRCB_UnRegisterCallback':
            # A second release of the same slot changes no live callback.
            if args[0] in self.isrcb_live:
                self.isrcb_live.discard(args[0])
                self.rec('isrcb-unregister', True)
        else:
            self.rec('isrcb', args[0])

    def on_return(self, u, sink):
        """sink(r0) once, when the function just entered returns."""
        box = []

        def back(u2, address, size, _):
            u2.hook_del(box[0])
            sink(u2.reg_read(UC_ARM_REG_R0))
        lr = u.reg_read(UC_ARM_REG_LR) & ~1
        box.append(u.hook_add(UC_HOOK_CODE, back, begin=lr, end=lr))

    def _set_bit(self, m, a):
        bit, base = a[:2]
        address = base + 4 * (bit // 32)
        m.write(address, words(m.u32(address) | 1 << (bit % 32)))
        return 0

    def _affinity(self, m, a):
        self.rec('affinity', a[0], m.u32(a[1]) if a[1] else None)
        return 0

    def _request_threaded_irq(self, m, a):
        ret = super()._request_threaded_irq(m, a)
        self.rec('irq-request', a[0], self.irqs[a[0]]['name'], a[3])
        return ret

    def _free_irq(self, m, a):
        self.rec('irq-free', a[0])
        return super()._free_irq(m, a)

    def _window_control_read(self, env, address, size):
        high = (address & ~1) + 1
        self.wr8(high, self.rd8(high) & ~0x81)

    def _trigger_read(self, env, address, size):
        self.wr8(address, self.rd8(address) & ~1)

    def _riu_write(self, env, address, size, value):
        bank, offset = divmod(address - RIU_VA, 0x200)
        reg, byte = divmod(offset, 4)
        if not (PADS_BY_PINCTRL and bank in PAD_BANKS + (CLOCK_BANK,)):
            self.rec('write', bank, reg, byte, size, value, self.riu_rd16(bank, reg))
        if bank in VIF_BANKS and reg in (0x40, 0x6a, 0x5d):
            old = self.riu_rd16(bank, reg)
            word = value if size == 2 else (old & ~(0xff << (8 * byte))) | value << (8 * byte)
            if reg == 0x40:
                key = (bank, (word >> 9) & 0xf, word & 0xf)
                if word & 0x100:
                    data = tuple(self.riu_rd16(bank, r) for r in range(0x42, 0x46))
                    self.tables[key] = data
                    self.rec('table-write', *key, data)
                if word & 0x8000:
                    data = self.tables.get(key, (0, 0, 0, 0))
                    for r, val in enumerate(data, 0x46):
                        self.riu_wr16(bank, r, val)
            else:
                clear = value << (8 * byte) if size == 1 else value
                status = 0x70 if reg == 0x6a else 0x5f
                self.riu_wr16(bank, status, self.riu_rd16(bank, status) & ~clear)
        elif bank in WDMA_BANKS and reg % 0x20 == 0x10 and byte == 0:
            if value & 1 and self.riu_rd16(bank, reg - 0x10) & 1:
                sub = reg // 0x20
                dma = WDMA_BANKS.index(bank) * 4 + sub
                base = riu_va(bank, sub * 0x20)
                addr = (self.rd16(base + 0x20) | (self.rd16(base + 0x24) & 0xfff) << 16) << 4
                fence = self.rd16(riu_va(bank, (0x18, 0x38, 0x1a, 0x3a)[sub]))
                self.armed[dma].append((addr, fence))
                self.rec('wdma-arm', dma, addr, fence)
        elif (bank == 0x1342 and reg <= 0x16 and reg % 4 == 2
              or bank == 0x1302 and 0x2a <= reg <= 0x42 and reg % 4 == 2):
            status = self.riu_rd16(bank, reg + 1)
            self.riu_wr16(bank, reg + 1, status & ~(value << (8 * byte)))

    def received(self, ch, width, height, *, field=0):
        bank = 0x1304 + ch // 4
        for reg, val in ((0x50, width), (0x51, height), (0x54, width), (0x55, height), (0x57, height)):
            self.riu_wr16(bank, reg, val)
        self.riu_wr16(bank, 0x30, (self.riu_rd16(bank, 0x30) & ~0x400) | (field << 10))

    def efuse(self, *, cut_down=False, cap=False):
        self.riu_wr16(0x101f, 0x26, (0x800 if cut_down else 0) | (4 if cap else 0))
        self.riu_wr16(0x101f, 0x2e, int(cut_down))

    def irq_status(self, ch):
        return (self.riu_rd16(0x1304 + ch // 4, 0x70) >> (4 * (ch % 4))) & 0xf

    def irq(self, ch, bits, elapsed=0, *, nested=False):
        self.now_us += elapsed
        bank = 0x1304 + ch // 4
        self.riu_wr16(bank, 0x70, self.riu_rd16(bank, 0x70) | bits << (4 * (ch % 4)))
        self.rec('irq', ch, bits, self.now_us)
        if not nested:
            return self.fire_irq(VIF_IRQ)

        # A timer event interrupted the process poll. Use a lower stack and restore its CPU state.
        saved = self.u.context_save()
        info = self.irqs[VIF_IRQ]
        self.irq_depth += 1
        try:
            self.u.reg_write(UC_ARM_REG_SP, (self.u.reg_read(UC_ARM_REG_SP) - 0x200) & ~7)
            self.u.reg_write(UC_ARM_REG_LR, RET | 1)
            self.u.reg_write(UC_ARM_REG_R0, VIF_IRQ)
            self.u.reg_write(UC_ARM_REG_R1, info['dev_id'])
            self.u.emu_start(info['handler'] | 1, RET, count=4_000_000)
            check(self.u.reg_read(UC_ARM_REG_PC) & ~1, RET, 'nested IRQ return')
            return self.u.reg_read(UC_ARM_REG_R0)
        finally:
            self.irq_depth -= 1
            self.u.context_restore(saved)

    def delayed_line(self, delay_us, ch=0):
        self.mask_deadline = (self.now_us + delay_us, ch)

    def _time(self, m, a):
        seconds, micros = divmod(self.now_us, 1_000_000)
        m.write(a[0], words(seconds, micros * 1000))
        return 0

    def _sleep(self, env, unit, amount):
        if self.mask_deadline and self.now_us >= self.mask_deadline[0]:
            _, ch = self.mask_deadline
            self.mask_deadline = None
            self.irq(ch, 2, nested=True)

    def fence_switch(self, dma, *, wrong=False):
        address, fence = self.armed[dma].popleft()
        bank, sub = WDMA_BANKS[dma // 4], dma % 4
        check(dma in self.landing, False, 'previous DMA completion')
        self.landing[dma] = (address, fence)
        self.riu_wr16(bank, (0x19, 0x39, 0x1b, 0x3b)[sub], fence + int(wrong))
        self.riu_wr16(bank, sub * 0x20 + 3, self.riu_rd16(bank, sub * 0x20 + 3) | 0x3000)
        self.rec('wdma-fence', dma, fence + int(wrong))
        return fence

    def complete(self, dma):
        addr, _ = self.landing.pop(dma)
        bank, sub = WDMA_BANKS[dma // 4], dma % 4
        lo = sub * 0x20 + 0x14 if sub != 3 else 0x5e
        self.riu_wr16(bank, lo, addr >> 4)
        self.riu_wr16(bank, lo + 1, addr >> 20)
        self.rec('wdma-done', dma, addr)
        self.raise_wdma_done(dma)
        return addr

    def raise_wdma_done(self, dma):
        return self.fire_fifo(WDMA_DONE[dma])

    def fire_fifo(self, event):
        return self.call_in_irq('ISRCB_Proc', [event])

    def _copy_user(self, m, a):
        dest, src, size = a[:3]
        count = size if self.copy_limit is None else min(size, self.copy_limit)
        self.rec('user-copy', size, count)
        m.write(dest, m.read(src, count))
        return size - count

    def _scan(self, m, a):
        text, fmt = m.cstr(a[0]).decode(), m.cstr(a[1]).decode()
        fields = text.split()
        specs = re.findall(r'%\d*([sduxXi])', fmt)
        check(len(specs), fmt.count('%'), f'formats in {fmt}')
        words_out = [*a[2:], *(m.stack_arg(i) for i in range(max(0, len(specs) - 2)))]
        for index, (field, spec, dest) in enumerate(zip(fields, specs, words_out)):
            if spec == 's':
                m.write(dest, field.encode() + b'\0')
            else:
                try:
                    base = {'x': 16, 'X': 16, 'i': 0}.get(spec, 10)
                    value = int(field, base)
                except ValueError:
                    return index
                m.write(dest, words(value & 0xffffffff))
        return min(len(fields), len(specs))

    def _direct_alloc(self, m, a):
        name, size, va, pa = a
        self.rec('alloc', m.cstr(name).decode(), size, self.alloc_error)
        if self.alloc_error:
            return -1
        miu = self.next_miu
        self.next_miu += (size + 0xfff) & ~0xfff
        addr = m.alloc(bytes(size))
        phys = miu + 0x20000000
        self.allocations[phys] = (addr, size)
        for out, value in ((va, addr), (pa, phys), (m.stack_arg(0), miu)):
            m.write(out, words(value))
        return 0

    def _phys_to_virt(self, m, a):
        phys = a[0]
        for base, (va, size) in self.allocations.items():
            if base <= phys < base + size:
                return va + phys - base
        raise AssertionError(f'unknown DMA physical address {phys:#x}')

    def _direct_free(self, m, a):
        self.rec('free', a[1])
        for phys, pair in self.allocations.items():
            if pair == tuple(a[:2]):
                del self.allocations[phys]
                return 0
        raise AssertionError(f'unknown DMA allocation {a[:2]}')

    def _file_open(self, m, a):
        path = m.cstr(a[0]).decode()
        self.rec('file-open', path, a[1], a[2], self.file_error)
        if self.file_error:
            return -2
        ptr = m.alloc(bytes(256))
        self.files[ptr] = path
        return ptr

    def _file_write(self, m, a):
        file, addr, size, position = a
        if file not in self.files:
            # The stock VifFileOpen misses the error pointer. Record it at the vfs_write boundary.
            self.rec('file-write-bad', s32(file), size)
            return -9
        self.rec('file-write', self.files[file], size, m.read(addr, min(size, 16)).hex())
        pos = struct.unpack('<Q', m.read(position, 8))[0]
        m.write(position, struct.pack('<Q', pos + size))
        return size

    def _file_close(self, m, a):
        self.rec('file-close', self.files.pop(a[0], s32(a[0])))
        return 0

    def set_revision(self, revision):
        """The chip's revision: 4.9's mhal asks CamOs, 7.3's reads register 001E.67 (bits 15:8, plus 1); 0, which no
        chip reports, reads there as 256."""
        self.ko.h['CamOsChipRevision'] = lambda m, a: revision
        self.riu_wr16(0x1E, 0x67, ((revision - 1) & 0xFF) << 8)

    def fops(self, kind, *args):
        fops = self.misc_devs['vif']['fops']
        return self.call(self.ko.u32(fops + self.layout[FOPS[kind]]), args)

    def debug_write(self, text):
        data = text.encode() + b'\0'
        return self.fops('write', 0, self.ko.alloc(data), len(data), 0)

    def sysfs(self, name):
        for dev, attr in self.dev_files:
            if self.ko.cstr(self.ko.u32(attr)).decode() == name:
                buf = self.ko.alloc(bytes(4096))
                count = self.call(self.ko.u32(attr + 8), [dev, attr, buf])
                return self.ko.read(buf, count).decode()
        raise KeyError(name)


def setup(w, *, hdr=0, dma=False, pipe=0, port=0, pixel=0x2a):
    width, height = (640, 480) if dma or hdr else (3840, 2160)
    yield w.step('registry', 'ISRCB_EarlyInit', expected=0)
    yield w.step('probe', 'DrvVif_Init', expected=0,
                 output=lambda: [sorted(w.misc_devs), sorted(w.irqs), len(w.dev_files)])
    yield w.step('mhal init', 'MHal_VIF_Init', expected=0)
    yield w.step('pad map', 'MHal_VIF_SetVIFDev2SensorPadMux', [0, w.ko.alloc(words(0, 0, 1, 2, 3))], expected=0)
    yield w.step('pads', 'DrvVif_SetIOPad', [0, 4, 0], expected=0)
    yield w.step('mclk', 'DrvVif_SetMclk', [0, 1, 24000], expected=0)
    group = w.ko.alloc(words(4, 3, hdr, *([0] * 9)))
    yield w.step('group config', 'MHal_VIF_GroupSetConfig', [0, group, w.mem_ops], expected=0)
    yield w.step('group enable', 'MHal_VIF_GroupEnable', [0], expected=0)
    for ch in range(2 if hdr else 1):
        w.received(ch, width, height)
        dev = w.ko.alloc(struct.pack('<4H8I', 0, 0, width, height, pixel, 1, 0, 0, 0, 0, 0, 0))
        yield w.step(f'dev {ch} config', 'MHal_VIF_DevSetConfig', [ch, dev], expected=0)
        yield w.step(f'dev {ch} enable', 'MHal_VIF_DevEnable', [ch], expected=0)
    for event in (0, 1, 2, 4):
        yield w.step(f'event {event}', 'MHal_VIF_RegisterEventCallback', [0, event, w.event_cb, 0, 0x100 + event],
                     expected=0)
    yield w.step('PTS callback', 'MHal_VIF_RegisterGetPtsCallback', [w.pts_cb], expected=0)
    yield w.step('pipe route', 'MHal_VIF_PipeSetConfig', [0, pipe, w.ko.alloc(words(1, 0))], expected=0)
    yield port_config(w, pipe, port, 1, dma, width, height, pixel)


def port_config(w, pipe, port, on, dma, width, height, pixel=0x2a):
    cfg = struct.pack('<2I4H6I', on, 0, 0, 0, width, height, height, width, int(dma), pixel, 0, 0)
    return w.step('port on' if on else 'port off', 'MHal_VIF_PortSetConfig',
                  [pipe, port, w.ko.alloc(cfg)], expected=0)


def teardown(w, *, pipe=0, hdr=False):
    yield w.step('pipe release', 'MHal_VIF_PipeSetConfig', [0, pipe, w.ko.alloc(words(0, 0))], expected=0)
    for ch in range(2 if hdr else 1):
        yield w.step(f'dev {ch} disable', 'MHal_VIF_DevDisable', [ch], expected=0)
    yield w.step('group reset', 'MHal_VIF_GroupReset', [0, 0], expected=0)
    yield w.step('group disable', 'MHal_VIF_GroupDisable', [0], expected=0)
    yield w.step('mhal deinit', 'MHal_VIF_Deinit', expected=0)
    yield w.step('remove', 'DrvVif_Deinit', expected=0,
                 output=lambda: [sorted(w.misc_devs), sorted(w.irqs), len(w.dev_files)])


def stat(w, name, pipe, port=0):
    out = w.ko.alloc(bytes(0x34))
    return w.step(name, 'MHal_VIF_PortStatQuery', [pipe, port, out], expected=0,
                  output=lambda: w.ko.read(out, 0x34).hex())


def query(w, name, count):
    out = w.ko.alloc(words(0xffffffff))
    step = w.step(name, 'MHal_VIF_QueryFrames', [0, 0, out], expected=0, output=lambda: w.ko.u32(out))
    check(step['ret'][1], count, name)
    return step


def realtime(w):
    yield from setup(w)
    yield w.step('unmask', 'MHal_VIF_InputMask', [0, 0], expected=0)
    for n in range(10):
        start = w.step(f'frame {n + 1} start', w.irq, [0, 1, FRAME_US * 7 // 10], expected=1)
        check(kinds(start, 'mi-event', 'isrcb'),
              [['mi-event', 0, 0, 0x100, None, 1], ['isrcb', 8]], 'start before IRQ clear')
        check(w.irq_status(0), 0, 'start IRQ cleared')
        yield start
        line = w.step(f'frame {n + 1} line', w.irq, [0, 2, FRAME_US - FRAME_US * 7 // 10], expected=1)
        check(kinds(line, 'isrcb'), [['isrcb', 0x18]], 'line IRQ dispatch')
        check(w.irq_status(0), 0, 'line IRQ cleared')
        yield line
    yield w.step('FIFO full', w.call_in_irq, ['ISRCB_Proc', [0x38]])
    yield stat(w, 'realtime stats', 0)
    for name in ('vif_ints', 'vif_info'):
        yield w.step(name, w.sysfs, [name])
    yield w.step('debug open', w.fops, ['open', 0, 0], expected=0)
    yield w.step('debug read', w.fops, ['read', 0, 0, 0, 0], expected=0)
    yield w.step('debug ioctl wrong type', w.fops, ['ioctl', 0, 0, 0], expected=0xffffffe7)
    reset = w.ko.alloc(bytes(0x60))
    yield w.step('debug ioctl reset', w.fops, ['ioctl', 0, 0x80605642, reset], expected=0)
    w.copy_limit = 4
    yield w.step('debug ioctl short copy', w.fops, ['ioctl', 0, 0x80605642, reset], expected=0xfffffff2)
    yield w.step('debug write short copy', w.debug_write, ['pdbg 0 1'], expected=9)
    w.copy_limit = None
    yield w.step('debug invalid command', w.debug_write, ['unknown'], expected=8)
    yield w.step('debug valid command', w.debug_write, ['pdbg 0 1'], expected=9)
    yield w.step('debug release', w.fops, ['release', 0, 0], expected=0)
    yield port_config(w, 0, 0, 0, False, 3840, 2160)
    pad_map = (2, 3, 2, 1, 0)
    yield w.step('change pad map before remove', 'MHal_VIF_SetVIFDev2SensorPadMux',
                 [0, w.ko.alloc(words(*pad_map))], expected=0)
    yield from teardown(w)
    yield w.step('reprobe', 'DrvVif_Init', expected=0)
    out = w.ko.alloc(bytes(20))
    persisted = w.step('persisted pad map', 'MHal_VIF_GetVIFDev2SensorPadMux', [0, out], expected=0,
                       output=lambda: struct.unpack('<5I', w.ko.read(out, 20)))
    check(persisted['ret'][1], pad_map, 'pad map after reprobe')
    yield persisted
    yield w.step('remove again', 'DrvVif_Deinit', expected=0)


def hdr_mask(w):
    yield from setup(w, hdr=1)

    def mask_bits():
        return [w.riu_rd16(0x1304, reg) & 1 for reg in (8, 9)]

    check(mask_bits(), [1, 1], 'initial pair mask')
    w.delayed_line(1500)
    delayed = w.step('delayed pair unmask', 'MHal_VIF_InputMask', [0, 0], expected=0, output=mask_bits)
    check(kinds(delayed, 'irq'), [['irq', 0, 2, 1500]], 'line IRQ during mask wait')
    check(delayed['ret'][1], [0, 0], 'unmasked pair')
    yield delayed
    timeout = w.step('pair mask timeout', 'MHal_VIF_InputMask', [0, 1], expected=0xffffffff, output=mask_bits)
    check(timeout['ret'][1], [0, 0], 'pair after timeout')
    yield timeout
    late = w.step('late line applies mask', w.irq, [0, 2], expected=1, output=mask_bits)
    check(late['ret'][1], [1, 1], 'pair after the late line')
    yield late
    yield port_config(w, 0, 0, 0, False, 640, 480)
    yield from teardown(w, hdr=True)


def isp_abi(w):
    cfg = w.ko.alloc(words(1, 0))
    yield w.step('route channel 1 to pipe 2', 'MHal_VIF_PipeSetConfig', [1, 2, cfg], expected=0)
    out = w.ko.alloc(words(0xdeadbeef))
    channel = w.step('ISP reads channel 1 through out', 'DrvVif_GetVifChnByPipe', [2, out], expected=0,
                     output=lambda: w.ko.u32(out))
    check(channel['ret'][1], 1, 'logical channel written to out')
    yield channel

    # Seed a wide counter through the vendor's metadata writer.
    w.call('DrvVif_SetMetaDataCnt', [2, 0, 0x12345678, 0xabcd])
    for getter in ('DrvVif_GetSensorFrmCnt64', 'MHal_Vif_GetSensorFrmCnt64'):
        yield w.step(f'{getter} returns both words', getter, [2], expected=0xabcd12345678, wide=True)

    cfg = w.ko.alloc(words(0, 0))
    yield w.step('release pipe 2', 'MHal_VIF_PipeSetConfig', [1, 2, cfg], expected=0)


def wdma(w):
    yield from setup(w, dma=True, pipe=1)
    yield w.step('unmask', 'MHal_VIF_InputMask', [0, 0], expected=0)
    for n in range(3):
        yield w.step(f'queue {n}', 'MHal_VIF_QueueFrameBuffer',
                     [0, 0, w.ko.alloc(frame(0x200000 + n * 0x100000, 0x42 + n))], expected=0)
    yield w.step('arm first', w.irq, [0, 2], expected=1)
    yield query(w, 'armed is not ready', 0)
    yield w.step('arm second', w.irq, [0, 2], expected=1)
    yield w.step('wrong fence', lambda: w.fence_switch(1, wrong=True))
    yield w.step('frame start with wrong fence', w.irq, [0, 1, FRAME_US], expected=1)
    yield query(w, 'wrong fence is not ready', 0)
    yield w.step('first WDMA done', w.complete, [1], expected=0x200000)
    yield w.step('switch second fence', w.fence_switch, [1])
    yield w.step('frame start and PTS', w.irq, [0, 1, FRAME_US], expected=1)
    yield w.step('frame count at ring 1', 'DrvVif_GetSensorFrmCnt64', [1], expected=2, wide=True)
    yield w.step('frame count for dev 0', 'MHal_Vif_GetSensorFrmCnt64', [0], expected=0, wide=True)
    yield w.step('frame count for channel -1', 'DrvVif_GetSensorFrmCnt64', [0xffffffff], expected=0, wide=True)
    yield w.step('frame count for invalid dev', 'MHal_Vif_GetSensorFrmCnt64', [16], expected=0xffffffffffffffff,
                 wide=True)
    yield query(w, 'ready for dequeue', 1)
    elem = w.ko.alloc(bytes(0x58))
    dequeued = w.step('dequeue', 'MHal_VIF_DequeueFrameBuffer', [0, 0, elem], expected=0,
                      output=lambda: w.ko.read(elem, 0x58).hex())
    check(struct.unpack('<Q', w.ko.read(elem, 8))[0], 0x200000, 'dequeued address')
    check(struct.unpack('<Q', w.ko.read(elem + 0x30, 8))[0], w.now_us + (1 << 32), 'dequeued PTS')
    check(w.ko.u32(elem + 0x40), 0x42, 'dequeued cookie')
    yield dequeued
    yield stat(w, 'WDMA stats', 1)
    yield port_config(w, 1, 0, 0, True, 640, 480)
    late = w.step('late WDMA done after stop', w.complete, [1], expected=0x300000)
    check(kinds(late, 'mi-event'), [], 'late completion after stop')
    yield late
    yield port_config(w, 1, 0, 1, True, 640, 480)
    yield query(w, 'restart ring empty', 0)
    restarted = stat(w, 'restart stats', 1)
    stats = bytes.fromhex(restarted['ret'][1])
    check(stats[4:8], bytes(4), 'restarted ring indices')
    check(stats[0x2c:], bytes([3] * 8), 'restarted ring slots')
    yield restarted
    yield w.step('queue after restart', 'MHal_VIF_QueueFrameBuffer',
                 [0, 0, w.ko.alloc(frame(0x500000, 0x55))], expected=0)
    arm = w.step('arm after restart', w.irq, [0, 2], expected=1)
    check(kinds(arm, 'wdma-arm'), [['wdma-arm', 1, 0x500000, 0]], 'first arm after restart')
    yield arm
    yield port_config(w, 1, 0, 0, True, 640, 480)
    yuv = w.ko.alloc(struct.pack('<4H8I', 0, 0, 640, 480, 0, 1, 0, 0, 0, 0, 0, 0))
    yield w.step('YUV input for port 1', 'MHal_VIF_DevSetConfig', [0, yuv], expected=0)
    yield port_config(w, 1, 1, 1, True, 640, 480)
    yield w.step('queue port 1', 'MHal_VIF_QueueFrameBuffer',
                 [0, 1, w.ko.alloc(frame(0x600000, 0x56))], expected=0)
    arm = w.step('arm port 1', w.irq, [0, 2], expected=1)
    check(kinds(arm, 'wdma-arm'), [['wdma-arm', 9, 0x600000, 0]], 'port 1 WDMA')
    yield arm
    yield w.step('frame start on port 1', w.irq, [0, 1, FRAME_US], expected=1)
    yield w.step('frame count at port 1 ring', 'DrvVif_GetSensorFrmCnt64', [9], expected=1, wide=True)
    yield port_config(w, 1, 1, 0, True, 640, 480)
    yield from isp_abi(w)
    yield from teardown(w, pipe=1)


def kinds(step, *names):
    return [e for e in step['events'] if e[0] in names]


def debug_frames(w):
    """The /dev/vif frame commands: allocator and file failures, CPU VA / MIU / PA and release."""
    yield from setup(w, dma=True, pipe=1)
    yield w.step('unmask', 'MHal_VIF_InputMask', [0, 0], expected=0)
    # alloc_buf / free_buf fetch DrvVifGetSysMemAlloc's ops and only mark the id; no allocator runs [R ELF].
    for text in ('alloc_buf 0 64', 'free_buf 0'):
        step = w.step(f'debug {text.split()[0]}', w.debug_write, [text])
        check(kinds(step, 'alloc', 'free', 'mi-memory'), [], f'{text}: allocator calls')
        yield step
    w.alloc_error = True
    step = w.step('qframe allocation failure', w.debug_write, ['qframe 0 1 10 640 480'])
    w.alloc_error = False
    check(kinds(step, 'alloc'), [['alloc', 'WDMA0', 640 * 480 * 2, True]], 'failed allocation')
    yield step
    yield query(w, 'nothing queued after failure', 0)
    for n in range(3):
        yield w.step(f'qframe {n}', w.debug_write, ['qframe 0 1 10 640 480'])
    check(len(w.allocations), 3, 'qframe allocations')
    yield w.step('arm 0', w.irq, [0, 2], expected=1)
    yield w.step('arm 1', w.irq, [0, 2], expected=1)
    yield w.step('fence 0', w.fence_switch, [1])
    yield w.step('frame start 0', w.irq, [0, 1, FRAME_US], expected=1)
    yield w.step('done 0', w.complete, [1])
    yield w.step('fence 1', w.fence_switch, [1])
    yield w.step('frame start 1', w.irq, [0, 1, FRAME_US], expected=1)
    yield query(w, 'frame 0 ready', 1)
    w.file_error = True
    step = w.step('dqframe file failure', w.debug_write, ['dqframe 0 /tmp/vif.raw'])
    w.file_error = False
    check([e[0] for e in kinds(step, 'file-open', 'file-write', 'file-write-bad', 'free')],
          ['file-open', 'file-write-bad', 'free'], 'dqframe on a failed open')
    yield step
    yield w.step('arm 2', w.irq, [0, 2], expected=1)
    # Frame start finishes the fill slot only when the next slot is armed and the fence reads the fill slot.
    yield w.step('done 1', w.complete, [1])
    yield w.step('frame start 2', w.irq, [0, 1, FRAME_US], expected=1)
    yield query(w, 'frame 1 ready', 1)
    step = w.step('dqframe', w.debug_write, ['dqframe 0 /tmp/vif.raw'])
    check([e[0] for e in kinds(step, 'file-open', 'file-write', 'file-close', 'free')],
          ['file-open', 'file-write', 'file-close', 'free'], 'dqframe')
    yield step
    # The frame still in the ring at stop keeps its buffer: the debug commands never free it.
    check(len(w.allocations), 1, 'qframe buffers left')
    yield port_config(w, 1, 0, 0, True, 640, 480)
    yield from teardown(w, pipe=1)


def scenarios(ko):
    for scenario in (realtime, hdr_mask, wdma, debug_frames):
        for step in scenario(VifWorld(ko)):
            yield {'scenario': scenario.__name__, **step}


def main():
    parser = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    parser.add_argument('--vendor', type=Path, default=VENDOR)
    parser.add_argument('--trace', type=Path, help='write the vendor events, prints, returns and outputs as JSON')
    args = parser.parse_args()
    steps = []
    for step in scenarios(args.vendor):
        steps.append(step)
        print(f"{step['scenario']}/{step['step']}: {step['ret']!r}"[:180], flush=True)
    if args.trace:
        args.trace.write_text(json.dumps(steps, indent=2) + '\n')
    print(f'{len(steps)} vendor steps passed')


if __name__ == '__main__':
    main()

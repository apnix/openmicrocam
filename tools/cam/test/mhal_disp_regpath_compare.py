#!/usr/bin/env python3
"""DISP regpath of microcam-mhal against the vendor's mhal.ko under the emulator (disp_world.py).

The same calls and start state go to the vendor's regpath and to ours, and what each does is compared: the return
value, the RIU writes, every call into the caller's CMDQ table (slot, table, the arguments that carry meaning, each
batch entry {addr, val, mask} in order), the prints, the sleeps, the lock order, and the channel state read back (the
counts, the access mode). Two levels:
  - the entries: the vendor's HalDispUtility* called by name on a channel HalDispUtilityInit opened, ours' disp_ch_* /
    disp_w* on a channel disp_ch_open opened; every write is regpath's here, so every write is compared;
  - the handshakes: the vendor's four exports SetRegAccessConfig / SetRegFlipConfig / SetRegWaitDoneConfig /
    SetCmdqInterface on a device (and a DMA) its own exports made, ours' disp_ch_access / _flip / _waitdone /
    _dma_flip / _set_iface on an open channel; the set-up's regpath writes are compared, the vendor's set-up ends with
    a CPU kick of what the other parts queued (ours' stands in for them with nothing queued), and a flip with enable 0
    zeroes the counts on both sides; under test, the writes and batch entries of regpath and of no owner are compared,
    and every batch sent, also one of other parts' entries only (those entries are the join's: their hooks are stubs
    here).
In the join (DISP_JOIN=1, disp_world.py) every write is compared, and ours' handshakes and devices go through the same
exports as the vendor's, on the full DISP.
The vendor's run supplies the reference. Decided cases check ours' differences on purpose on both sides.

usage: mhal_disp_regpath_compare.py [--vendor KO] [--ours KO] [-v] [-k CASE]"""
import argparse
import json
import os
import re
import struct
import sys

from unicorn import UC_HOOK_CODE

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from mhal_emu import MhalEmu  # noqa: E402
from disp_world import DispWorld, CMDQ_SLOTS, CMDQ_BYTES, slot_args, owners, panel_3840x2160_30, REPO, TIMING_3840x2160_30, JOIN, output_image  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

VENDOR = os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'miservice/modules/4.9.227/mhal.ko')
OURS = os.path.join(REPO, 'kmods/microcam-mhal/mhal.ko')


# core's refusal lines in the join, the vendor's and ours: the core test's; ours' regpath lines start with RP_PRINT
CORE_PRINTS = ('MHAL_DISP_', '_DrvDispIf', 'DrvDispIf', 'HalDispIfQuery', '_DrvDispCtx', 'disp: ')
RP_PRINT = 'disp: regpath: '

DMA_OUT_H = 480                 # the DMA's output height; its ring height differs, so the poll shows which it waits for


def R(bank, reg):
    return bank << 8 | reg << 1


class RpWorld(DispWorld):
    """disp_world with the CMDQ slots' meaningful arguments, scripted slot returns, sleeps and lock operations."""

    def __init__(self, ko):
        self.cq_ret = {}            # slot name -> list of returns, the last one repeats
        h = {}
        for op, inner in (('lock', MhalEmu._mutex_lock), ('unlock', MhalEmu._mutex_unlock)):
            for name in (f'mutex_{op}', f'CamOsMutex{op.capitalize()}'):
                h[name] = self._mx(op, inner)
        h['CamOsGetTimeOfDay'] = self._tod
        super().__init__(ko, extra_handlers=h)
        self.on_sleep_cb = lambda e, k, v: self.events.append({'k': 'sleep', 'what': k, 'v': v})

    def _tod(self, m, a):
        self.now_us += 1            # a busy wait on the time of day ends
        m.write(a[0], struct.pack('<II', self.now_us // 1000000, self.now_us % 1000000))
        return 0

    def _mx(self, op, inner):
        def h(m, a):
            self.events.append({'k': 'mx', 'op': op})
            return inner(self, m, a)
        return h

    def _cmdq_slot(self, off):
        name = CMDQ_SLOTS[off]

        def h(m, a):
            tbl = next((i for i, p in enumerate(self.cmdq) if p == a[0]), -1)
            ev = {'k': 'cmdq', 'slot': name, 'ch': tbl}
            if name == 'write_mask_multi':
                ev['batch'] = [list(struct.unpack('<IHH', m.read(a[1] + i * 8, 8))) for i in range(a[2] & 0xFFFF)]
            else:
                ev['args'] = slot_args(name, m, a)
            if name == 'read_status':
                m.write(a[1], struct.pack('<I', self._next(name, 0)))
            self.events.append(ev)
            if name == 'write_mask_multi':
                return self._next(name, a[2] & 0xFFFF)
            return self._next(name, {'check_avail': 1}.get(name, 0))
        return h

    def _next(self, name, dflt):
        q = self.cq_ret.get(name)
        if not q:
            return dflt
        return q.pop(0) if len(q) > 1 else q[0]


# ---- the two sides behind one set of verbs ----
class Side:
    def __init__(self, ko):
        self.w = RpWorld(ko)
        self.tbl = self.w.cmdq

    def mem(self, b):
        return self.w.mem(b)

    def c(self, fn, *args):
        return self.w.call(fn, list(args))

    def dbg(self, mask):
        raise NotImplementedError


class Vendor(Side):
    name = 'vendor'

    def __init__(self, ko):
        super().__init__(ko)
        self.ctx0 = self.w.ko.syms['gstDispUtilityCmdqCtx']
        self.devs = {}
        self.dma = None

    def ch(self, i):
        return 0 if i is None else self.ctx0 + 0x50 * i

    def dbg(self, mask):
        self.c('MHAL_DISP_DbgLevel', self.mem(struct.pack('<I', mask)))

    # entries
    def open(self, i):
        return 'ok' if self.c('HalDispUtilityInit', i) == 1 else 'fail'

    def close(self, i):
        return 'ok' if self.c('HalDispUtilityDeInit', i) == 1 else 'fail'

    def mode(self, i, cmdq):
        self.c('HalDispUtilitySetRegAccessMode', i, int(cmdq))

    def is_cmdq(self, i):
        return self.c('HalDispUtilityGetRegAccessMode', i) == 1

    def iface(self, i, t):
        self.c('HalDispUtilitySetCmdqInf', t, i)

    def w16(self, i, a, v, m):
        self.c('HalDispUtilityW2BYTEMSK', a, v, m, self.ch(i))

    def w8(self, i, a, v, m):
        self.c('HalDispUtilityWBYTEMSK', a, v, m, self.ch(i))

    def w16_cmdq_now(self, i, a, v, m):
        self.c('HalDispUtilityAddW2BYTEMSK', a, v, m, self.ch(i))

    def w16_now(self, a, v, m):
        self.c('HalDispUtilityW2BYTEMSKDirect', a, v, m, self.ch(0))   # it takes the shadow off a context

    def w16_raw(self, a, v, m):
        self.c('HalDispUtilityW2BYTEMSKDirectAndNoshadow', a, v, m)

    def r16(self, a):
        return self.c('HalDispUtilityR2BYTEDirect', a) & 0xFFFF

    def kick(self, i):
        self.c('HalDispUtilityW2BYTEMSKDirectCmdqWrite', self.ch(i))
        return 'ok'

    def mark_delay(self, i, t):
        self.c('HalDispUtilityWriteDelayCmd', t, self.ch(i))

    def mark_poll(self, i, a, v, m, ns, eq):
        self.c('HalDispUtilityWritePollCmd', a, v, m, ns, eq, self.ch(i))

    def mark_frame(self, i):
        self.c('HalDispUtilityWriteWaitDoneCmd', self.ch(i))

    def delay(self, i, t):
        self.c('HalDispUtilityAddDelayCmd', self.ch(i), t)

    def wait_event(self, i):
        self.c('HalDispUtilityAddWaitCmd', self.ch(i))

    def poll(self, i, a, v, m, ns, eq):
        return self.c('HalDispUtilityPollWait', self.w.ko.u32(self.ch(i) + 0x18), a, v, m, ns, eq)

    def frames(self, i, n):
        self.c('__HalDispIfSetDelayWait', self.ch(i), n)

    def counts(self, i):
        return list(struct.unpack('<HHHB', self.w.ko.read(self.ch(i) + 0x1C, 7)))

    def poke_count(self, i, k, n):     # k: 0 flips, 1 wait-dones, 2 syncs
        self.w.ko.write(self.ch(i) + 0x1C + 2 * k, struct.pack('<H', n))

    # a device made by the vendor's own exports
    def device(self, d, intf):
        out = self.mem(bytes(4))
        if not self.devs:
            self.c('_DrvDispModuleInit')
            self.c('MHAL_DISP_InitPanelConfig', self.mem(panel_3840x2160_30()), 1)
        r = self.c('MHAL_DISP_DeviceCreateInstance', self.mem(bytes(8)), d, out)
        self.devs[d] = self.w.ko.u32(out)
        self.c('MHAL_DISP_DeviceAddOutInterface', self.devs[d], intf)
        self.leave_empty(d)
        return 'ok' if r == 1 else 'fail'

    def leave_empty(self, i):
        """Out of the join: the other parts' writes a set-up queued go out now (the CPU replays them, the channel has
        no table yet), as ours' set-up stands in for those parts with nothing queued."""
        if not JOIN:
            self.kick(i)

    def destroy(self, d):
        return 'ok' if self.c('MHAL_DISP_DeviceDestroyInstance', self.devs.pop(d)) == 1 else 'fail'

    def dma_device(self):
        self.device(0, 1)
        self.device(1, 1)
        out = self.mem(bytes(4))
        self.c('MHAL_DISP_DmaCreateInstance', self.mem(bytes(8)), 0, out)
        self.dma = self.w.ko.u32(out)
        self.c('MHAL_DISP_DmaBind', self.dma, self.mem(struct.pack('<II', self.devs[0], self.devs[1])))
        self.c('MHAL_DISP_DmaSetAttr', self.dma,
               self.mem(struct.pack('<IIIHHIIIIHH', 0, 11, 0, 3840, 2160, 0, 0, 11, 0, 720, DMA_OUT_H)))
        self.c('MHAL_DISP_DmaSetBufferAttr', self.dma,
               self.mem(struct.pack('<B7x3Q3IHHH6x', 1, 0x22000000, 0x22065400, 0, 720, 720, 0, 288, 0, 3)))
        self.leave_empty(2)

    def ex(self, r):
        return 'ok' if r == 1 else 'fail'

    def access(self, d, typ, t):
        return self.ex(self.c('MHAL_DISP_SetRegAccessConfig', self.devs[d], self.mem(struct.pack('<II', typ, t))))

    def flip(self, d, intf, en, t):
        return self.ex(self.c('MHAL_DISP_SetRegFlipConfig', self.devs[d], self.mem(struct.pack('<BxxxI', en, t))))

    def waitdone(self, d, intf, typ, t):
        return self.ex(self.c('MHAL_DISP_SetRegWaitDoneConfig', self.devs[d], self.mem(struct.pack('<II', typ, t))))

    def dma_flip(self, src, frame, t):
        return self.ex(self.c('MHAL_DISP_SetRegFlipConfig', self.dma, self.mem(struct.pack('<BxxxI', 1, t))))

    def set_iface(self, d, t):
        return self.ex(self.c('MHAL_DISP_SetCmdqInterface', d, self.mem(struct.pack('<I', t))))

    def vde(self, d):
        w = self.w
        name = f'mdisp_interisr{d}'
        virq = next(irq for irq, line in w.irq_lines.items() if any(i['name'] == name for i in line))
        w.now_us += 33333
        w.riu_wr16(0x1160 if d else 0x1150, 0x02, 0x0010)
        w.fire_irq(virq)


class Ours(Side):
    name = 'ours'

    def ch(self, i):
        return 0 if i is None else self.c('disp_ch', i)

    def dbg(self, mask):
        self.w.ko.write(self.w.ko.syms['disp_dbgmg'], struct.pack('<I', mask))

    def open(self, i):
        return 'ok' if self.c('disp_ch_open', i) == 0 else 'fail'

    def close(self, i):
        return 'ok' if self.c('disp_ch_close', i) == 0 else 'fail'

    def mode(self, i, cmdq):            # the access mode, struct disp_ch's byte at 9
        self.w.ko.write(self.ch(i) + 9, bytes([int(cmdq)]))

    def is_cmdq(self, i):
        return bool(self.c('disp_ch_is_cmdq', self.ch(i)) & 0xFF)

    def iface(self, i, t):
        if t:
            self.c('disp_ch_set_iface', i, self.mem(struct.pack('<I', t)))
        else:   # SetCmdqInterface keeps a table when none comes; a flip with enable 0 takes the config's, none
            self.c('disp_ch_flip', self.ch(i), i, 0, self.mem(bytes(8)))

    def w16(self, i, a, v, m):
        self.c('disp_w16', self.ch(i), a, v, m)

    def w8(self, i, a, v, m):
        self.c('disp_w8', self.ch(i), a, v, m)

    def w16_cmdq_now(self, i, a, v, m):
        self.c('disp_w16_cmdq_now', self.ch(i), a, v, m)

    def w16_now(self, a, v, m):
        self.c('disp_w16_now', a, v, m)

    def w16_raw(self, a, v, m):
        self.c('disp_w16_raw', a, v, m)

    def r16(self, a):
        return self.c('disp_r16', a) & 0xFFFF

    def kick(self, i):
        return 'ok' if self.c('disp_kick', self.ch(i)) == 0 else 'fail'

    def mark_delay(self, i, t):
        self.c('disp_mark_delay', self.ch(i), t)

    def mark_poll(self, i, a, v, m, ns, eq):
        self.c('disp_mark_poll', self.ch(i), a, v, m, ns, eq)

    def mark_frame(self, i):
        self.c('disp_mark_frame', self.ch(i))

    def delay(self, i, t):
        self.c('disp_delay', self.ch(i), t)

    def wait_event(self, i):
        self.c('disp_wait_event', self.ch(i))

    def poll(self, i, a, v, m, ns, eq):
        return self.c('disp_poll', self.ch(i), a, v, m, ns, eq)

    def frames(self, i, n):
        self.c('disp_frames', self.ch(i), n)

    def counts(self, i):
        out = self.mem(bytes(8))
        self.c('disp_ch_counts', i, out)
        return list(struct.unpack('<HHHB', self.w.ko.read(out, 7)))

    def poke_count(self, i, k, n):     # the counts lead struct disp_ch
        self.w.ko.write(self.ch(i) + 2 * k, struct.pack('<H', n))

    # the channel of a device, opened as core does at DeviceCreateInstance
    def device(self, d, intf):
        r = self.open(d)
        self.c('disp_ch_unmask', self.ch(d))
        return r

    def destroy(self, d):
        self.c('disp_ch_mcu_reset', d)
        return self.close(d)

    def dma_device(self):
        self.device(0, 1)
        self.device(1, 1)
        self.open(2)

    def ex(self, r):
        return 'ok' if r == 0 else 'fail'

    def access(self, d, typ, t):
        return self.ex(self.c('disp_ch_access', self.ch(d), self.mem(struct.pack('<II', typ, t))))

    def flip(self, d, intf, en, t):
        return self.ex(self.c('disp_ch_flip', self.ch(d), d, intf, self.mem(struct.pack('<BxxxI', en, t))))

    def waitdone(self, d, intf, typ, t):
        return self.ex(self.c('disp_ch_waitdone', self.ch(d), d, intf, self.mem(struct.pack('<II', typ, t))))

    def dma_flip(self, src, frame, t):
        # DMA 0 (channel 2); core passes the DMA's output height: the poll waits for that many lines written
        return self.ex(self.c('disp_ch_dma_flip', 0, src, DMA_OUT_H, self.mem(struct.pack('<BxxxI', 1, t))))

    def set_iface(self, d, t):
        return self.ex(self.c('disp_ch_set_iface', d, self.mem(struct.pack('<I', t))))

    def vde(self, d):
        self.c('disp_ch_vde_fall', d)



class Joined(Ours):
    """The join: ours' devices, DMA and handshakes through the exports, as the vendor's; its entries as Ours."""
    def __init__(self, ko):
        super().__init__(ko)
        self.devs = {}
        self.dma = None

    device, destroy, dma_device, ex = Vendor.device, Vendor.destroy, Vendor.dma_device, Vendor.ex
    access, flip, waitdone, dma_flip = Vendor.access, Vendor.flip, Vendor.waitdone, Vendor.dma_flip
    set_iface, vde, leave_empty = Vendor.set_iface, Vendor.vde, Vendor.leave_empty

# ---- what is compared ----
def ours_entry(e):
    """A batch entry or a write that this test compares at the handshake level: regpath's or no owner's."""
    return 'regpath' in e or '?' in e


def events_of(side, n0, level):
    out = []
    for e in side.w.events[n0:]:
        k = e['k']
        if k == 'w':
            if level == 'entries' or ours_entry(e['parts']):
                out.append(('w', e['reg'], e['byte'], e['size'], e['val']))
        elif k == 'cmdq':
            if 'batch' in e:
                b = e['batch']
                if level != 'entries':
                    b = [x for x in b if ours_entry(owners(x[0] >> 8, (x[0] & 0xFF) >> 1, x[2]))]
                out.append(('cmdq', e['slot'], e['ch'], json.dumps(b)))
            elif level == 'entries' or e['slot'] != 'check_avail':
                out.append(('cmdq', e['slot'], e['ch'], json.dumps(e.get('args'))))
        elif k == 'print':
            text = re.sub(r'^\x01.|\x1b\[[0-9;]*m', '', e['text'])
            if text.startswith(RP_PRINT) or not text.startswith(CORE_PRINTS):
                out.append(('print', e['text']))
        elif k == 'sleep':
            out.append(('sleep', e['what'], e['v']))
        elif k == 'mx' and level == 'entries':
            out.append(('mx', e['op']))
        elif k in ('irq_ctl',) and level == 'entries':
            out.append((k, e['what']))
    return out


class Run:
    """One case on one side: a list of (label, result, events)."""

    def __init__(self, side, level):
        self.s, self.level, self.steps = side, level, []
        self.checks = []

    def __call__(self, label, fn, *args):
        queued = (self.level == 'entries' and args and args[0] is not None
                  and (fn.startswith('mark_') or fn == 'frames') and self.s.is_cmdq(args[0]))
        n0 = len(self.s.w.events)
        try:
            r = getattr(self.s, fn)(*args)
        except (RuntimeError, KeyError) as ex:
            r = f'stopped: {str(ex)[:100]}'
        events = events_of(self.s, n0, self.level)
        if JOIN:                # output's batch entries and clock gates as the device is left by them
            events = output_image(events, riu=False)
        if fn == 'open' and self.s.name == 'vendor':
            # the vendor's fill takes the shadow's lock once per bank; ours' shadow has no lock
            locks = [e for e in events if e[0] == 'mx']
            self.checks.append((label + ' vendor fill locks', len(locks) in (0, 2 * len(PATTERN_BANKS)), True))
            events = [e for e in events if e[0] != 'mx']
        if queued:
            pair = [('mx', 'lock'), ('mx', 'unlock')]
            writes = args[1] if fn == 'frames' else 0
            marks = (writes if fn == 'frames' else 1) if self.s.name == 'ours' else 0
            locks = [e for e in events if e[0] == 'mx']
            self.checks.append((label + ' locks', locks, pair * (writes + marks)))
            events = [e for e in events if e[0] != 'mx']
        self.steps.append((label, r, events))
        return r

    def look(self, label, value):
        self.steps.append((label, value, []))

    def setup(self, label, fn, *args):
        """A set-up step: its regpath writes are compared, the rest is the set-up's."""
        n0 = len(self.s.w.events)
        r = getattr(self.s, fn)(*args)
        ev = events_of(self.s, n0, 'handshake')
        ev = [e for e in (output_image(ev) if JOIN else ev) if e[0] == 'w']
        self.steps.append((label, r, ev))


# ---- the cases: the same calls on both sides ----
PATTERN_BANKS = [0x145B, 0x1150, 0x1151, 0x1152, 0x1153, 0x1160, 0x1161, 0x1163, *range(0x1170, 0x117A), 0x1158,
                 0x1038, 0x1156, 0x1157, 0x1037, 0x145A, 0x116F]


def fill_riu(s):
    for t, b in enumerate(PATTERN_BANKS):
        for r in range(0x80):
            s.w.riu_wr16(b, r, (t << 8 | r) ^ 0x5A00)


VENDOR_DUMP = re.compile(r'\x017Bank:([0-9a-f]+)\n((?:[0-9a-f]{2}: (?:0x[0-9A-F]{4} ){8}\n){16})\n$')
OUR_ROW = re.compile(r'\x017disp: regpath: shadow ([0-9a-f]{6}):((?: [0-9a-f]{4}){16})\n$')


def dumped_banks(events):
    """The bank dumps of a fill's trace in their order, [(bank, [0x80 words])], and the events left."""
    banks, kept = [], []
    for event in events:
        text = event[1] if event[0] == 'print' else ''
        vendor, ours = VENDOR_DUMP.match(text), OUR_ROW.match(text)
        if vendor:
            banks.append((int(vendor[1], 16) >> 8, [int(w, 16) for w in re.findall(r'0x([0-9A-F]{4})', vendor[2])]))
        elif ours:
            bank, reg = int(ours[1], 16) >> 8, (int(ours[1], 16) & 0xFF) >> 1
            if not banks or banks[-1][0] != bank:
                banks.append((bank, [None] * 0x80))
            banks[-1][1][reg:reg + 16] = [int(w, 16) for w in ours[2].split()]
        elif 'BankCpyToBuffer' not in text:
            kept.append(event)
    return banks, kept


def trace_fill(x, label, *, check_boundary=False):
    """The first open with the trace on: each bank dumped as the RIU held it, ours by address. The vendor's dumps go in
    its slot order; each shows the bank's first 0x40 words and the empty rest of its slot (its fill copies 0x40 words
    4 bytes apart), and its LPLL slot holds bank 145A."""
    w = x.s.w
    vendor = x.s.name == 'vendor'
    after_shadow = 0xBEEF if check_boundary else 0
    if vendor and check_boundary:
        def seed_tail(u, addr, size, data):
            shadow = w.u32(w.ko.syms['gpvRegBuffer'])
            w.ko.write(shadow + 0x1900, struct.pack('<H', after_shadow))

        fn = w.ko.syms['_HalDispUtilityReadBankCpyToBuffer'] & ~1
        w.u.hook_add(UC_HOOK_CODE, seed_tail, begin=fn, end=fn)

    x(label, 'open', 0)
    # The model's status registers update when the module reads them.
    x.fill = {bank: [w.riu_rd16(bank, r) for r in range(0x80)] for bank in PATTERN_BANKS}
    if vendor:
        want = [(0x145A if b == 0x1037 else b, x.fill[0x145A if b == 0x1037 else b][:0x40] + [0] * 0x40)
                for b in PATTERN_BANKS]
        want[-1][1][0x40] = after_shadow
    else:
        want = [(b, x.fill[b]) for b in sorted(PATTERN_BANKS)]
    step, ret, events = x.steps[-1]
    banks, kept = dumped_banks(events)
    for i, (bank, words) in enumerate(want):
        x.checks.append((f'{label}: dump {i} (bank {bank:04X})', banks[i] if i < len(banks) else None, (bank, words)))
    x.checks.append((f'{label}: banks dumped', len(banks), len(want)))
    x.steps[-1] = step, ret, kept


def case_open_close(x):
    x('open 3', 'open', 3)
    x('open 0', 'open', 0)
    x('open 0 again', 'open', 0)
    x('open 1', 'open', 1)
    x('mode 0 cmdq', 'is_cmdq', 0)
    x('counts 0', 'counts', 0)
    x('close 0', 'close', 0)
    x('close 0 again', 'close', 0)
    x('close 5', 'close', 5)
    x('open 2', 'open', 2)
    x('close 2', 'close', 2)
    x('close 1', 'close', 1)
    x.s.w.riu_wr16(0x1150, 0x01, 0x4242)
    x.s.dbg(0x200)
    trace_fill(x, 'reopen 0 (shadow taken in again)')
    x('w16 1150:00 shows the new fill', 'w16', 0, R(0x1150, 0x00), 0x1, 0x1)
    x('w16 1150:01', 'w16', 0, R(0x1150, 0x01), 0x1, 0x1)


def case_shadow(x):
    fill_riu(x.s)
    x.s.dbg(0x200)
    trace_fill(x, 'open 0 (bank fill printed)', check_boundary=True)
    x('w16 sees the fill', 'w16', 0, R(0x1151, 0x00), 0x1, 0x1)
    x('w16 sees the upper half of the bank', 'w16', 0, R(0x1151, 0x7F), 0x1, 0x1)
    x('w8 sees the high byte of the fill', 'w8', 0, R(0x1151, 0x05) | 1, 0x1, 0x1)
    x('open 0 again', 'open', 0)
    x('w16 after a second open of 0', 'w16', 0, R(0x1151, 0x02), 0x1, 0x1)
    x('open 1', 'open', 1)
    for reg in (0x00, 0x01, 0x05, 0x3F, 0x40, 0x41, 0x7F):
        x(f'w16 cmdq 1150:{reg:02X}', 'w16', 0, R(0x1150, reg), 0xA500 | reg, 0xFFFF)
    for reg in (0x05, 0x7F):
        x(f'w16 cmdq masked 1150:{reg:02X}', 'w16', 0, R(0x1150, reg), 0x0055, 0x00FF)
    x('w8 odd', 'w8', 0, R(0x1150, 0x05) | 1, 0x77, 0xFF)
    x('w8 even masked', 'w8', 0, R(0x1150, 0x05), 0x66, 0x0F)
    for bank in (0x145B, 0x1160, 0x1179, 0x1158, 0x1038, 0x1156, 0x1157, 0x1037, 0x145A, 0x116F):
        x(f'w16 bank {bank:04X}', 'w16', 1, R(bank, 0x02), 0x1234, 0xFFFF)
        x(f'w16 bank {bank:04X} again', 'w16', 1, R(bank, 0x02), 0x00F0, 0x00F0)
    for bank in (0x1154, 0x1125, 0x1459):
        x(f'w16 unknown bank {bank:04X}', 'w16', 0, R(bank, 0x0B), 0x1, 0x1)
        x(f'w8 unknown bank {bank:04X}', 'w8', 0, R(bank, 0x0B) | 1, 0x2, 0x3)
        x(f'w16_now unknown bank {bank:04X}', 'w16_now', R(bank, 0x0C), 0x3, 0xFF)
        x(f'w16_raw unknown bank {bank:04X}', 'w16_raw', R(bank, 0x0D), 0x3C, 0xFF)
    x('w16_raw shadowed bank', 'w16_raw', R(0x1150, 0x07), 0x1234, 0x0FF0)
    x('w16 after raw: the shadow did not see it', 'w16_now', R(0x1150, 0x07), 0x1, 0x1)
    x('kick to the CPU', 'kick', 0)
    x('cpu mode', 'mode', 0, False)
    x('w16 cpu', 'w16', 0, R(0x1150, 0x06), 0x2222, 0x00FF)
    x('w16 cpu again', 'w16', 0, R(0x1150, 0x06), 0x3333, 0xFF00)
    x('w8 cpu', 'w8', 0, R(0x1150, 0x08) | 1, 0x88, 0x0F)
    x('w8 cpu even', 'w8', 0, R(0x1151, 0x07), 0x11, 0xFF)
    x('w16_now', 'w16_now', R(0x1151, 0x06), 0x4444, 0xFFFF)
    x('w16_now masked', 'w16_now', R(0x1151, 0x06), 0x5555, 0x00F0)
    x('r16', 'r16', R(0x1150, 0x06))
    x('r16 1151:07', 'r16', R(0x1151, 0x07))
    x.s.dbg(0)
    x('w16 trace off', 'w16', 0, R(0x1150, 0x06), 0x1, 0x1)


def case_cpu_replay(x):
    x('open 0', 'open', 0)
    x('mark at 0: delay', 'mark_delay', 0, 12345)
    x('w16', 'w16', 0, R(0x1150, 0x10), 0x9999, 0xFFFF)
    x('mark: poll that passes', 'mark_poll', 0, R(0x1150, 0x42), 0x8, 0x8, 2000000000, 1)
    x('w16 b', 'w16', 0, R(0x1150, 0x11), 0x1, 0x1)
    x('mark: frame', 'mark_frame', 0)
    x('mark: poll that fails, 50 us', 'mark_poll', 0, R(0x1150, 0x43), 0x1, 0x1, 50000, 1)
    x('mark: poll that fails, eq 0', 'mark_poll', 0, R(0x1150, 0x43), 0x1, 0x1, 0, 0)
    x('w8', 'w8', 0, R(0x1150, 0x12) | 1, 0x2, 0x3)
    x('mark at the end', 'mark_delay', 0, 7)
    x('kick (no table)', 'kick', 0)
    x('kick empty', 'kick', 0)
    x('cpu mode', 'mode', 0, False)
    x('mark in cpu mode', 'mark_delay', 0, 5)
    x('mark in cpu mode, 12345', 'mark_delay', 0, 12345)
    x('frame mark in cpu mode', 'mark_frame', 0)
    x('poll mark in cpu mode (passes)', 'mark_poll', 0, R(0x1150, 0x42), 0x8, 0x8, 50000, 1)
    x('w16 in cpu mode', 'w16', 0, R(0x1150, 0x13), 0x4, 0x4)
    x('kick in cpu mode', 'kick', 0)


def case_kick_table(x):
    t = x.s.tbl
    x('open 0', 'open', 0)
    x('open 1', 'open', 1)
    x('table 0', 'iface', 0, t[0])
    x('table 1', 'iface', 1, t[1])
    for i in (0, 1):
        x(f'{i}: mark first', 'mark_delay', i, 100)
        x(f'{i}: w16 a', 'w16', i, R(0x1150, 0x20), 0x1111, 0xFFFF)
        x(f'{i}: w16 b', 'w16', i, R(0x1150, 0x21), 0x2222, 0x0F0F)
        x(f'{i}: frame', 'mark_frame', i)
        x(f'{i}: poll ns 0', 'mark_poll', i, R(0x1150, 0x43), 0x1, 0x3, 0, 1)
        x(f'{i}: poll ns', 'mark_poll', i, R(0x1150, 0x43), 0x2, 0x3, 777, 0)
        x(f'{i}: w8', 'w8', i, R(0x1150, 0x22) | 1, 0x33, 0xFF)
        x(f'{i}: delay last', 'mark_delay', i, 5)
        x.s.w.cq_ret['poll_bits'] = [5]
        x(f'{i}: kick', 'kick', i)
        x.s.w.cq_ret.clear()
        x(f'{i}: kick empty', 'kick', i)
        x(f'{i}: marks only', 'mark_frame', i)
        x(f'{i}: kick marks only', 'kick', i)
    x('cpu mode with a table', 'mode', 0, False)
    x('w16 cpu', 'w16', 0, R(0x1150, 0x23), 0x5, 0x5)
    x('kick cpu with a table', 'kick', 0)
    x('cmdq mode', 'mode', 0, True)
    x.s.w.cq_ret['check_avail'] = [0, 0, 1]
    x.s.w.cq_ret['read_status'] = [0x1000, 0x0001, 0]
    x('w16 when the engine is full', 'w16', 0, R(0x1150, 0x24), 0x6, 0x6)
    x('kick waits for room, resets on 0x1700', 'kick', 0)
    x.s.w.cq_ret.clear()


def case_empty_kick(x):
    x('open 0', 'open', 0)
    x('table 0', 'iface', 0, x.s.tbl[0])
    x('frame before empty kick', 'mark_frame', 0)
    x('empty kick', 'kick', 0)
    x('write in the next batch', 'w16', 0, R(0x1150, 0x25), 1, 1)
    x('kick after empty kick', 'kick', 0)


def case_cpu_tail(x):
    x('open 0', 'open', 0)
    x('write before trailing marks', 'w16', 0, R(0x1150, 0x25), 1, 1)
    x('trailing delay 1', 'mark_delay', 0, 7)
    x('trailing frame', 'mark_frame', 0)
    x('trailing delay 2', 'mark_delay', 0, 11)
    x('kick with trailing delays', 'kick', 0)


def case_cpu_poll(x):
    """The CPU's own poll (no table): the masked bits against val's, equal or not as eq asks."""
    x('open 0', 'open', 0)
    x.s.w.riu_wr16(0x1150, 0x43, 0x0005)
    reg = R(0x1150, 0x43)
    x('poll equal', 'poll', 0, reg, 0x5, 0xF, 30000, 1)
    x('poll unequal, eq 0, fails', 'poll', 0, reg, 0x5, 0xF, 30000, 0)
    x('poll for clear bits', 'poll', 0, reg, 0x0, 0x2, 30000, 1)
    x('poll for two bits, one set, fails', 'poll', 0, reg, 0x6, 0x6, 30000, 1)
    x('poll eq 0 passes', 'poll', 0, reg, 0x2, 0x2, 30000, 0)
    x('cpu mode', 'mode', 0, False)
    x('mark poll in cpu mode, eq 0, passes', 'mark_poll', 0, reg, 0x2, 0x2, 50000, 0)


def case_null_slots(x):
    """A table without its poll, wait, status and delay slots: the CPU polls, the wait and the delay are left out,
    and no write goes to the table."""
    w = x.s.w
    t = w.ko.alloc(w.ko.read(x.s.tbl[0], CMDQ_BYTES))
    for name in ('poll_bits', 'add_wait', 'read_status', 'cmd_delay'):
        w.ko.write(t + next(off for off, n in CMDQ_SLOTS.items() if n == name), bytes(4))
    x('open 0', 'open', 0)
    x('the table', 'iface', 0, t)
    x('delay', 'delay', 0, 1000)
    x('wait', 'wait_event', 0)
    w.riu_wr16(0x1150, 0x43, 0x0004)
    x('poll by the CPU', 'poll', 0, R(0x1150, 0x43), 0x4, 0x4, 30000, 1)
    x('cmdq-now', 'w16_cmdq_now', 0, R(0x1150, 0x31), 0x00AA, 0x00FF)
    x('w16', 'w16', 0, R(0x1150, 0x20), 0x1, 0x1)
    x('kick', 'kick', 0)


def case_flip_refusal(x):
    handshake(x, 0, 1)
    t = x.s.tbl[0]
    x('access cmdq', 'access', 0, 1, t)
    x.s.w.riu_wr16(0x1172, 0x0F, 0x0100)
    x('refused poll mark', 'mark_poll', 0, R(0x1150, 0x43), 1, 1, 777, 1)
    x('write after the poll', 'w16', 0, R(0x1172, 0x1F), 0x7700, 0xFF00)
    x.s.w.cq_ret['poll_by_time'] = [5]
    x('flip with refused poll', 'flip', 0, 1, 1, t)
    x('counts after refused poll', 'counts', 0)
    x.s.w.cq_ret.clear()
    x('write after failed flip', 'w16', 0, R(0x1150, 0x26), 1, 1)
    x('recovery kick', 'kick', 0)


def case_overflow(x):
    x('open 0', 'open', 0)
    x('table 0', 'iface', 0, x.s.tbl[0])
    for i in range(0x380 + 2):
        x(f'w16 #{i}', 'w16', 0, R(0x1170 + i % 10, (i // 10) & 0x7F), i & 0xFFFF, 0xFFFF)
    for i in range(0x20 + 2):
        x(f'mark #{i}', 'mark_delay', 0, i + 1)
    x('poll mark when full', 'mark_poll', 0, R(0x1150, 0x43), 0x1, 0x1, 0, 1)
    x('frame mark when full', 'mark_frame', 0)
    x('kick the full queue', 'kick', 0)
    x('cpu: full queue without a table', 'iface', 0, 0)
    for i in range(0x380 + 1):
        x(f'w16 b#{i}', 'w16', 0, R(0x1151, i & 0x7F), i & 0xFFFF, 0xFFFF)
    x('kick to the CPU', 'kick', 0)


def case_mark_overflow(x):
    handshake(x, 0, 1)
    t = x.s.tbl[0]
    x('access cmdq', 'access', 0, 1, t)
    x.s.w.riu_wr16(0x1172, 0x0F, 0x0100)
    x('write in overflowed batch', 'w16', 0, R(0x1172, 0x1F), 0x7700, 0xFF00)
    for i in range(0x20 + 1):
        x(f'mark #{i}', 'mark_delay', 0, i + 1)
    x('flip after mark overflow', 'flip', 0, 1, 1, t)
    x('write after overflowed flip', 'w16', 0, R(0x1150, 0x26), 1, 1)
    x('recovery kick', 'kick', 0)


def case_missing_channel(x):
    reg = R(0x1150, 0x25)
    x('word without a channel', 'w16', None, reg, 0x1234, 0xFFFF)
    x('byte without a channel', 'w8', None, reg | 1, 0x77, 0xFF)
    x('immediate write without a channel', 'w16_cmdq_now', None, reg, 0x56, 0xFF)
    x('delay mark without a channel', 'mark_delay', None, 7)
    x('frame mark without a channel', 'mark_frame', None)
    x('poll mark without a channel', 'mark_poll', None, reg, 1, 1, 0, 1)
    x('delay without a channel', 'delay', None, 7)
    x('wait without a channel', 'wait_event', None)
    x('frames without a channel', 'frames', None, 2)
    x('kick without a channel', 'kick', None)
    x('final word without a channel', 'r16', reg)


def case_now_and_waits(x):
    t = x.s.tbl
    for i in (0, 1, 2):
        x(f'open {i}', 'open', i)
    x('cmdq-now without a table', 'w16_cmdq_now', 0, R(0x1150, 0x30), 0x1234, 0x0FF0)
    x('delay without a table', 'delay', 0, 1000)
    x('wait without a table', 'wait_event', 0)
    x('poll without a table', 'poll', 0, R(0x1150, 0x43), 0x1, 0x1, 30000, 1)
    x.s.w.riu_wr16(0x1150, 0x43, 1)
    x('poll without a table, bit set', 'poll', 0, R(0x1150, 0x43), 0x1, 0x1, 30000, 1)
    for i in (0, 1, 2):
        x(f'table {i}', 'iface', i, t[i])
        x(f'{i}: cmdq-now', 'w16_cmdq_now', i, R(0x1150, 0x31), 0x00AA, 0x00FF)
        x(f'{i}: delay', 'delay', i, 2000)
        x(f'{i}: wait', 'wait_event', i)
        x(f'{i}: poll ns 0', 'poll', i, R(0x1150, 0x43), 0x4, 0x4, 0, 1)
        x(f'{i}: poll ns', 'poll', i, R(0x1150, 0x43), 0x4, 0x4, 123456, 0)
    x.s.w.cq_ret['poll_by_time'] = [5]
    x('poll fails in the table', 'poll', 0, R(0x1150, 0x43), 0x4, 0x4, 4321, 1)
    x.s.w.cq_ret.clear()
    x('cpu mode with a table', 'mode', 0, False)
    x('cpu: cmdq-now', 'w16_cmdq_now', 0, R(0x1150, 0x32), 0x1, 0x1)
    x('cpu: delay', 'delay', 0, 3000)
    x('cpu: wait', 'wait_event', 0)
    x('cpu: poll', 'poll', 0, R(0x1150, 0x43), 0x4, 0x4, 0, 1)
    x('frames cpu', 'frames', 0, 3)
    x('cmdq mode', 'mode', 0, True)
    x('frames cmdq', 'frames', 0, 2)
    x('frames cmdq dev 1', 'frames', 1, 1)
    x('kick 0', 'kick', 0)
    x('kick 1', 'kick', 1)
    x('mode stays over close', 'mode', 1, False)
    x('close 1', 'close', 1)
    x('open 1', 'open', 1)
    x('mode of 1', 'is_cmdq', 1)


def handshake(x, d, intf, dbg=0):
    x.setup(f'dev{d} set-up', 'device', d, intf)
    x(f'dev{d} mode after create', 'is_cmdq', d)
    x(f'dev{d} drain', 'flip', d, intf, 0, 0)
    x.s.dbg(dbg)


def case_access_flip(x):
    t = x.s.tbl
    handshake(x, 0, 1)
    x('counts', 'counts', 0)
    x('access cmdq', 'access', 0, 1, t[0])
    x('mode', 'is_cmdq', 0)
    x('flip', 'flip', 0, 1, 1, t[0])
    x('counts after flip', 'counts', 0)
    x.s.w.riu_wr16(0x1172, 0x0F, 0x0100)
    x('flip while busy', 'flip', 0, 1, 1, t[0])
    x('counts while busy', 'counts', 0)
    x.s.w.riu_wr16(0x1172, 0x0F, 0x0000)
    x('w16 then flip off', 'w16', 0, R(0x1150, 0x50), 0x1, 0x1)
    x('w16 of regpath then flip off', 'w16', 0, R(0x1172, 0x1F), 0x0500, 0xff00)
    x('flip enable 0 keeps the queue', 'flip', 0, 1, 0, t[0])
    x('kick after the drop', 'kick', 0)
    x('flip with another table', 'flip', 0, 1, 1, t[1])
    x('flip with no table', 'flip', 0, 1, 1, 0)
    x('the table again', 'set_iface', 0, t[0])
    x('kick what that flip left', 'kick', 0)
    x('access cmdq type 2', 'access', 0, 2, t[0])
    x('mode type 2', 'is_cmdq', 0)
    x('w16 in that mode', 'w16', 0, R(0x1150, 0x51), 0x1, 0x1)
    x('flip in that mode', 'flip', 0, 1, 1, t[0])
    x('counts', 'counts', 0)
    x('access cpu', 'access', 0, 0, t[0])
    x('flip cpu', 'flip', 0, 1, 1, t[0])
    x('access cmdq without a table', 'access', 0, 1, 0)
    x('flip without a table', 'flip', 0, 1, 1, 0)
    x('access cmdq again', 'access', 0, 1, t[0])
    x.s.poke_count(0, 0, 0xFFFF)
    x('flip at the wrap', 'flip', 0, 1, 1, t[0])
    x('counts at the wrap', 'counts', 0)
    x.s.poke_count(0, 0, 0xFFFE)
    x('flip at 0xfffe', 'flip', 0, 1, 1, t[0])
    x('counts after 0xfffe', 'counts', 0)
    x('access cmdq without a table keeps the table', 'access', 0, 1, 0)
    x('w16 for the kept table', 'w16', 0, R(0x1150, 0x55), 0x1, 0x1)
    x('kick to the kept table', 'kick', 0)
    x('close', 'close', 0)
    x('counts after close', 'counts', 0)


def case_flip_dev1_mcu(x):
    t = x.s.tbl
    handshake(x, 1, 0x200000)
    x('access cmdq', 'access', 1, 1, t[1])
    x('flip mcu (no poll)', 'flip', 1, 0x200000, 1, t[1])
    x('counts', 'counts', 1)


def case_waitdone(x):
    t = x.s.tbl
    handshake(x, 0, 1)
    x('access cmdq', 'access', 0, 1, t[0])
    x('waitdone', 'waitdone', 0, 1, 0, t[0])
    x('counts', 'counts', 0)
    x.s.w.riu_wr16(0x1172, 0x0F, 0x0100)
    x('waitdone while busy', 'waitdone', 0, 1, 0, t[0])
    x('counts while busy', 'counts', 0)
    x.s.w.riu_wr16(0x1172, 0x0F, 0x0000)
    x('vde fall', 'vde', 0)
    x('counts after vde', 'counts', 0)
    x('waitdone with another table', 'waitdone', 0, 1, 0, t[1])
    x('waitdone type 1', 'waitdone', 0, 1, 1, t[0])
    x('waitdone without a table', 'waitdone', 0, 1, 0, 0)
    x('w16 after it', 'w16', 0, R(0x1150, 0x54), 0x1, 0x1)
    x('kick: no table now', 'kick', 0)
    x('access cpu', 'access', 0, 0, t[0])
    x('waitdone cpu', 'waitdone', 0, 1, 0, t[0])
    x('counts', 'counts', 0)
    x('flip enable 0', 'flip', 0, 1, 0, t[0])
    x('counts after the drop', 'counts', 0)
    x('access cmdq again', 'access', 0, 1, t[0])
    x.s.poke_count(0, 1, 0xFFFE)
    x('waitdone at 0xfffe', 'waitdone', 0, 1, 0, t[0])
    x.s.poke_count(0, 2, 0xFFFE)
    x('vde at 0xfffe', 'vde', 0)
    x('counts after the wraps', 'counts', 0)


def case_waitdone_dev1(x):
    t = x.s.tbl
    handshake(x, 1, 1)
    x('access cmdq', 'access', 1, 1, t[1])
    x('waitdone dev1', 'waitdone', 1, 1, 0, t[1])
    x('vde dev1', 'vde', 1)
    x('counts', 'counts', 1)


def case_waitdone_lcd(x, intf):
    t = x.s.tbl
    handshake(x, 0, intf)
    x('access cmdq', 'access', 0, 1, t[0])
    for k in range(2):
        x(f'waitdone #{k}', 'waitdone', 0, intf, 0, t[0])
    x('counts', 'counts', 0)
    x('destroy', 'destroy', 0)
    x.setup('dev0 again', 'device', 0, intf)
    x('drain', 'flip', 0, intf, 0, 0)
    x('access cmdq', 'access', 0, 1, t[0])
    x('waitdone after re-create', 'waitdone', 0, intf, 0, t[0])


def case_dma(x):
    t = x.s.tbl
    x.setup('dma set-up', 'dma_device')
    for frame, bit in ((3, 0), (3, 0x8000)):
        x.s.w.riu_wr16(0x1158, 0x01, bit)
        x.s.w.dma_frame = frame
        x(f'dma flip, 1158:01 {bit:#x}', 'dma_flip', 0, frame, t[2])
    x('counts 2', 'counts', 2)
    x.s.w.riu_wr16(0x1150, 0x02, 0x0004)
    x.s.w.dma_frame = 0
    x('DMA write before timeout', 'w16', 2, R(0x1158, 0x7F), 1, 1)
    x('DMA flip times out without a table', 'dma_flip', 0, 0, 0)


def case_set_iface(x):
    t = x.s.tbl
    handshake(x, 0, 1)
    x('set iface dev0', 'set_iface', 0, t[1])
    x('w16', 'w16', 0, R(0x1150, 0x52), 0x1, 0x1)
    x('kick goes to that table', 'kick', 0)
    x('set iface dev0, no table', 'set_iface', 0, 0)
    x('w16 b', 'w16', 0, R(0x1150, 0x53), 0x1, 0x1)
    x('kick keeps that table', 'kick', 0)
    x('set iface 3', 'set_iface', 3, t[0])


CASES = {
    'open-close': ('entries', case_open_close),
    'shadow': ('entries', case_shadow),
    'cpu-replay': ('entries', case_cpu_replay),
    'kick-table': ('entries', case_kick_table),
    'empty-kick': ('entries', case_empty_kick),
    'cpu-tail': ('entries', case_cpu_tail),
    'cpu-poll': ('entries', case_cpu_poll),
    'null-slots': ('entries', case_null_slots),
    'flip-refusal': ('handshake', case_flip_refusal),
    'overflow': ('entries', case_overflow),
    'mark-overflow': ('handshake', case_mark_overflow),
    'missing-channel': ('entries', case_missing_channel),
    'now-waits': ('entries', case_now_and_waits),
    'access-flip': ('handshake', case_access_flip),
    'flip-mcu': ('handshake', case_flip_dev1_mcu),
    'waitdone': ('handshake', case_waitdone),
    'waitdone-dev1': ('handshake', case_waitdone_dev1),
    'waitdone-ttl': ('handshake', lambda x: case_waitdone_lcd(x, 0x10000)),
    'waitdone-mcu': ('handshake', lambda x: case_waitdone_lcd(x, 0x200000)),
    'waitdone-mcu-flm': ('handshake', lambda x: case_waitdone_lcd(x, 0x800000)),
    'dma-flip': ('handshake', case_dma),
    'set-iface': ('handshake', case_set_iface),
}


SHADOW_OLD = {
    'w16 1150:01': ('0000', '4242'),
    'w16 sees the upper half of the bank': ('0000', '587f'),
    'w8 sees the high byte of the fill': ('00', '58'),
    'w16 after a second open of 0': ('5801', '5802'),
}


def cpu_poll_sleeps(ns):
    """Ours' CPU poll that never sees its value: a look, then a sleep of a hundredth of ns (at least 1 us), until ns."""
    limit = ns // 1000
    step = max(limit // 100, 1)
    return [('sleep', 'us', step)] * -(-limit // step)


VENDOR_POLL_TIMEOUT = [('sleep', 'us', 3)] * 200     # the vendor's CPU poll of 30000 ns that times out
# the vendor's CPU poll ignores eq and passes on any bit of val & mask set; ours compares the masked bits
CPU_POLL = {
    'poll unequal, eq 0, fails': ([], 0, cpu_poll_sleeps(30000)),
    'poll for clear bits': (VENDOR_POLL_TIMEOUT, 1, []),
    'poll for two bits, one set, fails': ([], 0, cpu_poll_sleeps(30000)),
    'poll eq 0 passes': (VENDOR_POLL_TIMEOUT, 1, []),
}
VENDOR_SHADOW_WRITE = re.compile(r'W([12])Byte : Reg \[([0-9a-f]+)\] Val \[([0-9a-f]+)\] Mask \[([0-9a-f]+)\] '
                                 r'OriRegVal \[([0-9a-f]+)\]')


def wiped_shadow(state, events, checks):
    """The vendor wipes the shadow when a second channel opens; ours keeps the fill. The old value of each write after
    that comes from a model of ours' shadow (the fill, then the writes); the vendor's from zero."""
    out = []
    for e in events:
        m = VENDOR_SHADOW_WRITE.search(e[1]) if e[0] == 'print' else None
        if m:
            reg, val, mask, was = (int(m[i], 16) for i in (2, 3, 4, 5))
            shift = 8 * (reg & 1) if m[1] == '1' else 0
            word = reg & ~1
            ours = state['ours'].setdefault(word, state['fill'][reg >> 8][(reg & 0xFF) >> 1])
            vendor = state['vendor'].get(word, 0)
            width = 0xFF if m[1] == '1' else 0xFFFF
            checks.append((f'vendor wiped {reg:06x}', was, vendor >> shift & width))
            e = ('print', e[1][:m.start(5)] + f'{ours >> shift & width:0{len(m[5])}x}' + e[1][m.end(5):])
            for model, key in ((ours, 'ours'), (vendor, 'vendor')):
                state[key][word] = model & ~(mask << shift) | (val & mask) << shift
        out.append(e)
    return out


SHADOW_TRACE = (re.compile(r'W[12]Byte : Reg \[([0-9a-f]+)\] Val \[([0-9a-f]+)\] Mask \[([0-9a-f]+)\] '
                           r'OriRegVal \[([0-9a-f]+)\]'),
                re.compile(r'shadow ([0-9a-f]+) was ([0-9a-f]+), write ([0-9a-f]+) mask ([0-9a-f]+)'))


def norm(events):
    """Each side's lines as what they say: a shadow write (address, old value, value, mask), a refusal (one, however
    many lines carry it)."""
    out = []
    for e in events:
        if e[0] == 'print' and e[1].startswith('\x017'):
            vendor, ours = (p.search(e[1]) for p in SHADOW_TRACE)
            if vendor:
                e = ('shadow', *(int(vendor[i], 16) for i in (1, 4, 2, 3)))
            elif ours:
                e = ('shadow', *(int(ours[i], 16) for i in (1, 2, 3, 4)))
        elif e[0] == 'print':
            e = ('refusal',)
            if out and out[-1] == e:
                continue
        out.append(e)
    return out


def expected_step(case, label, ret, events, state):
    """Transform the observed vendor result only where ours differs on purpose."""
    checks = []
    again = [e for e in events if e[0] == 'print' and 'already Init' in e[1]]
    if again:       # the vendor's trace notes a second open of a channel; ours' trace is the shadow's only
        checks.append(('vendor notes a second open', label.startswith('open'), True))
        events = [e for e in events if e not in again]
    if case == 'shadow' and label == 'open 1':
        state['ours'], state['vendor'] = {}, {}
    elif 'ours' in state:
        events = wiped_shadow(state, events, checks)
    if label in CPU_POLL:
        vendor_events, our_ret, ours = CPU_POLL[label]
        checks.append(('vendor CPU poll', (events, ret), (vendor_events, 1)))
        ret, events = our_ret, ours
    elif label in SHADOW_OLD:
        before, after = SHADOW_OLD[label]
        print_event = events[0]
        checks.append(('vendor old shadow value', print_event[1].split('OriRegVal [')[-1].split(']')[0], before))
        events = [('print', print_event[1].replace(f'OriRegVal [{before}]', f'OriRegVal [{after}]')), *events[1:]]
    elif ' unknown bank ' in label and not label.startswith('w16_raw'):
        warnings = [e for e in events if e[0] == 'print']
        checks.append(('vendor unknown-bank warning', ['Unknown Bank:' in e[1] for e in warnings[:1]], [True]))
        if label.startswith('w16'):
            checks.append(('vendor word warning', ['W2Byte Fail' in e[1] for e in warnings[1:]], [True]))
        events = [e for e in events if e not in warnings]
    elif label in ('kick after empty kick', 'kick waits for room, resets on 0x1700'):
        event = ('cmdq', 'add_wait', 0, '[31]')
        checks.append(('vendor carried frame mark', events[1:2], [event]))
        events = events[:1] + events[2:]
    elif label == 'kick with trailing delays':
        checks.append(('vendor skipped both tail delays', [e for e in events if e[0] == 'sleep'], []))
        events = events[:-1] + [('sleep', 'ms', 7), ('sleep', 'ms', 16), ('sleep', 'ms', 11)] + events[-1:]
    elif label == 'kick (no table)':
        checks.append(('vendor wrote after the skipped polls', events[-2:-1], [('w', '1150:12', 0, 2, 512)]))
        events = (events[:1] + [('sleep', 'ms', 12345)] + events[1:3]
                  + [('sleep', 'ms', 16)] + cpu_poll_sleeps(50000) + events[-1:])
        ret = 'fail'
    elif label == 'poll without a table':
        checks.append(('vendor reports success after timing out', (ret, events), (1, VENDOR_POLL_TIMEOUT)))
        ret, events = 0, cpu_poll_sleeps(30000)
    elif label == 'DMA flip times out without a table':
        checks.append(('vendor DMA flip accepts a missing table', (ret, events), ('ok', [])))
        ret, events = 'fail', cpu_poll_sleeps(2000000000)
    elif label in ('0: kick', '1: kick', 'flip with refused poll'):
        notice = next((i for i, e in enumerate(events) if e[0] == 'print'
                       and 'CmdqPollRegBits' in e[1] and 'Fail' in e[1]), -1)
        checks.append(('vendor continues writing after poll refusal',
                       any(e[:2] == ('cmdq', 'write_mask_multi') for e in events[notice + 1:]) and notice >= 0, True))
        checks.append(('vendor reports success after a refused poll', ret, 'ok'))
        events = events[:notice + 1] + (events[-1:] if case == 'kick-table' else [])
        ret = 'fail'
    elif label == 'counts after refused poll':
        checks.append(('vendor counts a refused flip', ret, [1, 0, 0, 0]))
        ret = [0, 0, 0, 0]
    elif case == 'overflow' and label in ('kick the full queue', 'kick to the CPU'):
        batch = next((json.loads(e[3]) for e in events if e[:2] == ('cmdq', 'write_mask_multi')), [])
        writes = len(batch) + sum(e[0] == 'w' for e in events)
        checks.append(('vendor sends the truncated batch', (ret, writes), ('ok', 0x380)))
        ret, events = 'fail', [('mx', 'lock'), ('mx', 'unlock')]
    elif label == 'flip after mark overflow':
        delays = [json.loads(e[3])[0] for e in events if e[:2] == ('cmdq', 'cmd_delay')]
        checks.append(('vendor reports success with truncated marks', (ret, delays), ('ok', list(range(1000, 33000, 1000)))))
        ret, events = 'fail', []
    elif case == 'missing-channel':
        if label == 'immediate write without a channel':
            checks.append(('vendor immediate CPU write', events, [('w', '1150:25', 0, 2, 0x0056)]))
            events = [('w', '1150:25', 0, 2, 0x7756)]
        elif label == 'final word without a channel':
            checks.append(('vendor final word', ret, 0x0056))
            ret = 0x7756
        else:
            checks.append(('vendor faults', 'UC_ERR_READ_UNMAPPED' in str(ret), True))
            if label == 'kick without a channel':
                checks.append(('vendor locks before fault', events, [('mx', 'lock')]))
            else:
                checks.append(('vendor side effects before fault', events, []))
            events = {'word without a channel': [('w', '1150:25', 0, 2, 0x1234)],
                      'byte without a channel': [('w', '1150:25', 1, 1, 0x77)]}.get(label, [])
            ret = 'fail' if label == 'kick without a channel' else None
    return ret, events, checks


def run_case(name, vko, oko, verbose):
    level, fn = CASES[name]
    runs = []
    for cls, ko in ((Vendor, vko), (Joined if JOIN else Ours, oko)):
        x = Run(cls(ko), level)
        fn(x)
        runs.append(x)
    ven, our = runs
    state = {'fill': getattr(ven, 'fill', None)}
    side_checks = ven.checks + our.checks
    passed = sum(got == want for _, got, want in side_checks)
    failed = len(side_checks) - passed
    for label, got, want in side_checks:
        if got != want:
            print(f'  FAIL {name}: {label}\n     expected {str(want)[:200]}\n     observed {str(got)[:200]}')
    for (lbl, rv, ev), (_, ro, eo) in zip(ven.steps, our.steps, strict=True):
        rv, ev, checks = expected_step(name, lbl, rv, ev, state)
        ev, eo = norm(ev), norm(eo)
        checks += [('result', ro, rv)] + [(f'event {i}', a, b) for i, (a, b) in
                                         enumerate(zip(eo + [None] * (len(ev) - len(eo)),
                                                       ev + [None] * (len(eo) - len(ev))))]
        bad = [(what, a, b) for what, a, b in checks if a != b]
        passed += len(checks) - len(bad)
        failed += len(bad)
        if bad:
            print(f'  FAIL {name}: {lbl}')
            for what, a, b in bad[:4 if not verbose else 40]:
                print(f'     {what}: expected {str(b)[:200]}\n     {" " * len(what)}  observed {str(a)[:200]}')
    return passed, failed


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('--vendor', default=VENDOR)
    ap.add_argument('--ours', default=OURS)
    ap.add_argument('-k', help='one case')
    ap.add_argument('-v', action='store_true')
    a = ap.parse_args()
    total_p = total_f = 0
    for name in ([a.k] if a.k else CASES):
        p, f = run_case(name, a.vendor, a.ours, a.v)
        print(f'{name:18} {p:6} passed {f:4} failed')
        total_p += p
        total_f += f
    print(f'regpath: {total_p} checks passed, {total_f} failed')
    return 1 if total_f else 0


if __name__ == '__main__':
    sys.exit(main())

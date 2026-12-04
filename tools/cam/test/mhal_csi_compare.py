#!/usr/bin/env python3
"""Compare microcam-mhal's CSI block (the MIPI CSI-2 receivers) against vendor mhal.ko under Unicorn.

Both modules get the same calls, inputs, device tree and random start state of the CSI register banks; each case
compares the return value, the output buffers, the kernel registrations, and every written register bit's history
(the values it took, in order) — so a pulse, an order the hardware needs within a register or a field's mask shows,
while writes to different registers may come in any order. Cases:
  - lifecycle: mstar_csi_init / exit, the platform driver (name, compatible, callbacks), probe / remove under the
    board's DT and its failures (allocation, misc, IRQ, ioremap, short bank list, five interrupts, none);
  - the SNR-facing calls Drv_CSISetClk, SetLane, SetLongPacket, SetClkDataSkip, SetHDRMode, SetYUVOrderSwap,
    QueryLaneNum on pads 0..5 with their argument ranges, sr0_mipi_mode 0 / 2 and other lane routings;
  - /dev/csi through the registered file operations (open, read, write, release, every ioctl, bad ones);
  - sysfs csi0 through the registered attributes (csi_ints, csi_dbg_mask show / store);
  - the MAC error interrupt through the registered handler, with a status register the clear bits act on.
Where ours answers otherwise on purpose a check marked «decided» holds both sides: what the
vendor's block does and what ours does, the latter built from a vendor run wherever the decision leaves it the same.

usage: mhal_csi_compare.py [--vendor KO] [--ours KO] [--seed N] [-v]
  needs: uv run --with-requirements tools/cam/test/requirements.txt (the pinned unicorn, pyelftools).
  Exits 0 when all checks pass, 1 on any mismatch."""
import argparse
import os
import random
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
from mhal_emu import CLOCK_BANK, MhalEmu, RIU_VA, clock_levels, s32  # noqa: E402
import klayout  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

SYSROOT = hostconf.get('MICROCAM_SYSROOT')
DEF_VENDOR = os.path.join(SYSROOT, 'miservice/modules/4.9.227/mhal.ko')
DEF_OURS = os.path.join(REPO, 'kmods/microcam-mhal/mhal.ko')

BANKS = [0x153b, 0x153c, 0x153d, 0x1543, 0x1544, 0x1545, 0x1538, 0x1539, 0x153a, 0x1540, 0x1541, 0x1542,
         0x1038, 0x153e, 0x1546]
MAC = {0: 0x153a, 1: 0x1542, 2: 0x153d, 3: 0x1545}
ANA = {0: 0x1538, 1: 0x1540, 2: 0x153b, 3: 0x1543}
CH_LP, CH_HS = (0x04, 0x08, 0x0c, 0x20, 0x23), (0x05, 0x09, 0x0d, 0x21, 0x24)
# The D-PHY's LP source fields: only the value a call leaves counts (the vendor's SetLane writes them 0, then the
# routing, within one bring-up; nothing acts on the 0 [I]).
LP_SRC = {f'{bank:04x}.{reg:02x}' for bank in ANA.values() for reg in (0x19, 0x1a, 0x1b)}
BOARD = {'csi_sr1_lane_select': [2, 1, 0], 'csi_sr2_lane_select': [2, 1, 0], 'csi_sr3_lane_select': [2, 1, 0],
         'csi_sr1_lane_pn_swap': [1, 1, 1], 'csi_sr2_lane_pn_swap': [1, 1, 1], 'csi_sr3_lane_pn_swap': [1, 1, 1]}
IOC_FIRST = 0x40104301
# 7.3: the clock generator (1038) is the clock framework's: its bits are left out of the registers, and a receiver's
# clocks are compared as levels (mhal_emu.clock_levels)
CLOCKS_BY_FRAMEWORK = False
BAD_USER = 0x0BAD0000
class Runner:
    def __init__(self, verbose=False):
        self.verbose = verbose
        self.passed = 0
        self.failed = 0

    def eq(self, name, ours, stock):
        if ours == stock:
            self.passed += 1
            if self.verbose:
                print(f'PASS {name}')
        else:
            self.failed += 1
            print(f'FAIL {name}:\n  ours  = {brief(ours, stock)!r}\n  stock = {brief(stock, ours)!r}')

    def decided(self, name, why, stock, ours, want_stock, want_ours):
        """A case ours answers otherwise on purpose: the vendor's answer as it is, ours as
        decided. A want built from a vendor run keeps ours held to the vendor's everywhere the decision is silent."""
        self.eq(f'{name} [decided: {why}]', (stock, ours), (want_stock, want_ours))


def brief(a, b):
    """What of a differs from b: the differing keys of a dict, item by item in a tuple or list of the same length."""
    if isinstance(a, dict) and isinstance(b, dict):
        return {k: a.get(k, '-') for k in sorted(set(a) | set(b), key=str) if a.get(k, '-') != b.get(k, '-')}
    if isinstance(a, (tuple, list)) and isinstance(b, (tuple, list)) and len(a) == len(b):
        return type(a)(brief(x, y) if x != y else '=' for x, y in zip(a, b))
    return a


# ---- kernel pieces the default emulator lacks ----

def h_sscanf(m, a):
    """The kernel's vsscanf for the one format of csi_dbg_mask: "%d %x"."""
    s = m.cstr(a[0]).decode('latin1')
    fmt = m.cstr(a[1]).decode('latin1')
    if fmt != '%d %x':
        raise RuntimeError(f'sscanf format {fmt!r}')
    got = 0
    mm = re.match(r'\s*([+-]?\d+)', s)
    if not mm:
        return 0
    m.write(a[2], struct.pack('<I', int(mm.group(1)) & 0xFFFFFFFF))
    got = 1
    mx = re.match(r'\s*(?:0[xX])?([0-9a-fA-F]+)', s[mm.end():])
    if mx:
        m.write(a[3], struct.pack('<I', int(mx.group(1), 16) & 0xFFFFFFFF))
        got = 2
    return got


def h_bitop(kind):
    def h(m, a):
        p = a[1] + 4 * (a[0] >> 5)
        w, b = m.u32(p), 1 << (a[0] & 31)
        m.write(p, struct.pack('<I', w | b if kind == 'set' else w & ~b))
        return 1 if w & b else 0
    return h


def h_copy_from_user(m, a):
    dst, src, n = a[0], a[1], a[2]
    if src == BAD_USER:
        return n
    m.write(dst, m.read(src, n))
    return 0


# Import names of both modules folded to one event name.
FOLD = {
    'CamOsMemAlloc': 'alloc', '__kmalloc': 'alloc', 'kmem_cache_alloc': 'alloc',
    'CamOsMemRelease': 'free', 'kfree': 'free',
    'CamOsIrqFree': 'free_irq', 'free_irq': 'free_irq',
    'request_threaded_irq': 'request_irq', 'CamOsIrqRequest': 'request_irq',
    'CamDeviceCreate': 'device_create', 'device_create': 'device_create',
    'CamDeviceCreateFile': 'device_create_file', 'device_create_file': 'device_create_file',
    'CamDeviceRemoveFile': 'device_remove_file', 'device_remove_file': 'device_remove_file',
    'CamDeviceDestroy': 'device_destroy', 'device_destroy': 'device_destroy', 'device_unregister': 'device_unregister',
    'CamPlatformDriverRegister': 'driver_register', '__platform_driver_register': 'driver_register',
    'CamPlatformDriverUnregister': 'driver_unregister', 'platform_driver_unregister': 'driver_unregister',
    'misc_register': 'misc_register', 'misc_deregister': 'misc_deregister',
    'ioremap': 'ioremap', 'iounmap': 'iounmap', 'alloc_chrdev_region': 'alloc_chrdev_region',
    'unregister_chrdev_region': 'unregister_chrdev_region',
}


class Side:
    """One module under the emulator with the CSI platform device probed (unless told not to)."""

    def __init__(self, ko, dt=None, drop=(), fail=None, probe=True, init=True):
        board = dict(BOARD)
        board.update(dt or {})
        self.fail = dict(fail or {})
        self.events = []
        self.env = env = MhalEmu(ko, dt={'sstar,csi': board}, extra_handlers={
            'sscanf': h_sscanf, 'arm_copy_from_user': h_copy_from_user, '__stack_chk_fail': lambda m, a: 0,
            '_set_bit': h_bitop('set'), '_clear_bit': h_bitop('clear'), 'CamOsIrqSetAffinityHint': lambda m, a: 0})
        for prop in drop:
            env.dt['sstar,csi'].pop(prop, None)
        self.k = env.ko
        # every defined global by name, at the address the loader gives it
        self.strong = strong_symbols(ko)
        self.k.syms.update({n: va for n, (va, _sz, bind) in self.strong.items() if bind == 'STB_GLOBAL'})
        self.drv = self.pdev = self.priv = self.sysdev = None
        self._wrap()
        if not init:
            return
        self.ret_init = s32(env.call('mstar_csi_init'))
        self.find_driver()
        if probe and self.drv:
            self.pdev = env.make_dt_pdev('sstar,csi')
            self.ret_probe = s32(env.call(self.k.u32(self.drv), [self.pdev]))

    def _wrap(self):
        h = self.k.h
        for name, fn in list(h.items()):
            if name not in FOLD:
                continue

            def w(m, a, _n=name, _f=fn):
                ev = FOLD[_n]
                if ev in self.fail:
                    r = self.fail[ev]
                    self.events.append((ev, 'failed', r))
                    return r & 0xFFFFFFFF
                r = _f(m, a)
                self.events.append(self._event(ev, _n, m, a, r))
                return r
            h[name] = w

    def _event(self, ev, imp, m, a, r):
        if ev == 'alloc':
            self.priv = r
            return (ev,)
        if ev == 'free':
            return (ev, 'priv' if a[0] == self.priv else hex(a[0]))
        if ev == 'ioremap':
            return (ev, hex(a[0] | (a[1] << 32)), hex(a[2]))
        if ev == 'iounmap':
            return (ev, hex(a[0] - RIU_VA) if a[0] else 0)
        if ev == 'request_irq':
            if imp == 'CamOsIrqRequest':
                return (ev, a[0], 0, 0, m.cstr(a[2]), 'priv' if a[3] == self.priv else hex(a[3]))
            # less the flag 7.3's request_irq adds for every caller
            return (ev, a[0], a[2], a[3] & ~self.env.layout['IRQF_COND_ONESHOT'], m.cstr(m.stack_arg(0)),
                    'priv' if m.stack_arg(1) == self.priv else 'other')
        if ev == 'free_irq':
            return (ev, a[0], 'priv' if a[1] == self.priv else hex(a[1]))
        if ev == 'misc_register':
            return (ev, m.u32(a[0]), m.cstr(m.u32(a[0] + 4)), self._who(m.u32(a[0] + 20)))
        if ev == 'device_create':
            fmt = m.cstr(m.stack_arg(0))
            if b'%' in fmt:
                fmt = fmt.replace(b'%s', m.cstr(m.stack_arg(1)))
            self.sysdev = r
            return (ev, self.env.classes.get(a[0]), a[1], a[2], a[3], fmt)
        if ev in ('device_create_file', 'device_remove_file'):
            return (ev, self._who(a[0]), m.cstr(m.u32(a[1])))
        if ev == 'device_destroy':
            return (ev, self.env.classes.get(a[0]), a[1])
        if ev == 'device_unregister':
            return (ev, self._who(a[0]))
        if ev in ('driver_register', 'driver_unregister'):
            return (ev,)
        if ev == 'misc_deregister':
            return (ev,)
        if ev == 'alloc_chrdev_region':
            return (ev, a[1], a[2], m.cstr(a[3]))
        return (ev,) + tuple(a[:2])

    def _who(self, dev):
        if dev and dev == self.sysdev:
            return 'csi0'
        if dev and self.pdev and self.pdev <= dev < self.pdev + 512:
            return f'pdev+{dev - self.pdev:#x}'
        return hex(dev)

    def find_driver(self):
        self.drv = None
        for d in self.env.platform_drivers:
            if self.k.cstr(self.k.u32(d + 20)) == b'sstar,csi':
                self.drv = d

    def probe(self):
        self.pdev = self.env.make_dt_pdev('sstar,csi')
        self.ret_probe = self.call(self.k.u32(self.drv), [self.pdev])

    # ---- the module's tables ----

    def fops(self):
        f = self.env.misc_devs['csi']['fops']
        return {n: self.k.u32(f + self.env.layout['FOPS_' + n.upper()])
                for n in ('read', 'write', 'ioctl', 'open', 'release')}

    def attr(self, name):
        for _dev, at in self.env.dev_files:
            if self.k.cstr(self.k.u32(at)) == name.encode():
                return at
        raise KeyError(name)

    def driver_table(self):
        k, d = self.k, self.drv
        om = k.u32(d + 44)
        return {
            'name': k.cstr(k.u32(d + 20)),
            'compatible': k.cstr(om + 64) if om else None,
            'next compatible': k.cstr(om + 0xc4 + 64) if om else None,
            'callbacks': tuple(bool(k.u32(d + 4 * i)) or i in EMPTY_OK_DRIVER for i in range(5)),
        }

    def driver_fn(self, slot):
        return self.k.u32(self.drv + 4 * slot)

    # ---- registers ----

    def set_by_test(self, b):
        """Whether the test sets this bank: not a generator that is the clock framework's (7.3), its clock driver's."""
        return b != CLOCK_BANK or self.env.k49

    def fill(self, rng):
        self.start = {}
        for b in BANKS:
            data = bytes(rng.getrandbits(8) for _ in range(0x200))
            if not self.set_by_test(b):
                continue
            va = RIU_VA + b * 0x200
            self.env.u.mem_write(va, data)
            for i, v in enumerate(data):
                self.start[va + i] = v
        self.now = dict(self.start)
        self.env.mmio_writes.clear()

    def history(self):
        """Every written bit: the values it took, in order (writes that left it alone do not count); an LP source
        bit only by the value it was left at."""
        now = self.now
        hist = {}
        for va, size, val in self.env.mmio_writes:
            for i in range(size):
                a = va + i
                # outside the banks filled: a window the emulator mapped zeroed (a bank at a wrong base)
                old, new = now.get(a, 0), (val >> 8 * i) & 0xFF
                reg = f'{(a - RIU_VA) >> 9:04x}.{((a & 0x1ff) >> 2):02x}' if a in self.start else hex(a & ~1)
                for bit in range(8):
                    if (old ^ new) >> bit & 1:
                        hist.setdefault((reg, (a & 1) * 8 + bit), []).append(new >> bit & 1)
                now[a] = new
        self.env.mmio_writes.clear()
        for key in [k for k in hist if k[0] in LP_SRC]:
            if len(hist[key]) % 2 == 0:
                del hist[key]
            else:
                hist[key] = hist[key][-1:]
        if CLOCKS_BY_FRAMEWORK:
            hist = {k: v for k, v in hist.items() if not k[0].startswith(f'{CLOCK_BANK:04x}.')}
        return hist

    def restore(self, state):
        """The banks put back to a register state (self.now of this side or of the other)."""
        for b in filter(self.set_by_test, BANKS):
            va = RIU_VA + b * 0x200
            self.env.u.mem_write(va, bytes(state[va + i] for i in range(0x200)))
        self.now = dict(state)
        self.env.mmio_writes.clear()

    def trial(self, fn, args):
        """fn run on the register state as it is, which is then put back: its answer, history and end state."""
        before = dict(self.now)
        ret = self.call(fn, args)
        hist = self.history()
        end = dict(self.now)
        self.restore(before)
        return ret, hist, end

    def slot(self, fn, args=()):
        """A callback as the kernel calls it: an empty open, release, suspend or resume slot answers 0."""
        return 0 if not fn else self.call(fn, args)

    def call(self, fn, args=()):
        try:
            return s32(self.env.call(fn, list(args)))
        except RuntimeError as e:
            # a fault (an oops on the camera): the access that faulted, not where the code was
            return 'fault: ' + ('read' if 'READ' in str(e) else 'write' if 'WRITE' in str(e) else str(e))


def strong_symbols(path):
    """name -> (va, size, bind) of the defined global and weak symbols, at the addresses koload.py gives them."""
    from elftools.elf.elffile import ELFFile
    from koload import IMAGE
    out = {}
    with open(path, 'rb') as f:
        elf = ELFFile(f)
        base, at = {}, IMAGE
        for i, sec in enumerate(elf.iter_sections()):
            if sec['sh_flags'] & 2 and sec['sh_size']:
                al = max(sec['sh_addralign'], 4)
                at = (at + al - 1) & ~(al - 1)
                base[i] = at
                at += sec['sh_size']
        for sym in elf.get_section_by_name('.symtab').iter_symbols():
            bind = sym['st_info']['bind']
            if bind in ('STB_GLOBAL', 'STB_WEAK') and sym['st_shndx'] in base and sym.name:
                if bind == 'STB_GLOBAL' or sym.name not in out:
                    out[sym.name] = (base[sym['st_shndx']] + sym['st_value'], sym['st_size'], bind)
    return out


# ---- the cases ----

def first(evs, name, last=False):
    at = [i for i, e in enumerate(evs) if e[0] == name]
    return (at[-1] if last else at[0]) if at else None


def events(evs):
    """The registrations a step made, in any order, and the orders the hardware sets: the banks are mapped before
    the interrupt that reads them is taken, and the interrupt is freed before they are unmapped."""
    io, irq = first(evs, 'ioremap'), first(evs, 'request_irq')
    unmap, free = first(evs, 'iounmap'), first(evs, 'free_irq', last=True)
    return (sorted(evs, key=repr),
            'banks before irq' if io is None or irq is None else io < irq,
            'irq freed before unmap' if unmap is None or free is None else free < unmap)


def remove_as_decided(evs, taken):
    """Ours' remove from the vendor's: the files off csi0, where they are, and csi0 itself
    unregistered, not a dev_t-0 device of the class; only the lines taken are freed."""
    out = []
    for e in evs:
        if e[0] == 'device_remove_file':
            out.append((e[0], 'csi0', e[2]))
        elif e[0] == 'device_destroy':
            out.append(('device_unregister', 'csi0'))
        elif e[0] != 'free_irq' or e[1] in taken:
            out.append(e)
    return out


def check_remove(r, name, st, ou, taken):
    """The remove's events (in st.events / ou.events) and the files left on csi0. The vendor's: the files taken off
    the platform device, the class's dev_t 0 destroyed, all four interrupt slots freed, both files left."""
    def odd(s):
        return ([e[1] == 'csi0' for e in s.events if e[0] == 'device_remove_file'],
                [e[2] for e in s.events if e[0] == 'device_destroy'],
                len([e for e in s.events if e[0] == 'free_irq']),
                len([d for d, _at in s.env.dev_files if d == s.sysdev]))
    r.decided(name, 'csi0 removed by itself, only the lines taken freed', odd(st),
              (events(ou.events), odd(ou)[3]), ([False, False], [0], 4, 2),
              (events(remove_as_decided(st.events, taken)), 0))


def stopped(start, ref, pad):
    """A receiver stopped, from a register state: the channels held off and the MAC lanes off as
    the vendor's run ref leaves them, and the analog PHY powered down: `.00[6]`, `.01[0]`, `.01[1]` = 1."""
    out = dict(start)
    at = lambda bank, reg: RIU_VA + bank * 0x200 + reg * 4  # noqa: E731
    fields = [(at(MAC[pad], 0x00), 0x3c)]
    for c in range(5 if pad < 2 else 3):
        fields += [(at(ANA[pad], CH_LP[c]), 0xc0), (at(ANA[pad], CH_HS[c]) + 1, 0x0c)]
    for va, mask in fields:
        out[va] = out[va] & ~mask | ref[va] & mask
    out[at(ANA[pad], 0x00)] |= 0x40
    out[at(ANA[pad], 0x01)] |= 0x03
    return out


def decided_want(st, fn, args, ioctl=False):
    """Where ours answers a call otherwise on purpose: (why, the vendor's (answer, history), ours' (answer, end
    state)), both built from vendor runs on st's register state; None where ours answers as the vendor's."""
    if fn == 'Drv_CSISetClk' and ioctl:
        ret, hist, end = st.trial(fn, args)
        if ret:
            return 'the ioctl passes the refusal on', (0, hist), (ret, end)
    if fn != 'Drv_CSISetLane' or args[0] >= 4:
        return None
    pad, lanes, on = args[0], args[1] & 0xffff, args[2] & 0xff
    start = dict(st.now)
    _ret, hist, _end = st.trial(fn, [pad, lanes, 1])
    if lanes not in (1, 2, 4):
        return 'a lane count other than 1, 2, 4 refused before any write', (0, hist), (-2, start)
    if on == 0:
        ref = st.trial(fn, [pad, 0, 1])[2]
        return 'on = 0 stops the receiver', (0, hist), (0, stopped(start, ref, pad))
    if pad == 0 and lanes == 2 and st.env.dt['sstar,csi'].get('sr0_mipi_mode', [0])[0] == 2:
        return 'sr0_mipi_mode 2 routed once, not by the DT first', (_ret, hist), (_ret, _end)
    return None


def run_pair(r, name, st, ou, fn, args, call_st, call_ou, ioctl=False):
    """One call on both sides from the same register state; call_x(side) makes it. Where it is decided, ours'
    end state is checked and then made the vendor's, so the next call starts the same on both."""
    want = decided_want(st, fn, args, ioctl)
    got_st = (call_st(st), st.history())
    got_ou = call_ou(ou), ou.history()
    if want is None:
        r.eq(name, got_ou, got_st)
        return
    why, want_st, want_ou = want
    r.decided(name, why, got_st, (got_ou[0], but_generator(ou.now)), want_st, (want_ou[0], but_generator(want_ou[1])))
    ou.restore(st.now)


def but_generator(state):
    """A register state; on 7.3 without the clock generator's bank, which ours does not write."""
    return {va: v for va, v in state.items() if not CLOCKS_BY_FRAMEWORK or (va - RIU_VA) >> 9 != CLOCK_BANK}


def pair(r, vendor, ours, tag, **kw):
    try:
        st = Side(vendor, **kw)
    except Exception as e:  # noqa: BLE001
        st = e
    try:
        ou = Side(ours, **kw)
    except Exception as e:  # noqa: BLE001
        ou = e
    if isinstance(st, Exception) or isinstance(ou, Exception):
        r.eq(f'{tag}: lifecycle runs', repr(ou) if isinstance(ou, Exception) else 'ran',
             repr(st) if isinstance(st, Exception) else 'ran')
        return None, None
    return st, ou


# Probes ours refuses, with the refusal: a DT without what every receiver call writes through, a
# failed mapping. The vendor's: (probe's answer, banks mapped in the RIU, banks mapped from address 0, SetLane(0..3, 4)).
PROBE_REFUSED = {
    'three banks only': (-22, (0, 3, 0, ['fault: read', 'fault: read', 0, 'fault: read'])),
    'ioremap fails': (-12, (0, 0, 0, ['fault: read'] * 4)),
    'no io_phy_addr': (-22, (0, 0, 15, [0] * 4)),
    'no banks': (-22, (0, 0, 0, ['fault: read'] * 4)),
}
RIU_PHYS = 0x1f000000
# Callback slots the kernel answers 0 for when empty, as the vendor's code there does: /dev/csi open and release,
# the platform driver's suspend (3) and resume (4).
EMPTY_OK_FOPS = ('open', 'release')
EMPTY_OK_DRIVER = (3, 4)


def check_probe_refused(r, tag, st, ou, has_base):
    """Ours' probe from the vendor's events: the banks the vendor mapped, to its first failure, unless the DT
    gives no base; those unmapped again and the private data freed."""
    err, want_st = PROBE_REFUSED[tag]
    maps = [e for e in st.events if e[0] == 'ioremap'] if has_base else []
    for i, e in enumerate(maps):
        if e[1] == 'failed':
            maps = maps[:i + 1]
            break
    want_ou = ([e for e in st.events if e[0] in ('driver_register', 'alloc')] + maps +
               [('iounmap', hex(int(e[1], 16) - RIU_PHYS)) for e in maps if e[1] != 'failed'] + [('free', 'priv')])
    ioremaps = [int(e[1], 16) for e in st.events if e[0] == 'ioremap' and e[1] != 'failed']
    vendor = (st.ret_probe, len([a for a in ioremaps if a >= RIU_PHYS]), len([a for a in ioremaps if a < RIU_PHYS]),
              [st.call('Drv_CSISetLane', [pad, 4, 1]) for pad in range(4)])
    r.decided(f'{tag}: probe', 'the probe refused, what it took given back', vendor,
              (ou.ret_probe, events(ou.events)), want_st, (err, events(want_ou)))


# Registrations that fail: the vendor's init takes a "csi" char region and unregisters the driver.
INIT_REFUSED = {
    'driver register fails': (0, ['driver_register', 'alloc_chrdev_region', 'driver_unregister']),
    'driver register and chrdev fail': (-16, ['driver_register', 'alloc_chrdev_region']),
}


def check_init_refused(r, tag, st, ou):
    reg = [e for e in st.events if e[0] == 'driver_register']
    r.decided(f'{tag}: init', "the registration's answer, no char region",
              (st.ret_init, [e[0] for e in st.events]), (ou.ret_init, ou.events), INIT_REFUSED[tag], (reg[0][2], reg))


def check_lifecycle(r, vendor, ours):
    cases = [
        ('board DT', {}),
        ('sr0_mipi_mode 2', {'dt': {'sr0_mipi_mode': [2]}}),
        ('three banks only', {'dt': {'banks': BANKS[:3]}}),
        ('banks permuted', {'dt': {'banks': BANKS[6:9] + BANKS[:6] + BANKS[9:]}}),
        ('no interrupts', {'dt': {'interrupts': []}}),
        ('five interrupts', {'dt': {'interrupts': [0x41, 0x42, 0x43, 0x44, 0x45]}}),
        ('second interrupt 0', {'dt': {'interrupts': [0x41, 0, 0x43]}}),
        ('no sr0_mipi_mode, no io_phy_addr base 0', {'dt': {'io_phy_addr': [0]}}),
        ('allocation fails', {'fail': {'alloc': 0}}),
        ('misc_register fails', {'fail': {'misc_register': -16}}),
        ('request_irq fails', {'fail': {'request_irq': -22}}),
        ('ioremap fails', {'fail': {'ioremap': 0}}),
        ('driver register fails', {'fail': {'driver_register': -12}, 'probe': False}),
        ('driver register and chrdev fail', {'fail': {'driver_register': -12, 'alloc_chrdev_region': -16},
                                             'probe': False}),
        ('no csi_sr1_lane_num', {'drop': ('csi_sr1_lane_num',)}),
        ('no lane_select, no pn_swap of sr0', {'drop': ('csi_sr0_lane_select', 'csi_sr0_lane_pn_swap')}),
        ('no sr0 lanes at all', {'drop': ('csi_sr0_lane_num', 'csi_sr0_lane_select', 'csi_sr0_lane_pn_swap')}),
        ('no io_phy_addr', {'drop': ('io_phy_addr',)}),
        ('no banks', {'drop': ('banks',)}),
        ('lane_select longer than lane_num + 1', {'dt': {'csi_sr0_lane_select': [1, 2, 3, 4, 0, 3, 3]}}),
        ('lane_select shorter than lane_num + 1', {'dt': {'csi_sr0_lane_select': [1, 2]}}),
    ]
    for tag, kw in cases:
        st, ou = pair(r, vendor, ours, tag, **kw)
        if st is None:
            continue
        if tag in INIT_REFUSED:
            check_init_refused(r, tag, st, ou)
            continue
        r.eq(f'{tag}: init returns', ou.ret_init, st.ret_init)
        if tag in PROBE_REFUSED:
            check_probe_refused(r, tag, st, ou, 'io_phy_addr' not in kw.get('drop', ()))
            st.events.clear(), ou.events.clear()
            st.call('mstar_csi_exit'), ou.call('mstar_csi_exit')
            r.eq(f'{tag}: exit events', ou.events, st.events)
            continue
        if kw.get('probe', True) and st.drv and ou.drv:
            r.eq(f'{tag}: probe returns', ou.ret_probe, st.ret_probe)
        r.eq(f'{tag}: init + probe events', events(ou.events), events(st.events))
        if not (st.drv and ou.drv):
            r.eq(f'{tag}: a driver is registered', bool(ou.drv), bool(st.drv))
            continue
        r.eq(f'{tag}: platform driver table', ou.driver_table(), st.driver_table())
        if not kw.get('probe', True):
            st.events.clear(), ou.events.clear()
            st.call('mstar_csi_exit'), ou.call('mstar_csi_exit')
            r.eq(f'{tag}: exit events', ou.events, st.events)
            continue
        if 'alloc' in kw.get('fail', {}):
            continue
        r.eq(f'{tag}: misc device', {k: v['ptr'] != 0 for k, v in ou.env.misc_devs.items()},
             {k: v['ptr'] != 0 for k, v in st.env.misc_devs.items()})
        r.eq(f'{tag}: irq table', sorted((i, d['flags'], d['name'], d['thread_fn']) for i, d in ou.env.irqs.items()),
             sorted((i, d['flags'], d['name'], d['thread_fn']) for i, d in st.env.irqs.items()))
        attrs = lambda s: sorted((s.k.cstr(s.k.u32(at)), s.k.read(at + 4, 2), bool(s.k.u32(at + 8)),  # noqa: E731
                                  bool(s.k.u32(at + 12)), s._who(d)) for d, at in s.env.dev_files)
        r.eq(f'{tag}: sysfs attributes', attrs(ou), attrs(st))
        fops = lambda s: ({n: bool(v) or n in EMPTY_OK_FOPS for n, v in s.fops().items()}  # noqa: E731
                          if 'csi' in s.env.misc_devs else None)
        r.eq(f'{tag}: file operations present', fops(ou), fops(st))
        if 'csi' in st.env.misc_devs and 'csi' in ou.env.misc_devs:
            owner = lambda s: s.k.u32(s.env.misc_devs['csi']['fops'])  # noqa: E731
            r.decided(f'{tag}: /dev/csi owner', 'an open /dev/csi holds the module', owner(st),
                      owner(ou), 0, ou.strong['__this_module'][0])
        if 'banks' in kw.get('dt', {}) or 'sr0_mipi_mode' in kw.get('dt', {}) or 'lane' in tag or 'drop' in kw:
            # where the DT put each receiver: bring every pad up and compare the registers written
            rng = random.Random(7)
            st.fill(rng)
            ou.fill(random.Random(7))
            for pad, lanes in ((0, 4), (0, 2), (1, 2), (2, 2), (3, 1)):
                run_pair(r, f'{tag}: SetLane({pad}, {lanes})', st, ou, 'Drv_CSISetLane', [pad, lanes, 1],
                         lambda s, _a=[pad, lanes, 1]: s.call('Drv_CSISetLane', _a),
                         lambda s, _a=[pad, lanes, 1]: s.call('Drv_CSISetLane', _a))
            for pad in range(4):
                marks = (st.env.clock_mark(), ou.env.clock_mark())
                r.eq(f'{tag}: SetClk({pad}) registers', (ou.call('Drv_CSISetClk', [pad, 216000]), ou.history()),
                     (st.call('Drv_CSISetClk', [pad, 216000]), st.history()))
                if CLOCKS_BY_FRAMEWORK:
                    want, got = clock_levels(st.env, ou.env, marks)
                    r.eq(f'{tag}: SetClk({pad}) clocks', got, want)
        lanes = []
        for s in (st, ou):
            buf = s.k.alloc(bytes(4))
            lanes.append([(s.call('Drv_CSIQueryLaneNum', [pad, buf]), s.k.read(buf, 4)) for pad in range(4)])
        r.eq(f'{tag}: lanes per pad', lanes[1], lanes[0])
        for name, slot in (('suspend', 3), ('resume', 4)):
            r.eq(f'{tag}: {name} returns', ou.slot(ou.driver_fn(slot), [ou.pdev, 0]),
                 st.slot(st.driver_fn(slot), [st.pdev, 0]))
        st.events.clear(), ou.events.clear()
        taken = set(st.env.irqs)
        r.eq(f'{tag}: remove returns', ou.call(ou.driver_fn(1), [ou.pdev]), st.call(st.driver_fn(1), [st.pdev]))
        check_remove(r, f'{tag}: remove events', st, ou, taken)
        if tag == 'board DT':
            # probe again on a DT that changed meanwhile: what a pad keeps when its properties are gone
            for s in (st, ou):
                s.env.dt['sstar,csi'].pop('csi_sr1_lane_num')
                s.env.dt['sstar,csi']['csi_sr1_lane_pn_swap'] = [0, 1, 1]
                s.env.dt['sstar,csi']['csi_sr2_lane_num'] = [1]
                s.env.dt['sstar,csi']['csi_sr2_lane_select'] = [1, 2]
                s.env.dt['sstar,csi']['csi_sr2_lane_pn_swap'] = [1, 0]
                s.events.clear()
            r.eq(f'{tag}: probe again', ou.call(ou.driver_fn(0), [ou.pdev]), st.call(st.driver_fn(0), [st.pdev]))
            r.eq(f'{tag}: probe again events', events(ou.events), events(st.events))
            st.fill(random.Random(9))
            ou.fill(random.Random(9))
            for pad in range(4):
                r.eq(f'{tag}: probed again, SetLane({pad}, 2)', (ou.call('Drv_CSISetLane', [pad, 2, 1]), ou.history()),
                     (st.call('Drv_CSISetLane', [pad, 2, 1]), st.history()))
                bufs = [s.k.alloc(bytes(4)) for s in (st, ou)]
                r.eq(f'{tag}: probed again, lanes of pad {pad}',
                     (ou.call('Drv_CSIQueryLaneNum', [pad, bufs[1]]), ou.k.read(bufs[1], 4)),
                     (st.call('Drv_CSIQueryLaneNum', [pad, bufs[0]]), st.k.read(bufs[0], 4)))
            st.call(st.driver_fn(1), [st.pdev]), ou.call(ou.driver_fn(1), [ou.pdev])
        st.events.clear(), ou.events.clear()
        st.call('mstar_csi_exit'), ou.call('mstar_csi_exit')
        r.eq(f'{tag}: exit events', ou.events, st.events)


def call_cases(rng):
    """The SNR-facing calls with their argument ranges: (entry, args)."""
    pads = (0, 1, 2, 3, 4, 5, 0xFFFF)
    out = []
    for pad in pads:
        for khz in (216000, 0, 240000, 172000, 144000, 86000, 40000, 108000, 288000, 24000, 12000, 123000, 1):
            out.append(('Drv_CSISetClk', (pad, khz)))
        for lanes in (0, 1, 2, 3, 4, 5, 8):
            out.append(('Drv_CSISetLane', (pad, lanes, rng.choice((0, 1)))))
        for _ in range(4):
            out.append(('Drv_CSISetLongPacket', (pad, rng.getrandbits(16), rng.getrandbits(16), rng.getrandbits(16))))
        out.append(('Drv_CSISetLongPacket', (pad, 0x0004, 0x1c00, 0)))
        out.append(('Drv_CSISetLongPacket', (pad, 0, 0x1c00, 0)))
        for a, b in ((0x13, 0x13), (0, 0), (0xff, 0x01), (rng.getrandbits(8), rng.getrandbits(8))):
            out.append(('Drv_CSISetClkDataSkip', (pad, a, b)))
        for t in range(8):
            for on in (0, 1, 2, 0xff):
                out.append(('Drv_CSISetHDRMode', (pad, t, on)))
        out.append(('Drv_CSISetHDRMode', (pad, 0x101, 1)))
        for v in (0, 1, 2, 3, 0x80, 0xff):
            out.append(('Drv_CSISetYUVOrderSwap', (pad, v)))
    return out


def check_calls(r, vendor, ours, seed, tag, dt=None):
    rng = random.Random(seed)
    st, ou = pair(r, vendor, ours, tag, dt=dt)
    if st is None:
        return
    st.fill(random.Random(seed + 1))
    ou.fill(random.Random(seed + 1))
    for fn, args in call_cases(rng):
        name = f'{tag}: {fn}{tuple(hex(x) if x > 9 else x for x in args)}'
        run_pair(r, name, st, ou, fn, args, lambda s: s.call(fn, args), lambda s: s.call(fn, args))
    for pad in (0, 1, 2, 3, 4, 7, 0x10000):
        outs = []
        for s in (st, ou):
            buf = s.k.alloc(b'\xaa' * 8)
            outs.append((s.call('Drv_CSIQueryLaneNum', [pad, buf]), s.k.read(buf, 8)))
        r.eq(f'{tag}: Drv_CSIQueryLaneNum({pad})', outs[1], outs[0])


def check_devnode(r, vendor, ours, seed):
    rng = random.Random(seed)
    st, ou = pair(r, vendor, ours, '/dev/csi')
    if st is None:
        return
    st.fill(random.Random(seed))
    ou.fill(random.Random(seed))
    fs, fo = st.fops(), ou.fops()
    for name, args in (('open', (0, 0)), ('release', (0, 0)), ('read', (0, 0x1000, 16, 0)),
                       ('write', (0, 0x1000, 16, 0))):
        r.eq(f'/dev/csi {name} returns', ou.slot(fo[name], args), st.slot(fs[name], args))
    cmds = [IOC_FIRST + i for i in range(6)] * 6
    cmds += [IOC_FIRST - 1, IOC_FIRST + 6, 0x40104300, 0x80104301, 0x40084301, 0x4010440a, 0x00004301, 0x43, 0x4301]
    for cmd in cmds:
        nr = (cmd & 0xff) if (cmd >> 8) & 0xff == 0x43 else 0
        pad = rng.choice((0, 1, 2, 3, 4, 0x10002))
        a = rng.choice((216000, 0, 4, 2, 1, 0x1c00, rng.getrandbits(32)))
        if nr == 1 and rng.random() < .5:
            a = rng.choice((216000, 0, 240000))
        payload = struct.pack('<IIII', pad, a, rng.getrandbits(32) if rng.random() < .3 else rng.randrange(8),
                              rng.getrandbits(32))
        q = struct.unpack('<IIII', payload)
        fn, args = {1: ('Drv_CSISetClk', [q[0], q[1]]), 2: ('Drv_CSISetLane', [q[0], q[1], q[2]])}.get(
            nr if cmd >> 16 == 0x4010 else 0, (None, None))
        ioc = lambda s, _f: s.call(_f['ioctl'], [0, cmd, s.k.alloc(payload)])  # noqa: E731
        run_pair(r, f'ioctl {cmd:#x} {payload.hex()}', st, ou, fn, args, lambda s: ioc(s, fs), lambda s: ioc(s, fo),
                 ioctl=True)
    for cmd in (IOC_FIRST, IOC_FIRST + 3):
        r.eq(f'ioctl {cmd:#x} unreadable argument', (ou.call(fo['ioctl'], [0, cmd, BAD_USER]), ou.history()),
             (st.call(fs['ioctl'], [0, cmd, BAD_USER]), st.history()))


def show(s, name):
    at = s.attr(name)
    buf = s.k.alloc(bytes(4096))
    n = s.call(s.k.u32(at + 8), [s.sysdev or 0, at, buf])
    return n, s.k.read(buf, max(n, 0))


def store(s, name, text):
    at = s.attr(name)
    buf = s.k.alloc(text + b'\0')
    return s.call(s.k.u32(at + 12), [s.sysdev or 0, at, buf, len(text)])


def status_model(s):
    """The MAC error status: a bit stays until a 1 is written to the same bit of the clear register."""
    for pad, bank in MAC.items():
        clear = RIU_VA + bank * 0x200 + 0x05 * 4
        stat = RIU_VA + bank * 0x200 + 0x0c * 4

        def on_clear(env, va, size, val, _st=stat, _cl=clear):
            if size == 2:
                bits = val
            else:
                bits = val << (8 * (va - _cl))
            env.wr16(_st, env.rd16(_st) & ~bits)
        s.env.on_mmio_write(clear, on_clear)
        s.env.on_mmio_write(clear + 1, on_clear)


MASK_REGS = {f'{bank:04x}.03' for bank in MAC.values()}
WHY_MASK = 'the interrupt leaves the error mask alone'


def mask_pulse(s, stat):
    """What the vendor's interrupt writes to the error mask: each source seen masked while it is counted, then
    unmasked, also one the mask held before."""
    out = {}
    for pad, bank in MAC.items():
        mask = s.env.riu_rd16(bank, 0x03)
        for bit in range(15):
            if stat[pad] >> bit & 1:
                out[(f'{bank:04x}.03', bit)] = [0] if mask >> bit & 1 else [1, 0]
    return out


def unmasked(hist):
    return {k: v for k, v in hist.items() if k[0] not in MASK_REGS}


def check_irq_sysfs(r, vendor, ours, seed):
    rng = random.Random(seed)
    st, ou = pair(r, vendor, ours, 'interrupt + sysfs')
    if st is None:
        return
    st.fill(random.Random(seed))
    ou.fill(random.Random(seed))
    for s in (st, ou):
        status_model(s)
    r.eq('csi_ints before any interrupt', show(ou, 'csi_ints'), show(st, 'csi_ints'))
    r.eq('csi_dbg_mask from the start state', show(ou, 'csi_dbg_mask'), show(st, 'csi_dbg_mask'))
    for rnd in range(12):
        stat = [rng.getrandbits(16) if rng.random() < .8 else 0 for _ in range(4)]
        if rnd == 0:
            stat = [0x7fff, 0xffff, 0x8000, 0]
        outs, pulse = [], mask_pulse(st, stat)
        for s in (st, ou):
            for pad, bank in MAC.items():
                s.env.riu_wr16(bank, 0x0c, stat[pad])
            irq = sorted(s.env.irqs)[0]
            ret = s.env.fire_irq(irq)
            left = [s.env.riu_rd16(bank, 0x0c) for bank in MAC.values()]
            outs.append((s32(ret), s.history(), left))
        ret, hist, left = outs[0]
        r.decided(f'interrupt {rnd} status {[hex(x) for x in stat]}', WHY_MASK, outs[0], outs[1],
                  (ret, unmasked(hist) | pulse, left), (ret, unmasked(hist), left))
        ou.restore(st.now)
    r.eq('csi_ints after the interrupts', show(ou, 'csi_ints'), show(st, 'csi_ints'))
    for text in (b'1 3f', b'4 3f', b'2 0x7fff', b'0 ffff', b'3 0', b'5 12', b'-1 7', b'1', b'', b'zz', b'2 zz', b'1 123456',
                 b' 3   abc\n', b'0 8000'):
        outs = []
        for s in (st, ou):
            outs.append((store(s, 'csi_dbg_mask', text), s.history(), show(s, 'csi_dbg_mask')))
        r.eq(f'csi_dbg_mask store {text!r}', outs[1], outs[0])


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--vendor', default=DEF_VENDOR)
    ap.add_argument('--ours', default=DEF_OURS, help='our full mhal.ko')
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('-v', '--verbose', action='store_true')
    args = ap.parse_args()
    global CLOCKS_BY_FRAMEWORK
    CLOCKS_BY_FRAMEWORK = klayout.release(args.ours) != '4.9.227'
    r = Runner(args.verbose)
    targets = [('full', args.ours)]
    for label, ko in targets:
        before = (r.passed, r.failed)
        check_lifecycle(r, args.vendor, ko)
        check_calls(r, args.vendor, ko, args.seed, 'calls, board DT')
        check_calls(r, args.vendor, ko, args.seed + 10, 'calls, sr0_mipi_mode 2 and other routing',
                    dt={'sr0_mipi_mode': [2], 'csi_sr0_lane_select': [4, 0, 1, 3, 2],
                        'csi_sr0_lane_pn_swap': [0, 1, 0, 1, 1], 'csi_sr1_lane_num': [4],
                        'csi_sr1_lane_select': [0, 7, 2, 1, 3], 'csi_sr1_lane_pn_swap': [1, 0, 1, 0, 1],
                        'csi_sr2_lane_num': [4], 'csi_sr2_lane_select': [1, 0, 2, 4, 3],
                        'csi_sr2_lane_pn_swap': [0, 0, 1, 1, 0], 'csi_sr3_lane_num': [1],
                        'csi_sr3_lane_select': [3, 1], 'csi_sr3_lane_pn_swap': [0, 1]})
        check_devnode(r, args.vendor, ko, args.seed)
        check_irq_sysfs(r, args.vendor, ko, args.seed)
        print(f'{label} ({os.path.basename(ko)}): {r.passed - before[0]} passed, {r.failed - before[1]} failed')
    print(f'total: {r.passed} passed, {r.failed} failed')
    sys.exit(1 if r.failed else 0)


if __name__ == '__main__':
    main()

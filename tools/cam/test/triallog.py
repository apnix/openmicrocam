#!/usr/bin/env python3
"""The trial kernel's lines in the camera's log as the next stock boot reads them under unicorn.
The trial side is microcam_log built into the 7.3.6 trial kernel (its object from kernel/build.sh): started by its
command-line parameter, given the kernel's messages through its console, the ring reached through its fixmap page,
nothing else mapped. Then a reset: nothing ends the boot. The stock side is microcam_log.ko for 4.9 (kmods/build-ko.sh),
loaded on the same ring and read through its device by `cam log --prev` (tools/cam/cam, its reader as it is).
Cases: the ring a 4.9 boot left by a reboot; a ring of garbage (a power-cycle); a trial that goes round the ring.
Each: `cam log --prev` shows the trial's lines, in order, up to its last one; the 4.9 boot finds it ended in a reset;
the attempt block U-Boot wrote at +0x800 stays.
usage: triallog.py [--trial OBJ] [--stock KO] [-v]
  OBJ: obj-linux-7.3.6/drivers/misc/microcam_log.o beside the kernel's tree; KO: microcam_log.ko built for 4.9.
  needs: uv run --with-requirements tools/cam/test/requirements.txt python3 tools/cam/test/triallog.py
  Exit 0 when every case holds, 1 otherwise."""
import argparse
import importlib.machinery
import os
import re
import struct
import sys
import types

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(REPO, 'tools'))
import klayout  # noqa: E402
from koload import Ko, ARGS  # noqa: E402
from unicorn.arm_const import UC_ARM_REG_R4  # noqa: E402
import hostconf  # noqa: E402

BASE, SIZE = 0x2FF00000, 0x100000
PAGE = 4096
FIX_VA = 0xFFF00000 - PAGE - 1 * PAGE   # the fixmap page FIX_MICROCAM_LOG (index 1) below FIXADDR_TOP (arm fixmap.h)
ATTEMPT = 0x800
END_REBOOT = 0x5245424F


def printf(m, fmt, first):
    """vsnprintf for the formats the log uses; the arguments from register `first` on, then the stack (AAPCS)."""
    reg, stack = first, 0

    def word(wide):
        nonlocal reg, stack
        if wide:
            reg += reg & 1
            if reg + 1 < 4:
                v = m.u.reg_read(ARGS[reg]) | m.u.reg_read(ARGS[reg + 1]) << 32
                reg += 2
                return v
            reg, stack = 4, stack + (stack & 1)
            v = m.stack_arg(stack) | m.stack_arg(stack + 1) << 32
            stack += 2
            return v
        if reg < 4:
            reg += 1
            return m.u.reg_read(ARGS[reg - 1])
        stack += 1
        return m.stack_arg(stack - 1)

    def one(mt):
        flags, width, length, conv = mt.groups()
        if conv == '%':
            return '%'
        v = word(length == 'll')
        if conv == 's':
            s = m.cstr(v).decode('latin-1')
        elif conv == 'd':
            s = str(v - (1 << 32) if v & 0x80000000 else v)
        elif conv == 'x':
            s = f'{v:x}'
        else:
            s = str(v)
        w = int(width or 0)
        return s.ljust(w) if flags == '-' else s.rjust(w, '0' if flags == '0' else ' ')
    return re.sub(r'%([-0]?)(\d*)(ll|l|z)?([udxs%])', one, fmt)


def heap(m, n):
    return m.alloc(bytes(n))


def common(log):
    def scnprintf(m, a):
        s = printf(m, m.cstr(a[2]).decode('latin-1'), 3).encode('latin-1')[:max(a[1] - 1, 0)]
        m.write(a[0], s + b'\0')
        return len(s)

    def strscpy(m, a):
        s = m.cstr(a[1])[:a[2] - 1]
        m.write(a[0], s + b'\0')
        return len(s)

    def copy(m, a):
        m.write(a[0], m.read(a[1], a[2]))
        return 0

    def udivmod(m, a):
        return (a[0] // a[1], a[0] % a[1])

    def do_div64(m, a):  # n in r0:r1, the divisor in r4; the quotient back in r2:r3, the remainder in r1
        n, d = a[0] | a[1] << 32, m.u.reg_read(UC_ARM_REG_R4)
        q = n // d
        return (a[0], n % d, q & 0xFFFFFFFF, q >> 32)

    clock = [0]

    def sched_clock(m, a):
        clock[0] += 1000
        return (clock[0] & 0xFFFFFFFF, clock[0] >> 32)

    return {
        '_raw_spin_lock_irqsave': lambda m, a: 0, '_raw_spin_unlock_irqrestore': lambda m, a: None,
        '_raw_spin_trylock': lambda m, a: 1, 'arm_heavy_mb': lambda m, a: None,
        'sched_clock': sched_clock, 'ktime_get_with_offset': lambda m, a: (0, 0),
        'mmiocpy': lambda m, a: m.write(a[0], m.read(a[1], a[2])), 'memset': lambda m, a: m.write(a[0], bytes([a[1] & 0xFF]) * a[2]),
        'scnprintf': scnprintf, 'strscpy': strscpy, 'sized_strscpy': strscpy,
        '__aeabi_uidivmod': udivmod, '__do_div64': do_div64,
        'register_console': lambda m, a: log.append(('console', a[0])), 'console_lock': lambda m, a: None,
        'console_unlock': lambda m, a: None,
        '__kmalloc': lambda m, a: heap(m, a[0]), '__kmalloc_noprof': lambda m, a: heap(m, a[0]),
        'kmem_cache_alloc': lambda m, a: heap(m, 4096), 'kmem_cache_alloc_trace': lambda m, a: heap(m, a[2]),
        '__kmalloc_cache_noprof': lambda m, a: heap(m, a[2]), 'kfree': lambda m, a: None,
        'vmalloc': lambda m, a: heap(m, a[0]), 'vfree': lambda m, a: None,
        'arm_copy_to_user': copy, 'arm_copy_from_user': copy,
        'misc_register': lambda m, a: 0, 'register_reboot_notifier': lambda m, a: 0,
        'atomic_notifier_chain_register': lambda m, a: 0,
        'region_intersects': lambda m, a: 1,			# REGION_DISJOINT
        '__request_region': lambda m, a: heap(m, 64),
    }


DATA = {'oops_in_progress': 4, 'console_drivers': 4, 'console_list': 4, 'memblock': 256, 'panic_notifier_list': 64,
        'iomem_resource': 64, 'kmalloc_caches': 4096, 'arm_delay_ops': 64}


def say(m, text, level=6, seq=[0]):
    """a kernel message as printk hands it to an extended console: "level,seq,usecs,flags;text\\n" """
    seq[0] += 1
    rec = f'{level},{seq[0]},{seq[0] * 1000},-;{text}\n'.encode()
    m.call('con_write', [0, m.alloc(rec), len(rec)])


class Stock:
    """microcam_log.ko of 4.9 on the ring: the boot opens it; lines; the device read whole."""
    def __init__(self, ko, ring):
        log = []
        h = common(log)
        self.at = None

        def ioremap(m, a):
            self.at = m.alloc(bytes(ring), PAGE)
            return self.at
        h['__arm_ioremap'] = h['ioremap_wc'] = h['__arm_ioremap_caller'] = ioremap
        self.m = Ko(ko, h, DATA)
        self.m.write(self.m.syms['base'], struct.pack('<I', BASE))
        self.m.write(self.m.syms['size'], struct.pack('<I', SIZE))
        r = self.m.call('microcam_log_init', [])
        if r:
            raise RuntimeError(f'4.9 microcam_log_init: {r - (1 << 32)}')

    def ring(self):
        return bytearray(self.m.read(self.at, SIZE))

    def text(self):
        f, pos = heap(self.m, 512), heap(self.m, 8)
        self.m.call('dev_open', [0, f])
        buf, out = heap(self.m, 65536), b''
        while True:
            n = self.m.call('dev_read', [f, buf, 65536, pos])
            if not n or n >= 1 << 31:
                return out.decode('latin-1')
            out += self.m.read(buf, n)


class Trial:
    """microcam_log built into the trial kernel: the ring only through the fixmap page, moved by __set_fixmap."""
    def __init__(self, obj, ring):
        self.ring, self.page, self.moves = ring, None, 0
        self.phys_size = klayout.load('7.3.6', 'triallog')['PHYS_SIZE']
        log = []
        h = common(log)
        h['__set_fixmap'] = self.set_fixmap
        h['memparse'] = self.memparse
        h['memblock_overlaps_region'] = lambda m, a: 0
        self.m = Ko(obj, h, DATA)
        self.m.u.mem_map(FIX_VA, PAGE)
        arg = self.m.alloc(f'{BASE:#x},{SIZE:#x}'.encode() + b'\0')
        r = self.m.call('microcam_log_early', [arg])
        if r or not log:
            raise RuntimeError(f'the trial log did not start: {r}, {log}')
        self.flush()

    def memparse(self, m, a):
        s = m.cstr(a[0]).decode()
        t = re.match(r'0x[0-9a-fA-F]+|\d+', s).group(0)
        m.write(a[1], struct.pack('<I', a[0] + len(t)))
        v = int(t, 0)
        return (v & 0xFFFFFFFF, v >> 32)

    def set_fixmap(self, m, a):
        idx = a[0]
        phys = a[2] if self.phys_size == 8 else a[1]	# 64-bit with LPAE: the pair r2:r3
        if idx != 1 or not BASE <= phys < BASE + SIZE or phys % PAGE:
            raise RuntimeError(f'__set_fixmap({idx}, {phys:#x})')
        self.flush()
        self.page = phys - BASE
        self.moves += 1
        m.write(FIX_VA, self.ring[self.page:self.page + PAGE])

    def flush(self):
        if self.page is not None:
            self.ring[self.page:self.page + PAGE] = self.m.read(FIX_VA, PAGE)


def prev(text):
    """`cam log --prev` on this device text: its reader, the camera's shell answered from here"""
    cam = importlib.machinery.SourceFileLoader('cam', os.path.join(REPO, 'tools', 'cam', 'cam')).load_module()
    cam.camlib.sh = lambda cmd, timeout=None, log=True: (0, text)
    out = []
    cam.print = lambda s='': out.append(s)
    cam.cmd_log(types.SimpleNamespace(mark=None, prev=True, since=None, last=None, part=None, level=None, grep=None,
                                      dedup=False))
    return out[0].split('\n') if out and out[0] else []


def case(name, ring, args, lines, before_boot):
    ring[ATTEMPT:ATTEMPT + 12] = struct.pack('<3I', 0x4F4D4354, 0x1234ABCD, 0)
    t = Trial(args.trial, ring)
    for i in range(lines):
        say(t.m, f'trial line {i} ' + 'x' * (i % 70))
    t.flush()
    s = Stock(args.stock, t.ring)
    got = prev(s.text())
    end = s.ring()
    kernel = [re.sub(r'^.*? kernel \[ *\d+\.\d{3}\] ', '', l) for l in got if ' kernel [' in l]
    want = [f'trial line {i} ' + 'x' * (i % 70) for i in range(lines)]
    boot = [l for l in got if ' boot boot ' in l]
    stock_boot = re.search(r'previous boot ended: (\w+)$', [l for l in s.text().splitlines() if ' boot boot ' in l][-1])
    checks = [
        ('the trial wrote through the fixmap page only', t.moves > 0),
        ('the previous boot read ends at the trial\'s last line', bool(kernel) and kernel[-1] == want[-1]),
        ('its lines in order, none missing', bool(kernel) and kernel == want[len(want) - len(kernel):]),
        ('the trial\'s boot record leads it' if len(kernel) == lines else 'gone round: the oldest lines overwritten',
         (len(boot) == 1 and boot[0].endswith(f'previous boot ended: {before_boot}')) if len(kernel) == lines
         else not boot),
        ('the 4.9 boot finds the trial ended in a reset', stock_boot and stock_boot[1] == 'reset'),
        ('the attempt block stays', end[ATTEMPT:ATTEMPT + 12] == struct.pack('<3I', 0x4F4D4354, 0x1234ABCD, 0)),
    ]
    bad = [c for c, ok in checks if not ok]
    print(f'{"ok  " if not bad else "FAIL"} {name}: {len(kernel)} of {lines} trial lines shown, fixmap moved '
          f'{t.moves} times' + ''.join(f'\n     failed: {c}' for c in bad))
    if args.v or bad:
        print('\n'.join('     | ' + l for l in got[:3] + ['...'] + got[-3:]))
    return not bad


def main():
    build = os.path.dirname(hostconf.get('KTREE'))		# the trees beside each other, as kernel/build.sh has them
    p = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    p.add_argument('--trial', default=os.path.join(build, 'obj-linux-7.3.6', 'drivers', 'misc', 'microcam_log.o'))
    p.add_argument('--stock', default=os.path.join(REPO, 'kmods', 'microcam-log', 'microcam_log.ko'))
    p.add_argument('-v', action='store_true')
    args = p.parse_args()
    ok = True
    # the ring a 4.9 boot left: its lines, then a reboot
    s = Stock(args.stock, bytearray(os.urandom(SIZE)))
    for i in range(50):
        say(s.m, f'stock line {i}')
    s.m.call('on_reboot', [0, 0, 0])
    ok &= case('after a 4.9 boot and its reboot', s.ring(), args, 300, 'reboot')
    ok &= case('after a power-cycle (garbage)', bytearray(os.urandom(SIZE)), args, 300, 'none')
    ok &= case('a trial that goes round the ring', bytearray(os.urandom(SIZE)), args, 16000, 'none')
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())

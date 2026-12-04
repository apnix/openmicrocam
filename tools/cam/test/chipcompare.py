#!/usr/bin/env python3
"""Compare the chip's small services, ours against the stock kernel's built-in ones under unicorn (koload.py): the
boot time stamps (mach-sstar's recode_*; ours kernel/src/.../mercury6-boottime.c built as a 7.3 module), msys's
booting_time file (our microcam_msys, its 4.9 and 7.3 builds) and the chip data of the border with Linux
(kmods/include/microcam_linux.h: on 4.9 the stock calls, on 7.3 our own reads).
Stamps: the boot loaders' lists in the SRAM and the stamps taken, then what recode_show prints, line by line (a
list's address in its heading is left out). booting_time: what its read and its write call. Chip data: the id, the
revision, the package and the DRAM record over the same registers and the same MIU answer.

usage: chipcompare.py [--vendor-image IMG] [--ksyms TXT] [-v] [-k CASE]
  needs: uv run --with-requirements tools/cam/test/requirements.txt; the trees of klayout.py; our msys built for
  4.9 (kmods/build-ko.sh) and 7.3 (--msys73 KO; without it the 7.3 msys cases are skipped).
  Exit 0 when every case matches, 1 on any mismatch."""
import argparse
import os
import re
import struct
import sys

import capstone
from unicorn import UC_HOOK_CODE
from unicorn.arm_const import UC_ARM_REG_PC, UC_ARM_REG_R0

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
import klayout  # noqa: E402
from koload import IMAGE, Ko, Image  # noqa: E402
from miucompare import cformat, s32  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

DEFAULT_IMAGE = os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'kernel-Image')
DEFAULT_KSYMS = os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'kallsyms.txt')
MSYS49 = os.path.join(REPO, 'kmods/microcam-msys/microcam_msys.ko')
BOOTTIME = os.path.join(REPO, 'kernel/src/arch/arm/mach-mstar/mercury6-boottime.c')
STOCK = [(0xc001a916, 0xc001ab50),	# recode_timestamp, _ext, recode_show, mstar_get_package_type
         (0xc0018498, 0xc0018502),	# mstar_get_device_id, mstar_get_revision
         (0xc01f7928, 0xc01f7948),	# CamOsDramInfo
         (0xc01f4bd8, 0xc01f4be2),	# msys: profiling_booting_show
         (0xc01f4e10, 0xc01f4e50)]	# msys: profiling_booting_store
SRAM, LOADERS = 0xf9000000, 0xf900f000		# the stock kernel's mapping of the SRAM; the IPL's list, U-Boot's +0x400
IO = 0xfd000000					# the RIU, where both kernels map it
LICENSE = b'#include <linux/module.h>\nMODULE_LICENSE("GPL");\nMODULE_DESCRIPTION("chipcompare");\n'
CHIP_C = b'''#include <linux/module.h>
#include <microcam_linux.h>
u32 chip_id(void) { return mc_chip_id(); }
u32 chip_revision(void) { return mc_chip_revision(); }
u32 package_type(void) { return mc_package_type(); }
int dram_info(struct mc_dram *d) { return mc_dram_info(d); }
'''
# the kernel's character classes (lib/ctype.c) for ASCII: upper, lower, digit, control, punctuation, space, hex, blank
CTYPE = bytes((8 | 0x20 * (9 <= c <= 13)) if c < 32 or c == 127 else 0xa0 if c == 32 else
              4 if chr(c).isdigit() else 0x41 * chr(c).isupper() | 0x42 * chr(c).islower() if chr(c).isalpha() else
              0x10 for c in range(128)) + bytes(128)
# the built-in's names in the test module: the 7.3 kernel itself exports them
RENAMED = ' '.join(f'-D{n}=t_{n}' for n in ('recode_timestamp', 'recode_timestamp_ext', 'recode_show', 'boottime_now'))
TICK = 6 * 1237		# the counter's step between two readings: 1237 us at 6 MHz


def built(rel, name, files, objs, flags=''):
    files = dict(files, **{'license.c': LICENSE})
    out = klayout.build(rel, name, files, f'obj-m := {name}.o\n{name}-y := {objs} license.o\n'
                        f'ccflags-y := -I{REPO}/kmods/include -I{REPO}/kernel/src/include {flags}\n')
    return os.path.join(out, name + '.ko')


def loader_list(stamps):
    """A boot loader's list as it lays it out: the count, then 100 × {us, line, name[32]}; `stamps` (us, line, name)
    or a bare count for a list never written."""
    if isinstance(stamps, int):
        return struct.pack('<I', stamps) + bytes(4000)
    body = b''.join(struct.pack('<II32s', us, line, name.encode()) for us, line, name in stamps)
    return struct.pack('<I', len(stamps)) + body + bytes(4000 - len(body))


def do_div64(e, a):
    """ARM's 64-bit division helper (arch/arm/lib/div64.S): r0:r1 by r4, the quotient in r2:r3, the remainder in r1."""
    from unicorn.arm_const import UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_R4
    n, d = a[1] << 32 | a[0], e.u.reg_read(UC_ARM_REG_R4)
    for reg, v in ((UC_ARM_REG_R2, n // d), (UC_ARM_REG_R3, n // d >> 32), (UC_ARM_REG_R1, n % d)):
        e.u.reg_write(reg, v & 0xffffffff)


class Side:
    """One side's emulator: the log it prints, the counter it reads, the calls booting_time makes."""

    def __init__(self, args, which, case, msys_only=False):
        self.which, self.log, self.calls, self.clock = which, [], [], 6 * 1_000_000
        loaders = loader_list(case.get('ipl', 0))[:0x400] + loader_list(case.get('bl', 0))	# the IPL's has 0x400 bytes
        h = {'printk': self.printk, '_printk': self.printk, 'vprintk_default': self.vprintk,
             'strncpy': lambda e, a: (e.write(a[0], (e.cstr(a[1])[:a[2]]).ljust(a[2], b'\0')), a[0])[1],
             'sized_strscpy': lambda e, a: (e.write(a[0], e.cstr(a[1])[:a[2] - 1] + b'\0'), min(len(e.cstr(a[1])),
                                                                                           a[2] - 1))[1],
             'Chip_Inv_Cache_Range': lambda e, a: 0, 'preempt_schedule_notrace': lambda e, a: 0,
             '_raw_spin_lock_irqsave': lambda e, a: 0, '_raw_spin_unlock_irqrestore': lambda e, a: 0,
             'read_timestamp': lambda e, a: self.tick() // 6,
             'memunmap': lambda e, a: 0, '__aeabi_uidiv': lambda e, a: a[0] // a[1], '__do_div64': do_div64,
             'recode_show': lambda e, a: (self.calls.append(('recode_show',)), 0)[1],
             'recode_timestamp': lambda e, a: (self.calls.append(('recode_timestamp', s32(a[0]),
                                                                  e.cstr(a[1]).decode())), 0)[1],
             'simple_strtoul': lambda e, a: int(re.match(rb'\d*', e.cstr(a[0])).group() or b'0') & 0xffffffff,
             'MDrv_MIU_Info': lambda e, a: (e.write(a[0], struct.pack('<3I4B', *case['miu'])), 0)[1]}
        regs = case.get('regs', {})
        if which == 'stock':
            self.e = Image(args.vendor_image, args.ksyms, h, STOCK[3:] if msys_only else STOCK)
            self.e.u.mem_map(SRAM, 0x20000)
            self.e.u.mem_write(LOADERS, loaders)
            self.e.write(self.e.syms['g_record_inited'], bytes(4))
        elif which == 'stamps73':
            self.e = Ko(built('7.3.6', 'boottime', {'mercury6-boottime.c': open(BOOTTIME, 'rb').read()},
                              'mercury6-boottime.o', RENAMED), h)
            at = self.e.alloc(loaders)
            h['memremap'] = lambda e, a: at
            self.counter_hooks()
        elif which in ('msys49', 'msys73'):
            self.e = Ko(args.msys73 if which == 'msys73' else MSYS49, h, data={'_ctype': CTYPE})
            stub = self.e.add_stub('recode_show')
            h['kallsyms_lookup_name'] = lambda e, a: stub if e.cstr(a[0]) == b'recode_show' else 0
        else:					# chip49 / chip73: the border's chip data
            rel = '4.9.227' if which == 'chip49' else '7.3.6'
            if rel == '4.9.227':
                img = Side(args, 'stock', case).e
                for ours, theirs in (('CamOsChipId', 'mstar_get_device_id'), ('CamOsChipRevision', 'mstar_get_revision'),
                                     ('Chip_Get_Package_Type', 'mstar_get_package_type')):
                    h[ours] = lambda e, a, t=theirs: img.call(t, [])
                h['CamOsDramInfo'] = lambda e, a: self.dram_from(img, e, a[0])
            self.e = Ko(built(rel, 'chipdata', {'chip.c': CHIP_C}, 'chip.o'), h)
        if which != 'chip49':
            self.e.u.mem_map(IO, 0x400000)
            for (bank, idx), v in regs.items():
                self.e.u.mem_write(IO + bank * 0x200 + idx * 4, struct.pack('<H', v))

    @staticmethod
    def dram_from(img, e, at):
        buf = img.alloc(bytes(8))
        r = img.call('CamOsDramInfo', [buf])
        e.write(at, img.read(buf, 8))
        return r

    def tick(self):
        self.clock += TICK
        return self.clock

    def counter_hooks(self):
        """The architected counter our code reads by coprocessor: CNTPCT the test's clock, CNTFRQ 6 MHz."""
        md = capstone.Cs(capstone.CS_ARCH_ARM, capstone.CS_MODE_THUMB)
        lo, hi = IMAGE, self.e.stubs		# the module's sections
        for i in md.disasm(self.e.read(lo, hi - lo), lo):
            if i.mnemonic == 'mrrc' and 'c14' in i.op_str:
                rt, rt2 = [self.reg(x) for x in i.op_str.split(', ')[2:4]]
                self.e.u.hook_add(UC_HOOK_CODE, self.cntpct, (rt, rt2, i.address + i.size), begin=i.address,
                                  end=i.address)
            elif i.mnemonic == 'mrc' and i.op_str.endswith('c14, c0, #0'):
                rt = self.reg(i.op_str.split(', ')[2])
                self.e.u.hook_add(UC_HOOK_CODE, self.cntfrq, (rt, i.address + i.size), begin=i.address,
                                  end=i.address)

    @staticmethod
    def reg(name):
        from unicorn import arm_const
        return getattr(arm_const, 'UC_ARM_REG_' + {'sb': 'R9', 'sl': 'R10', 'fp': 'R11', 'ip': 'R12'}.get(
            name, name.upper()))

    def cntpct(self, u, a, size, d):
        v = self.tick()
        u.reg_write(d[0], v & 0xffffffff)
        u.reg_write(d[1], v >> 32)
        u.reg_write(UC_ARM_REG_PC, d[2] | 1)

    def cntfrq(self, u, a, size, d):
        u.reg_write(d[0], 6_000_000)
        u.reg_write(UC_ARM_REG_PC, d[1] | 1)

    def printk(self, e, a):
        try:
            self.log.append(cformat(e, e.cstr(a[0]), lambda i: a[1 + i] if i < 3 else e.stack_arg(i - 3)))
        except Exception:		# the stock package call prints a string through a pointer never set here
            self.log.append(e.cstr(a[0]))
        return 0

    def vprintk(self, e, a):
        self.log.append(cformat(e, e.cstr(a[0]), lambda i: e.u32(a[1] + 4 * i)))
        return 0

    def lines(self):
        """The log with its levels, a list's heading without its address."""
        return [re.sub(r'^((?:\x01.)?\w+: ?)0x\S+$', r'\1', m.decode('latin1').rstrip('\n')) for m in self.log]


def stamps(side, steps):
    e = side.e
    t = '' if side.which == 'stock' else 't_'
    for st in steps:
        if st[0] == 'stamp':
            e.call(t + 'recode_timestamp', [st[1], e.alloc(st[2].encode() + b'\0')])
        elif st[0] == 'ext':
            e.call(t + 'recode_timestamp_ext', [st[1], e.alloc(st[2].encode() + b'\0'), st[3]])
        elif st[0] == 'show':
            side.log.clear()
            e.call(t + 'recode_show', [])
    return side.lines()


def booting_time(side, steps):
    e, res = side.e, []
    show, store = (('profiling_booting_show', 'profiling_booting_store') if side.which == 'stock' else
                   ('booting_time_show', 'booting_time_store'))
    for st in steps:
        side.calls.clear()
        if st[0] == 'read':
            buf = e.alloc(bytes(4096))
            res.append((s32(e.call(show, [0, 0, buf])), list(side.calls)))
        else:
            text = st[1].encode()
            res.append((s32(e.call(store, [0, 0, e.alloc(text + b'\0'), len(text)])), list(side.calls)))
    return res


def chip(side):
    e = side.e
    if side.which == 'stock':
        buf = e.alloc(bytes(8))
        r = e.call('CamOsDramInfo', [buf])
        return [e.call('mstar_get_device_id', []), e.call('mstar_get_revision', []),
                e.call('mstar_get_package_type', []), (s32(r), e.read(buf, 8).hex())]
    buf = e.alloc(bytes(8))
    r = e.call('dram_info', [buf])
    return [e.call('chip_id', []), e.call('chip_revision', []), e.call('package_type', []), (s32(r), e.read(buf, 8).hex())]


LONG = 'a_name_longer_than_the_field_of_32_bytes'
STAMPS = [
    ('empty: nothing printed', {}, [('show',)]),
    ('the boot loaders\' lists and the kernel\'s stamps',
     {'ipl': [(1000, 10, 'ipl+'), (2500, 20, 'ddr-'), (4000, 30, 'ipl-')], 'bl': [(5000, 1, 'uboot+'), (9000, 2, 'uboot-')]},
     [('ext', 0, 'start_kernel+', 15000), ('stamp', 520, 'setup_arch-'), ('stamp', 885, 'do_basic_setup+'),
      ('show',)]),
    ('a list the boot loader never wrote (count 0xFFFFFFFF), a name filling its field',
     {'ipl': 0xffffffff, 'bl': [(5000, 1, LONG[:32])]}, [('stamp', 7, LONG), ('show',)]),
    ('the hundred stamps kept, later ones dropped', {}, [('stamp', i, f's{i}') for i in range(105)] + [('show',)]),
]
BOOTING = [('read prints, a word stamps its number, an empty first word refused',
            [('read',), ('write', '1234'), ('write', '77\n'), ('write', 'x1'), ('write', ''), ('write', ' 5')])]
CHIP = [('M6 revision 2, DDR3 16 bits', {'regs': {(0x1E, 0x00): 0x33F4, (0x1E, 0x67): 0x0100},
                                       'miu': (256 << 20, 1866, 466, 0, 4, 16, 1)}),
        ('another id, revision 1, DDR4 32 bits', {'regs': {(0x1E, 0x00): 0x00A7, (0x1E, 0x67): 0x00FF},
                                                  'miu': (128 << 20, 2133, 533, 1, 8, 32, 0)})]


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--vendor-image', default=DEFAULT_IMAGE)
    p.add_argument('--ksyms', default=DEFAULT_KSYMS)
    p.add_argument('--msys73')
    p.add_argument('-v', action='store_true')
    p.add_argument('-k')
    args = p.parse_args()
    runs = [(f'stamps: {n}', c, lambda s, st=st: stamps(s, st), ['stamps73']) for n, c, st in STAMPS]
    runs += [(f'booting_time: {n}', {}, lambda s, st=st: booting_time(s, st),
              ['msys49'] + (['msys73'] if args.msys73 else [])) for n, st in BOOTING]
    runs += [(f'chip: {n}', c, chip, ['chip49', 'chip73']) for n, c in CHIP]
    fails = 0
    for name, case, run, ours in runs:
        if args.k and args.k not in name:
            continue
        want = run(Side(args, 'stock', case, msys_only=name.startswith('booting_time')))
        for which in ours:
            got = run(Side(args, which, case))
            ok = got == want
            fails += not ok
            print(f'{"ok  " if ok else "FAIL"} {which:8} {name}')
            if not ok or args.v:
                print(f'  stock: {want}\n  ours:  {got}')
    print(f'{fails} mismatches')
    sys.exit(1 if fails else 0)


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""The RTC and the MXP partition parser of our 7.3 kernel (kernel/src/drivers/rtc/rtc-mercury6.c,
drivers/mtd/parsers/mxp.c), each built as a module of the 7.3 tree and run under unicorn (koload.py).
RTC: the stock kernel's HAL (hal_rtc_set_time, hal_rtc_read_time) and ours over one model of the RTC domain: what
crosses the isolation at each handshake (the request bits, the word to write) and what the domain then holds.
Compared: a set's first two crossings (the base, then the counter's restart with the base still requested) and the
domain after it; a read near the end of the 32-bit range (both stop at 0xFFFFFFFF). Our differences from stock that
are kept: the marks cross check first, then 0xBABE; the counter counts half seconds; a clock never set answers -EINVAL
and writes nothing.
MXP: a flash whose table is at each of the six offsets stock looks at, the partitions found; a short read refused.

usage: rtcmxpcompare.py [--vendor-image IMG] [--ksyms TXT] [-v]
  needs: uv run --with-requirements tools/cam/test/requirements.txt; the 7.3 tree of klayout.py.
  Exit 0 when every case matches, 1 on any mismatch."""
import argparse
import os
import struct
import sys

from unicorn.arm_const import UC_ARM_REG_R1

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
import klayout  # noqa: E402
from koload import Ko, Image  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

DEFAULT_IMAGE = os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'kernel-Image')
DEFAULT_KSYMS = os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'kallsyms.txt')
SRC = os.path.join(REPO, 'kernel/src/drivers')
STOCK = (0xc01fd7ac, 0xc01fdaac)	# hal_rtc_iso_ctrl_ex … hal_rtc_set_time
BANK = 0x1f000000			# where the RTC bank is mapped for both sides
U32 = 0xffffffff
BASE_WR, CNT_RST, SW0_WR, SW1_WR = 1 << 1, 1 << 3, 1 << 5, 1 << 6
RD = {1 << 2: 'base', 1 << 7: 'sw0', 1 << 8: 'sw1'}

RTC_C = b'''#include "rtc-mercury6.c"
static struct mercury6_rtc t_rtc;
static struct device t_dev;
static void t_at(void __iomem *base) { t_rtc.base = base; dev_set_drvdata(&t_dev, &t_rtc); }
int t_set(void __iomem *base, u32 lo, u32 hi)
{ struct rtc_time tm; t_at(base); rtc_time64_to_tm((time64_t)hi << 32 | lo, &tm); return mercury6_rtc_set_time(&t_dev, &tm); }
int t_read(void __iomem *base, u32 *t)
{ struct rtc_time tm; int ret; t_at(base); ret = mercury6_rtc_read_time(&t_dev, &tm); *t = rtc_tm_to_time64(&tm); return ret; }
'''
MXP_C = b'''#include "mxp.c"
static struct mtd_info t_mtd;
static const struct mtd_partition *t_parts;
int t_parse(u32 size) { t_mtd.size = size; return mxp_parse(&t_mtd, &t_parts, NULL); }
const char *t_part(int i, u32 *off, u32 *size) { *off = t_parts[i].offset; *size = t_parts[i].size; return t_parts[i].name; }
'''


def built(name, src, wrapper):
    out = klayout.build('7.3.6', name, {os.path.basename(src): open(src, 'rb').read(), 't.c': wrapper},
                        f'obj-m := {name}.o\n{name}-y := t.o\nccflags-y := -I$(src)\n')
    return os.path.join(out, name + '.ko')


class Domain:
    """The RTC bank as both sides see it, and the domain behind the isolation."""

    def __init__(self, base=0, sw0=0, sw1=0, count=0):
        self.dom = {'base': base, 'sw0': sw0, 'sw1': sw1}
        self.count, self.regs, self.ack, self.crossed = count, {}, 0, []

    def read(self, idx):
        if idx == 0x15:
            return 1 << 5			# the 1 kHz clock runs
        if idx == 0x31:
            return self.ack
        if idx == 0x0b:
            return 0				# no counter update under way
        return self.regs.get(idx, 0)

    def write(self, idx, v):
        self.regs[idx] = v
        if idx == 0x30 and v & 1:
            req, data = self.regs.get(0, 0), self.regs.get(5, 0) << 16 | self.regs.get(4, 0)
            self.crossed.append((req, self.regs.get(1, 0) & 1, data))
            if req & BASE_WR:
                self.dom['base'] = data
            if req & CNT_RST:
                self.count = 0
            if req & SW0_WR:
                self.dom['sw0'] = data & 0xffff
            if req & SW1_WR:
                self.dom['sw1'] = data & 0xffff
            for bit, name in RD.items():
                if req & bit:
                    self.regs[9], self.regs[10] = self.dom[name] & 0xffff, self.dom[name] >> 16
            if self.regs.get(1, 0) & 1:
                self.shadow = self.count
            self.ack = 1
        elif idx == 0x32 and v & 1:
            self.ack = 0
        elif idx == 0x0e and v & 1:
            self.regs[0x0c], self.regs[0x0d] = self.shadow & 0xffff, self.shadow >> 16

    def map(self, e):
        e.u.mmio_map(BANK, 0x1000, lambda uc, off, size, _: self.read(off // 4), None,
                     lambda uc, off, size, v, _: self.write(off // 4, v), None)


def stock_side(args, d):
    h = {'CamOsUsDelay': lambda e, a: 0, 'CamOsMsDelay': lambda e, a: 0, 'printk': lambda e, a: 0}
    e = Image(args.vendor_image, args.ksyms, h, STOCK)
    d.map(e)
    hal = e.alloc(struct.pack('<I', BANK) + bytes(0x3c))
    return e, hal


def ours_side(path, d):
    now = [0]

    def ktime(e, a):
        now[0] += 20_000
        e.u.reg_write(UC_ARM_REG_R1, now[0] >> 32)
        return now[0]

    def to_tm(e, a):				# the time kept whole in the struct: t_read gives it back
        e.write(a[2], struct.pack('<II', a[0], a[1]))

    def from_tm(e, a):
        lo, hi = struct.unpack('<II', e.read(a[0], 8))
        e.u.reg_write(UC_ARM_REG_R1, hi)
        return lo
    h = {'ktime_get': ktime, 'usleep_range_state': lambda e, a: 0, 'rtc_time64_to_tm': to_tm,
         'rtc_tm_to_time64': from_tm, '__might_sleep': lambda e, a: 0, 'arm_heavy_mb': lambda e, a: 0}
    e = Ko(path, h)
    d.map(e)
    return e


def rtc_cases(args, rtc_ko, verbose):
    bad = 0

    def check(name, ok, detail):
        nonlocal bad
        bad += not ok
        print(f'{"ok  " if ok else "FAIL"} {name}' + (f': {detail}' if verbose or not ok else ''))

    t = 0x6a5b3c2d
    sides = {}
    for who in ('stock', 'ours'):
        d = Domain(count=1234)
        if who == 'stock':
            e, hal = stock_side(args, d)
            r = e.call('hal_rtc_set_time', [hal, t])
        else:
            e = ours_side(rtc_ko, d)
            r = e.call('t_set', [BANK, t, 0])
        sides[who] = (r, d)
    (rs, ds), (ro, do) = sides['stock'], sides['ours']
    first = [(q & (BASE_WR | CNT_RST), x) for q, _, x in ds.crossed[:2]], [(q & (BASE_WR | CNT_RST), x)
                                                                           for q, _, x in do.crossed[:2]]
    check('set: the base, then the counter restarted with the base still requested', ro == 0 and first[0] == first[1]
          and first[1] == [(BASE_WR, t), (BASE_WR | CNT_RST, t)], f'stock {first[0]}, ours {first[1]}')
    end = ds.dom, ds.count, ds.regs.get(6, 0) & 1, ds.regs.get(0)
    endo = do.dom, do.count, do.regs.get(6, 0) & 1, do.regs.get(0)
    check('set: the domain after it (base, marks, counter, SET, requests dropped)', end == endo,
          f'stock {end}, ours {endo}')

    base, count = U32 - 0x10, 0x100
    got = {}
    for who in ('stock', 'ours'):
        d = Domain(base, 0xbabe, base & 0xffff, count)
        if who == 'stock':
            e, hal = stock_side(args, d)
            out = e.alloc(bytes(4))
            r = e.call('hal_rtc_read_time', [hal, out])
        else:
            e = ours_side(rtc_ko, d)
            out = e.alloc(bytes(4))
            r = e.call('t_read', [BANK, out])
        got[who] = (r, e.u32(out))
    check('read near the end of the range stops at 0xFFFFFFFF', got['stock'] == got['ours'] == (0, U32),
          f'stock {got["stock"]}, ours {got["ours"]}')
    return bad


def mxp_record(kind, name, start, size):
    r = b'MXPT' + bytes((1, kind, 0, 0)) + struct.pack('<QQII', start, size, 0, 0) + name.ljust(16, b'\0')
    r = r.ljust(0x7d, b'\0') + b'TPXM'
    return r.ljust(0x88, b'\0')


def mxp_cases(mxp_ko, verbose):
    bad = 0
    flash_size = 0x1000000
    table = mxp_record(1, b'IPL', 0, 0x10000) + mxp_record(3, b'BOOT', 0x100000, 0x200000) + \
        mxp_record(3, b'KERNEL', 0x300000, 0x400000) + bytes(0x88)
    want = [('BOOT', 0x100000, 0x200000), ('KERNEL', 0x300000, 0x400000)]
    for at, short in [(a, False) for a in (0xa000, 0xc000, 0xf000, 0x20000, 0x40000, 0x80000)] + [(0x20000, True)]:
        flash = bytearray(b'\xff' * 0x90000)
        flash[at:at + len(table)] = table

        def mtd_read(e, a):
            off, n, retlen, buf = a[2] | a[3] << 32, e.stack_arg(0), e.stack_arg(1), e.stack_arg(2)
            got = n // 2 if short else n
            e.write(buf, bytes(flash[off:off + got]))
            e.write(retlen, struct.pack('<I', got))
            return 0
        h = {'mtd_read': mtd_read, '_printk': lambda e, a: 0, 'kfree': lambda e, a: 0,
             'memcmp': lambda e, a: (e.read(a[0], a[2]) != e.read(a[1], a[2])),
             '__kmalloc_cache_noprof': lambda e, a: e.alloc(bytes(a[2])),
             '__kmalloc_noprof': lambda e, a: e.alloc(bytes(a[0])),
             'kstrndup': lambda e, a: e.alloc(e.cstr(a[0])[:a[1]] + b'\0')}
        e = Ko(mxp_ko, h)
        n = e.call('t_parse', [flash_size])
        n -= (n & 1 << 31) << 1
        parts = []
        if not short:
            for i in range(max(n, 0)):
                o = e.alloc(bytes(8))
                name = e.cstr(e.call('t_part', [i, o, o + 4])).decode()
                parts.append((name, e.u32(o), e.u32(o + 4)))
        ok = n == -5 if short else parts == want
        name = 'a short read is refused (-EIO)' if short else f'the table at 0x{at:x} found'
        bad += not ok
        print(f'{"ok  " if ok else "FAIL"} mxp: {name}' + (f': {n} {parts}' if verbose or not ok else ''))
    return bad


def main():
    p = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    p.add_argument('--vendor-image', default=DEFAULT_IMAGE)
    p.add_argument('--ksyms', default=DEFAULT_KSYMS)
    p.add_argument('-v', action='store_true')
    args = p.parse_args()
    rtc_ko = built('rtccmp', os.path.join(SRC, 'rtc/rtc-mercury6.c'), RTC_C)
    mxp_ko = built('mxpcmp', os.path.join(SRC, 'mtd/parsers/mxp.c'), MXP_C)
    bad = rtc_cases(args, rtc_ko, args.v) + mxp_cases(mxp_ko, args.v)
    print('all match' if not bad else f'{bad} mismatch(es)')
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()

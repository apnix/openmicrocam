#!/usr/bin/env python3
"""The pad controller of our 7.3 kernel (kernel/src/drivers/pinctrl/pinctrl-mercury6.c), built as a module of the 7.3
tree and run under unicorn (koload.py) over a model of the RIU registers that logs every write.
Compared with what stock writes:
- a PHY mode (eth_phy, usb0_phy) on pads in their GPIO mode: stock (HalPadSetMode_MISC) writes the mode's settings
  only, so every write leaves the bits the mode does not set, and the bits it sets go straight to their final value;
- a mode in a field another mode holds: the field goes straight from the old value to the new one;
- a mode over a pad another field's mode holds: that field is turned off, the mode written.
Our difference from stock that is a fix: a pull change writes the direction before the enable bit, so the pull is
never on the old way (stock: the enable bit first).

usage: pinctrlcompare.py [-v]
  needs: uv run --with-requirements tools/cam/test/requirements.txt; the 7.3 tree of klayout.py.
  Exit 0 when every case passes, 1 on any failure."""
import argparse
import os
import re
import sys

import klayout
from koload import Ko

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
SRC = os.path.join(REPO, 'kernel/src/drivers/pinctrl')
RIU, RIU_SIZE = 0x1f000000, 0x400000

WRAP = b'''#include "pinctrl-mercury6.c"
static struct mercury6_pinctrl t_pc;
void *t_init(void __iomem *riu, const u16 *banks, unsigned int n)
{
	unsigned int i;

	for (i = 0; i < n; i++) {
		t_pc.banks[i].bank = banks[i];
		t_pc.banks[i].base = riu + banks[i] * BANK_SIZE;
	}
	t_pc.nbanks = n;
	return &t_pc;
}
int t_group(const char *name)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(m6_modes); i++)
		if (!strcmp(m6_modes[i].name, name))
			return i;
	return -1;
}
int t_pad(const char *name)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(m6_pads); i++)
		if (!strcmp(m6_pads[i].name, name))
			return i;
	return -1;
}
int t_mux(unsigned int group) { return m6_set_mux(NULL, m6_modes[group].function, group); }
MODULE_LICENSE("GPL");
int t_pull(unsigned int pin, int how)
{
	unsigned long c = pinconf_to_config_packed(how == 0 ? PIN_CONFIG_BIAS_DISABLE : how == 1 ?
						   PIN_CONFIG_BIAS_PULL_UP : PIN_CONFIG_BIAS_PULL_DOWN, 1);

	return m6_pin_config_set(NULL, pin, &c, 1);
}
'''


def built():
    files = {f: open(os.path.join(SRC, f), 'rb').read() for f in ('pinctrl-mercury6.c', 'pinctrl-mercury6.h')}
    files['t.c'] = WRAP
    out = klayout.build('7.3.6', 'pinctrlcmp', files, 'obj-m := pinctrlcmp.o\npinctrlcmp-y := t.o\nccflags-y := -I$(src)\n')
    return os.path.join(out, 'pinctrlcmp.ko')


def table():
    """The header's registers: {mode name: [(reg, mask, val)]}, {pad name: (pull reg, mask, up reg, mask)}, banks."""
    h = open(os.path.join(SRC, 'pinctrl-mercury6.h')).read()
    reg = lambda b, i: int(b, 16) << 8 | int(i, 16)
    sets = lambda t: [(reg(b, i), int(m, 16), int(v, 16)) for b, i, m, v in
                      re.findall(r'S\(R\((0x\w+), (0x\w+)\), (0x\w+), (0x\w+)\)', t)]
    modes = {n: sets(t) for n, t in re.findall(r'MODE\(\d+, "(\w+)", SETS\((.*?)\), PINS', h)}
    pulls = {}
    for n, t in re.findall(r'PAD(?:_OF)?\("(\w+)", (.*)\),\n', h):
        p = re.search(r'\.pull = B\(R\((0x\w+), (0x\w+)\), (0x\w+)\), \.pull_up = B\(R\((0x\w+), (0x\w+)\), (0x\w+)\)', t)
        if p:
            pulls[n] = (reg(p[1], p[2]), int(p[3], 16), reg(p[4], p[5]), int(p[6], 16))
    banks = sorted({int(b, 16) for b in re.findall(r'R\((0x\w+), 0x\w+\)', h)})
    return modes, pulls, banks


class Riu:
    def __init__(self, regs=None):
        self.regs, self.log = dict(regs or {}), []

    def read(self, off):
        return self.regs.get(off // 0x200 << 8 | off % 0x200 // 4, 0)

    def write(self, off, v):
        r = off // 0x200 << 8 | off % 0x200 // 4
        self.log.append((r, self.regs.get(r, 0), v & 0xffff))
        self.regs[r] = v & 0xffff


def module(ko, riu, banks):
    lock = {'_raw_spin_lock_irqsave': lambda e, a: 0, '_raw_spin_unlock_irqrestore': lambda e, a: 0,
            'strcmp': lambda e, a: int(e.cstr(a[0]) != e.cstr(a[1])),
            'pinctrl_dev_get_drvdata': lambda e, a: pc[0], 'arm_heavy_mb': lambda e, a: 0}
    pc = [0]
    e = Ko(ko, lock)
    e.u.mmio_map(RIU, RIU_SIZE, lambda uc, off, size, _: riu.read(off), None,
                 lambda uc, off, size, v, _: riu.write(off, v), None)
    pc[0] = e.call('t_init', [RIU, e.alloc(b''.join(b.to_bytes(2, 'little') for b in banks)), len(banks)])
    return e


def name_arg(e, s):
    return e.alloc(s.encode() + b'\0')


def main():
    p = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    p.add_argument('-v', action='store_true')
    args = p.parse_args()
    ko = built()
    modes, pulls, banks = table()
    bad = 0

    def check(name, ok, detail):
        nonlocal bad
        bad += not ok
        print(f'{"ok  " if ok else "FAIL"} {name}' + (f': {detail}' if args.v or not ok else ''))

    def fmt(log):
        return ' '.join(f'{r >> 8:04x}.{r & 0xff:02x}:{a:04x}>{b:04x}' for r, a, b in log)

    def mux(name, regs):
        riu = Riu(regs)
        e = module(ko, riu, banks)
        g = e.call('t_group', [name_arg(e, name)])
        e.call('t_mux', [g])
        return riu

    def mode_regs(name):
        want = {}
        for r, m, v in modes[name]:
            want.setdefault(r, [0, 0])
            want[r][0] |= m
            want[r][1] = want[r][1] & ~m | v
        return want

    # the pads of a PHY mode in their GPIO mode (the GPIO settings of ETH_RN… and DM_P0, DP_P0 hold)
    phy_gpio = {'eth_phy': {0x101e12: 0x0000, 0x151569: 0x4000, 0x151671: 0x000f},
                'usb0_phy': {0x14211f: 0x4000, 0x142104: 0x0000, 0x142100: 0x0000}}
    for name, regs in phy_gpio.items():
        riu = mux(name, regs)
        want = mode_regs(name)
        stray = [(r, a, b) for r, a, b in riu.log if r not in want or (a ^ b) & ~want[r][0]
                 or (b ^ want[r][1]) & (a ^ b)]
        check(f'{name} on pads in their GPIO mode: only the mode\'s settings written, each straight to its value',
              not stray and all(riu.regs.get(r, 0) & m == v for r, (m, v) in want.items()),
              f'stray {fmt(stray)}; all {fmt(riu.log)}')

    riu = mux('test_in_mode_2', {0x101e12: 0x0001})
    check('test_in_mode_2 over test_in_mode_1: the field goes from 1 to 2 at once',
          [(a & 3, b & 3) for r, a, b in riu.log if r == 0x101e12] == [(1, 2)], fmt(riu.log))

    riu = mux('ej_mode_1', {0x101e12: 0x0002})
    ej = mode_regs('ej_mode_1')
    check('ej_mode_1 over test_in_mode_2: TEST_IN turned off, EJ written',
          riu.regs.get(0x101e12, 0) & 3 == 0 and all(riu.regs.get(r, 0) & m == v for r, (m, v) in ej.items()),
          fmt(riu.log))

    pad = 'SD0_CDZ'
    pr, pm, ur, um = pulls[pad]
    for on, up, how, label in ((1, 1, 2, 'up to down'), (1, 0, 1, 'down to up'), (0, 1, 2, 'off to down'),
                               (1, 1, 0, 'up to off')):
        regs = {}
        regs[pr] = regs.get(pr, 0) | (pm if on else 0)
        regs[ur] = regs.get(ur, 0) | (um if up else 0)
        riu = Riu(regs)
        e = module(ko, riu, banks)
        r = e.call('t_pull', [e.call('t_pad', [name_arg(e, pad)]), how])
        state, wrong = dict(regs), []
        for w in riu.log:
            state[w[0]] = w[2]
            if state[pr] & pm and bool(state[ur] & um) != (how == 1):
                wrong.append(w)
        ok = r == 0 and bool(state[pr] & pm) == (how != 0) and (how == 0 or not wrong)
        check(f'pull {label} on {pad}: never on the old way, ends as asked', ok, fmt(riu.log))
    print('all pass' if not bad else f'{bad} failure(s)')
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""Compare the core voltage rails, ours (kmods/microcam-voltage, its 4.9 and 7.3 builds) against the stock kernel's
built-in voltage-ctrl under unicorn (koload.py): the same rails probed from each side's device tree (the stock board's
dtb with its names; ours kernel/camera.dts or the same rail in our binding), then the same calls. Per step: what the
call returns, the VID pins it drives to a new level (a pin's first drive counts as new), the "[Core Voltage]" lines it
prints with their level (their subject left out: the stock names its function, ours the rail), and the texts of
/sys/devices/system/voltage/<rail>/ it reads. A probe compares as succeeded or failed. One difference is ours on
purpose (REFUSED): a write of no number to a sysfs file.

usage: voltcompare.py [--vendor-image IMG] [--ksyms TXT] [--vendor-dtb DTB] [-v] [-k CASE]
  needs: uv run --with-requirements tools/cam/test/requirements.txt; the trees of klayout.py (both builds of ours are
  made from kmods/microcam-voltage through klayout.build). Exit 0 when every case matches, 1 on any mismatch."""
import argparse
import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
import klayout  # noqa: E402
from koload import Image, Ko  # noqa: E402
from miucompare import cformat, s32  # noqa: E402
from sdmmc_pads import _fdt  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

DEFAULT_IMAGE = os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'kernel-Image')
DEFAULT_KSYMS = os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'kallsyms.txt')
DEFAULT_DTB = os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'kernel.dtb')
MODULE = os.path.join(REPO, 'kmods/microcam-voltage')
STOCK = (0xc01f30b4, 0xc01f39a0)	# get_voltage_ctrl … voltage_request_chip
EINVAL, EBUSY, EOVERFLOW = 22, 16, 75
FILES = ('scaling_voltage', 'voltage_available', 'voltage_current', 'vid_gpio_map')
STOCK_FN = {'show': {f: 'show_' + f for f in FILES}, 'store': {f: 'store_' + f for f in FILES}}
OUR_FN = {'show': {f: f + '_show' for f in FILES}, 'store': {f: f + '_store' for f in FILES}}
PINCTRL = 1		# the pin controller's phandle in a rail of our binding written by a case
# the stock takes a write without a number as done with nothing written (0), so a writer that writes the rest again
# (busybox's echo) never ends; ours refuses it
REFUSED = -EINVAL


def cells(*v):
    return struct.pack(f'>{len(v)}I', *v)


def ours_built(rel):
    files = {f: open(os.path.join(MODULE, f), 'rb').read() for f in ('voltage.c', 'voltage_linux.h')}
    kbuild = open(os.path.join(MODULE, 'Kbuild')).read().replace('$(src)/../include', REPO + '/kmods/include')
    return os.path.join(klayout.build(rel, 'microcam-voltage', files, kbuild), 'microcam_voltage.ko')


def read_u32s(props, name, lo, hi):
    """of_property_read_variable_u32_array: (count or -errno, the values)."""
    v = props.get(name)
    if v is None:
        return -EINVAL, []
    if len(v) < 4 * lo or (hi and len(v) > 4 * hi):
        return -EOVERFLOW, []
    n = lo if not hi else len(v) // 4
    return n, list(struct.unpack(f'>{n}I', v[:4 * n]))


class Side:
    """One side's emulator: the rails' nodes, the pins and who holds them, the log, the registered devices."""

    def __init__(self, args, which, nodes):
        self.which, self.nodes = which, nodes		# {rail name: {property: bytes}}
        self.level, self.held, self.changes, self.log = {}, {}, [], []
        self.dev, self.node_at, self.probing = {}, {}, None
        h = {n: (lambda e, a: 0) for n in (
            '__mutex_init', 'mutex_init_generic', 'mutex_lock', 'mutex_unlock', 'vfree', 'kfree', 'gpiod_export',
            'subsys_system_register', 'device_create_file', 'dev_set_name', 'put_device', 'device_unregister',
            'bus_unregister', 'platform_driver_unregister', '__platform_driver_register', 'of_node_put',
            'debug_locks_off', 'debug_mutex_unlock', 'debug_mutex_wake_waiter', 'wake_up_q', 'preempt_schedule',
            'warn_slowpath_fmt', '__stack_chk_fail')}
        h.update({
            'printk': self.printk, '_printk': self.printk,
            'dev_err': lambda e, a: self.printk(e, a[1:]), '_dev_err': lambda e, a: self.printk(e, a[1:]),
            'dev_err_probe': lambda e, a: a[1],
            'strcmp': lambda e, a: (lambda x, y: (x > y) - (x < y))(e.cstr(a[0]), e.cstr(a[1])),
            'sprintf': lambda e, a: self.put(e, a[0], 1 << 20, self.fmt(e, a, 1)),
            'scnprintf': lambda e, a: self.put(e, a[0], a[1], self.fmt(e, a, 2)),
            'sscanf': self.sscanf,
            'match_string': lambda e, a: next((i for i in range(a[1]) if e.cstr(e.u32(a[0] + 4 * i)) == e.cstr(a[2])),
                                              -EINVAL),
            'kmem_cache_alloc': lambda e, a: e.alloc(bytes(0x400)),
            'vzalloc': lambda e, a: e.alloc(bytes(max(a[0], 4))),
            'devm_kmalloc': lambda e, a: e.alloc(bytes(max(a[1], 4))),
            'device_register': self.device_register,
            'of_property_read_variable_u32_array': self.read_array,
            'of_property_count_elems_of_size': lambda e, a: (
                len(self.props(e, a[0]).get(e.cstr(a[1]).decode(), b'')) // a[2]
                if e.cstr(a[1]).decode() in self.props(e, a[0]) else -EINVAL),
            'of_find_node_by_name': lambda e, a: self.node(e, e.cstr(a[1]).decode()),
            # the stock's GPIO numbers and ours' pad controller lines name the same pads
            'gpio_request': lambda e, a: self.take(a[0]),
            'gpio_free': lambda e, a: self.held.pop(a[0], None) and 0,
            'gpio_to_desc': lambda e, a: 0x1000 + a[0],
            'gpiod_direction_output_raw': self.drive,
            'gpiod_count': self.gpiod_count,
            'devm_gpiod_get_index': self.get_index,
            'of_parse_phandle_with_args': lambda e, a: self.phandle_args(e, a[0], a[1], a[3], e.stack_arg(0)),
            '__of_parse_phandle_with_args': lambda e, a: self.phandle_args(e, a[0], a[1], e.stack_arg(0),
                                                                          e.stack_arg(1)),
        })
        if which == 'stock':
            self.L = klayout.load('4.9.227', 'voltage')
            self.e = Image(args.vendor_image, args.ksyms, h, STOCK)
        else:
            rel = '4.9.227' if which == 'ours49' else '7.3.6'
            self.L = klayout.load(rel, 'voltage')
            self.e = Ko(ours_built(rel), h)
            assert self.e.call('init_module', []) == 0

    # the device tree

    def node(self, e, name):
        if name not in self.nodes:
            return 0
        if name not in self.node_at.values():
            n = bytearray(self.L['NODE_BYTES'])
            struct.pack_into('<I', n, self.L['NODE_NAME'], e.alloc(name.encode() + b'\0'))
            self.node_at[e.alloc(bytes(n))] = name
        return next(a for a, n in self.node_at.items() if n == name)

    def props(self, e, np):
        return self.nodes[self.node_at[np]]

    def dev_props(self, e, dev):
        return self.props(e, e.u32(dev + self.L['DEV_OF_NODE']))

    def read_array(self, e, a):
        n, vals = read_u32s(self.props(e, a[0]), e.cstr(a[1]).decode(), a[3], e.stack_arg(0))
        if n > 0:
            e.write(a[2], struct.pack(f'<{n}I', *vals))
        return n

    def gpiod_count(self, e, a):
        v = self.dev_props(e, a[0]).get(e.cstr(a[1]).decode() + '-gpios')
        return len(v) // 12 if v else -2		# phandle, line, flags; -ENOENT

    def phandle_args(self, e, np, name, index, out):
        v = self.props(e, np).get(e.cstr(name).decode())
        if not v or 12 * index + 12 > len(v):
            return -EINVAL
        _, line, flags = struct.unpack('>3I', v[12 * index:12 * index + 12])
        L = self.L
        e.write(out + L['PHARGS_NP'], struct.pack('<I', 0x2000))
        e.write(out + L['PHARGS_COUNT'], struct.pack('<i', 2))
        e.write(out + L['PHARGS_ARGS'], struct.pack('<2I', line, flags))
        return 0

    def get_index(self, e, a):
        v = self.dev_props(e, a[0])['vid-gpios']
        line = struct.unpack('>I', v[12 * a[2] + 4:12 * a[2] + 8])[0]
        r = self.take(line)
        return 0x1000 + line if r == 0 else r

    # the pins

    def take(self, pin):
        if pin in self.held:
            return -EBUSY
        self.held[pin] = self.probing
        return 0

    def drive(self, e, a):
        pin, v = a[0] - 0x1000, a[1]
        if self.level.get(pin) != v:
            self.changes.append((pin, v))
        self.level[pin] = v
        return 0

    # the rails' devices

    def device_register(self, e, a):
        self.dev[self.probing] = a[0]
        return 0

    def probe(self, name):
        e, L = self.e, self.L
        if name not in self.nodes:
            return 'fail'
        pdev = e.alloc(bytes(0x400))
        e.write(pdev + L['PDEV_DEV'] + L['DEV_OF_NODE'], struct.pack('<I', self.node(e, name)))
        self.probing = name
        r = s32(e.call('sstar_voltage_ctrl_probe' if self.which == 'stock' else 'rail_probe', [pdev]))
        if r:		# a failed probe gives back its pins (the stock frees them, ours are devm's)
            self.held = {p: n for p, n in self.held.items() if n != name}
            self.dev.pop(name, None)
        return 'ok' if r == 0 else 'fail'

    # printing and reading text

    def fmt(self, e, a, first):
        return cformat(e, e.cstr(a[first]), lambda i: a[first + 1 + i] if first + 1 + i < 4 else
                       e.stack_arg(first + 1 + i - 4))

    @staticmethod
    def put(e, buf, size, text):
        n = min(len(text), size - 1)
        e.write(buf, text[:n] + b'\0')
        return n

    def printk(self, e, a):
        text = self.fmt(e, a, 0).decode('latin1')
        m = re.match(r'\x01([0-7d])', text)
        self.log.append(f'<{m.group(1) if m else "d"}>' + text[m.end() if m else 0:])	# no level: the default
        return 0

    def sscanf(self, e, a):
        fmt, text = e.cstr(a[1]), e.cstr(a[0]).decode('latin1')
        assert fmt in (b'%d', b'%u', b'%i'), fmt
        m = re.match(r'\s*([-+]?\d+)', text)
        if not m:
            return 0
        e.write(a[2], struct.pack('<I', int(m.group(1)) & 0xffffffff))
        return 1

    # the steps

    def step(self, st):
        e = self.e
        self.changes, self.log = [], []
        op = st[0]
        if op == 'probe':
            r = self.probe(st[1])
        elif op in ('set', 'get', 'available', 'pin'):
            name = e.alloc(st[1].encode() + b'\0') if st[1] is not None else 0
            if op == 'set':
                r = s32(e.call('set_core_voltage', [name, st[2] & 0xffffffff, st[3] & 0xffffffff]))
            else:
                out, n = e.alloc(bytes(4)), e.alloc(bytes(4))
                fn = {'get': 'get_core_voltage', 'available': 'core_voltage_available', 'pin': 'core_voltage_pin'}[op]
                r = s32(e.call(fn, [name, out] + ([] if op == 'get' else [n])))
                if op == 'get':
                    r = (r, s32(e.u32(out)) if r == 0 else None)
                elif r == 0:
                    r = (r, [s32(e.u32(e.u32(out) + 4 * i)) for i in range(e.u32(n))])
        else:				# ('show', rail, file) / ('store', rail, file, text)
            fns = STOCK_FN if self.which == 'stock' else OUR_FN
            dev, attr = self.dev[st[1]], e.alloc(bytes(64))
            if op == 'show':
                buf = e.alloc(bytes(4096))
                n = s32(e.call(fns['show'][st[2]], [dev, attr, buf]))
                r = e.read(buf, n).decode('latin1') if n >= 0 else n
            else:
                text = st[3].encode()
                r = s32(e.call(fns['store'][st[2]], [dev, attr, e.alloc(text + b'\0'), len(text)]))
        said = [re.sub(r'^(<.>)\[Core Voltage\] \w+: ', r'\1[Core Voltage] ', m) for m in self.log
                if m[3:].startswith('[Core Voltage]')]
        return r, self.changes, said


def our_rail(pins, levels, init=None):
    p = {'compatible': b'sstar,voltage-ctrl\0', 'vid-gpios': b''.join(cells(PINCTRL, n, 0) for n in pins),
         'vid-voltages': cells(*levels)}
    if init is not None:
        p['init-voltage'] = cells(init)
    return p


def stock_rail(pins, levels, init=None, width=None):
    p = {'compatible': b'sstar,voltage-ctrl\0', 'vid_width': cells(len(pins) if width is None else width),
         'vid_gpios': cells(*pins), 'vid_voltages': cells(*levels)}
    if init is not None:
        p['init_voltage'] = cells(init)
    return p


def rails_of(dtb, names):
    nodes, _ = _fdt(open(dtb, 'rb').read())
    by_name = {p.rsplit('/', 1)[1]: v for p, v in nodes.items() if v.get('compatible') == b'sstar,voltage-ctrl\0'}
    return {n: by_name[n] for n in names if n in by_name}


SHOWS = [(op, r, f) for r in ('cpu_power', 'core_power') for op, f in (('show', f) for f in FILES)]
CAMERA = [('probe', 'cpu_power'), ('probe', 'core_power'), ('probe', 'dla_power')] + SHOWS + [
    ('get', 'core_power'), ('available', 'core_power'), ('pin', 'cpu_power'),
    ('set', 'core_power', 2, 1000),			# the codec's demand: changes nothing under TEMPERATURE's
    ('set', 'cpu_power', 1, 900), ('set', 'core_power', 1, 900),	# the temperature thread lowers it
    ('show', 'core_power', 'voltage_current'), ('get', 'core_power'),
    ('set', 'core_power', 2, 900), ('set', 'core_power', 5, 900),
    ('set', 'cpu_power', 0, 850), ('get', 'cpu_power'),	# cpufreq's 850 mV: not a level, 900
    ('set', 'core_power', 3, 1100),				# above every level: the highest
    ('set', 'core_power', 3, 0), ('set', 'core_power', 6, 1000), ('set', 'core_power', -1, 1000),
    ('set', None, 6, 1000),					# no rail named: the demander is checked first
    ('set', 'gpu_power', 5, 900), ('get', 'gpu_power'), ('available', 'gpu_power'), ('pin', 'gpu_power'),
    ('store', 'core_power', 'voltage_current', '1000\n'), ('show', 'core_power', 'voltage_current'),
    ('store', 'core_power', 'scaling_voltage', '0'), ('show', 'core_power', 'scaling_voltage'),
    ('store', 'core_power', 'voltage_current', '900'), ('set', 'core_power', 2, 900),
    ('show', 'core_power', 'voltage_current'), ('store', 'core_power', 'scaling_voltage', '1'),
    ('store', 'core_power', 'voltage_current', 'x'), ('store', 'cpu_power', 'scaling_voltage', 'on'),
    ('show', 'core_power', 'voltage_current'), ('show', 'cpu_power', 'scaling_voltage')]
FOUR = [850, 900, 950, 1000]
WIDE = [('probe', 'cpu_power')] + [(op, 'cpu_power', f) for op, f in (('show', f) for f in FILES)] + [
    ('set', 'cpu_power', 0, 870), ('set', 'cpu_power', 0, 950), ('set', 'cpu_power', 2, 1000),
    ('set', 'cpu_power', 2, 0), ('set', 'cpu_power', 5, 0), ('set', 'cpu_power', 0, 0), ('get', 'cpu_power'),
    ('set', 'cpu_power', 0, -5), ('show', 'cpu_power', 'voltage_current'), ('available', 'cpu_power'),
    ('pin', 'cpu_power')]
CASES = [
    ('the camera: the stock board\'s rails against camera.dts', 'camera', CAMERA),
    ('two VID pins, four levels, no init voltage',
     ({'cpu_power': stock_rail([10, 11], FOUR)}, {'cpu_power': our_rail([10, 11], FOUR)}), WIDE),
    ('init voltage not a level, then the second rail',
     ({'core_power': stock_rail([11], [900, 1000], 950), 'cpu_power': stock_rail([10], [900, 1000])},
      {'core_power': our_rail([11], [900, 1000], 950), 'cpu_power': our_rail([10], [900, 1000])}),
     [('probe', 'core_power'), ('probe', 'cpu_power'), ('show', 'core_power', 'voltage_current'),
      ('show', 'cpu_power', 'voltage_current')]),
    ('a rail of another name, with and without init voltage',
     ({'gpu_power': stock_rail([12], [900, 1000], 900), 'npu_power': stock_rail([13], [900, 1000]),
       'cpu_power': stock_rail([10], [900, 1000], 900)},
      {'gpu_power': our_rail([12], [900, 1000], 900), 'npu_power': our_rail([13], [900, 1000]),
       'cpu_power': our_rail([10], [900, 1000], 900)}),
     [('probe', 'gpu_power'), ('probe', 'npu_power'), ('probe', 'cpu_power'), ('show', 'gpu_power', 'voltage_current'),
      ('show', 'npu_power', 'voltage_current'), ('show', 'cpu_power', 'voltage_current')]),
    ('bad rails: pins and levels that do not agree, no pins',
     ({'a_power': stock_rail([10, 11], [900, 1000], width=1), 'b_power': stock_rail([10], [900, 950, 1000]),
       'c_power': stock_rail([], [900], width=0)},
      {'a_power': our_rail([10, 11], [900, 1000]), 'b_power': our_rail([10], [900, 950, 1000]),
       'c_power': our_rail([], [900])}),
     [('probe', 'a_power'), ('probe', 'b_power'), ('probe', 'c_power'), ('get', 'a_power')]),
]


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--vendor-image', default=DEFAULT_IMAGE)
    p.add_argument('--ksyms', default=DEFAULT_KSYMS)
    p.add_argument('--vendor-dtb', default=DEFAULT_DTB)
    p.add_argument('-v', action='store_true')
    p.add_argument('-k')
    args = p.parse_args()
    fails = 0
    for name, dts, steps in CASES:
        if args.k and args.k not in name:
            continue
        if dts == 'camera':
            names = ('cpu_power', 'core_power', 'dla_power')
            stock_nodes = rails_of(args.vendor_dtb, names)
            our_nodes = rails_of(klayout.dtb('7.3.6', 'camera', os.path.join(REPO, 'kernel/camera.dts')), names)
        else:
            stock_nodes, our_nodes = dts
        stock = Side(args, 'stock', stock_nodes)
        want = [stock.step(st) for st in steps]
        for i, st in enumerate(steps):
            if st[0] == 'store' and not re.match(r'\s*[-+]?\d', st[3]):
                assert want[i][0] == 0, want[i]
                want[i] = (REFUSED,) + want[i][1:]
        for which in ('ours49', 'ours73'):
            side = Side(args, which, our_nodes)
            got = [side.step(st) for st in steps]
            bad = [i for i, (w, g) in enumerate(zip(want, got)) if w != g]
            fails += bool(bad)
            print(f'{"ok  " if not bad else "FAIL"} {which:6} {name}')
            for i in (range(len(steps)) if args.v else bad):
                print(f'  {steps[i]}\n    stock: {want[i]}\n    ours:  {got[i]}')
    print(f'{fails} mismatches')
    sys.exit(1 if fails else 0)


if __name__ == '__main__':
    main()

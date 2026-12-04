"""The pads under sdmmccompare: the code that sets them runs for real, beside the SD driver, on one set of pad registers.
4.9 (the stock driver and our 4.9 build): their MDrv_GPIO_* calls run the stock kernel image's GPIO and pad code.
7.3 (our 7.3 build): its pinctrl and GPIO line calls run our pinctrl-mercury6 built as a module against the 7.3 tree;
this file plays the pinctrl core and gpiolib over what that driver registers: a state's nodes from the device tree
(sdmmc/board.dts: kernel/camera.dts with the stock board's second slot), its mux settings first, then each pin's
generic configuration; a line request through the pin controller, its direction and level through the GPIO chip.
The registers start as the stock 4.9 system holds them (sdmmc/pads-stock.txt).
usage (as a library): pads = StockPads(regs) or OurPads(regs, case_dt); pads.call(...) / pads.select(...)"""
import os
import struct

from unicorn import UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE

import klayout
from koload import Image, Ko
import sys  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
KERNEL_IMAGE = os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'kernel-Image')
KSYMS = os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'kallsyms.txt')
GPIO_HAL = (0xc01fddb8, 0xc01fe9f0)	# MDrv_GPIO_Init … HalPadModeToVal: the GPIO driver's calls and the pad HAL
IO, IO_SZ = 0xFD000000, 0x400000	# the RIU as both kernels map it here: phys - 0x22000000
PINCTRL = os.path.join(REPO, 'kernel/src/drivers/pinctrl')


def stock_regs():
    """{RIU virtual address: value} of sdmmc/pads-stock.txt."""
    regs = {}
    for line in open(os.path.join(HERE, 'sdmmc/pads-stock.txt')):
        if line.startswith('bank'):
            w = line.split()
            bank, row = int(w[1], 16), int(w[2].rstrip(':'))
            for i, v in enumerate(w[3:]):
                regs[IO + bank * 0x200 + (row * 32 + i) * 4] = int(v, 16)
    return regs


class Pads:
    """The registers shared with the SD driver's world (`regs`, by address); a read while `level` is set returns it in
    bit 0, the input bit of every pad the cases read."""

    def __init__(self, emu, regs, on_write):
        self.regs, self.on_write, self.level = regs, on_write, None
        emu.u.mem_map(IO, IO_SZ)
        emu.u.hook_add(UC_HOOK_MEM_READ, self._read, begin=IO, end=IO + IO_SZ - 1)
        emu.u.hook_add(UC_HOOK_MEM_WRITE, self._write, begin=IO, end=IO + IO_SZ - 1)

    def _read(self, u, acc, a, size, v, _):
        k = a & ~3
        v = self.regs.get(k, 0)
        if self.level is not None:
            v = (v & ~1) | self.level
            self.regs[k] = v
        u.mem_write(k, struct.pack('<I', v))

    def _write(self, u, acc, a, size, v, _):
        k = a & ~3
        old = self.regs.get(k, 0)
        new = (old & ~(0xFF << 8 * (a & 1))) | ((v & 0xFF) << 8 * (a & 1)) if size == 1 else v & 0xFFFF
        self.on_write(k, old, new)

    def read_input(self, level, fn):
        self.level = level
        try:
            return fn()
        finally:
            self.level = None


class StockPads(Pads):
    """The stock kernel's GPIO driver: MDrv_GPIO_<name>(args) as the 4.9 kernel runs it."""

    def __init__(self, regs, on_write):
        h = {n: (lambda e, a: 0) for n in ('_raw_spin_lock_irqsave', '_raw_spin_unlock_irqrestore', '_raw_spin_lock',
                                           '_raw_spin_unlock', 'printk')}
        self.e = Image(KERNEL_IMAGE, KSYMS, h, GPIO_HAL)
        super().__init__(self.e, regs, on_write)

    def call(self, name, args):
        return self.e.call(name, list(args))


def _fdt(blob):
    """The flattened device tree: {path: {property: bytes}} in the blob's order, {phandle: path}."""
    _, _, off_struct, off_strings = struct.unpack_from('>4I', blob, 0)
    p, stack, nodes, phandles = off_struct, [], {}, {}
    while True:
        tok = struct.unpack_from('>I', blob, p)[0]
        p += 4
        if tok == 1:
            e = blob.index(b'\0', p)
            stack.append(blob[p:e].decode())
            p = (e + 4) & ~3
            nodes['/' + '/'.join(stack[1:])] = {}
        elif tok == 2:
            stack.pop()
        elif tok == 3:
            n, name_off = struct.unpack_from('>II', blob, p)
            name = blob[off_strings + name_off:blob.index(b'\0', off_strings + name_off)].decode()
            val = blob[p + 8:p + 8 + n]
            p = (p + 8 + n + 3) & ~3
            path = '/' + '/'.join(stack[1:])
            nodes[path][name] = val
            if name == 'phandle':
                phandles[struct.unpack('>I', val)[0]] = path
        elif tok == 9:
            return nodes, phandles


def _strings(v):
    return v.rstrip(b'\0').decode().split('\0')


def _cells(v):
    return list(struct.unpack(f'>{len(v) // 4}I', v))


def board_dtb():
    """sdmmc/board.dts built as kernel/build.sh builds camera.dts."""
    return klayout.dtb('7.3.6', 'sdmmc-board', os.path.join(HERE, 'sdmmc/board.dts'))


def pinctrl_ko():
    """pinctrl-mercury6 as a module of the 7.3 tree (built into the trial kernel; a module here only to be loaded)."""
    files = {f: open(os.path.join(PINCTRL, f), 'rb').read() for f in ('pinctrl-mercury6.c', 'pinctrl-mercury6.h')}
    files['license.c'] = b'#include <linux/module.h>\nMODULE_LICENSE("GPL");\nMODULE_DESCRIPTION("sdmmc_pads");\n'
    out = klayout.build('7.3.6', 'pinctrl-mercury6', files,
                        'obj-m := m6pinctrl.o\nm6pinctrl-y := pinctrl-mercury6.o license.o\n')
    return os.path.join(out, 'm6pinctrl.ko')


class OurPads(Pads):
    """pinctrl-mercury6 probed on the DT's pin controller node; the sdmmc node's states and the case's GPIO lines."""

    def __init__(self, regs, on_write, case_dt):
        self.L = L = klayout.load('7.3.6', 'pinctrl')
        self.nodes, self.phandles = _fdt(open(board_dtb(), 'rb').read())
        self.case_dt = case_dt
        self.pdrv = self.desc = self.chip = None
        h = {
            '__platform_driver_register': self._driver,
            'platform_get_resource': self._resource,
            # (dev, offset, size): a 64-bit offset (LPAE) takes the register pair r2:r3
            'devm_ioremap': lambda m, a: ((a[2] if L['PHYS_SIZE'] == 8 else a[1]) - 0x22000000) & 0xFFFFFFFF,
            'devm_kmalloc': lambda m, a: m.alloc(bytes(max(a[1], 4))),
            'devm_pinctrl_register_and_init': self._register,
            'pinctrl_enable': lambda m, a: 0,
            'pinctrl_dev_get_drvdata': lambda m, a: self.data,
            'devm_gpiochip_add_data_with_key': self._gpiochip,
            'gpiochip_get_data': lambda m, a: self.data,
            'dev_err_probe': lambda m, a: a[1],
            '_raw_spin_lock_irqsave': lambda m, a: 0,
            '_raw_spin_unlock_irqrestore': lambda m, a: 0,
            'arm_heavy_mb': lambda m, a: 0,
        }
        self.m = m = Ko(pinctrl_ko(), h)
        super().__init__(m, regs, on_write)
        node = next(p for p, props in self.nodes.items() if props.get('compatible') == b'sstar,mercury6-pinctrl\0')
        self.reg = _cells(self.nodes[node]['reg'])
        assert m.call('init_module', []) == 0
        pdev = m.alloc(bytes(1024))
        r = m.call(m.u32(self.pdrv + L['PDRV_PROBE']), [pdev])
        assert r == 0, f'pinctrl-mercury6 probe: {r:#x}'
        ops = lambda off, field: m.u32(m.u32(self.desc + off) + L[field])	# noqa: E731
        self.set_mux, self.request = ops(L['DESC_PMXOPS'], 'PMX_SET_MUX'), ops(L['DESC_PMXOPS'], 'PMX_GPIO_REQUEST')
        self.conf_set = ops(L['DESC_CONFOPS'], 'CONF_SET')
        pmx = m.u32(self.desc + L['DESC_PMXOPS'])
        pctl = m.u32(self.desc + L['DESC_PCTLOPS'])
        names = lambda ops_, count, name: {	# noqa: E731
            m.cstr(m.call(m.u32(ops_ + L[name]), [self.pctl, i])).decode(): i
            for i in range(m.call(m.u32(ops_ + L[count]), [self.pctl]))}
        self.functions = names(pmx, 'PMX_FUNCS_COUNT', 'PMX_FUNC_NAME')
        self.groups = names(pctl, 'PCTL_GROUPS_COUNT', 'PCTL_GROUP_NAME')
        pins = m.u32(self.desc + L['DESC_PINS'])
        self.pins = {m.cstr(m.u32(pins + i * L['PIN_SIZE'] + L['PIN_NAME'])).decode(): i
                     for i in range(m.u32(self.desc + L['DESC_NPINS']))}
        custom = m.u32(self.desc + L['DESC_CUSTOM'])
        self.custom = {m.cstr(m.u32(custom + i * L['PARAM_SIZE'] + L['PARAM_PROPERTY'])).decode():
                       m.u32(custom + i * L['PARAM_SIZE'] + L['PARAM_PARAM'])
                       for i in range(m.u32(self.desc + L['DESC_NCUSTOM']))}
        self.sdmmc = next(p for p, props in self.nodes.items() if props.get('compatible') == b'sstar,sdmmc\0')
        self.state = None

    def _driver(self, m, a):
        self.pdrv = a[0]
        return 0

    def _resource(self, m, a):
        i = a[2]
        if a[1] != self.L['IORESOURCE_MEM'] or 2 * i >= len(self.reg):
            return 0
        start, size = self.reg[2 * i], self.reg[2 * i + 1]
        r = bytearray(self.L['RES_SIZE'])
        fmt = '<I' if self.L['PHYS_SIZE'] == 4 else '<Q'
        struct.pack_into(fmt, r, self.L['RES_START'], start)
        struct.pack_into(fmt, r, self.L['RES_END'], start + size - 1)
        struct.pack_into('<I', r, self.L['RES_FLAGS'], self.L['IORESOURCE_MEM'])
        return m.alloc(bytes(r))

    def _register(self, m, a):
        self.desc, self.data = a[1], a[2]
        self.pctl = m.alloc(bytes(4))
        m.write(a[3], struct.pack('<I', self.pctl))
        return 0

    def _gpiochip(self, m, a):
        self.chip = a[1]
        return 0

    # the pinctrl core

    def lookup(self, name):
        """The state's phandles, or None when the sdmmc node has no state of that name."""
        props = self.nodes[self.sdmmc]
        names = _strings(props.get('pinctrl-names', b''))
        return tuple(_cells(props[f'pinctrl-{names.index(name)}'])) if name in names else None

    def _configs(self, props):
        """A node's generic configuration in pinconf-generic's order (its table, then the driver's own)."""
        L, out = self.L, []
        generic = (('bias-disable', 'CFG_BIAS_DISABLE', 0), ('bias-pull-up', 'CFG_BIAS_PULL_UP', 1),
                   ('bias-pull-down', 'CFG_BIAS_PULL_DOWN', 1), ('output-disable', 'CFG_OUTPUT_ENABLE', 0),
                   ('output-enable', 'CFG_OUTPUT_ENABLE', 1), ('output-high', 'CFG_LEVEL', 1),
                   ('output-low', 'CFG_LEVEL', 0))
        known = {'pins', 'groups', 'function', 'phandle'} | {g[0] for g in generic} | set(self.custom)
        unknown = set(props) - known
        assert not unknown, f'sdmmc_pads: DT properties not played: {unknown}'
        for prop, param, default in generic:
            if prop in props:
                arg = _cells(props[prop])[0] if props[prop] else default
                out.append(arg << 8 | L[param])
        for prop, param in self.custom.items():
            if prop in props:
                out.append(_cells(props[prop])[0] << 8 | param)
        return out

    def _drive(self, pin, cfg):
        """IP 1's pads in SD mode take their drive level from the slot's state on 7.3 (the stock DT's slot-*-driving on
        4.9): a level the state sets is the case's value for the pad's part, none where the case leaves it unset
        (0xFFFFFFFF)."""
        part = {'CLK': 'clk', 'CMD': 'cmd'}.get(pin[4:], 'data')
        param = self.custom['sstar,drive-level']
        if not pin.startswith('SD1_') or all(c & 0xFF != param for c in cfg):
            return cfg
        level = self.case_dt[f'slot-{part}-driving'][self.case_dt['slot-ip-orders'].index(1)]
        cfg = [c for c in cfg if c & 0xFF != param]
        return cfg + ([level << 8 | param] if level != 0xFFFFFFFF else [])

    def select(self, state):
        """pinctrl_select_state: nothing when it is the state in force; else its muxes, then its pins' configs."""
        if state == self.state:
            return 0
        muxes, confs = [], []
        sd_mode = state == self.lookup('slot1')
        for ph in state:
            node = self.phandles[ph]
            for path in [node] + [p for p in self.nodes if p.rsplit('/', 1)[0] == node]:
                props = self.nodes[path]
                if 'function' in props:
                    f = self.functions[_strings(props['function'])[0]]
                    muxes += [(f, self.groups[g]) for g in _strings(props['groups'])]
                cfg = self._configs(props)
                if cfg:
                    assert 'pins' in props, f'{path}: group configs not played'
                    confs += [(self.pins[p], self._drive(p, cfg) if sd_mode else cfg) for p in _strings(props['pins'])]
        m = self.m
        for f, g in muxes:
            r = m.call(self.set_mux, [self.pctl, f, g])
            if r:
                return r
        for pin, cfg in confs:
            r = m.call(self.conf_set, [self.pctl, pin, m.alloc(struct.pack(f'<{len(cfg)}I', *cfg)), len(cfg)])
            if r:
                return r
        self.state = state
        return 0

    # gpiolib, the lines the case's DT names (power's polarity by slot-en-pwr-high-valid)

    def get_line(self, con, idx, flags):
        dt = self.case_dt
        line = dt['slot-pwr-gpios' if con == 'pwr' else 'slot-cdzs-gpios'][idx]
        low = con == 'pwr' and not dt['slot-en-pwr-high-valid'][idx]
        m = self.m
        r = m.call(self.request, [self.pctl, 0, line])
        if not r and flags == self.L['GPIOD_IN']:
            r = m.call(m.u32(self.chip + self.L['CHIP_DIRECTION_INPUT']), [self.chip, line])
        return r, (line, low)

    def direction_output(self, desc, value):
        line, low = desc
        return self.m.call(self.m.u32(self.chip + self.L['CHIP_DIRECTION_OUTPUT']),
                           [self.chip, line, int(bool(value)) ^ low])

    def get_raw(self, desc, level):
        return self.read_input(level, lambda: self.m.call(self.m.u32(self.chip + self.L['CHIP_GET']),
                                                          [self.chip, desc[0]]))


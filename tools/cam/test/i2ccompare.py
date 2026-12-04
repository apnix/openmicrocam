#!/usr/bin/env python3
"""Compare our microcam_i2c.ko with the stock kernel's built-in SigmaStar I2C driver under unicorn.
The stock driver runs from the raw kernel image (its functions by kallsyms, every other kernel function
a Python handler), ours from its .ko (koload.py). Both get the same device tree, the same I2C bus with
its slaves, and the same faults; compared per case: the return value, what the slaves see on the bus,
the bytes read, the final registers of the port, the pad select and the PM pad bank, the clocks, the
adapter's number, name, class and functionality, the delays in microseconds.

The same cases run our 4.9 or our 7.3 build (--ours), each with its kernel's structure layouts (klayout.py); on 7.3
the pads are the pin controller's, so there ours must leave them untouched.

usage: i2ccompare.py [--vendor-image IMG] [--ksyms TXT] [--ours KO] [-v] [-k CASE] [--coverage]
  --coverage: also list which functions of the stock driver the cases reach.
  needs: uv run --with-requirements tools/cam/test/requirements.txt (the pinned unicorn, pyelftools).
  Exit 0 when every case matches, 1 on any mismatch."""
import argparse
import os
import struct
import sys

from unicorn import UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
from koload import Ko, Image  # noqa: E402
import klayout  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

DEFAULT_IMAGE = os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'kernel-Image')
DEFAULT_KSYMS = os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'kallsyms.txt')
DEFAULT_OURS = os.path.join(REPO, 'kmods/microcam-i2c/microcam_i2c.ko')
I2C_LO, I2C_HI = 0xc01ff96c, 0xc0201b78		# the stock driver's text, kernel-platform.md §8
IO, IO_SZ = 0xFD000000, 0x400000			# the RIU as the 4.9 kernel maps it: phys - 0x22000000
BANK = [0x1F223000, 0x1F223200, 0x1F223400, 0x1F223800, 0x1F223A00, 0x1F223C00]
CHIPTOP, CLKGEN, PM = 0x1F207800, 0x1F207000, 0x1F007E00
XLOOPS_PER_US = 214748				# UDELAY_MULT of the 4.9 ARM kernel at HZ=100
PDEV, NODE = 0x200, 0x100


def virt(phys):
    return (phys - 0x22000000) & 0xffffffff


def riu(base, b):
    return virt(base) + (b >> 1) * 4 + (b & 1)


class Bus:
    """The I2C side: the slaves, the faults, and the log of what crossed the wires."""

    def __init__(self, slaves, fault=None, nak_data=()):
        self.slaves = {a: bytearray(d) for a, d in slaves.items()}
        self.nak_data = set(nak_data)		# slaves that take their address but no data byte
        self.got = {a: bytearray() for a in slaves}
        self.fault, self.log = fault, []
        self.cur, self.rd = None, False


class Hw:
    """The registers of the six ports, the pad banks and the clock bank, and the controller's answers."""

    def __init__(self, bus):
        self.mem, self.bus, self.dma_map = {}, bus, {}
        self.port_at = {}
        for n, b in enumerate(BANK):
            for r in range(0x80):
                self.port_at[riu(b, r)] = (n, r)
        self.expect_addr = {}

    def rd(self, a):
        return self.mem.get(a, 0)

    def r8(self, n, r):
        return self.rd(riu(BANK[n], r))

    def w8(self, n, r, v):
        self.mem[riu(BANK[n], r)] = v & 0xff

    def u32(self, n, r):
        return sum(self.r8(n, r + i // 2 * 2 + (i & 1)) << (8 * i) for i in range(4))

    def write(self, emu, a, size, v):
        for i in range(size):
            b = (v >> (8 * i)) & 0xff
            at = a + i
            if at in self.port_at:
                self.port_write(emu, *self.port_at[at], b)
            else:
                self.mem[at] = b

    def event(self, n, v=1):
        if self.bus.fault != 'no_event':
            self.w8(n, 0x08, self.r8(n, 0x08) | v)

    def port_write(self, emu, n, r, v):
        bus = self.bus
        if r == 0x08:				# write 1 clears
            self.w8(n, r, self.r8(n, r) & ~v)
            return
        if r == 0x48:
            self.w8(n, r, self.r8(n, r) & ~(v & 1))
            return
        old = self.r8(n, r)
        self.w8(n, r, v)
        if r == 0x02 and v & 1 and not old & 1:
            self.w8(n, r, v & ~1)
            bus.log.append((n, 'start'))
            self.expect_addr[n] = True
            self.w8(n, 0x0a, 1)
            self.event(n)
        elif r == 0x03 and v & 1 and not old & 1:
            self.w8(n, r, v & ~1)
            bus.log.append((n, 'stop'))
            bus.cur = None
            self.w8(n, 0x0a, 0)
            self.event(n)
        elif r == 0x04:
            if self.expect_addr.get(n):
                self.expect_addr[n] = False
                bus.cur, bus.rd = v >> 1, bool(v & 1)
                ack = bus.cur in bus.slaves
                bus.log.append((n, 'addr', v, ack))
            else:
                ack = bus.cur in bus.slaves and not bus.rd and bus.cur not in bus.nak_data
                bus.log.append((n, 'tx', v, ack))
                if ack:
                    bus.got[bus.cur].append(v)
            self.w8(n, 0x05, 0 if ack else 1)
            self.event(n)
        elif r == 0x07:
            d = bus.slaves.get(bus.cur)
            byte = d.pop(0) if d else 0xff
            self.w8(n, 0x06, byte)
            bus.log.append((n, 'rx', byte, bool(v & 2)))
            self.event(n)
        elif r == 0x00 and v & 1:
            bus.log.append((n, 'reset'))
        elif r == 0x5e and v & 1 and not old & 1:
            self.w8(n, r, v & ~1)
            self.dma(emu, n)

    def dma(self, emu, n):
        bus = self.bus
        slave = self.r8(n, 0x5c) | (self.r8(n, 0x5d) & 3) << 8
        read = bool(self.r8(n, 0x46) & 0x40)
        stop = not self.r8(n, 0x46) & 0x20
        length = self.u32(n, 0x54)
        cmd = bytes(self.r8(n, 0x4a + i) for i in range(self.r8(n, 0x52)))
        buf = self.dma_map.get(self.u32(n, 0x42) + 0x20000000)
        ok = slave in bus.slaves and (read or slave not in bus.nak_data)
        if buf is None:
            bus.log.append((n, 'dma-outside-buffer', hex(self.u32(n, 0x42))))
            return
        if bus.fault == 'dma_hang':
            bus.log.append((n, 'dma-hang'))
            return
        if read:
            data = bytes(bus.slaves[slave][:length]) if ok else b''
            if ok:
                del bus.slaves[slave][:length]
                emu.write(buf, data.ljust(length, b'\xff'))
            bus.log.append((n, 'dma-r', slave, cmd, length, ok, stop))
        else:
            data = emu.read(buf, length) if buf else b''
            if ok:
                bus.got[slave] += cmd + data
            bus.log.append((n, 'dma-w', slave, cmd, data, ok, stop))
        self.w8(n, 0x05, 0 if ok else 1)
        self.w8(n, 0x48, self.r8(n, 0x48) | 1)

    def read_hook(self, emu, a, size):
        v = sum(self.rd(a + i) << (8 * i) for i in range(size))
        emu.u.mem_write(a, struct.pack('<I', v)[:size])


class Kernel:
    """The kernel both drivers call: one handler per function, by name."""

    def __init__(self, case, layout):
        self.case, self.L, self.calls, self.us, self.clk = case, layout, [], 0, {}
        self.adapters, self.algos, self.pdevs, self.phys = {}, {}, {}, 0x21000000

    def handlers(self):
        h = {}
        noop = ('CamOsMutexInit', '__mutex_init', 'mutex_lock', 'mutex_unlock', 'CamOsMutexLock',
                'CamOsMutexUnlock', 'CamOsMutexDestroy', '__init_waitqueue_head', 'of_match_device', 'kfree', 'Chip_Flush_Cache_Range',
                'Chip_Inv_Cache_Range', 'iounmap', 'i2c_put_adapter', 'warn_slowpath_null', 'clk_put',
                'mutex_init_generic', 'arm_heavy_mb')
        for n in noop:
            h[n] = lambda e, a: 0
        for n in ('CamOsPrintf', 'printk', 'vprintk', 'dev_err', '_printk', '_dev_err'):
            h[n] = self.log
        h['CamOsUsDelay'] = lambda e, a: self.delay(a[0])
        for n in ('__loop_const_udelay', '__timer_const_udelay', 'const_udelay'):
            h[n] = lambda e, a: self.delay(round(a[0] / XLOOPS_PER_US))
        h['udelay'] = lambda e, a: self.delay(a[0])
        h['kmem_cache_alloc'] = lambda e, a: e.alloc(bytes(0x40))
        h['__kmalloc'] = lambda e, a: e.alloc(bytes(max(a[0], 4)))
        h['devm_kmalloc'] = lambda e, a: e.alloc(bytes(a[1]))
        h['memset'] = h['mmioset'] = lambda e, a: (e.write(a[0], bytes([a[1] & 0xff]) * a[2]), a[0])[1]
        h['memcpy'] = h['mmiocpy'] = lambda e, a: (e.write(a[0], e.read(a[1], a[2])), a[0])[1]
        h['sprintf'] = h['scnprintf'] = h['snprintf'] = self.printf
        h['platform_get_resource'] = self.resource
        h['of_property_read_variable_u32_array'] = self.prop
        # resource_size_t: 64-bit with LPAE (r2:r3), else 32-bit (r1)
        h['devm_ioremap'] = lambda e, a: virt(a[2] if self.L['PHYS_SIZE'] == 8 else a[1])
        h['ioremap'] = lambda e, a: virt(a[0])
        h['mdrv_padmux_active'] = lambda e, a: int(self.case.get('padmux') is not None)
        h['mdrv_padmux_getpad'] = lambda e, a: self.case.get('padmux', {}).get(a[0], 0xffff)
        h['CamOsMemPhysToMiu'] = lambda e, a: a[0] - 0x20000000
        h['dma_alloc_from_coherent'] = self.dma_alloc
        h['dma_release_from_coherent'] = lambda e, a: (self.calls.append(('dma_free',)), 1)[1]
        h['dma_alloc_attrs'] = self.dma_alloc_attrs
        h['dma_free_attrs'] = lambda e, a: (self.calls.append(('dma_free',)), 0)[1]
        h['of_clk_get_parent_count'] = lambda e, a: 1
        h['of_clk_get'] = lambda e, a: 0x50000000 + self.node_port(a[0]) * 0x10 + a[1] * 4
        for n in ('clk_prepare', 'clk_enable', 'clk_disable', 'clk_unprepare'):
            h[n] = self.clock(n)
        h['clk_set_rate'] = lambda e, a: (self.clk_state(a[0]).__setitem__('rate', a[1]), 0)[1]
        h['clk_set_parent'] = lambda e, a: (self.clk_state(a[0]).__setitem__('parent', a[1]), 0)[1]
        h['__clk_get_hw'] = lambda e, a: e.alloc(struct.pack('<II', 0, a[0]))
        h['clk_hw_get_parent_by_index'] = lambda e, a: e.alloc(struct.pack('<II', 0, 0x5f000000 + a[1]))
        h['i2c_add_numbered_adapter'] = self.add_adapter
        h['i2c_del_adapter'] = lambda e, a: (self.calls.append(('del_adapter', e.u32(a[0] + self.L['ADAP_NR']))), 0)[1]
        h['i2c_get_adapter'] = lambda e, a: (self.calls.append(('get_adapter', a[0])), self.adapters.get(a[0], 0))[1]
        port_of = lambda a: {v: k for k, v in self.adapters.items()}.get(a)
        for n in ('i2c_transfer', '__i2c_transfer'):
            h[n] = lambda e, a: (self.calls.append(('transfer', port_of(a[0]), a[1], a[2])), a[2])[1]
        for n in ('i2c_adapter_lock_bus', 'i2c_adapter_unlock_bus'):
            h[n] = lambda e, a: 0
        h['i2c_adapter_trylock_bus'] = lambda e, a: 1
        return h

    def log(self, e, a):
        return 0

    def delay(self, us):
        self.us += us
        return 0

    def printf(self, e, a):
        dst, args = a[0], list(a[1:])
        if e is not None and len(args) and args[0] < 0x10000:		# snprintf / scnprintf: size first
            args = args[1:]
        fmt = e.cstr(args[0]).decode()
        vals = args[1:] + [e.stack_arg(i) for i in range(4)]
        out = fmt.replace('%#x', '%x').replace('%u', '%d') % tuple(vals[:fmt.count('%')])
        e.write(dst, out.encode() + b'\0')
        return len(out)

    def resource(self, e, a):
        pdev, n = a[0], a[2]
        port = self.pdevs[pdev]
        if n > 2 or self.case.get('no_res') == n:
            return 0
        start = (BANK[port], CHIPTOP, CLKGEN)[n]
        L, r = self.L, bytearray(self.L['RES_SIZE'])
        q = '<Q' if L['PHYS_SIZE'] == 8 else '<I'
        struct.pack_into(q, r, L['RES_START'], start)
        struct.pack_into(q, r, L['RES_END'], start + 0x1ff)
        struct.pack_into('<I', r, L['RES_FLAGS'], 0x200)
        return e.alloc(r)

    def node_port(self, np):
        return self.pdevs[np - NODE]

    def prop(self, e, a):
        port = self.node_port(a[0])
        name = e.cstr(a[1]).decode()
        props = dict(self.case.get('dt', {}).get(port, {}))
        props.setdefault('i2c-group', port)
        if name not in props:
            return -22 & 0xffffffff
        e.write(a[2], struct.pack('<I', props[name] & 0xffffffff))
        return 0

    def dma_alloc(self, e, a):
        virt_ = e.alloc(bytes(0x1000), 0x1000)
        phys, self.phys = self.phys, self.phys + 0x1000
        e.hw.dma_map[phys] = virt_
        e.write(a[2], struct.pack('<I', phys))
        e.write(a[3], struct.pack('<I', virt_))
        self.calls.append(('dma_alloc', a[1]))
        return 1

    def dma_alloc_attrs(self, e, a):
        """7.3: the soc bus's dma-ranges make the handle the MIU address (DRAM's 0x20000000 is the MIU's 0)."""
        virt_ = e.alloc(bytes(0x1000), 0x1000)
        phys, self.phys = self.phys, self.phys + 0x1000
        e.hw.dma_map[phys] = virt_
        # dma_addr_t: as wide as resource_size_t on ARM (64-bit with LPAE)
        e.write(a[2], struct.pack('<Q' if self.L['PHYS_SIZE'] == 8 else '<I', phys - 0x20000000))
        self.calls.append(('dma_alloc', a[1]))
        return virt_

    def clk_state(self, c):
        return self.clk.setdefault(c, {'prep': 0, 'en': 0, 'rate': None, 'parent': None})

    def clock(self, name):
        key, step = {'clk_prepare': ('prep', 1), 'clk_unprepare': ('prep', -1), 'clk_enable': ('en', 1),
                     'clk_disable': ('en', -1)}[name]

        def fn(e, a):
            self.clk_state(a[0])[key] += step
            return 0
        return fn

    def add_adapter(self, e, a):
        adap, L = a[0], self.L
        nr = e.u32(adap + L['ADAP_NR'])
        self.adapters[nr] = adap
        e.write(adap + L['ADAP_LOCK_OPS'], struct.pack('<I', e.lock_ops))
        self.algos[nr] = e.u32(adap + L['ADAP_ALGO'])
        self.calls.append(('add_adapter', nr, e.cstr(adap + L['ADAP_NAME']).decode(), e.u32(adap + L['ADAP_CLASS'])))
        return 0


def setup(emu, hw):
    emu.hw = hw
    emu.u.mem_map(IO, IO_SZ)
    emu.u.hook_add(UC_HOOK_MEM_WRITE, lambda u, acc, a, s, v, _: hw.write(emu, a, s, v), begin=IO, end=IO + IO_SZ - 1)
    emu.u.hook_add(UC_HOOK_MEM_READ, lambda u, acc, a, s, v, _: hw.read_hook(emu, a, s), begin=IO, end=IO + IO_SZ - 1)


class Side:
    """One driver with its kernel, hardware and bus, driven through the interface both have."""

    def __init__(self, vendor, args, case):
        self.L = L = args.stock_layout if vendor else args.ours_layout
        self.k = Kernel(case, L)
        self.bus = Bus(case.get('slaves', {}), case.get('fault'), case.get('nak_data', ()))
        self.hw = Hw(self.bus)
        h = self.k.handlers()
        if vendor:
            self.e = Image(args.vendor_image, args.ksyms, h, (I2C_LO, I2C_HI), args.cover)
            self.e.lock_ops = self.e.alloc(struct.pack('<III', *(self.e.syms[n] | 1 for n in (
                'i2c_adapter_lock_bus', 'i2c_adapter_trylock_bus', 'i2c_adapter_unlock_bus'))))
        else:
            self.e = Ko(args.ours, h, data={'arm_delay_ops': 16, 'arm_dma_ops': 64})
            ops = self.e.syms['arm_delay_ops']
            self.e.write(ops, struct.pack('<III', *(self.e.add_stub(n) for n in ('delay', 'const_udelay', 'udelay'))))
            self.e.lock_ops = self.e.alloc(struct.pack('<III', *(self.e.add_stub(n) for n in (
                'i2c_adapter_lock_bus', 'i2c_adapter_trylock_bus', 'i2c_adapter_unlock_bus'))))
        setup(self.e, self.hw)
        self.vendor = vendor
        self.pdev = {}

    def fn(self, name):
        return {'probe': 'mstar_i2c_probe', 'remove': 'mstar_i2c_remove', 'suspend': 'mstar_i2c_suspend',
                'resume': 'mstar_i2c_resume'}[name] if self.vendor else {
                'probe': 'iic_probe', 'remove': 'iic_remove', 'suspend': 'iic_suspend', 'resume': 'iic_resume'}[name]

    def probe(self, port):
        e = self.e
        pdev = e.alloc(bytes(0x400), 0x100)
        e.write(pdev + self.L['PDEV_ID'], struct.pack('<i', port))
        e.write(pdev + self.L['PDEV_DEV'] + self.L['DEV_OF_NODE'], struct.pack('<I', pdev + NODE))
        self.k.pdevs[pdev] = port
        self.pdev[port] = pdev
        r = e.call(self.fn('probe'), [pdev])
        if port in self.k.algos:
            adap = self.k.adapters[port]
            func = e.u32(self.k.algos.pop(port) + self.L['ALGO_FUNC'])
            self.k.calls.append(('functionality', e.call(func & ~1, [adap])))
        return r

    def pm(self, what, port):
        pdev = self.pdev[port]
        r = self.e.call(self.fn(what), [pdev if self.vendor or what == 'remove' else pdev + self.L['PDEV_DEV']])
        return 0 if what == 'remove' and self.L['RELEASE'] != '4.9.227' else r	# 7.3: remove returns void

    def xfer(self, port, msgs):
        e = self.e
        adap = self.k.adapters[port]
        bufs, raw = [], b''
        for addr, flags, data in msgs:
            b = e.alloc(bytes(data) if isinstance(data, (bytes, list)) else bytes(data or 0))
            bufs.append((b, len(data) if isinstance(data, (bytes, list)) else (data or 0)))
            raw += struct.pack('<HHHxxI', addr, flags, bufs[-1][1], b if data is not None else 0)[:12]
        m = e.alloc(raw)
        xfer = e.u32(e.u32(adap + self.L['ADAP_ALGO']) + self.L['ALGO_XFER'])
        r = e.call(xfer & ~1, [adap, m, len(msgs)])
        return r, [e.read(b, n) for b, n in bufs]

    def bsp(self, fn, slave, cmd, n, data=None):
        e = self.e
        c = e.alloc(bytes(cmd)) if cmd is not None else 0
        d = e.alloc(bytes(data) if data is not None else bytes(n))
        r = e.call(fn, [slave, len(cmd or b''), c, n, d])
        return r, e.read(d, n)

    def state(self, ports):
        hw = self.hw
        regs = {n: {r: hw.r8(n, r) for r in range(0x70) if hw.r8(n, r)} for n in ports}
        pads = {b: hw.rd(riu(CHIPTOP, b)) for b in (0xde, 0xdf, 0xe6, 0xe7)}
        pm = hw.rd(riu(PM, 0xac))
        return {'regs': regs, 'pads': pads, 'pm': pm, 'clk': self.k.clk, 'bus': self.bus.log,
                'got': {a: bytes(v) for a, v in self.bus.got.items()}, 'us': self.k.us,
                'calls': [c for c in self.k.calls if c[0] != 'dma_free']}


def board(ports=range(6)):
    return list(ports)


def run_case(args, name, case):
    """Run one case on both sides; return the list of differences."""
    out = []
    for vendor in (True, False):
        s = Side(vendor, args, case)
        res = []
        for step in case['steps']:
            op = step[0]
            try:
                if op == 'probe':
                    res.append(('probe', step[1], s32(s.probe(step[1]))))
                    s.bus.log.clear()		# the engine's resets while no transfer runs touch no slave
                elif op == 'xfer':
                    r, data = s.xfer(step[1], step[2])
                    res.append(('xfer', s32(r), [d for (a, f, x), d in zip(step[2], data) if f & 1]))
                elif op in ('read', 'write'):
                    fn = 'MDrv_HWI2C_ReadBytes' if op == 'read' else 'MDrv_HWI2C_WriteBytes'
                    r, data = s.bsp(fn, *step[1:])
                    res.append((op, r & 0xff, data if op == 'read' else b''))
                elif op in ('suspend', 'resume', 'remove'):
                    res.append((op, s32(s.pm(op, step[1]))))
                    s.bus.log.clear()
                elif op == 'init':			# MDrv_HW_IIC_Init from outside: port, pad mode, speed, DMA
                    port = step[1]
                    s.e.call('MDrv_HW_IIC_Init', [virt(BANK[port]), virt(CHIPTOP), port, virt(CLKGEN), *step[2:]])
                    res.append(('init',))
                    s.bus.log.clear()
                elif op == 'cam':
                    h = s.e.alloc(bytes(8))
                    s.e.call('CamI2cOpen', [h, step[1]])
                    s.e.call('CamI2cTransfer', [h, 0x7000, 2])
                    res.append(('cam', s32(s.e.call('CamI2cClose', [h]))))
                elif op == 'cam-closed':		# a transfer on a handle after its close
                    h = s.e.alloc(bytes(8))
                    s.e.call('CamI2cOpen', [h, step[1]])
                    s.e.call('CamI2cClose', [h])
                    res.append(('cam-closed', s32(s.e.call('CamI2cTransfer', [h, 0x7000, 2]))))
            except RuntimeError as err:
                res.append((op, 'error', str(err)))
                break
        out.append((res, s.state(case.get('ports', range(6)))))
    (rv, sv), (ro, so) = out
    if 'decided' in case:
        return [] if ro == case['decided'] else [f'decided difference: ours {ro}, want {case["decided"]}']
    diffs = []
    if args.ours_layout['RELEASE'] != '4.9.227':	# on 7.3 the pin controller sets the pads, never the driver
        for k in ('pads', 'pm'):
            if any(v for v in (so[k].values() if isinstance(so[k], dict) else [so[k]])):
                diffs.append(f'{k}: ours set them on 7.3: {so[k]}')
            sv.pop(k)
    if rv != ro:
        diffs.append(f'results: stock {rv} ours {ro}')
    for k in sv:
        if k in case.get('skip', ()):
            continue
        if sv[k] != so[k]:
            diffs.append(f'{k}: stock {sv[k]} ours {so[k]}')
    return diffs


def s32(v):
    return v - (1 << 32) if v & 0x80000000 else v


SENSOR, EEPROM = 0x37, 0x50
SL = {SENSOR: b'\x86\x13\x01\x02\x03\x04', EEPROM: b'\xa0\xa1\xa2\xa3'}


def cases():
    c = {}
    c['probe-board'] = {'steps': [('probe', n) for n in range(6)]}
    for sp in range(10):
        c[f'probe-speed{sp}'] = {'dt': {1: {'i2c-speed': sp}}, 'steps': [('probe', 1)], 'ports': [1]}
    c['probe-dma-off'] = {'dt': {1: {'i2c-en-dma': 0}}, 'steps': [('probe', 1)], 'ports': [1]}
    c['probe-dma-on0'] = {'dt': {0: {'i2c-en-dma': 1}}, 'steps': [('probe', 0)], 'ports': [0]}
    for port, mode in ((2, 4), (1, 3), (4, 6), (5, 5), (3, 2)):
        c[f'probe-pad{port}-{mode}'] = {'dt': {port: {'i2c-padmux': mode}}, 'steps': [('probe', port)],
                                        'ports': [port]}
    # decided: a pad mode the chip lacks; the stock driver adds an adapter on an unset port, ours refuses
    c['probe-pad4-6']['decided'] = [('probe', 4, -22)]
    c['probe-pad1-4'] = {'dt': {1: {'i2c-padmux': 4}}, 'steps': [('probe', 1)], 'ports': [1],
                         'decided': [('probe', 1, -22)]}
    c['probe-padmux-owned'] = {'padmux': {0x60100: 1}, 'steps': [('probe', 1)], 'ports': [1]}
    c['probe-no-res'] = {'no_res': 2, 'steps': [('probe', 1)], 'ports': [1]}
    for port in (0, 1):
        path = 'byte' if port == 0 else 'dma'
        base = {'slaves': SL, 'ports': [port]}
        c[f'{path}-write'] = dict(base, steps=[('probe', port), ('xfer', port, [(SENSOR, 0, b'\x30\x08\x5a')])])
        c[f'{path}-regread'] = dict(base, steps=[('probe', port), ('xfer', port, [
            (SENSOR, 0, b'\x30\x08'), (SENSOR, 1, 2)])])
        c[f'{path}-read1'] = dict(base, steps=[('probe', port), ('xfer', port, [(EEPROM, 1, 1)])])
        c[f'{path}-nak'] = dict(base, steps=[('probe', port), ('xfer', port, [(0x21, 0, b'\x01\x02')])])
        c[f'{path}-nak-read'] = dict(base, steps=[('probe', port), ('xfer', port, [(0x21, 1, 2)])])
        c[f'{path}-empty-msg'] = dict(base, steps=[('probe', port), ('xfer', port, [
            (SENSOR, 0, b''), (EEPROM, 0, None), (EEPROM, 1, 2)])])
        c[f'{path}-no-stop'] = dict(base, steps=[('probe', port), ('xfer', port, [(SENSOR, 2, b'\x30\x08')])])
        c[f'{path}-two-writes'] = dict(base, steps=[('probe', port), ('xfer', port, [
            (SENSOR, 0, b'\x01'), (EEPROM, 0, b'\x02\x03')])])
        c[f'{path}-bsp-write'] = dict(base, steps=[('probe', port), ('write', port << 8 | SENSOR << 1, b'\x30\x08', 2,
                                                                     b'\x11\x22')])
        c[f'{path}-bsp-read'] = dict(base, steps=[('probe', port), ('read', port << 8 | EEPROM << 1, b'\x00', 3)])
        c[f'{path}-bsp-nocmd'] = dict(base, steps=[('probe', port), ('write', port << 8 | SENSOR << 1, None, 1, b'\x05')])
        c[f'{path}-bsp-nak'] = dict(base, steps=[('probe', port), ('write', port << 8 | 0x42, b'\x01', 1, b'\x05'),
                                                  ('read', port << 8 | 0x42, b'\x01', 2)])
        c[f'{path}-suspend'] = dict(base, steps=[('probe', port), ('suspend', port), ('resume', port),
                                                  ('xfer', port, [(EEPROM, 1, 2)])])
        c[f'{path}-remove'] = dict(base, steps=[('probe', port), ('remove', port)])
        c[f'{path}-bsp-cmd7'] = dict(base, steps=[('probe', port), ('write', port << 8 | SENSOR << 1,
                                                                    b'\x01\x02\x03\x04\x05\x06\x07', 1, b'\x08')])
        c[f'{path}-bsp-cmd8'] = dict(base, steps=[('probe', port), ('write', port << 8 | SENSOR << 1,
                                                                    bytes(range(1, 9)), 1, b'\x09')])
        c[f'{path}-nak-data'] = dict(base, nak_data=[SENSOR], steps=[('probe', port), ('xfer', port, [
            (SENSOR, 0, b'\x30\x08'), (SENSOR, 1, 2)]), ('write', port << 8 | SENSOR << 1, b'\x30', 1, b'\x01')])
        c[f'{path}-read-long'] = dict(base, steps=[('probe', port), ('xfer', port, [(EEPROM, 1, 9)]),
                                                    ('read', port << 8 | EEPROM << 1, b'\x00', 3)])
        # skip clk: the stock init enables the clock once more without a disable (a leaked enable); ours
        # releases the port first
        c[f'{path}-init'] = dict(base, skip=('clk',), steps=[('probe', port), ('init', port, 0, 2, port), ('xfer', port, [
            (SENSOR, 0, b'\x30\x08'), (SENSOR, 1, 2)])])
    c['byte-stuck'] = {'slaves': SL, 'fault': 'no_event', 'ports': [0],
                       'steps': [('probe', 0), ('xfer', 0, [(SENSOR, 0, b'\x01')])]}
    c['dma-hang'] = {'slaves': SL, 'fault': 'dma_hang', 'ports': [1],
                     'steps': [('probe', 1), ('xfer', 1, [(SENSOR, 0, b'\x01')])]}
    c['bsp-bad-port'] = {'slaves': SL, 'ports': [1], 'steps': [('probe', 1), ('write', 6 << 8 | 0x6e, b'\x01', 1, b'\x05')]}
    c['cam-handle'] = {'slaves': SL, 'ports': [1], 'steps': [('probe', 1), ('cam', 1)], 'skip': ()}
    # decided: the stock CamI2cClose keeps the adapter and a later transfer still runs; ours releases it and refuses
    c['cam-closed'] = {'slaves': SL, 'ports': [1], 'steps': [('probe', 1), ('cam-closed', 1)],
                       'decided': [('probe', 1, 0), ('cam-closed', -19)]}
    return c


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--vendor-image', default=DEFAULT_IMAGE)
    ap.add_argument('--ksyms', default=DEFAULT_KSYMS)
    ap.add_argument('--ours', default=DEFAULT_OURS)
    ap.add_argument('-k', action='append', help='run only cases whose name holds this')
    ap.add_argument('-v', action='store_true')
    ap.add_argument('--coverage', action='store_true')
    args = ap.parse_args()
    args.cover = set() if args.coverage else None
    args.stock_layout = klayout.load('4.9.227', 'i2c')
    args.ours_layout = klayout.load(args.ours, 'i2c')
    fails = 0
    all_ = cases()
    names = [n for n in all_ if not args.k or any(k in n for k in args.k)]
    for name in names:
        diffs = run_case(args, name, all_[name])
        fails += bool(diffs)
        print(('FAIL ' if diffs else 'ok   ') + name)
        for d in diffs[:None if args.v else 4]:
            print('     ', d[:None if args.v else 600])
    print(f'{len(names) - fails} of {len(names)} cases match')
    if args.coverage:
        ks = [ln.split() for ln in open(args.ksyms)]
        fns = sorted({n for a, t, n in (k[:3] for k in ks) if t in 'tT' and I2C_LO <= int(a, 16) < I2C_HI})
        missed = [n for n in fns if n not in args.cover]
        print(f'stock functions reached: {len(fns) - len(missed)} of {len(fns)}; not reached: {" ".join(missed)}')
    sys.exit(1 if fails else 0)


if __name__ == '__main__':
    main()

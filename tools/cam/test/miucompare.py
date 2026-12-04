#!/usr/bin/env python3
"""Compare our microcam_miu.ko with the stock kernel's built-in MIU driver under unicorn.
The stock driver runs from the raw kernel image (its functions by kallsyms, every other kernel function a Python
handler), ours from its .ko (koload.py). Both get the same MIU registers; compared per case: what each exported call
returns, the data it hands back (the client slot lists, the hit record, the DRAM record, the names), every register
write in order (bank, register, the 16-bit value after it) and what the MMU's fault handler passes on. In a
protection call, the writes made while the block's check is off are compared as the values they leave (the hardware
sees only those), and a run of writes to one flag register as its last value. A case marked so also compares the
log lines each side prints, by level. The sysfs side:
the files the two devices of /sys/devices/system/miu get (name, mode), the arbiter's boot policy, then each file's
show and store called through the attribute the driver registered, compared by text, return and register writes.
A write that leaves an arbiter register as it was is not compared (the stock kernel writes some twice).

The same cases run our 4.9 or our 7.3 build (--ours).

usage: miucompare.py [--vendor-image IMG] [--ksyms TXT] [--ours KO] [-v] [-k CASE] [--coverage]
  --coverage: also list which functions of the stock driver the cases reach.
  needs: uv run --with-requirements tools/cam/test/requirements.txt (the pinned unicorn, pyelftools).
  Exit 0 when every case matches, 1 on any mismatch."""
import argparse
import os
import re
import struct
import sys

from unicorn import UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
from koload import Ko, Image  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

DEFAULT_IMAGE = os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'kernel-Image')
DEFAULT_KSYMS = os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'kallsyms.txt')
DEFAULT_OURS = os.path.join(REPO, 'kmods/microcam-miu/microcam_miu.ko')
MIU_LO, MIU_HI = 0xc020b8c0, 0xc020d09c		# the stock driver's text (kernel-platform.md §12.1)
STOCK = [(MIU_LO, MIU_HI),
         (0xc0018ad8, 0xc0019408),	# mach-sstar: miu0's files, the client table's helpers, the subsystem
         (0xc00194a8, 0xc001a8ec),	# mach-sstar: the arbiter and miu_arb0's files
         (0xc01f4a18, 0xc01f4adc),	# msys: set_bist
         (0xc01f5974, 0xc01f59a4)]	# msys: msys_miu_client_switch
IO, IO_SZ = 0xFD000000, 0x400000			# the RIU as the 4.9 kernel maps it: bank n at IO + n * 0x200


def at(bank, idx):
    return IO + bank * 0x200 + idx * 4


def arbiter_reg(bank, idx):
    group_reg = 0x20 <= idx < 0x60 and (idx - 0x20) % 0x10 in (0x0, 0x1, 0xA, 0xB, 0xC, 0xE)
    return bank == 0x1012 and (group_reg or idx == 0x7F) or bank == 0x1013 and 0x30 <= idx < 0x40


class Hw:
    """The MIU banks as plain registers, the MMU's page table behind its access register, and the write log."""

    def __init__(self, preset, mmu_ready=True):
        self.mem, self.log, self.table, self.mmu_ready = {}, [], {}, mmu_ready
        for (bank, idx), v in preset.items():
            self.set16(at(bank, idx), v)

    def get16(self, a):
        return self.mem.get(a, 0) | self.mem.get(a + 1, 0) << 8

    def set16(self, a, v):
        self.mem[a], self.mem[a + 1] = v & 0xff, v >> 8 & 0xff

    def write(self, a, size, v):
        w = a & ~3
        old = self.get16(w)
        for i in range(min(size, 2)):
            self.mem[a + i] = v >> 8 * i & 0xff
        bank, idx = (w - IO) // 0x200, (w - IO) % 0x200 // 4
        val = self.get16(w)
        if not (arbiter_reg(bank, idx) and val == old):
            self.log.append((hex(bank), hex(idx), hex(val)))
        if (bank, idx) == (0x1013, 0x50) and val & 0x30 and self.mmu_ready:
            self.set16(w, val | 0x40)			# the reset of the page table is done at once
        if (bank, idx) == (0x1013, 0x5B) and val & 1:	# an access of the page table
            entry = self.get16(at(0x1013, 0x51))
            if entry & 0x8000:
                self.table[entry & 0x3ff] = self.get16(at(0x1013, 0x52))
            else:
                self.set16(at(0x1013, 0x53), self.table.get(entry & 0x3ff, 0x3ff))

    def read_hook(self, emu, a, size):
        emu.u.mem_write(a, bytes(self.mem.get(a + i, 0) for i in range(size)))


class Side:
    def __init__(self, vendor, args, case):
        self.hw = Hw(case.get('regs', {}), case.get('mmu_ready', True))
        self.notes, self.files, self.devs, self.logs = [], {}, [], []
        h = {n: (lambda e, a: 0) for n in ('_raw_spin_unlock_irqrestore', '__lock_text_start', '_raw_spin_lock_irqsave',
                                             '__stack_chk_fail', 'of_node_put', 'arm_heavy_mb')}
        h['printk'] = h['_printk'] = lambda e, a: (self.logs.append(log_level(e.cstr(a[0]))), 0)[1]
        h['__aeabi_uidiv'] = h['__udivsi3'] = lambda e, a: a[0] // a[1] if a[1] else 0
        h['__aeabi_idiv'] = h['__divsi3'] = lambda e, a: int(s32(a[0]) / s32(a[1])) if a[1] else 0
        h['strcpy'] = lambda e, a: (e.write(a[0], e.cstr(a[1]) + b'\0'), a[0])[1]
        h['memset'] = h['mmioset'] = lambda e, a: (e.write(a[0], bytes([a[1] & 0xff]) * a[2]), a[0])[1]
        h['of_find_compatible_node'] = lambda e, a: 0x100
        h['irq_of_parse_and_map'] = lambda e, a: 81
        h['request_threaded_irq'] = lambda e, a: 0
        for n in ('__loop_const_udelay', '__timer_const_udelay', 'const_udelay', 'udelay', 'delay', '__const_udelay'):
            h[n] = lambda e, a: 0
        h['notify'] = h['dump_stack'] = lambda e, a: (self.notes.append(tuple(a[:4])), 0)[1]
        h['msleep'] = lambda e, a: (self.notes.append(('msleep', a[0])), 0)[1]
        h.update(libc_handlers())
        for n in ('subsys_system_register', 'device_register', 'put_device', 'device_unregister', 'bus_unregister',
                  'Chip_Get_Package_Type'):
            h[n] = lambda e, a: 0
        h['device_create_file'] = lambda e, a: (self.add_file(a[0], a[1]), 0)[1]
        if vendor:
            self.e = Image(args.vendor_image, args.ksyms, h, STOCK, args.cover)
            self.notify = self.e.syms['dump_stack']	# any kernel function: its handler stands for sys's
        else:
            self.e = Ko(args.ours, h, data={'arm_delay_ops': 16})
            ops = self.e.syms['arm_delay_ops']
            self.e.write(ops, struct.pack('<III', *(self.e.add_stub(n) for n in ('delay', 'const_udelay', 'udelay'))))
            self.e.write(self.e.syms['banks'], struct.pack('<I', at(0x1010, 0)))
            self.e.write(self.e.syms['pll'], struct.pack('<I', at(0x1031, 0)))
            self.notify = self.e.add_stub('notify')
        self.vendor = vendor
        self.e.u.mem_map(IO, IO_SZ)
        hw = self.hw
        self.e.u.hook_add(UC_HOOK_MEM_WRITE, lambda u, acc, a, s, v, _: hw.write(a, s, v), begin=IO, end=IO + IO_SZ - 1)
        self.e.u.hook_add(UC_HOOK_MEM_READ, lambda u, acc, a, s, v, _: hw.read_hook(self.e, a, s), begin=IO,
                          end=IO + IO_SZ - 1)

    def add_file(self, dev, attr):
        """A sysfs file the driver registers: by its device (in the order the devices come) and its name."""
        if dev not in self.devs:
            self.devs.append(dev)
        name = self.e.cstr(self.e.u32(attr)).decode()
        mode = struct.unpack('<H', self.e.read(attr + 4, 2))[0]
        self.files[(ARB if name in ARB_FILES else BW, name)] = (dev, attr, self.e.u32(attr + 8),
                                                                  self.e.u32(attr + 12), mode)

    def u16s(self, a, n=16):
        return list(struct.unpack(f'<{n}H', self.e.read(a, 2 * n)))

    def step(self, op, *a):
        e = self.e
        if op == 'call':				# a call that returns a plain value
            return s32(e.call(a[0], list(a[1:])))
        if op == 'protect':				# block, clients, start, end, on
            ids = e.alloc(struct.pack('<16H', *(list(a[1]) + [0] * 16)[:16]))
            return s32(e.call('MDrv_MIU_Protect', [a[0], ids, *u64(a[2]), *u64(a[3]), a[4]]))
        if op == 'vpa':					# block, start, end, on: the 64-bit start in r2:r3
            return s32(e.call('MDrv_MIU_SetAccessFromVpaOnly', [a[0], 0, *u64(a[1]), *u64(a[2]), a[3]]))
        if op == 'ext':					# space, clients, block, on, keep, invert
            ids = e.alloc(struct.pack('<16H', *(list(a[1]) + [0] * 16)[:16]))
            return s32(e.call('MDrv_MIU_Protect_Add_Ext_Feature', [a[0], ids, *a[2:]]))
        if op == 'lists':
            return [self.u16s(e.call(f, [0])) for f in ('MDrv_MIU_GetDefaultClientID_KernelProtect',
                    'MDrv_MIU_GetClientID_KernelProtect', 'MDrv_MMU_GetClientID_KernelProtect')] + [
                    e.read(e.syms['u8_MiuWhiteListNum'], 1)[0], e.read(e.syms['u8_MmuWhiteListNum'], 1)[0]]
        if op == 'enables':
            return [[e.call('MDrv_MIU_Get_IDEnables_Value', [0, b, i]) & 0xff for i in range(16)]
                    for b in (0, 1, 2, 3, 4, 16, 17, 18, 19)]
        if op == 'name':
            buf = e.alloc(bytes(40)) if a[1] else 0
            r = s32(e.call(a[0], [a[2], buf]))
            return r, e.cstr(buf) if buf and r == 0 else None
        if op == 'hit':
            buf = e.alloc(bytes(8))
            e.call('MDrv_MIU_GetProtectInfo', [0, buf])
            return e.read(buf, 8).hex()
        if op == 'info':
            buf = e.alloc(bytes(16))
            r = s32(e.call('MDrv_MIU_Info', [buf]))
            return r, struct.unpack('<3I4B', e.read(buf, 16))
        if op == 'base':
            e.call('MDrv_MIU_GetMmuBaseAddr', [])
            return self.r01()
        if op == 'poke':				# bank, register, value: set without a write of the driver
            self.hw.set16(at(a[0], a[1]), a[2])
            return None
        if op == 'nodes':				# the subsystem, its two devices and their files, the boot policy
            if self.vendor:
                e.call('mstar_create_MIU_node', [])
            else:
                e.call('miu_arb_load_policy', [])
                e.call('miu_sysfs_add', [])
            return sorted((d, n, oct(f[4])) for (d, n), f in self.files.items())
        if op == 'show':				# device, file
            dev, attr, show, _, _ = self.files[(a[0], a[1])]
            buf = e.alloc(bytes(4096))
            n = s32(e.call(show, [dev, attr, buf]))
            return n, e.read(buf, n).decode('latin1') if 0 < n <= 4096 else None
        if op == 'store':				# device, file, text
            dev, attr, _, store, _ = self.files[(a[0], a[1])]
            text = a[2].encode()
            return s32(e.call(store, [dev, attr, e.alloc(text + b'\0'), len(text)]))
        if op in ('suspend', 'resume'):
            if self.vendor:
                for dev in self.devs:
                    e.call(f'miu_subsys_{op}', [dev, 0])
            else:
                e.call(f'miu_{op}', [0])
            return None
        if op == 'bist':				# on, percent: stock through its file's text, ours by the call
            if self.vendor:
                text = f'{a[0]} {a[1]}'.encode()
                e.call('set_bist', [0, 0, e.alloc(text + b'\0'), len(text)])
            else:
                e.call('miu_set_bist', [a[0], a[1]])
            return None
        if op == 'fault':				# the MMU's interrupt with sys's handler, or without one
            e.call('MDrv_MMU_CallbackFunc', [self.notify if a[0] else 0])
            fn = e.syms['MDrv_MMU_interrupt'] if self.vendor else e.syms['mmu_fault']
            e.call(fn, [46, 0])
            return self.notes[-1:] if a[0] else None
        raise ValueError(op)

    def r01(self):
        from unicorn.arm_const import UC_ARM_REG_R0, UC_ARM_REG_R1
        return hex(self.e.u.reg_read(UC_ARM_REG_R1) << 32 | self.e.u.reg_read(UC_ARM_REG_R0))


FMT = re.compile(rb'%([-+ 0#]*)(\d*)(?:\.(\d+))?(?:hh|h|ll|l|z)?([diuxXsc%])')


def cformat(e, fmt, arg):
    """The kernel's printf for what these files print; arg(i) gives the i-th argument word."""
    out, pos, i = b'', 0, 0
    for m in FMT.finditer(fmt):
        out += fmt[pos:m.start()]
        pos = m.end()
        flags, width, prec, conv = (g.decode() if g else '' for g in m.groups())
        if conv == '%':
            out += b'%'
            continue
        v = arg(i)
        i += 1
        spec = '%' + flags + width + ('.' + prec if prec else '')
        if conv == 's':
            out += ((spec + 's') % e.cstr(v).decode('latin1')).encode('latin1')
        elif conv == 'c':
            out += bytes([v & 0xff])
        else:
            out += ((spec + {'i': 'd', 'u': 'd'}.get(conv, conv)) % (s32(v) if conv in 'di' else v)).encode()
    return out + fmt[pos:]


def put(e, buf, size, text):
    n = min(len(text), size - 1) if size else 0
    if size:
        e.write(buf, text[:n] + b'\0')
    return n


def strsep(e, a):
    p = e.u32(a[0])
    if not p:
        return 0
    s, delims = e.cstr(p), e.cstr(a[1])
    cut = next((i for i, c in enumerate(s) if c in delims), None)
    if cut is None:
        e.write(a[0], struct.pack('<I', 0))
    else:
        e.write(p + cut, b'\0')
        e.write(a[0], struct.pack('<I', p + cut + 1))
    return p


def strtoul(s):
    m = re.match(rb'\d*', s)
    return int(m.group() or b'0') & 0xffffffff


def kstrtol(e, a):
    m = re.fullmatch(rb'([+-]?)(\d+)\n?', e.cstr(a[0]))
    if not m:
        return -22
    v = int(m.group(2)) * (-1 if m.group(1) == b'-' else 1)
    if not -(1 << 31) <= v < 1 << 31:
        return -34
    e.write(a[2], struct.pack('<i', v))
    return 0


def sscanf(e, a):
    vals = re.findall(rb'[+-]?\d+', e.cstr(a[0]))[:2]
    for p, v in zip(a[2:], vals):
        e.write(p, struct.pack('<i', int(v)))
    return len(vals)


def idivmod(e, a):
    from unicorn.arm_const import UC_ARM_REG_R1
    n, d = s32(a[0]), s32(a[1])
    q = int(n / d) if d else 0
    e.u.reg_write(UC_ARM_REG_R1, (n - q * d) & 0xffffffff)
    return q


def libc_handlers():
    h = {}
    h['scnprintf'] = lambda e, a: put(e, a[0], a[1], cformat(e, e.cstr(a[2]), lambda i: a[3] if i == 0 else
                                                             e.stack_arg(i - 1)))
    h['sprintf'] = lambda e, a: put(e, a[0], 1 << 30, cformat(e, e.cstr(a[1]), lambda i: a[2 + i] if i < 2 else
                                                              e.stack_arg(i - 2)))
    h['vsnprintf'] = lambda e, a: put(e, a[0], a[1], cformat(e, e.cstr(a[2]), lambda i: e.u32(a[3] + 4 * i)))
    h['simple_strtoul'] = lambda e, a: strtoul(e.cstr(a[0]))
    h['_kstrtol'] = h['kstrtol'] = kstrtol
    h['sscanf'] = sscanf
    h['strsep'] = strsep
    h['strlen'] = lambda e, a: len(e.cstr(a[0]))
    h['strcspn'] = lambda e, a: next((i for i, c in enumerate(e.cstr(a[0])) if c in e.cstr(a[1])), len(e.cstr(a[0])))
    h['strncmp'] = lambda e, a: (e.cstr(a[0])[:a[2]] > e.cstr(a[1])[:a[2]]) - (e.cstr(a[0])[:a[2]] < e.cstr(a[1])[:a[2]])
    h['__kmalloc'] = lambda e, a: e.alloc(bytes(a[0]))
    h['kstrdup'] = lambda e, a: e.alloc(e.cstr(a[0]) + b'\0')
    h['kfree'] = lambda e, a: 0
    h['__aeabi_idivmod'] = idivmod
    return h


ENABLES = {('0x1012', '0x69'), ('0x1011', '0x6f'), ('0x1013', '0x6a')}	# the blocks' check bits
FLAGS = ENABLES | {('0x1012', '0x59')}					# with the «only through the window» flags


def unordered_while_off(log, cuts):
    """The write log with each protection call's writes between two writes of a check register (the block off)
    as the sorted values they leave, and each run of writes to one flag register as its last."""
    out, bounds = [], cuts[1:] + [(None, len(log))]
    for (op, a), (_, b) in zip(cuts, bounds):
        part = log[a:b]
        if op not in ('protect', 'vpa', 'ext'):
            out += part
            continue
        runs = [w for i, w in enumerate(part) if not (w[:2] in FLAGS and i + 1 < len(part) and part[i + 1][:2] == w[:2])]
        marks = [i for i, w in enumerate(runs) if w[:2] in ENABLES]
        if len(marks) >= 2:
            lo, hi = marks[0], marks[-1]
            left = {w[:2]: w for w in runs[lo + 1:hi]}
            runs = runs[:lo + 1] + sorted(left.values()) + runs[hi:]
        out += runs
    return out


def log_level(fmt):
    """A log line's level: its KERN_ prefix, or 'default' for none (KERN_DEFAULT is the same)."""
    return chr(fmt[1]) if fmt[:1] == b'\x01' and fmt[1:2] != b'd' else 'default'


def u64(v):
    return [v & 0xffffffff, v >> 32]


def s32(v):
    v &= 0xffffffff
    return v - (1 << 32) if v & 0x80000000 else v


def run_case(args, name, case):
    out = []
    for vendor in (True, False):
        s = Side(vendor, args, case)
        res, cuts = [], []
        for st in case['steps']:
            cuts.append((st[0], len(s.hw.log)))
            try:
                res.append((st[0], s.step(*st)))
            except RuntimeError as err:
                res.append((st[0], 'error', str(err)))
                break
        out.append((res, unordered_while_off(s.hw.log, cuts), s.notes, s.logs if case.get('logs') else []))
    if 'decided' in case:
        return case['decided'](*out)
    (rv, lv, nv, gv), (ro, lo, no, go) = out
    diffs = []
    if rv != ro:
        diffs += [f'step {i} {a[0]}: stock {a[1:]} ours {b[1:]}' for i, (a, b) in enumerate(zip(rv, ro)) if a != b]
    if lv != lo:
        i = next((i for i, (a, b) in enumerate(zip(lv, lo)) if a != b), min(len(lv), len(lo)))
        diffs.append(f'writes differ from #{i}: stock {lv[i:i + 6]} ours {lo[i:i + 6]} (of {len(lv)} / {len(lo)})')
    if nv != no:
        diffs.append(f'notes: stock {nv} ours {no}')
    if gv != go:
        diffs.append(f'log lines (by level): stock {gv} ours {go}')
    return diffs


DRAM_256M = {(0x1012, 0x69): 0x8000}		# the DRAM size code the IPL leaves: 256 MiB
K = [0x70, 0x0F, 0x12, 0x11, 0x17, 0x13, 0x14, 0x04, 0x07, 0x02, 0x03]


def cases():
    c = {}
    c['init-empty'] = {'steps': [('call', 'MDrv_MIU_Init'), ('lists',), ('enables',)]}
    c['init-readback'] = {'regs': {(0x1012, 0x10): 0x0007, (0x1012, 0x17): 0x7085, (0x1012, 0x18): 0x0f12,
                                   (0x1011, 0x6E): 0x0010, (0x1013, 0x6C): 0x0003, (0x1013, 0x77): 0x2120},
                          'steps': [('call', 'MDrv_MIU_Init'), ('lists',), ('enables',)]}
    lo, hi = 0x20000000, 0x20000000 + 0x02000000
    for b in range(6):
        c[f'protect{b}'] = {'regs': DRAM_256M, 'logs': True, 'steps': [
            ('call', 'MDrv_MIU_Init'), ('protect', b, K, lo, hi, 1), ('lists',), ('enables',),
            ('protect', b, K, lo, hi, 0), ('lists',), ('enables',)]}
    c['protect-miu-addr'] = {'regs': DRAM_256M, 'steps': [('protect', 1, [0x31], 0x00100000, 0x00200000, 1)]}
    c['protect-bad'] = {'regs': DRAM_256M, 'logs': True, 'steps': [
        ('protect', 0, K, lo + 0x1000, hi, 1), ('protect', 0, K, lo, hi + 4, 1), ('protect', 0, K, hi, lo, 1),
        ('protect', 32, K, lo, hi, 1), ('protect', 0, K, 0xffffffff, hi, 1), ('protect', 0, K, lo, 0xffffffff, 1)]}
    c['protect-slots-run-out'] = {'regs': DRAM_256M, 'steps': [
        ('protect', 0, list(range(0x20, 0x30)), lo, hi, 1), ('protect', 1, [0x31, 0x32], lo, hi, 1), ('lists',),
        ('enables',), ('protect', 0, [], lo, hi, 0), ('protect', 1, [0x31, 0x32], lo, hi, 1), ('lists',)]}
    c['protect-shared-slots'] = {'regs': DRAM_256M, 'steps': [
        ('protect', 0, [0x20, 0x21], lo, hi, 1), ('protect', 2, [0x21, 0x22], hi, hi + 0x100000, 1),
        ('protect', 0, [0x20, 0x21], lo, hi, 0), ('lists',), ('enables',)]}
    c['protect-unknown-client'] = {'regs': DRAM_256M, 'steps': [('protect', 0, [0x45, 0x7f, 0x80], lo, hi, 1),
                                                                ('lists',)]}
    c['protect-client-above-7f'] = {'regs': DRAM_256M, 'steps': [
        ('call', 'MDrv_MMU_SetPageSize', 1), ('call', 'MDrv_MMU_SetRegion', 0, 1),
        ('protect', 0, [0x81, 0x31, 0xff], lo, hi, 1), ('protect', 16, [0x31, 0x1a5], lo, lo + 0x400000, 1),
        ('lists',)]}
    win = [('call', 'MDrv_MMU_SetPageSize', 1), ('call', 'MDrv_MMU_SetRegion', 0, 1)]
    for b in (16, 19, 20, 5):
        c[f'protect-window{b}'] = {'regs': DRAM_256M, 'logs': True, 'steps': win + [
            ('protect', b, [0x31, 0x2a], 0x20000000, 0x20400000, 1), ('lists',), ('enables',),
            ('protect', b, [0x31, 0x2a], 0x20000000, 0x20400000, 0), ('lists',)]}
    c['protect-window-region'] = {'regs': DRAM_256M, 'logs': True, 'steps': win + [
        ('protect', 16, [0x31], 0x30000000, 0x30400000, 1), ('protect', 0, [0x31], 0x30000000, 0x30400000, 1)]}
    for b in range(6):
        c[f'vpa{b}'] = {'regs': DRAM_256M, 'logs': True, 'steps': [
            ('vpa', b, lo, hi, 1),
            ('vpa', b, lo, hi, 0)]}
    c['vpa-bad'] = {'logs': True, 'steps': [('vpa', 0, lo + 4, hi, 1), ('vpa', 16, lo, hi, 1), ('vpa', 16, lo + 4, hi, 1),
                                            ('vpa', 7, lo, hi, 1), ('vpa', 7, hi, lo, 1), ('vpa', 2, 0xffffffff, hi, 1),
                                            ('vpa', 1, lo, 0xffffffff, 1)]}
    c['vpa-set-again'] = {'regs': {**DRAM_256M, (0x1012, 0x59): 0xf800}, 'steps': [
        ('vpa', 0, lo, hi, 1), ('vpa', 4, lo, hi, 1), ('vpa', 4, lo, hi, 0)]}
    for space, b in ((0, 0), (0, 4), (0, 5), (1, 16), (1, 19), (1, 20), (2, 0)):
        c[f'ext{space}-{b}'] = {'regs': DRAM_256M, 'steps': [
            ('protect', b, [0x31], lo, hi, 1), ('ext', space, [0x31], b, 1, 1, 1), ('lists',),
            ('ext', space, [0x31], b, 1, 0, 0), ('lists',), ('ext', space, [0x31], b, 0, 0, 1), ('lists',)]}
    c['ext-invert-again'] = {'regs': {**DRAM_256M, (0x1012, 0x69): 0x0f0f, (0x1013, 0x6A): 0x0f00}, 'steps': [
        ('ext', 0, [0x31], 2, 1, 1, 1), ('ext', 1, [0x31], 17, 1, 1, 1), ('ext', 0, [0x31], 2, 1, 1, 0)]}
    c['names'] = {'steps': [('name', 'MDrv_MIU_ClientIdToName', 1, i) for i in list(range(0x42)) + [0x6f, 0x70, 0x73,
                  0x74, 0x80, 0x100]] + [('name', 'MDrv_MIU_ClientIdToName', 0, 1),
                                         ('name', 'clientId_KernelProtectToName', 1, 0x25)]}
    for code in (0, 5, 8, 0xb):
        c[f'dram-size{code}'] = {'regs': {(0x1012, 0x69): code << 12},
                                 'steps': [('call', 'MDrv_MIU_ProtectDramSize'), ('info',)]}
    c['info'] = {'regs': {**DRAM_256M, (0x1010, 0x18): 0x5555, (0x1010, 0x19): 0x0030, (0x1031, 0x03): 0x0144,
                                            (0x1012, 0x01): 0x0109, (0x1010, 0x14): 0x8000},
                 'steps': [('info',), ('call', 'MDrv_MIU_Info', 0)]}
    c['hit-none'] = {'steps': [('hit',)]}
    c['hit-miu'] = {'regs': {(0x1012, 0x6F): 0x3150, (0x1012, 0x6D): 0x1234, (0x1012, 0x6E): 0x0001},
                    'steps': [('hit',)]}
    c['hit-vcodec'] = {'regs': {(0x1012, 0x6F): 0x2030, (0x1012, 0x6D): 0x0040}, 'steps': [('hit',)]}
    c['hit-window'] = {'regs': {(0x1013, 0x6F): 0x2a70, (0x1013, 0x75): 0x0800, (0x1013, 0x76): 0x0002},
                       'steps': [('hit',)]}
    c['hit-both'] = {'regs': {(0x1013, 0x6F): 0x2a70, (0x1013, 0x75): 0x0800, (0x1012, 0x6F): 0x3150,
                              (0x1012, 0x6D): 0x0010}, 'steps': [('hit',)]}
    c['mmu-base'] = {'steps': [('base',)]}
    for mode in range(4):
        c[f'mmu-page{mode}'] = {'regs': {(0x1013, 0x50): 0xffff}, 'steps': [
            ('call', 'MDrv_MMU_SetPageSize', mode), ('call', 'MDrv_MMU_SetRegion', 1, 3),
            ('call', 'MDrv_MMU_SetRegion', 8, 0), ('call', 'MDrv_MMU_SetRegion', 0, 32)]}
    c['mmu-map'] = {'steps': [('call', 'MDrv_MMU_Map', 5, 0x123), ('call', 'MDrv_MMU_MapQuery', 5),
                              ('call', 'MDrv_MMU_UnMap', 5), ('call', 'MDrv_MMU_MapQuery', 5),
                              ('call', 'MDrv_MMU_Map', 1024, 1), ('call', 'MDrv_MMU_Map', 1, 1024),
                              ('call', 'MDrv_MMU_UnMap', 1024), ('call', 'MDrv_MMU_MapQuery', 1024)]}
    c['mmu-enable'] = {'regs': {(0x1013, 0x59): 0x0015}, 'steps': [('call', 'MDrv_MMU_Enable', 1),
                                                                   ('call', 'MDrv_MMU_Enable', 0)]}
    c['mmu-reset'] = {'regs': {(0x1013, 0x50): 0x0083}, 'steps': [('call', 'MDrv_MMU_Reset')]}
    c['mmu-reset-hangs'] = {'regs': {(0x1013, 0x50): 0x0083}, 'mmu_ready': False, 'logs': True,
                            'steps': [('call', 'MDrv_MMU_Reset')]}
    for name, irq in (('collision', 0x0040), ('bad-read', 0x0080), ('bad-write', 0x0300), ('all', 0x03c0),
                      ('none', 0)):
        regs = {(0x1013, 0x59): irq, (0x1013, 0x5A): 0x0111, (0x1013, 0x5C): 0x0222, (0x1013, 0x5D): 0x00b1}
        c[f'fault-{name}'] = {'regs': regs, 'steps': [('fault', 1)]}
    c['fault-no-handler'] = {'regs': {(0x1013, 0x59): 0x0080}, 'steps': [('fault', 0)]}
    arb_cases(c)
    return c


ARB, BW = 1, 0		# the devices in the order their files come: miu0, miu_arb0
ARB_FILES = ('client', 'group', 'group_burst', 'group_member_burst', 'client_nolimit', 'client_max_mbr_serv_idx',
             'client_priority', 'client_flowctrl', 'dump')


def arb(*steps):
    return [('nodes',)] + [(op, ARB, *rest) for op, *rest in steps]


def show_all():
    return [('show', f) for f in ARB_FILES]


def serv_idx_over(stock, ours):
    """Defect of stock, fixed: an index above 3 runs into the next client's bits there; ours refuses it."""
    texts = [[v[1] for op, v in side[0] if op == 'show'] for side in (stock, ours)]
    nodes = [sum(1 for w in side[1]) for side in (stock, ours)]
    want = (['Client 7 max member service index: 0\n', 'Client 6 max member service index: 3\n',
             'Client 7 max member service index: 1\n'],
            ['Client 7 max member service index: 0\n', 'Client 6 max member service index: 0\n',
             'Client 7 max member service index: 0\n'])
    diffs = [f'{who}: shows {t}, expected {w}' for who, t, w in zip(('stock', 'ours'), texts, want) if t != w]
    if nodes[1] != nodes[0] - 1:
        diffs.append(f'writes: stock {nodes[0]}, ours {nodes[1]} (ours one fewer expected)')
    return diffs


def arb_cases(c):
    c['nodes-policy'] = {'steps': [('nodes',)]}
    c['nodes-policy-over'] = {'regs': {(0x1012, 0x20 + i): 0x5a5a for i in range(0x40)} | {
        (0x1013, 0x30 + i): 0xa5a5 for i in range(0x10)} | {(0x1012, 0x7F): 0x0123}, 'steps': [('nodes',)]}
    c['arb-defaults'] = {'steps': arb(*show_all())}
    c['arb-pick'] = {'steps': arb(('store', 'client', '33'), ('show', 'client'), ('store', 'client', '21'),
                                  ('store', 'client', '64'), ('store', 'client', 'abc'), ('show', 'client'),
                                  ('store', 'client', '63\n'), ('show', 'client'), ('store', 'group', '2'),
                                  ('show', 'group'), ('store', 'group', '4'), ('show', 'group'),
                                  ('store', 'group', '3'), ('show', 'group'))}
    c['arb-burst'] = {'steps': arb(('store', 'group', '1'), ('store', 'group_burst', '48'), ('show', 'group_burst'),
                                   ('store', 'group_burst', '0'), ('show', 'group_burst'),
                                   ('store', 'group_burst', '300'), ('show', 'group_burst'), ('show', 'dump'))}
    steps = [('store', 'group', '3')]
    for t in ('0 24', '1 32', '2 40', '3 50', '4 9', '1 0', '2', '0,300', '1;;7', ''):
        steps += [('store', 'group_member_burst', t), ('show', 'group_member_burst')]
    c['arb-member-burst'] = {'steps': arb(*steps, ('show', 'dump'))}
    c['arb-nolimit'] = {'steps': arb(('store', 'client', '60'), ('store', 'client_nolimit', '1'),
                                     ('show', 'client_nolimit'), ('store', 'client_nolimit', '0'),
                                     ('show', 'client_nolimit'), ('store', 'group', '3'),
                                     ('store', 'group_member_burst', '0 0'), ('store', 'client_nolimit', '1'),
                                     ('show', 'client_nolimit'), ('store', 'client_nolimit', '0'))}
    steps = []
    for cl, idx in (('61', '3'), ('57', '2'), ('57', '0'), ('6', '1'), ('15', '1'), ('8', '3')):
        steps += [('store', 'client', cl), ('store', 'client_max_mbr_serv_idx', idx),
                  ('show', 'client_max_mbr_serv_idx'), ('show', 'client_nolimit')]
    c['arb-serv-idx'] = {'steps': arb(*steps, ('show', 'dump'))}
    c['arb-serv-idx-over'] = {'steps': arb(('store', 'client', '7'), ('show', 'client_max_mbr_serv_idx'),
                                           ('store', 'client', '6'), ('store', 'client_max_mbr_serv_idx', '7'),
                                           ('show', 'client_max_mbr_serv_idx'), ('store', 'client', '7'),
                                           ('show', 'client_max_mbr_serv_idx')), 'decided': serv_idx_over}
    c['arb-priority'] = {'steps': arb(('store', 'client', '17'), ('store', 'client_priority', '1'),
                                      ('show', 'client_priority'), ('store', 'client_priority', '0'),
                                      ('show', 'client_priority'), ('store', 'client', '33'),
                                      ('store', 'client_priority', '5'), ('show', 'client_priority'))}
    steps = [('show', 'client_flowctrl')]
    for cl, t in (('34', '1 64'), ('35', '1 64'), ('36', '1 32'), ('37', '1 16'), ('35', '1 16'), ('34', '0'),
                  ('36', '1 32'), ('0', '1 5'), ('39', '1 5'), ('38', '1'), ('38', '1 0'), ('38', '1 300'),
                  ('38', '1,,5'), ('38', '0 7'), ('2', '1 8'), ('2', '1;9'), ('34', '1 255')):
        steps += [('store', 'client', cl), ('store', 'client_flowctrl', t), ('show', 'client_flowctrl')]
    c['arb-flow'] = {'steps': arb(*steps, ('show', 'dump'))}
    c['arb-dump'] = {'steps': arb(('show', 'dump'), ('store', 'dump', '1'), ('show', 'dump'), ('store', 'dump', '2'),
                                  ('show', 'dump'), ('store', 'dump', '0'))
                     + [('poke', 0x1012, 0x7F, 0x0100), ('show', ARB, 'dump'), ('poke', 0x1012, 0x7F, 0),
                        ('show', ARB, 'dump'), ('poke', 0x1012, 0x30, 0x810E), ('poke', 0x1012, 0x3E, 0x0005),
                        ('poke', 0x1013, 0x36, 0x00E4), ('poke', 0x1012, 0x3B, 0x2077), ('show', ARB, 'dump')]}
    bw = [('nodes',)]
    c['bw-list'] = {'steps': bw + [('show', BW, 'monitor_client_enable'), ('store', BW, 'monitor_client_disable', 'all'),
                                   ('store', BW, 'monitor_client_enable', '1,2;17 70 abc 66 21 -3 67\n'),
                                   ('show', BW, 'monitor_client_enable'),
                                   ('store', BW, 'monitor_client_enable', 'all'),
                                   ('store', BW, 'monitor_client_disable', '0,,5'),
                                   ('show', BW, 'monitor_client_disable')]}
    c['bw-duration'] = {'steps': bw + [('show', BW, 'monitor_set_duration_ms'),
                                       ('store', BW, 'monitor_set_duration_ms', '100'),
                                       ('show', BW, 'monitor_set_duration_ms')]}
    for name, v in (('', 0x0123), ('-zero', 0), ('-negative', 0x8123), ('-full', 0x03ff)):
        c['bw-measure' + name] = {'regs': {(0x1012, 0x0E): v}, 'logs': True, 'steps': bw + [
            ('store', BW, 'monitor_set_duration_ms', '20'), ('store', BW, 'monitor_client_enable', '5,17,66,64'),
            ('store', BW, 'measure_all', '0'), ('show', BW, 'measure_all'), ('store', BW, 'measure_all', '1'),
            ('show', BW, 'measure_all')]}
    for name, regs in (('', {(0x1010, 0x18): 0x5555, (0x1010, 0x19): 0x0030, (0x1031, 0x03): 0x0144,
                             (0x1012, 0x01): 0x0109, (0x1010, 0x14): 0x8000, (0x1012, 0x69): 0x8000}),
                       ('-ddr2', {(0x1010, 0x18): 0x1000, (0x1031, 0x03): 0x0360, (0x1012, 0x01): 0x020e,
                                  (0x1012, 0x69): 0xb000, (0x1010, 0x14): 0x4000}),
                       ('-empty', {})):
        c['dram-info' + name] = {'regs': regs, 'steps': bw + [('show', BW, 'dram_info')]}
    c['suspend-resume'] = {'steps': [('nodes',), ('poke', 0x1012, 0x69, 0x8abc), ('suspend',),
                                     ('poke', 0x1012, 0x69, 0x0123), ('poke', 0x1012, 0x20, 0), ('poke', 0x1013, 0x30, 0),
                                     ('resume',)]}
    for name, steps in (('on', [('bist', 1, 50)]), ('off', [('bist', 0, 0)]), ('on-off', [('bist', 1, 98), ('bist', 0, 3)]),
                        ('bad', [('bist', 1, 99), ('bist', 1, -1), ('bist', 0, 99)])):
        c['bist-' + name] = {'regs': {(0x1012, 0x20): 0xffff, (0x1012, 0x69): 0x8fff, (0x1012, 0x7F): 0x9000},
                             'steps': steps}
    c['client-switch'] = {'regs': {(0x1012, 0x7F): 0x9123}, 'steps': [
        ('call', 'msys_miu_client_switch', 1), ('call', 'msys_miu_client_switch', 0),
        ('call', 'msys_miu_client_switch', 2), ('call', 'msys_miu_client_switch', -1)]}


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
        fns = sorted({n for a, t, n in (k[:3] for k in ks)
                      if t in 'tT' and any(lo <= int(a, 16) < hi for lo, hi in STOCK)})
        missed = [n for n in fns if n not in args.cover]
        print(f'stock functions reached: {len(fns) - len(missed)} of {len(fns)}; not reached: {" ".join(missed)}')
    sys.exit(1 if fails else 0)


if __name__ == '__main__':
    main()

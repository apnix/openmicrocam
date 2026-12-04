#!/usr/bin/env python3
"""Reusable Unicorn emulator harness for comparing microcam-mhal blocks against vendor mhal.ko.

Built on koload.py so each mhal block test (tools/cam/test/mhal_<block>_compare.py) can supply
its own MMIO windows, register read/write hooks, DT overrides, and extra kernel stubs without
editing this file or koload.py.

Deferred events: request_threaded_irq / CamOsIrqRequest and queue_work_on record handlers
without running them inline. Tests trigger them explicitly via env.fire_irq(irq) and
env.run_work() so waits, timeouts, and DMA ordering are exercised faithfully. A handler fired so, or
a call made through env.call_in_irq(), runs in interrupt context: each call it makes that may sleep
(SLEEPING_CALLS) is recorded in env.irq_sleeps; one made while a spinlock is held (SPIN_LOCKS), in env.lock_sleeps.

Caches relocated ELF images in memory per (path, mtime, size) while still creating a fresh
isolated Unicorn VM, heap, stack, and MMIO regions for every MhalEmu instance.

usage (as a library):
  from mhal_emu import MhalEmu
  env = MhalEmu(ko_path, extra_mmio=[(0x18000000, 0x800000, 0x18000000)])
  env.on_mmio_read(addr, callback)
  ret = env.call('MDRV_IPU_Init', [cfg_ptr])
"""
import collections
import os
import re
import struct
import subprocess
import sys

from elftools.elf.elffile import ELFFile
from elftools.elf.relocation import RelocationSection
from unicorn import (
    UC_ARCH_ARM, UC_MODE_THUMB, UC_HOOK_CODE,
    UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE, Uc,
)
from unicorn.arm_const import UC_ARM_REG_C1_C0_2, UC_ARM_REG_C13_C0_3, UC_ARM_REG_FPEXC, UC_ARM_REG_LR, UC_ARM_REG_SP

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)
from koload import Ko, IMAGE, STUBS_SZ, STACK, STACK_SZ, HEAP, HEAP_SZ, RET  # noqa: E402
import klayout  # noqa: E402

RIU_PHYS = 0x1F000000
RIU_VA = 0xFD000000
RIU_SIZE = 0x00800000

MIU0_PHYS_BASE = 0x20000000

# Linux 4.9.227 ARMv7 struct resource (PHYS_ADDR_T_64BIT=y)
OFF_RES_START = 0
OFF_RES_END = 8
OFF_RES_NAME = 16
OFF_RES_FLAGS = 20

# struct miscdevice (4.9.227 ARMv7): minor(4), name(4), fops(4), list(8), parent(4)
OFF_MISC_MINOR = 0
OFF_MISC_NAME = 4
OFF_MISC_FOPS = 8
OFF_MISC_PARENT = 20

# Default board media DT nodes (from mhal-core.md §7 / board.dts).
DEFAULT_BOARD_DT = {
    'isp': {'status': 'ok', 'io_phy_addr': [0x1F000000], 'banks': [0x1302],
            'interrupts': [0x39], 'clocks': ['CLK_isp'], 'clock-frequency-index': [5]},
    'sstar,csi': {'status': 'ok', 'io_phy_addr': [0x1F000000],
                  'banks': [0x153b, 0x153c, 0x153d, 0x1543, 0x1544, 0x1545,
                            0x1538, 0x1539, 0x153a, 0x1540, 0x1541, 0x1542,
                            0x1038, 0x153e, 0x1546],
                  'interrupts': [0x41],
                  'csi_sr0_lane_num': [4], 'csi_sr1_lane_num': [2],
                  'csi_sr2_lane_num': [2], 'csi_sr3_lane_num': [2],
                  'csi_sr0_lane_select': [2, 4, 3, 1, 0],
                  'csi_sr0_lane_pn_swap': [1, 1, 1, 1, 1]},
    'sstar,vif': {'status': 'ok', 'interrupts': [0x59],
                  'clocks': ['CLK_sr00_mclk', 'CLK_sr01_mclk', 'CLK_sr1_mclk'],
                  'vif_sr0_mipi_mode': [1], 'vif_sr0_mipi_ctrl_mode': [1],
                  'vif_sr0_mclk_37p125': [1], 'vif_sr1_mclk_37p125': [1],
                  'vif_sr2_mclk_37p125': [1],
                  # 7.3's pad states: one sr<pad>-<bus> for each sensor pad and bus the stock sets pads for
                  'pinctrl-names': [f'sr{pad}-{bus}' for pad in range(4) for bus in ('mipi', 'bt656')] +
                  [f'sr{pad}-{bus}' for pad in range(2) for bus in ('parallel', 'bt1120')]},
    'sstar,sensorif': {'status': 'ok',
                       'sensorif_grp0_i2c': [1], 'sensorif_grp1_i2c': [2],
                       'sensorif_grp2_i2c': [1], 'sensorif_grp3_i2c': [2]},
    'sstar,ispscl': {'status': 'ok', 'interrupts': [0x71]},
    'sstar,ispmid': {'status': 'ok'},
    'sstar,venc': {'status': 'ok', 'interrupts': [0x35],
                   'clocks': ['CLK_vhe', 'CLK_mfe', 'CLK_ven_axi']},
    'sstar,cedric-jpe': {'status': 'ok', 'reg': [(0x1F2C4000, 0x100)],
                         'interrupts': [0x3D], 'clocks': ['CKG_jpe']},
    'sstar,njpd': {'status': 'ok', 'reg': [(0x1F2C4400, 0x100)],
                   'EOI': [0], 'interrupts': [0x4C], 'clocks': ['CKG_jpd']},
    'sstar,ge0': {'status': 'ok', 'interrupts': [0x76], 'clocks': ['CKG_ge']},
    'sstar,ldc': {'status': 'ok', 'reg': [(0x1F25E000, 0x100), (0x1F25E200, 0x100)],
                  'interrupts': [0x4B], 'clocks': ['CLK_ldcfeye']},
    'sigmastar,vpe': {'status': 'ok', 'interrupts': [0x34, 0x5A, 0x5B, 0x5F],
                      'clocks': ['CLK_fclk1']},
    'sstar,dip': {'status': 'ok', 'interrupts': [0x5F], 'clocks': ['CLK_fclk1']},
    'sstar,disp': {'status': 'ok', 'interrupts': [0x63, 0x67, 0x64, 0x68, 0x6A, 0x6C],
                   'clocks': ['CLK_mop0', 'CLK_mop1', 'CLK_disp_432', 'CLK_disp_216']},
    'sstar,hdmitx': {'status': 'ok', 'clocks': ['CLK_disp_432'],
                     'i2c_id': [0], 'hpd_gpio': [0x83], 'i2c_sw': [1],
                     'i2c_sda_gpio': [0x84], 'i2c_scl_gpio': [0x85]},
    'sstar,pnl': {'status': 'ok'},
    'sstar,mipitx': {'status': 'ok', 'interrupts': [0x56], 'clocks': ['CLK_mipi_tx_csi']},
    'sigmastar,gop': {'status': 'ok', 'clocks': ['CLK_gop', 'CLK_fclk1', 'CLK_ldcfeye']},
    'sstar,audio': {'status': 'ok', 'interrupts': [0x4A], 'clocks': ['CLK_bach']},
    'sstar,dla': {'status': 'ok', 'interrupts': [0x55]},
}
for _i in range(8):
    DEFAULT_BOARD_DT[f'sstar,cmdq{_i}'] = {
        'status': 'ok', 'clocks': ['CLK_mcu'],
        'interrupts': [0x31 if _i < 4 else 0x77],
    }

# 7.3: the clock generator (bank 1038) is the clock framework's; its driver and our device tree say which field is
# which clock and which node takes which clock.
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
CLOCK_BANK = 0x1038
CLOCK_DRIVER = os.path.join(REPO, 'kernel/src/drivers/clk/mstar/clk-mercury6.c')
CAMERA_DTS = os.path.join(REPO, 'kernel/camera.dts')
PLATFORM_SPEC = os.path.join(REPO, 'docs/firmware/components/kernel-platform.md')
_SEL_RE = re.compile(r'SEL\((\w+), "(\w+)", MAIN, (0x[0-9a-fA-F]+), (-?\d+), (\d+), (-?\d+), -?\d+, (\w+),')
_clock_tables = {}


def clock_fields():
    """The generator's clocks as 7.3's clock driver lays them out: name -> (register, source shift or -1, source
    width, stop bit or -1); and the driver's id -> name."""
    if not _clock_tables:
        text = open(CLOCK_DRIVER).read()
        rates = {n: int(r) for n, r in re.findall(r'\{ MERCURY6_CLK_\w+, "(\w+)", (\d+) \}', text)}
        for n, parent, div in re.findall(r'\{ MERCURY6_CLK_\w+, "(\w+)", "(\w+)", (\d+) \}', text):
            rates[n] = rates.get(parent, 0) // int(div)
        lists = {}
        for list_name, body in re.findall(r'static const char \*const (\w+)\[\] = \{([^}]*)\};', text):
            pos, srcs = 0, {}
            for item in body.split(','):
                at = re.match(r'\s*\[(\d+)\]\s*=', item)
                pos = int(at[1]) if at else pos
                if '"' in item:
                    srcs[pos] = re.findall(r'"(\w+)"', item)[0]
                    pos += 1
            lists[list_name] = srcs
        fields, names, sources = {}, {}, {}
        for cid, name, reg, shift, width, stop, src in _SEL_RE.findall(text):
            fields[name] = (int(reg, 16), int(shift), int(width), int(stop))
            names[cid] = name
            sources[name] = {i: rates.get(n, 0) for i, n in lists.get(src, {}).items()}
        _clock_tables['fields'], _clock_tables['ids'], _clock_tables['sources'] = fields, names, sources
    return _clock_tables['fields']


def stock_started_clocks():
    """The generator clocks the stock 4.9 board starts at boot (auto-enable in its DT; the specification's table of
    composite clocks): its clock driver holds one count of each."""
    if 'auto' not in _clock_tables:
        rows = re.findall(r'^\| `(\w+)` \| 1038\.[0-9a-f]+ \|.*\| ([^|]*) \|$', open(PLATFORM_SPEC).read(), re.M)
        _clock_tables['auto'] = {name for name, flags in rows if 'auto' in flags}
    return _clock_tables['auto']


def clock_sources(name):
    """A generator clock's sources: position -> rate, as the clock driver wires them (the stock board's DT has the
    same fixed rates)."""
    clock_fields()
    return dict(_clock_tables['sources'].get(name, {}))


def clock_source_by_rate(name, rate):
    """The source position the clock driver chooses for a rate: the fastest wired source not above it, else None."""
    clock_fields()
    best = None
    for i, r in _clock_tables['sources'].get(name, {}).items():
        if 0 < r <= rate and (best is None or r > best[1]):
            best = (i, r)
    return best and best[0]


def camera_dts_clocks():
    """Each node of camera.dts that takes clocks: compatible -> (the clocks' names in the driver, by position, None
    for an empty one; its clock-names, or None)."""
    if 'dts' not in _clock_tables:
        clock_fields()
        nodes, props = {}, {}
        for line in open(CAMERA_DTS).read().replace('\n\t\t\t', ' ').splitlines():
            line = line.strip()
            if line.endswith('{'):
                props = {}
            elif line.startswith(('compatible =', 'clocks =', 'clock-names =')):
                key, _, value = line.partition(' = ')
                props[key] = value
            elif line == '};' and 'compatible' in props and 'clocks' in props:
                ids = [_clock_tables['ids'].get(m) if m else None
                       for m in re.findall(r'<(?:&clkgen MERCURY6_CLK_(\w+)|0)>', props['clocks'])]
                names = re.findall(r'"([^"]+)"', props.get('clock-names', '')) or None
                nodes[re.findall(r'"([^"]+)"', props['compatible'])[0]] = (ids, names)
        _clock_tables['dts'] = nodes
    return _clock_tables['dts']

FMT_RE = re.compile(r'%(?P<flags>[-+#0 ]*)(?P<width>\d*|\*)(?:\.(?P<prec>\d*|\*))?(?P<len>ll|l|h|hh|z)?(?P<spec>[diuxXpsSc%])')

# Cached relocated ELF image snapshots for fast isolated MhalEmu instantiation.
_KO_SNAP_CACHE = {}


# kernel and CamOs calls that may sleep: never allowed in an interrupt handler
SLEEPING_CALLS = ('mutex_lock', 'CamOsMutexLock', 'msleep', 'CamOsMsSleep', 'CamOsUsSleep', 'usleep_range',
                  'CamOsTsemDown', 'CamOsTsemTimedDown', 'down_timeout', 'vzalloc')
# spinlock calls: each pair is (take, release); between them the caller is atomic and must not sleep
SPIN_LOCKS = (('_raw_spin_lock', '_raw_spin_unlock'), ('_raw_spin_lock_irqsave', '_raw_spin_unlock_irqrestore'),
              ('CamOsSpinLock', 'CamOsSpinUnlock'), ('CamOsSpinLockIrqSave', 'CamOsSpinUnlockIrqRestore'))


def s32(v):
    v &= 0xFFFFFFFF
    return v - 0x100000000 if v & 0x80000000 else v


def clock_levels(stock, ours, marks):
    """7.3: one step's clocks as levels, name -> (source while it runs, else None; whether it runs), stock's and ours,
    as each side's generator registers hold them: the clocks whose level either side changed. A generator register
    ours wrote itself, not through the clock driver, is in ours' as 'written'. marks: (stock.clock_mark(),
    ours.clock_mark()) before the step."""
    names = sorted(set(stock.clocks_changed(marks[0])) | set(ours.clocks_changed(marks[1])))
    want = {n: stock.clock_level(n) for n in names}
    got = {n: ours.clock_level(n) for n in names}
    written = sorted({reg for reg, _, own in ours.gen_writes[marks[1][0]:] if own})
    if written:
        got['written'] = written
    return want, got


def clock_level(name, value):
    """A clock as its generator register's value holds it: (its source while it runs, else None; whether it runs)."""
    reg, shift, width, stop = clock_fields()[name]
    running = stop < 0 or not value >> stop & 1
    return (value >> shift & (1 << width) - 1 if shift >= 0 else 0) if running else None, running


def riu_va(bank, reg16, byte_off=0):
    return RIU_VA + (bank << 9) + (reg16 << 2) + byte_off


def fmt_c(ko, fmt_addr, reg_args):
    """Minimal ARM EABI printf formatter for printk / CamOsPrintf / sprintf / snprintf."""
    fmt = ko.cstr(fmt_addr).decode('latin1')
    out = []
    pos = 0
    ai = 0
    first = 4 - len(reg_args)   # the register reg_args[0] came in: reg_args is the tail of r0..r3

    def next_u32():
        nonlocal ai
        if ai < len(reg_args):
            v = reg_args[ai]
        else:
            v = ko.stack_arg(ai - len(reg_args))
        ai += 1
        return v & 0xFFFFFFFF

    def next_u64():
        nonlocal ai
        if (first + ai) & 1:    # a u64 starts at an even register (r0..r3), and so on the stack after them
            ai += 1
        lo = next_u32()
        hi = next_u32()
        return lo | (hi << 32)

    for m in FMT_RE.finditer(fmt):
        out.append(fmt[pos:m.start()])
        spec = m.group('spec')
        flags = m.group('flags')
        width = m.group('width')
        length = m.group('len') or ''
        if spec == '%':
            out.append('%')
            pos = m.end()
            continue
        w = next_u32() if width == '*' else (int(width) if width else 0)
        z = '0' if '0' in flags else ''
        if spec == 's':
            p = next_u32()
            s = ko.cstr(p).decode('latin1') if p else '(null)'
            s = s.ljust(w) if '-' in flags else s.rjust(w)
        elif spec == 'c':
            s = chr(next_u32() & 0xFF)
        elif spec in ('d', 'i'):
            if length == 'll':
                v = next_u64()
                if v & (1 << 63):
                    v -= 1 << 64
            else:
                v = s32(next_u32())
            s = f'{v:{z}{w}d}' if w else str(v)
        elif spec == 'u':
            v = next_u64() if length == 'll' else next_u32()
            s = f'{v:{z}{w}d}' if w else str(v)
        elif spec in ('x', 'X'):
            v = next_u64() if length == 'll' else next_u32()
            pre = ('0' + spec) if '#' in flags else ''     # the kernel's %#x: 0x also before a 0
            s = pre + f'{v:{z}{max(w - len(pre), 0)}{spec}}' if z and w else (pre + f'{v:{spec}}').rjust(w)
        elif spec == 'p':
            v = next_u32()
            s = f'{v:08x}'
        else:
            s = m.group(0)
        out.append(s)
        pos = m.end()
    out.append(fmt[pos:])
    return ''.join(out)


def elf_section_bounds(ko_path):
    """Return {sec_name: (va_start, va_end, sh_size)} matching koload.py's section layout."""
    bounds = {}
    at = IMAGE
    with open(ko_path, 'rb') as f:
        elf = ELFFile(f)
        for s in elf.iter_sections():
            if s['sh_flags'] & 2 and s['sh_size']:
                al = max(s['sh_addralign'], 4)
                at = (at + al - 1) & ~(al - 1)
                bounds[s.name] = (at, at + s['sh_size'], s['sh_size'])
                at += s['sh_size']
    return bounds


def read_elf_exports(ko_path):
    """Return {export_name: (target_sec_name, target_offset)} from __ksymtab and ___ksymtab+*."""
    out = {}
    step = klayout.load(str(ko_path), 'mhal')['KSYM_SIZE']
    with open(ko_path, 'rb') as f:
        elf = ELFFile(f)
        symtab = elf.get_section_by_name('.symtab')
        if not symtab:
            return out
        syms = list(symtab.iter_symbols())
        for sec in elf.iter_sections():
            sn = sec.name
            if not (sn in ('__ksymtab', '__ksymtab_gpl') or sn.startswith(('___ksymtab+', '___ksymtab_gpl+'))):
                continue
            rsec = elf.get_section_by_name('.rel' + sn)
            if not rsec or not isinstance(rsec, RelocationSection):
                continue
            data = sec.data()
            by_off = {r['r_offset']: r for r in rsec.iter_relocations()}
            for off in range(0, len(data), step):
                vr = by_off.get(off)
                nr = by_off.get(off + 4)
                if not vr or not nr:
                    continue
                nsy = syms[nr['r_info_sym']]
                nsec = elf.get_section(nsy['st_shndx']).data()
                nadd = struct.unpack_from('<I', data, off + 4)[0]
                start = nsy['st_value'] + nadd
                end = nsec.index(0, start)
                name = nsec[start:end].decode('latin1')

                vsy = syms[vr['r_info_sym']]
                vadd = struct.unpack_from('<I', data, off)[0]
                vsec = elf.get_section(vsy['st_shndx']).name if isinstance(vsy['st_shndx'], int) else str(vsy['st_shndx'])
                voff = (vsy['st_value'] + vadd) & ~1
                out[name] = (vsec, voff)
    return out


def read_elf_params(ko_path):
    """Parse __param entries from ko_path -> {name: {perm, level, flags, ops, default}}."""
    out = {}
    with open(ko_path, 'rb') as f:
        elf = ELFFile(f)
        psec = elf.get_section_by_name('__param')
        if not psec or psec.data_size == 0:
            return out
        prel = elf.get_section_by_name('.rel__param')
        syms = list(elf.get_section_by_name('.symtab').iter_symbols())
        by_off = collections.defaultdict(list)
        if prel:
            for r in prel.iter_relocations():
                by_off[r['r_offset']].append(r)
        pdata = psec.data()
        for off in range(0, len(pdata), 20):
            nadd, _, _, perm, lvl, fl, aadd = struct.unpack_from('<IIIHbBI', pdata, off)
            nr = by_off[off][0]
            nsy = syms[nr['r_info_sym']]
            nsec = elf.get_section(nsy['st_shndx']).data()
            ns = nsy['st_value'] + nadd
            pname = nsec[ns:nsec.index(0, ns)].decode('latin1')

            ops_name = syms[by_off[off + 8][0]['r_info_sym']].name if by_off.get(off + 8) else None
            default_val = None
            if by_off.get(off + 16):
                ar = by_off[off + 16][0]
                asy = syms[ar['r_info_sym']]
                asec = elf.get_section(asy['st_shndx'])
                aoff = asy['st_value'] + aadd
                if asec['sh_type'] == 'SHT_NOBITS':
                    default_val = '' if ops_name in ('param_ops_string', 'param_ops_charp') else 0
                else:
                    ab = asec.data()
                    if ops_name == 'param_ops_int':
                        default_val = struct.unpack_from('<i', ab, aoff)[0]
                    elif ops_name in ('param_ops_uint', 'param_ops_ulong'):
                        default_val = struct.unpack_from('<I', ab, aoff)[0]
                    elif ops_name == 'param_ops_ushort':
                        default_val = struct.unpack_from('<H', ab, aoff)[0]
                    elif ops_name == 'param_ops_string':
                        maxlen = struct.unpack_from('<I', ab, aoff)[0]
                        rsec = elf.get_section_by_name('.rel' + asec.name)
                        sval = ''
                        if rsec:
                            for rr in rsec.iter_relocations():
                                if rr['r_offset'] == aoff + 4:
                                    ssy = syms[rr['r_info_sym']]
                                    ssec = elf.get_section(ssy['st_shndx'])
                                    if ssec['sh_type'] != 'SHT_NOBITS':
                                        sb = ssec.data()
                                        sadd = struct.unpack_from('<I', ab, aoff + 4)[0]
                                        st = ssy['st_value'] + sadd
                                        sval = sb[st:sb.index(0, st)].decode('latin1')
                                    break
                        default_val = (maxlen, sval)
                    elif ops_name == 'param_ops_charp':
                        rsec = elf.get_section_by_name('.rel' + asec.name)
                        sval = None
                        if rsec:
                            for rr in rsec.iter_relocations():
                                if rr['r_offset'] == aoff:
                                    ssy = syms[rr['r_info_sym']]
                                    ssec = elf.get_section(ssy['st_shndx'])
                                    sb = ssec.data()
                                    sadd = struct.unpack_from('<I', ab, aoff)[0]
                                    st = ssy['st_value'] + sadd
                                    sval = sb[st:sb.index(0, st)].decode('latin1')
                                    break
                        default_val = sval
            out[pname] = {
                'perm': perm, 'level': lvl, 'flags': fl,
                'ops': ops_name, 'default': default_val,
            }
    return out


def _vermagic(ko_path):
    """The kernel release a module was built for (its .modinfo vermagic), '' if none."""
    with open(ko_path, 'rb') as f:
        sec = ELFFile(f).get_section_by_name('.modinfo')
        info = sec.data() if sec else b''
    m = re.search(rb'vermagic=(\S+)', info)
    return m.group(1).decode() if m else ''


def _instantiate_ko_cached(ko_path, handlers, data):
    """Clone a cached relocated ELF snapshot into a brand-new isolated Ko / Uc instance."""
    st = os.stat(ko_path)
    data_key = tuple(sorted((k, bytes(v) if not isinstance(v, int) else v) for k, v in data.items()))
    key = (os.path.realpath(ko_path), st.st_mtime_ns, st.st_size, data_key)
    snap = _KO_SNAP_CACHE.get(key)
    if snap is None:
        base_ko = Ko(ko_path, handlers, data=data)
        img_bytes = bytes(base_ko.u.mem_read(IMAGE, base_ko.stubs - IMAGE))
        heap_used = base_ko.hp - HEAP
        heap_bytes = bytes(base_ko.u.mem_read(HEAP, heap_used)) if heap_used else b''
        snap = {
            'img': img_bytes,
            'heap_init': heap_bytes,
            'hp': base_ko.hp,
            'stubs': base_ko.stubs,
            'next_stub': base_ko._next_stub,
            'syms': dict(base_ko.syms),
            'imports': dict(base_ko.imports),
            'exports': read_elf_exports(ko_path),
        }
        _KO_SNAP_CACHE[key] = snap
        return base_ko, snap['exports']

    ko = object.__new__(Ko)
    ko.h = handlers
    ko.u = u = Uc(UC_ARCH_ARM, UC_MODE_THUMB)
    ko.stubs = snap['stubs']
    ko._next_stub = snap['next_stub']
    ko.syms = dict(snap['syms'])
    ko.imports = dict(snap['imports'])
    ko.hp = snap['hp']
    ko.stop = None

    u.mem_map(IMAGE, ko.stubs - IMAGE)
    u.mem_write(IMAGE, snap['img'])
    u.mem_map(HEAP, HEAP_SZ)
    if snap['heap_init']:
        u.mem_write(HEAP, snap['heap_init'])
    u.mem_map(ko.stubs, STUBS_SZ)
    u.mem_write(ko.stubs, b'\x70\x47\x00\xbf' * (STUBS_SZ // 4))
    u.mem_map(STACK, STACK_SZ)
    u.mem_map(RET, 0x1000)
    u.reg_write(UC_ARM_REG_C1_C0_2, u.reg_read(UC_ARM_REG_C1_C0_2) | (0xF << 20))
    u.reg_write(UC_ARM_REG_FPEXC, 0x40000000)
    u.hook_add(UC_HOOK_CODE, ko._import, begin=ko.stubs, end=ko.stubs + STUBS_SZ - 1)
    return ko, snap['exports']


class MhalEmu:
    """Isolated Unicorn environment for one mhal .ko (the vendor's or ours)."""

    def __init__(self, ko_path, *, extra_handlers=None, extra_data=None,
                 extra_mmio=None, dt=None, core_voltage=1000,
                 core_voltage_ret=0):
        self.ko_path = ko_path
        self.k49 = _vermagic(ko_path).startswith('4.')     # 4.9's ktime_t is a union, returned through memory
        self.layout = klayout.load(str(ko_path), 'mhal')
        self.core_voltage = core_voltage
        self.core_voltage_ret = core_voltage_ret

        # Runtime traces
        self.logs = []
        self.mmio_writes = []       # [(va, size, val), ...]
        self.mmio_reads = []        # [(va, size), ...]
        self.touched_mmio = set()
        self.ioremaps = []          # [(phys, size, va), ...]
        self.sleeps = []            # [('ms'|'us', amount), ...]
        self.now_us = 0
        self.voltage_calls = []     # [('get'|'set', name, val_or_ret), ...]
        self.find_symbol_calls = [] # [(name, found_bool), ...]
        self.mutex_ops = []         # [('init'|'lock'|'unlock'|'destroy', addr), ...]
        self.irq_depth = 0          # > 0 while a call runs as an interrupt handler (fire_irq, call_in_irq)
        self.irq_sleeps = []        # names of the calls that may sleep, made in interrupt context
        self.spin_depth = 0         # spinlocks held now
        self.lock_sleeps = []       # names of the calls that may sleep, made while a spinlock is held
        self.clk_ops = []           # [(op, clk_name, arg), ...]
        self.misc_devs = {}         # name -> {ptr, fops, parent}
        self.chr_regions = {}       # devt -> (count, name)
        self.cdevs = {}             # devt -> (cdev_ptr, fops, count)
        self.devices = {}           # ptr -> {cls, devt, name, parent, drvdata}, in creation order as a class's list
        self.stale_unregisters = []  # a device unregistered when it was no longer registered: the kernel's use after free
        self.classes = {}           # cls_ptr -> name
        self.dev_files = []         # [(dev_ptr, attr_ptr), ...]
        self.platform_drivers = []  # [drv_ptr, ...]
        self.of_reg_reads = []      # [(compat, idx, start, size), ...]
        self.warns = []             # the kernel warnings (WARN_ON) the module raised: file:line
        self._gpiods = {}           # 7.3 GPIO line -> (pad, active low)
        self._pinctrls = {}         # 7.3 pinctrl handle -> compat; its states -> (compat, name)
        self.pad_states = []        # 7.3: the pinctrl states selected, (compat, name), in order

        # Deferred event queues (never auto-fired inline)
        self.irqs = {}              # irq -> the last handler requested on it {handler, thread_fn, flags, name, dev_id}
        self.irq_lines = {}         # irq -> every handler on the line, in request order (a shared line has several)
        self.work_queue = []        # [(wq, work_ptr, fn_ptr), ...]
        self.sems = {}              # sem_addr -> count
        self.on_sleep_cb = None
        self.on_wait_cb = None

        # Per-address and range MMIO callbacks
        self._read_cbs = {}         # va -> fn(env, va, size)
        self._write_cbs = {}        # va -> fn(env, va, size, val)
        self._read_range_cbs = []   # [(start, end, fn), ...]
        self._write_range_cbs = []  # [(start, end, fn), ...]

        # Device tree state (deep-copied defaults + per-test overrides)
        self.dt = {compat: dict(props) for compat, props in DEFAULT_BOARD_DT.items()}
        self.gen_writes = []        # bank 1038's writes: (register, its value before, the module's own write)
        if dt:
            for compat, props in dt.items():
                if props is None:
                    self.dt.pop(compat, None)
                else:
                    merged = dict(self.dt.get(compat, {}))
                    merged.update(props)
                    self.dt[compat] = merged
        # 7.3: the nodes' clocks as camera.dts gives them. A clock the test gives (the stock board names one
        # CLK_<its name in the driver>) is looked up by camera.dts's name and recorded under the test's; camera.dts's
        # further clocks are added where the test gives the stock board's full list, each of them known (none, for a
        # node the stock gives none); a node only camera.dts has is added unless the test names it.
        self.clock_ids = {}         # a clock's name in a node -> its name in the driver
        self.clock_board = {}       # camera.dts's name -> the test's
        if not self.k49:
            for compat, (ids, names) in camera_dts_clocks().items():
                if compat not in self.dt and compat not in DEFAULT_BOARD_DT and compat not in (dt or {}):
                    self.dt[compat] = {'status': 'ok', 'clocks': list(names or ids)}
                node = self.dt.get(compat)
                if node is None:
                    continue
                pairs = list(zip(names if names and len(names) == len(ids) else [None] * len(ids), ids))
                clocks, matched = [], 0
                for given in node.get('clocks', []):
                    match = [(n, i) for n, i in pairs if i and given in (n, 'CLK_' + i, 'CKG_' + i)]
                    if match:
                        n, i = match[0]
                        matched += 1
                        pairs.remove(match[0])
                        self.clock_ids[n or given] = i
                        if n and n != given:
                            self.clock_board[n] = given
                        given = n or given
                    clocks.append(given)
                if matched == len(clocks) >= len(DEFAULT_BOARD_DT.get(compat, {}).get('clocks', ())):
                    for n, i in pairs:
                        if n:
                            clocks.append(n)
                            self.clock_ids[n] = i
                if clocks or 'clocks' in node:
                    node['clocks'] = clocks

        # Synthetic kernel objects
        self._dt_nodes = {}         # node_ptr -> compat
        self._dt_node_by_compat = {}
        self._pdevs = {}            # pdev_ptr -> compat
        self._clks = {}             # clk_ptr -> {name, rate, prepared, enabled}
        self._clk_sources = {}      # (clock name, position) -> the source's clk_hw
        self._driver_counts = {}    # a generator clock's start count in its driver, every handle's
        self._next_devt_major = 240
        self._next_dyn_mmio = 0xD0000000
        self._ksym_cache = {}

        handlers = self._default_handlers()
        defaults = dict(handlers)
        if extra_handlers:
            handlers.update(extra_handlers)
        handlers.update(self._camos_aliases(extra_handlers or {}, defaults))
        if not self.k49:
            handlers.update(self._k73_names(handlers))
        for name in SLEEPING_CALLS:
            if name in handlers:
                handlers[name] = self._may_sleep(name, handlers[name])
        for take, release in SPIN_LOCKS:
            handlers[take] = self._spin(1, handlers[take])
            handlers[release] = self._spin(-1, handlers[release])
        self._own_h = dict(handlers)        # the handlers as built: a CamOs one not changed since is the emulator's

        data = {
            '__stack_chk_guard': struct.pack('<I', 0xDEADBEEF),
            '__this_module': bytes(512),
            'kmalloc_caches': bytes(256),
            '__cpu_online_mask': struct.pack('<I', 1),
            'param_ops_charp': bytes(16),
            'param_ops_int': bytes(16),
            'param_ops_uint': bytes(16),
            'param_ops_ulong': bytes(16),
            'param_ops_ushort': bytes(16),
            'param_ops_string': bytes(16),
            'arm_delay_ops': bytes(16),
        }
        if extra_data:
            data.update(extra_data)

        self.ko, self.exports = _instantiate_ko_cached(ko_path, handlers, data)
        self.u = self.ko.u

        if 'arm_delay_ops' in self.ko.syms:
            dops = self.ko.syms['arm_delay_ops']
            s_udelay = self.ko.add_stub('__emu_udelay')
            s_const = self.ko.add_stub('__emu_const_udelay')
            s_loop = self.ko.add_stub('__emu_delay')
            self.ko.write(dops, struct.pack('<IIII', s_loop, s_const, s_udelay, 0))

        if not self.k49 and 'MHAL_CMDQ_SetMemFlush' in self.ko.syms:
            # on 7.3 our mi_sys hands mhal its flush at its start: the tester's CamOsMemFlush serves it
            self.ko.h['__mi_sys_flush'] = lambda m, a: self.ko.h.get('CamOsMemFlush', lambda m, a: 0)(m, a) or 0
            self.ko.call('MHAL_CMDQ_SetMemFlush', [self.ko.add_stub('__mi_sys_flush')])

        self.msys_class_ptr = self.ko.alloc(b'mstar\0' + bytes(58))
        self.classes[self.msys_class_ptr] = 'mstar'

        self.mmio_regions = []
        self.add_mmio_region(RIU_PHYS, RIU_SIZE, RIU_VA)
        for phys, size, va in (extra_mmio or []):
            self.add_mmio_region(phys, size, va)
        if not self.k49:
            # 7.3's revision is register 001E.67 bits 15:8 plus one (our border): the register holds the revision the
            # tester's CamOsChipRevision gives, where it gives one
            self.on_mmio_read(riu_va(0x1E, 0x67), self._revision_reg)

    def _revision_reg(self, env, va, size):
        rev = self.ko.h.get('CamOsChipRevision')
        if rev is not None:
            self.wr16(va, (self.rd16(va) & 0xFF) | (rev(self.ko, []) - 1 & 0xFF) << 8)

    def add_mmio_region(self, phys, size, va=None):
        """Map a physical MMIO window at VA and attach read/write hooks."""
        if va is None:
            va = phys
        for ep, es, ev in self.mmio_regions:
            if ep == phys and es == size and ev == va:
                return va
        self.u.mem_map(va, size)
        self.mmio_regions.append((phys, size, va))
        self.u.hook_add(UC_HOOK_MEM_READ, self._on_mmio_read, begin=va, end=va + size - 1)
        self.u.hook_add(UC_HOOK_MEM_WRITE, self._on_mmio_write, begin=va, end=va + size - 1)
        return va

    def on_mmio_read(self, va, cb):
        self._read_cbs[va] = cb

    def on_mmio_write(self, va, cb):
        self._write_cbs[va] = cb

    def on_mmio_read_range(self, start, end, cb):
        self._read_range_cbs.append((start, end, cb))

    def on_mmio_write_range(self, start, end, cb):
        self._write_range_cbs.append((start, end, cb))

    def _on_mmio_read(self, uc, access, addr, size, value, user_data):
        self.mmio_reads.append((addr, size))
        cb = self._read_cbs.get(addr)
        if cb:
            cb(self, addr, size)
        for start, end, rcb in self._read_range_cbs:
            if start <= addr < end:
                rcb(self, addr, size)

    def _on_mmio_write(self, uc, access, addr, size, value, user_data):
        mask = (1 << (size * 8)) - 1
        val = value & mask
        if (addr - RIU_VA) >> 9 == CLOCK_BANK:
            self.gen_writes.append(((addr - RIU_VA) >> 2 & 0x7f, self.rd16(addr & ~3), True))
        self.mmio_writes.append((addr, size, val))
        self.touched_mmio.add(addr)
        cb = self._write_cbs.get(addr)
        if cb:
            cb(self, addr, size, val)
        for start, end, wcb in self._write_range_cbs:
            if start <= addr < end:
                wcb(self, addr, size, val)

    # ---- MMIO helpers ----

    def rd8(self, va):
        return self.u.mem_read(va, 1)[0]

    def rd16(self, va):
        return struct.unpack('<H', self.u.mem_read(va, 2))[0]

    def rd32(self, va):
        return struct.unpack('<I', self.u.mem_read(va, 4))[0]

    def wr8(self, va, val):
        self.u.mem_write(va, bytes([val & 0xFF]))

    def wr16(self, va, val):
        self.u.mem_write(va, struct.pack('<H', val & 0xFFFF))

    def wr32(self, va, val):
        self.u.mem_write(va, struct.pack('<I', val & 0xFFFFFFFF))

    def riu_rd8(self, bank, reg16, byte_off=0):
        return self.rd8(riu_va(bank, reg16, byte_off))

    def riu_rd16(self, bank, reg16):
        return self.rd16(riu_va(bank, reg16))

    def riu_wr8(self, bank, reg16, val, byte_off=0):
        self.wr8(riu_va(bank, reg16, byte_off), val)

    def riu_wr16(self, bank, reg16, val):
        self.wr16(riu_va(bank, reg16), val)

    def clear_trace(self):
        self.logs.clear()
        self.mmio_writes.clear()
        self.mmio_reads.clear()
        self.sleeps.clear()
        self.voltage_calls.clear()
        self.find_symbol_calls.clear()
        self.mutex_ops.clear()
        self.clk_ops.clear()
        self.of_reg_reads.clear()

    def make_dt_pdev(self, compat):
        """Allocate a synthetic platform_device linked to the DT node for compat."""
        np = self._get_or_alloc_dt_node(compat)
        return self._of_find_device_by_node(self.ko, [np])

    # ---- Execution & deferred event driving ----

    def call(self, fn, args=(), limit=4_000_000_000):
        if not self.ko.depth:
            self._put_preempt_count()
        return self.ko.call(fn, list(args), limit=limit)

    def _put_preempt_count(self):
        """The kernel's interrupt state where its inline in_interrupt() reads it: preempt_count at +4 of thread_info,
        which 4.9 keeps at the 8 KiB base of the stack and 7.3 first in the task TPIDRURO points to. In an interrupt
        while a call runs through call_in_irq, or while the tester's CamOsInInterrupt answers 0 (in one)."""
        camos = self.ko.h.get('CamOsInInterrupt')
        irq = self.irq_depth > 0 or (camos is not None and camos(self.ko, []) == 0)
        count = struct.pack('<I', self.layout['HARDIRQ_OFFSET'] if irq else 0)
        self.ko.write((STACK + STACK_SZ - 0x1000 - 8) & ~0x1FFF, bytes(4) + count)
        if self._task is None:
            self._task = self.ko.alloc(bytes(0x1000))
            self.u.reg_write(UC_ARM_REG_C13_C0_3, self._task)
        self.ko.write(self._task + 4, count)

    _task = None

    def call_in_irq(self, fn, args=(), limit=4_000_000_000):
        """A call as the kernel makes it in an interrupt handler: a call that may sleep is recorded in irq_sleeps."""
        self.irq_depth += 1
        try:
            return self.call(fn, args, limit=limit)
        finally:
            self.irq_depth -= 1

    def _may_sleep(self, name, fn):
        def handler(m, a):
            if self.irq_depth:
                self.irq_sleeps.append(name)
            if self.spin_depth:
                self.lock_sleeps.append(name)
            return fn(m, a)
        return handler

    def _spin(self, step, fn):
        def handler(m, a):
            self.spin_depth += step
            return fn(m, a)
        return handler

    def fire_irq(self, irq):
        """Raise an IRQ line explicitly (never auto-fired on request_irq): as the kernel does, every
        handler on the line runs in request order with its own dev_id; returns the OR of their results."""
        line = self.irq_lines.get(irq) or []
        last = self.irqs.get(irq)
        if last is not None and not any(info is last for info in line):
            line = [last]           # put into irqs by a test's own request hook: fired alone
        if not line:
            raise KeyError(f'no IRQ handler registered for irq {irq}')
        ret = 0
        for info in list(line):
            r = self.call_in_irq(info['handler'], [irq, info['dev_id']])
            if r == 2 and info['thread_fn']:  # IRQ_WAKE_THREAD
                r = self.call(info['thread_fn'], [irq, info['dev_id']])
            ret |= r
        return ret

    def _irq_add(self, irq, info):
        self.irq_lines.setdefault(irq, []).append(info)
        self.irqs[irq] = info

    def run_work(self, max_items=None):
        """Run queued work items explicitly (never auto-run on queue_work_on)."""
        ran = 0
        while self.work_queue and (max_items is None or ran < max_items):
            wq, work_ptr, fn_ptr = self.work_queue.pop(0)
            self.call(fn_ptr, [work_ptr])
            ran += 1
        return ran

    # ---- Default kernel & CamOs stubs ----

    def _default_handlers(self):
        return {
            'warn_slowpath_null': self._warn,
            # String / memory
            'memset': self._memset,
            'memcpy': self._memcpy,
            'memmove': self._memmove,
            'memcmp': self._memcmp,
            'strcpy': self._strcpy,
            'strncpy': self._strncpy,
            'strlcpy': self._strlcpy,
            'strscpy': self._strscpy,
            'kernel_read': self._kernel_read,
            'kernel_write': self._kernel_write,
            'getnstimeofday64': self._timeofday64,
            'strlen': self._strlen,
            'strnlen': self._strnlen,
            'strcmp': self._strcmp,
            'strncmp': self._strncmp,
            'strchr': self._strchr,
            'strstr': self._strstr,
            'strcat': self._strcat,
            'sprintf': self._sprintf,
            'snprintf': self._snprintf,
            'scnprintf': self._scnprintf,
            'CamOsSnprintf': self._snprintf,
            'printk': self._printk,
            '_printk': self._printk,
            'CamOsPrintf': self._printk,
            '_kstrtoul': self._kstrtoul,
            '_kstrtol': self._kstrtol,
            'simple_strtoul': self._simple_strtoul,
            'simple_strtol': self._camos_strtol,           # CamOsStrtol is the kernel's simple_strtol
            'CamOsStrtol': self._camos_strtol,

            # Allocation
            '__kmalloc': self._kmalloc,
            'kmem_cache_alloc': self._kmem_cache_alloc,
            'kfree': lambda m, a: 0,
            'vmalloc': self._vmalloc,
            'vzalloc': self._vmalloc,
            'vfree': lambda m, a: 0,
            'CamOsMemAlloc': self._vmalloc,
            'CamOsMemAllocAtomic': self._vmalloc,
            'CamOsMemCalloc': self._calloc,
            'CamOsMemRelease': lambda m, a: 0,
            'CamDevmKmalloc': lambda m, a: m.alloc(bytes(max(a[1], 1))),
            'CamDevmKfree': lambda m, a: 0,

            # MMIO & delays
            'ioremap': self._ioremap,
            'iounmap': lambda m, a: 0,
            'msleep': self._msleep,
            'CamOsMsSleep': self._msleep,
            'CamOsMsDelay': self._msleep,
            'CamOsUsDelay': self._usleep,
            'CamOsUsSleep': self._usleep,
            'usleep_range': self._usleep,
            '__emu_udelay': self._usleep,
            '__emu_const_udelay': self._const_udelay,
            '__emu_delay': lambda m, a: 0,

            # Mutexes & spinlocks
            '__mutex_init': self._mutex_init,
            'mutex_lock': self._mutex_lock,
            'mutex_unlock': self._mutex_unlock,
            'mutex_destroy': self._mutex_destroy,
            'CamOsMutexInit': self._mutex_init,
            'CamOsMutexLock': self._mutex_lock,
            'CamOsMutexUnlock': self._mutex_unlock,
            'CamOsMutexDestroy': self._mutex_destroy,
            '__raw_spin_lock_init': lambda m, a: 0,
            '_raw_spin_lock': lambda m, a: 0,
            '_raw_spin_unlock': lambda m, a: 0,
            '_raw_spin_lock_irqsave': lambda m, a: 0,
            '_raw_spin_unlock_irqrestore': lambda m, a: 0,
            'CamOsSpinInit': lambda m, a: 0,
            'CamOsSpinLock': lambda m, a: 0,
            'CamOsSpinUnlock': lambda m, a: 0,
            'CamOsSpinLockIrqSave': lambda m, a: 0,
            'CamOsSpinUnlockIrqRestore': lambda m, a: 0,

            # Semaphores, atomics & threads
            'CamOsTsemInit': self._tsem_init,
            'CamOsTsemDeinit': self._tsem_deinit,
            'CamOsTsemUp': self._tsem_up,
            'CamOsTsemDown': self._tsem_down,
            'CamOsTsemTimedDown': self._tsem_timed_down,
            'CamOsAtomicSet': self._atomic_set,
            'CamOsAtomicRead': self._atomic_read,
            'CamOsAtomicIncReturn': self._atomic_inc_return,
            'CamOsAtomicDecReturn': self._atomic_dec_return,
            'CamOsThreadCreate': self._thread_create,
            'CamOsThreadStop': lambda m, a: 0,
            'CamOsThreadWakeUp': lambda m, a: 0,
            'CamOsThreadShouldStop': lambda m, a: 1,
            'CamOsConditionInit': lambda m, a: 0,
            'CamOsConditionDeinit': lambda m, a: 0,
            'CamOsConditionWakeUpAll': lambda m, a: 0,

            # IRQs & workqueues (deferred, never auto-run inline)
            'request_threaded_irq': self._request_threaded_irq,
            'free_irq': self._free_irq,
            'CamOsIrqRequest': self._camos_irq_request,
            'CamOsIrqFree': self._free_irq,
            'queue_work_on': self._queue_work_on,

            # Module symbol lookup
            'find_symbol': self._find_symbol,

            # Device tree & clocks
            'of_find_compatible_node': self._of_find_compatible_node,
            'of_find_device_by_node': self._of_find_device_by_node,
            'of_device_is_available': self._of_device_is_available,
            'of_match_node': self._of_match_node,
            'of_property_read_variable_u32_array': self._of_read_u32_array,
            'of_property_read_u32_index': self._of_read_u32_index,
            'irq_of_parse_and_map': self._irq_of_parse_and_map,
            'of_irq_to_resource': self._of_irq_to_resource,
            'of_address_to_resource': self._of_address_to_resource,
            'of_clk_get': self._of_clk_get,
            'of_clk_get_by_name': self._of_clk_get_by_name,
            'of_clk_get_parent_count': self._of_clk_get_parent_count,
            'of_clk_get_parent_name': self._of_clk_get_parent_name,
            'clk_prepare': self._clk_prepare,
            'clk_unprepare': self._clk_unprepare,
            'clk_enable': self._clk_enable,
            'clk_disable': self._clk_disable,
            'clk_set_rate': self._clk_set_rate,
            'clk_round_rate': self._clk_round_rate,
            'clk_get_rate': self._clk_get_rate,
            'clk_set_parent': self._clk_set_parent,
            '__clk_get_hw': lambda m, a: a[0],
            '__clk_is_enabled': self._clk_is_enabled,
            'clk_hw_get_parent_by_index': self._clk_parent_by_index,
            'clk_put': self._clk_put,
            'CamClkPrepare': self._clk_prepare,
            'CamClkUnprepare': self._clk_unprepare,
            'CamClkEnable': self._clk_enable,
            'CamClkDisable': self._clk_disable,
            'CamClkSetRate': self._clk_set_rate,
            'CamClkRoundRate': self._clk_round_rate,
            'CamClkGetRate': self._clk_get_rate,
            'CamClkSetParent': self._clk_set_parent,
            '__CamClkGetHw': lambda m, a: a[0],
            'CamClkGetParentByIndex': lambda m, a: a[0],
            'CamofPropertyReadU32': self._cam_of_read_u32,
            'CamOfPropertyReadU32Index': self._of_read_u32_index,
            'CamOfPropertyReadU32Array': self._cam_of_read_u32_array,
            'CamIrqOfParseAndMap': self._irq_of_parse_and_map,
            'CamOfIrqToResource': self._of_irq_to_resource,
            'CamOfAddressToResource': self._of_address_to_resource,
            'CamOfClkGetParentCount': self._of_clk_get_parent_count,
            'CamOfClkGetParentName': self._of_clk_get_parent_name,

            # Devices / platform
            'msys_get_sysfs_class': lambda m, a: self.msys_class_ptr,
            'misc_register': self._misc_register,
            'misc_deregister': self._misc_deregister,
            'alloc_chrdev_region': self._alloc_chrdev_region,
            'unregister_chrdev_region': self._unregister_chrdev_region,
            'cdev_alloc': self._cdev_alloc,
            'cdev_init': self._cdev_init,
            'cdev_add': self._cdev_add,
            'cdev_del': self._cdev_del,
            'device_create': self._device_create,
            'device_destroy': self._device_destroy,
            'device_unregister': self._device_unregister,
            'device_create_file': self._device_create_file,
            'device_remove_file': self._device_remove_file,
            '__class_create': self._class_create,
            'class_destroy': self._class_destroy,
            'CamClassCreate': self._class_create,
            'CamClassDestroy': self._class_destroy,
            'CamDeviceCreate': self._device_create,
            'CamDeviceDestroy': self._device_destroy,
            'CamDeviceCreateFile': self._device_create_file,
            'CamDeviceRemoveFile': self._device_remove_file,
            'CamDeviceUnregister': lambda m, a: 0,
            '__platform_driver_register': self._platform_driver_register,
            'platform_driver_unregister': self._platform_driver_unregister,
            'CamPlatformDriverRegister': self._platform_driver_register,
            'CamPlatformDriverUnregister': self._platform_driver_unregister,
            'put_device': lambda m, a: 0,

            # Platform power / MIU
            'get_core_voltage': self._get_core_voltage,
            'set_core_voltage': self._set_core_voltage,
            'Chip_MIU_to_Phys': self._miu_to_phys,
            'Chip_Phys_to_MIU': self._phys_to_miu,

            # ARM EABI division
            '__aeabi_uidiv': self._aeabi_uidiv,
            '__aeabi_idiv': self._aeabi_idiv,
            '__aeabi_uidivmod': self._aeabi_uidivmod,
            '__aeabi_idivmod': self._aeabi_idivmod,
            '__aeabi_uldivmod': self._aeabi_uldivmod,
            '__do_div64': self._do_div64,
            'div64_u64': self._div64_u64,
            'div64_u64_rem': self._div64_u64_rem,

            # the kernel's calls of ours where the stock calls CamOs, when the tester has no CamOs handler for them
            'kvfree': lambda m, a: 0,
            'kmem_cache_alloc_trace': lambda m, a: m.alloc(bytes(max(a[2], 1))),
            'kmalloc_order': lambda m, a: m.alloc(bytes(max(a[0], 1))),
            'arm_copy_from_user': lambda m, a: (m.write(a[0], m.read(a[1], a[2])) if a[2] else None) or 0,
            'panic': lambda m, a: (_ for _ in ()).throw(RuntimeError('panic: ' + fmt_c(m, a[0], a[1:]))),
            'up': self._tsem_up,
            'down_timeout': lambda m, a: 0 if not self.ko.h['CamOsTsemTimedDown'](m, [a[0], a[1] * 10]) else (-62 & 0xFFFFFFFF),
            'kthread_create_on_node': lambda m, a: m.alloc(bytes(16)),
            'wake_up_process': lambda m, a: 1,
            'kthread_stop': lambda m, a: 0,
            'kthread_should_stop': lambda m, a: 1,
            'sched_setscheduler': lambda m, a: 0,
            '__put_task_struct': lambda m, a: 0,
            'ktime_get_raw': self._raw_ns,
            'getrawmonotonic64': self._raw_ts64,
            'msys_request_dmem': self._msys_request_dmem,
            'msys_release_dmem': lambda m, a: 0,
            'filp_open': lambda m, a: -2 & 0xFFFFFFFF,
            'filp_close': lambda m, a: 0,
            'vfs_llseek': lambda m, a: (0, 0),
            'irq_set_affinity_hint': lambda m, a: 0,
            'sysfs_create_link': lambda m, a: 0,
            'print_hex_dump': lambda m, a: 0,
        }

    # ---- The kernel's calls of ours where the stock calls CamOs ----

    def _camos_aliases(self, extra, defaults):
        """Our mhal calls the kernel where the stock calls the vendor's CamOs layer: a tester's CamOs handler serves
        the kernel call too, its arguments and answer translated, unless the tester handles the kernel call itself.
        The CamOs handler is looked up at each call, so one a tester puts in later serves it as well; with none but
        the emulator's own, the kernel call's own default runs."""
        self._fresh_threads = set()

        def same(f):
            return f

        def stack_call(m, f, args, words):
            # a CamOs call with arguments past r3: they are put where the callee reads them, then the stack is restored
            sp = m.u.reg_read(UC_ARM_REG_SP)
            old = m.read(sp, 4 * len(words))
            m.write(sp, struct.pack('<%dI' % len(words), *words))
            try:
                return f(m, args)
            finally:
                m.write(sp, old)

        def cell():
            return self.ko.alloc(bytes(16))

        def thread_create(f):
            def h(m, a):
                name = fmt_c(m, a[3], [m.stack_arg(i) for i in range(4)]).encode('latin1')
                # CamOs's priority 50 is the normal policy, which a kernel thread starts with
                attr = self.ko.alloc(struct.pack('<III', 50, 0, self.ko.alloc(name + b'\0')) + bytes(8))
                out = cell()
                if s32(f(m, [out, attr, a[0], a[1]])):
                    return -12 & 0xFFFFFFFF
                task = m.u32(out) or cell()                 # a created kernel thread is never NULL
                self._fresh_threads.add(task)
                return task
            return h

        def wake_up(f):     # the first wake of a created thread is kthread_run's, which CamOsThreadCreate does itself
            def h(m, a):
                if a[0] in self._fresh_threads:
                    self._fresh_threads.discard(a[0])
                    return 1
                return f(m, a)
            return h

        def timed_down(f):      # HZ 100; -ETIME. None: the handler ended the call itself (a worker that yields)
            def h(m, a):
                r = f(m, [a[0], a[1] * 10])
                return r if r is None else 0 if not r else (-62 & 0xFFFFFFFF)
            return h

        def mono_ns(f):
            def h(m, a):
                c = cell()
                f(m, [c])
                sec, nsec = struct.unpack('<II', m.read(c, 8))
                return self._ktime(m, a, sec * 1000000000 + nsec)
            return h

        def mono_ts64(f):
            def h(m, a):
                c = cell()
                f(m, [c])
                sec, nsec = struct.unpack('<II', m.read(c, 8))
                m.write(a[0], struct.pack('<qi', sec, nsec))
                return 0
            return h

        def dmem_alloc(f):
            def h(m, a):
                rec = a[0]
                length = m.u32(rec + 36)
                va, pa, miu = cell(), cell(), cell()
                if stack_call(m, f, [rec + 4, length, va, pa], [miu]):
                    return -12 & 0xFFFFFFFF
                m.write(rec + 40, struct.pack('<QQ', self._dma_addr(m.u32(pa)), m.u32(va)))
                return 0
            return h

        def dmem_release(f):
            return lambda m, a: f(m, [m.u32(a[0] + 48), m.u32(a[0] + 36)])

        def fs_open(f):
            def h(m, a):
                out = cell()
                if f(m, [out, a[0], a[1], a[2]]) or not m.u32(out):
                    return -2 & 0xFFFFFFFF
                return m.u32(out)
            return h

        def fs_seek(f):
            return lambda m, a: (f(m, [a[0], a[2], m.stack_arg(0)]) & 0xFFFFFFFF, 0)

        def fs_rw(f):     # 4.9's kernel_read(file, loff_t pos, buf, n) and kernel_write(file, buf, n, loff_t pos)
            return f

        table = {
            'msleep': ('CamOsMsSleep', same), 'usleep_range': ('CamOsUsSleep', same),
            'kvfree': ('CamOsMemRelease', same), 'panic': ('CamOsPanic', same),
            'up': ('CamOsTsemUp', same), 'down_timeout': ('CamOsTsemTimedDown', timed_down),
            'kthread_create_on_node': ('CamOsThreadCreate', thread_create),
            'wake_up_process': ('CamOsThreadWakeUp', wake_up), 'kthread_stop': ('CamOsThreadStop', same),
            'ktime_get_raw': ('CamOsGetMonotonicTime', mono_ns),
            'getrawmonotonic64': ('CamOsGetMonotonicTime', mono_ts64),
            'ktime_get_raw_ts64': ('CamOsGetMonotonicTime', mono_ts64),
            'msys_request_dmem': ('CamOsDirectMemAlloc', dmem_alloc),
            'msys_release_dmem': ('CamOsDirectMemRelease', dmem_release),
            'filp_open': ('CamFsOpen', fs_open), 'vfs_llseek': ('CamFsSeek', fs_seek),
            'filp_close': ('CamFsClose', same),
            'irq_set_affinity_hint': ('CamOsIrqSetAffinityHint', same),
            'class_destroy': ('CamClassDestroy', same), 'sysfs_create_link': ('CamSysfsCreateLink', same),
        }
        def should_stop(f):
            return lambda m, a: int(not f(m, a))

        def fs_read(f):     # 4.9 kernel_read(file, loff_t pos, buf, n); 7.3 kernel_read(file, buf, n, loff_t *pos)
            if self.k49:
                return lambda m, a: f(m, [a[0], m.stack_arg(0), m.stack_arg(1)])

            def h(m, a):
                r = f(m, [a[0], a[1], a[2]])
                if s32(r) > 0:
                    m.write(a[3], struct.pack('<q', struct.unpack('<q', m.read(a[3], 8))[0] + s32(r)))
                return r
            return h

        def fs_write(f):    # 4.9 kernel_write(file, buf, n, loff_t pos); 7.3 kernel_write(file, buf, n, loff_t *pos)
            if self.k49:
                return lambda m, a: f(m, [a[0], a[1], a[2]])

            def h(m, a):
                r = f(m, [a[0], a[1], a[2]])
                if s32(r) > 0:
                    m.write(a[3], struct.pack('<q', struct.unpack('<q', m.read(a[3], 8))[0] + s32(r)))
                return r
            return h

        def hexdump(f):     # print_hex_dump(level, prefix, type, rowsize, groupsize, buf, len, ascii)
            return lambda m, a: f(m, [m.stack_arg(1), m.stack_arg(2)])

        def mem_map(f):     # memremap(phys_addr_t pa, size, flags): MEMREMAP_WB 1 is the cached mapping
            return lambda m, a: f(m, [a[0], a[1], a[2], int(a[3] == 1)])

        def mem_unmap(f):
            return lambda m, a: f(m, [a[0], 0])

        table.update({
            'kthread_should_stop': ('CamOsThreadShouldStop', should_stop),
            'kernel_read': ('CamFsRead', fs_read), 'kernel_write': ('CamFsWrite', fs_write),
            'printk': ('CamOsPrintf', same), '_printk': ('CamOsPrintf', same),
            'print_hex_dump': ('CamOsHexdump', hexdump),
            'memremap': ('CamOsMemMap', mem_map), 'vunmap': ('CamOsMemUnmap', mem_unmap),
        })
        def route(kernel, camos, adapt):
            own = extra.get(kernel, defaults.get(kernel))

            def h(m, a):
                f = self.ko.h.get(camos)
                if f is None or camos not in extra and f is self._own_h.get(camos):
                    if own is None:
                        raise RuntimeError(f'{kernel}: no handler')
                    return own(m, a)
                return adapt(f)(m, a)
            return h

        return {k: route(k, camos, adapt) for k, (camos, adapt) in table.items() if k not in extra}

    def _k73_names(self, handlers):
        """7.3's names of the calls the handlers know by their 4.9 names: each takes the 4.9 name's handler at call
        time (a tester's own one too), its arguments put in the 4.9 order. A name a tester serves itself stays its."""
        def to(name, args=lambda a: a):
            return lambda m, a: self.ko.h[name](m, args(a))

        def line(f, none=0):        # a NULL line, an optional one not found, does nothing: 0, or -EINVAL for its IRQ
            return lambda m, a: f(m, a, self._gpiods[a[0]][0]) if a[0] else none

        table = {
            '__kmalloc_noprof': to('__kmalloc'),
            '__kmalloc_cache_noprof': to('kmem_cache_alloc'),   # kzalloc of a fixed size: 4.9's kmem_cache_alloc
            '__kmalloc_large_noprof': to('kmalloc_order'),
            '__kvmalloc_node_noprof': to('__kmalloc'),     # kvzalloc: kmalloc first on both (4.9's microcam_linux.h)
            'vmalloc_noprof': to('vmalloc'),
            'vzalloc_noprof': to('vzalloc'),
            'sized_strscpy': to('strscpy'),
            'usleep_range_state': to('usleep_range'),
            'mutex_init_generic': to('__mutex_init', lambda a: [a[0], 0, 0]),
            'class_create': to('__class_create', lambda a: [0, a[0], 0]),
            '__seq_puts': to('seq_puts'),
            'seq_write': to('seq_puts'),            # 7.3's seq_puts of a literal: its text and length
            # sched_setattr_nocheck(task, struct sched_attr *): 4.9's sched_setscheduler(task, policy, &param)
            'sched_setattr_nocheck': lambda m, a: self.ko.h['sched_setscheduler'](
                m, [a[0], m.u32(a[1] + 4), m.alloc(m.read(a[1] + 20, 4))]),
            'call_rcu': lambda m, a: 0,             # a task struct put: the kernel frees its own memory
            'intlog10': self._intlog10,
            'pfn_valid': self._pfn_valid,
            'MDrv_MIU_Info': self._miu_info,
            'ktime_get_real_ts64': to('getnstimeofday64'),
            'timer_delete_sync': to('del_timer_sync'),
            'timer_init_key': self._timer_init_key,
            '__irq_apply_affinity_hint': to('irq_set_affinity_hint'),
            '__put_task_struct_rcu_cb': lambda m, a: 0,
            'synchronize_rcu': lambda m, a: 0,
            'arm_heavy_mb': self._heavy_mb,
            'refcount_warn_saturate': lambda m, a: 0,
            'warn_slowpath_fmt': self._warn,
            'fwnode_gpiod_get_index': self._gpiod_get,
            'gpiod_put': lambda m, a: 0,
            'gpiod_is_active_low': line(lambda m, a, pad: self._gpiods[a[0]][1]),
            'gpiod_direction_output_raw': line(lambda m, a, pad: self.ko.h['camdriver_gpio_direction_output'](
                m, [0, pad, a[1]])),
            'gpiod_direction_input': line(lambda m, a, pad: self.ko.h['camdriver_gpio_direction_input'](m, [0, pad])),
            'gpiod_get_raw_value': line(lambda m, a, pad: self.ko.h['camdriver_gpio_get'](m, [0, pad])),
            'gpiod_to_irq': line(lambda m, a, pad: self.ko.h['camdriver_gpio_to_irq'](m, [0, pad]),
                                 none=-22 & 0xFFFFFFFF),
            'pinctrl_get': self._pinctrl_get,
            'pinctrl_lookup_state': self._pinctrl_lookup_state,
            'pinctrl_select_state': self._pinctrl_select_state,
            'pinctrl_put': lambda m, a: 0,
        }
        return {k: v for k, v in table.items() if k not in handlers}

    # 7.3's GPIO lines of a node, by the stock binding the test DT keeps: the line's name, the stock property and its
    # words per line ({pad} or {pad, active level})
    GPIO_LINES = {'hpd': ('hpd_gpio', 1), 'sda': ('i2c_sda_gpio', 1), 'scl': ('i2c_scl_gpio', 1),
                  'amp': ('amp-gpio', 2)}

    _logtable = None

    def _intlog10(self, m, a):
        """7.3's intlog10(x), log10(x) · 2^24, as lib/math/int_log.c computes it, from that file's table."""
        if MhalEmu._logtable is None:
            text = open(os.path.join(klayout.tree('7.3.6')[0], 'lib/math/int_log.c')).read()
            body = text[text.index('logtable[256] = {'):]
            MhalEmu._logtable = [int(v, 16) for v in re.findall(r'0x[0-9a-f]+', body[:body.index('};')])]
        x = a[0]
        if not x:
            self._warn(m, [0, 0])
            return 0
        msb = x.bit_length() - 1
        sig = (x << (31 - msb)) & 0xFFFFFFFF
        entry = (sig >> 23) % 256
        t = self._logtable
        interp = (((sig & 0x7FFFFF) * ((t[(entry + 1) % 256] - t[entry]) & 0xFFFF)) & 0xFFFFFFFF) >> 15
        log2 = ((msb << 24) + (t[entry] << 8) + interp) & 0xFFFFFFFF
        return ((log2 * 646456993) >> 31) & 0xFFFFFFFF

    _ram_end = None

    def _pfn_valid(self, m, a):
        """7.3's pfn_valid(pfn): a page of the kernel's RAM, camera.dts's memory node, MIU0_PHYS_BASE up to the log's
        region."""
        if MhalEmu._ram_end is None:
            MhalEmu._ram_end = int(subprocess.run(['python3', os.path.join(klayout.REPO, 'kernel/trial.py'),
                                                   'log-region'], check=True, capture_output=True,
                                                  text=True).stdout.split()[0], 0)
        return int(MIU0_PHYS_BASE >> 12 <= a[0] < MhalEmu._ram_end >> 12)

    def _heavy_mb(self, m, a):
        """7.3's barriers call the platform's soc_mb, which drains the MIU's write pipe: mb()'s full one (dsb sy before
        the call) is what 4.9 asked by Chip_Flush_MIU_Pipe; a store barrier's (dsb st: wmb, each writel) is not."""
        lr = m.u.reg_read(UC_ARM_REG_LR) & ~1
        for at in range(lr - 8, lr - 24, -2):
            hw1, hw2 = struct.unpack('<HH', m.read(at, 4))
            if hw1 == 0xF3BF and hw2 & 0xFFF0 == 0x8F40:
                if hw2 & 0xF == 0xF and 'Chip_Flush_MIU_Pipe' in self.ko.h:
                    return self.ko.h['Chip_Flush_MIU_Pipe'](m, a)
                break
        return 0

    def _timer_init_key(self, m, a):
        """7.3's timer_init_key(timer, fn, flags, name, key) stores the function itself; 4.9's init_timer_key(timer,
        flags, name, key) found it stored."""
        m.write(a[0] + self.layout['TIMER_FUNCTION'], struct.pack('<I', a[1]))
        init = self.ko.h.get('init_timer_key')
        return init(m, [a[0], a[2], a[3], m.stack_arg(0)]) if init else 0

    def _gpiod_get(self, m, a):
        """fwnode_gpiod_get_index(fwnode, con_id, index, flags, label): a line the tester's camdriver_gpio_* serve."""
        compat = self._dt_nodes.get(a[0] - self.layout['NODE_FWNODE'])
        prop, n = self.GPIO_LINES.get(m.cstr(a[1]).decode('latin1'), (None, 1))
        words = self.dt.get(compat, {}).get(prop) or []
        if len(words) < (a[2] + 1) * n:
            return -2 & 0xFFFFFFFF
        desc = m.alloc(bytes(8))
        self._gpiods[desc] = (words[a[2] * n], int(n == 2 and not words[a[2] * n + 1]))
        return desc

    def _pinctrl_get(self, m, a):
        """pinctrl_get(dev): a handle on the states of the device's node, its pinctrl-names in the test DT."""
        node = struct.unpack('<I', m.read(a[0] + self.layout['DEV_OF_NODE'], 4))[0]
        p = m.alloc(bytes(8))
        self._pinctrls[p] = self._dt_nodes.get(node)
        return p

    def _pinctrl_lookup_state(self, m, a):
        compat, name = self._pinctrls.get(a[0]), m.cstr(a[1]).decode('latin1')
        if name not in self.dt.get(compat, {}).get('pinctrl-names', []):
            return -19 & 0xFFFFFFFF
        s = m.alloc(bytes(8))
        self._pinctrls[s] = (compat, name)
        return s

    def _pinctrl_select_state(self, m, a):
        self.pad_states.append(self._pinctrls[a[1]])
        return 0

    def _miu_info(self, m, a):
        """7.3's DRAM record from our miu (struct miu_dram_info), from the tester's CamOsDramInfo (size, type, bus)."""
        cell = m.alloc(bytes(8))
        self.ko.h['CamOsDramInfo'](m, [cell])
        size, kind, bus = struct.unpack('<IHH', m.read(cell, 8))
        m.write(a[0], struct.pack('<3I4B', size, 0, 0, kind, 0, bus, 0))
        return 0

    def _warn(self, m, a):
        """7.3's warn_slowpath_fmt(file, line, taint, fmt, ...) and 4.9's warn_slowpath_null(file, line): the kernel
        goes on; the warning is kept."""
        self.warns.append(f'{m.cstr(a[0]).decode("latin1")}:{a[1]}')
        print('kernel warning at', self.warns[-1], file=sys.stderr)
        return 0

    # ---- Handler implementations ----

    def _memset(self, m, a):
        dst, c, n = a[0], a[1] & 0xFF, a[2]
        if n:
            m.write(dst, bytes([c]) * n)
        return dst

    def _memcpy(self, m, a):
        dst, src, n = a[0], a[1], a[2]
        if n:
            m.write(dst, m.read(src, n))
        return dst

    def _memmove(self, m, a):
        dst, src, n = a[0], a[1], a[2]
        if n:
            buf = m.read(src, n)
            m.write(dst, buf)
        return dst

    def _memcmp(self, m, a):
        b1, b2 = m.read(a[0], a[2]), m.read(a[1], a[2])
        return -1 if b1 < b2 else (1 if b1 > b2 else 0)

    def _strcpy(self, m, a):
        s = m.cstr(a[1]) + b'\0'
        m.write(a[0], s)
        return a[0]

    def _strncpy(self, m, a):
        dst, src, n = a[0], a[1], a[2]
        if n == 0:
            return dst
        s = m.cstr(src, n)
        if len(s) >= n:
            m.write(dst, s[:n])
        else:
            m.write(dst, s + bytes(n - len(s)))
        return dst

    def _strlcpy(self, m, a):
        dst, src, n = a[0], a[1], a[2]
        s = m.cstr(src)
        if n:
            m.write(dst, s[:n - 1] + b'\0')
        return len(s)

    def _strscpy(self, m, a):
        dst, src, n = a[0], a[1], a[2]
        s = m.cstr(src)
        if not n:
            return -7 & 0xFFFFFFFF
        m.write(dst, s[:n - 1] + b'\0')
        return len(s) if len(s) < n else -7 & 0xFFFFFFFF  # -E2BIG

    # 4.9's kernel_read(file, loff_t pos, buf, count) and kernel_write(file, buf, count, loff_t pos) are the vendor's
    # vfs_read / vfs_write at a position: each goes to the tester's vfs_* handler of the moment
    def _pos_cell(self, m, pos):
        if not hasattr(self, '_pos_va'):
            self._pos_va = self.ko.alloc(bytes(8))
        m.write(self._pos_va, struct.pack('<q', pos))
        return self._pos_va

    # 4.9's kernel_read(file, loff_t pos, buf, n) and kernel_write(file, buf, n, loff_t pos); 7.3's take vfs_read's and
    # vfs_write's (file, buf, n, loff_t *pos)
    def _kernel_read(self, m, a):
        if not self.k49:
            return self.ko.h['vfs_read'](m, a)
        pos = a[2] | a[3] << 32
        return self.ko.h['vfs_read'](m, [a[0], m.stack_arg(0), m.stack_arg(1), self._pos_cell(m, pos)])

    def _kernel_write(self, m, a):
        if not self.k49:
            return self.ko.h['vfs_write'](m, a)
        pos = m.stack_arg(0) | m.stack_arg(1) << 32
        return self.ko.h['vfs_write'](m, [a[0], a[1], a[2], self._pos_cell(m, pos)])

    # the wall clock as struct timespec64, from the tester's CamOsGetTimeOfDay ({u32 sec, u32 nsec})
    def _timeofday64(self, m, a):
        cell = self._pos_cell(m, 0)
        self.ko.h['CamOsGetTimeOfDay'](m, [cell])
        sec, nsec = struct.unpack('<II', m.read(cell, 8))
        m.write(a[0], struct.pack('<qi', sec, nsec))
        return 0

    # the raw monotonic clock from the tester's CamOsGetMonotonicTime ({u32 sec, u32 nsec})
    def _raw_ns(self, m, a):
        cell = self._pos_cell(m, 0)
        if 'CamOsGetMonotonicTime' in self.ko.h:
            self.ko.h['CamOsGetMonotonicTime'](m, [cell])
        else:
            m.write(cell, struct.pack('<II', self.now_us // 1000000, self.now_us % 1000000 * 1000))
        sec, nsec = struct.unpack('<II', m.read(cell, 8))
        return self._ktime(m, a, sec * 1000000000 + nsec)

    def _ktime(self, m, a, ns):
        """A call's ktime_t answer: 4.9 writes it where r0 points, 7.3 returns it in r0:r1."""
        if self.k49:
            m.write(a[0], struct.pack('<q', ns))
            return a[0]
        return (ns & 0xFFFFFFFF, ns >> 32)

    def _raw_ts64(self, m, a):
        cell = self._pos_cell(m, 0)
        if 'CamOsGetMonotonicTime' in self.ko.h:
            self.ko.h['CamOsGetMonotonicTime'](m, [cell])
        else:
            m.write(cell, struct.pack('<II', self.now_us // 1000000, self.now_us % 1000000 * 1000))
        sec, nsec = struct.unpack('<II', m.read(cell, 8))
        m.write(a[0], struct.pack('<qi', sec, nsec))
        return 0

    # msys's DMEM: a zeroed buffer at the next physical address, as the stock's CamOsDirectMemAlloc gets it
    def _msys_request_dmem(self, m, a):
        length = m.u32(a[0] + 36)
        va = m.alloc(bytes(max(length, 64)))
        if not hasattr(self, '_dmem_next'):
            self._dmem_next = 0x28000000
        pa = self._dmem_next
        self._dmem_next += (max(length, 64) + 0xFFF) & ~0xFFF
        m.write(a[0] + 40, struct.pack('<QQ', self._dma_addr(pa), va))
        return 0

    def _dma_addr(self, pa):
        """msys's DMA address of a buffer at CPU address pa: on 4.9, asked without a device, the CPU's; on 7.3 the soc
        bus's dma-ranges give the MIU's, the DRAM 0x20000000 lower."""
        return pa if self.k49 or pa < 0x20000000 else pa - 0x20000000

    def _strlen(self, m, a):
        return len(m.cstr(a[0]))

    def _strnlen(self, m, a):
        return len(m.cstr(a[0], a[1]))

    def _strcmp(self, m, a):
        s1, s2 = m.cstr(a[0]), m.cstr(a[1])
        return -1 if s1 < s2 else (1 if s1 > s2 else 0)

    def _strncmp(self, m, a):
        s1, s2 = m.cstr(a[0], a[2]), m.cstr(a[1], a[2])
        return -1 if s1 < s2 else (1 if s1 > s2 else 0)

    def _strchr(self, m, a):
        s = m.cstr(a[0])
        c = a[1] & 0xFF
        if c == 0:
            return a[0] + len(s)
        idx = s.find(bytes([c]))
        return a[0] + idx if idx >= 0 else 0

    def _strstr(self, m, a):
        hay, ndl = m.cstr(a[0]), m.cstr(a[1])
        idx = hay.find(ndl)
        return a[0] + idx if idx >= 0 else 0

    def _strcat(self, m, a):
        dst_s = m.cstr(a[0])
        src_s = m.cstr(a[1]) + b'\0'
        m.write(a[0] + len(dst_s), src_s)
        return a[0]

    def _sprintf(self, m, a):
        txt = fmt_c(m, a[1], a[2:]).encode('latin1')
        m.write(a[0], txt + b'\0')
        return len(txt)

    def _snprintf(self, m, a):
        txt = fmt_c(m, a[2], a[3:]).encode('latin1')
        n = a[1]
        if n > 0:
            m.write(a[0], txt[:n - 1] + b'\0')
        return len(txt)

    def _scnprintf(self, m, a):
        txt = fmt_c(m, a[2], a[3:]).encode('latin1')
        n = a[1]
        if n == 0:
            return 0
        cut = txt[:n - 1]
        m.write(a[0], cut + b'\0')
        return len(cut)

    def _printk(self, m, a):
        txt = fmt_c(m, a[0], a[1:])
        self.logs.append(txt)
        return len(txt)

    @staticmethod
    def _kstrtoull_text(s, base):
        # The kernel's _kstrtoull: "0x" taken for base 16 (or found for base 0), digits to the end with one
        # '\n' allowed after them. Returns (errno, value).
        if base == 0:
            if s[:1] == '0':
                base = 16 if s[1:2].lower() == 'x' and s[2:3] and s[2:3].lower() in '0123456789abcdef' else 8
            else:
                base = 10
        if base == 16 and s[:1] == '0' and s[1:2].lower() == 'x':
            s = s[2:]
        digits = '0123456789abcdef'[:base]
        j = 0
        while j < len(s) and s[j].lower() in digits:
            j += 1
        rest = s[j:]
        if rest[:1] == '\n':
            rest = rest[1:]
        if j == 0 or rest:
            return -22, 0
        v = int(s[:j], base)
        return (-34, 0) if v >> 64 else (0, v)

    def _kstrto(self, m, a, unsigned):
        # kstrtoul / kstrtol on a 32-bit kernel: a '+' taken, a '-' only for the signed one, then the range of a long.
        s = m.cstr(a[0]).decode('latin1')
        neg = not unsigned and s[:1] == '-'
        err, v = self._kstrtoull_text(s[1:] if s[:1] == ('-' if neg else '+') else s, a[1])
        if not err:
            if unsigned:
                err = -34 if v > 0xFFFFFFFF else 0
            elif neg:
                err, v = (-34, 0) if v > 0x80000000 else (0, -v)
            else:
                err = -34 if v > 0x7FFFFFFF else 0
        if err:
            return err & 0xFFFFFFFF
        m.write(a[2], struct.pack('<I', v & 0xFFFFFFFF))
        return 0

    def _kstrtoul(self, m, a):
        return self._kstrto(m, a, True)

    def _kstrtol(self, m, a):
        return self._kstrto(m, a, False)

    def _simple_strtoul(self, m, a):
        s = m.cstr(a[0]).decode('latin1').strip()
        try:
            v = int(s, a[2] or 10)
        except ValueError:
            v = 0
        if a[1]:
            m.write(a[1], struct.pack('<I', a[0] + len(s)))
        return v & 0xFFFFFFFF

    def _camos_strtol(self, m, a):
        # The platform's CamOsStrtol: a leading '-' negates simple_strtoul of the rest, anything else goes to
        # simple_strtoull as it is (no whitespace skipped, no '+').
        s_addr, endp, base = a[0], a[1], a[2]
        if s_addr == 0:
            return 0
        raw = m.cstr(s_addr).decode('latin1')
        i = 0
        sign = 1
        if raw[:1] == '-':
            sign = -1
            i = 1
        b = base
        if b == 0:
            if raw[i:i + 2].lower() == '0x':
                b = 16
                i += 2
            elif raw[i:i + 1] == '0':
                b = 8
            else:
                b = 10
        elif b == 16 and raw[i:i + 2].lower() == '0x':
            i += 2
        j = i
        digits = '0123456789abcdefghijklmnopqrstuvwxyz'[:b]
        while j < len(raw) and raw[j].lower() in digits:
            j += 1
        val = int(raw[i:j], b) * sign if j > i else 0
        if endp:
            m.write(endp, struct.pack('<I', s_addr + (j if j > i else 0)))
        return val & 0xFFFFFFFF

    def _kmalloc(self, m, a):
        return m.alloc(bytes(max(a[0], 1)))

    def _kmem_cache_alloc(self, m, a):
        # the cache is not told apart (kmalloc_caches holds no records): the largest kmalloc cache of this kernel, 8 KiB
        return m.alloc(bytes(8192))

    def _vmalloc(self, m, a):
        return m.alloc(bytes(max(a[0], 1)))

    def _calloc(self, m, a):
        return m.alloc(bytes(max(a[0] * a[1], 1)))

    def _ioremap(self, m, a):
        phys = a[0] | (a[1] << 32)
        size = a[2]
        for rphys, rsize, rva in self.mmio_regions:
            if rphys <= phys and phys + size <= rphys + rsize:
                va = rva + (phys - rphys)
                self.ioremaps.append((phys, size, va))
                return va
        aligned_size = (max(size, 0x1000) + 0xFFF) & ~0xFFF
        va = self._next_dyn_mmio
        self._next_dyn_mmio += aligned_size + 0x10000
        self.add_mmio_region(phys, aligned_size, va)
        self.ioremaps.append((phys, size, va))
        return va

    def _msleep(self, m, a):
        ms = a[0]
        self.now_us += ms * 1000
        self.sleeps.append(('ms', ms))
        if self.on_sleep_cb:
            self.on_sleep_cb(self, 'ms', ms)
        return 0

    def _usleep(self, m, a):
        us = a[0]
        self.now_us += us
        self.sleeps.append(('us', us))
        if self.on_sleep_cb:
            self.on_sleep_cb(self, 'us', us)
        return 0

    # udelay(n) of a constant n: arm_delay_ops.const_udelay(n * UDELAY_MULT), UDELAY_MULT of HZ 100 on both kernels
    UDELAY_MULT = 2147 * 100 + 483648 * 100 // 1000000

    def _const_udelay(self, m, a):
        us = max(round(a[0] / self.UDELAY_MULT), 1)
        self.now_us += us
        self.sleeps.append(('us', us))
        if self.on_sleep_cb:
            self.on_sleep_cb(self, 'us', us)
        return 0

    def _mutex_init(self, m, a):
        self.mutex_ops.append(('init', a[0]))
        return 0

    def _mutex_lock(self, m, a):
        self.mutex_ops.append(('lock', a[0]))
        return 0

    def _mutex_unlock(self, m, a):
        self.mutex_ops.append(('unlock', a[0]))
        return 0

    def _mutex_destroy(self, m, a):
        self.mutex_ops.append(('destroy', a[0]))
        return 0

    def _tsem_init(self, m, a):
        self.sems[a[0]] = a[1]
        return 0

    def _tsem_deinit(self, m, a):
        self.sems.pop(a[0], None)
        return 0

    def _tsem_up(self, m, a):
        self.sems[a[0]] = self.sems.get(a[0], 0) + 1
        return 0

    def _tsem_down(self, m, a):
        if self.sems.get(a[0], 0) > 0:
            self.sems[a[0]] -= 1
            return 0
        if self.on_wait_cb:
            return self.on_wait_cb(self, a[0], -1)
        return -110 & 0xFFFFFFFF

    def _tsem_timed_down(self, m, a):
        if self.sems.get(a[0], 0) > 0:
            self.sems[a[0]] -= 1
            return 0
        if self.on_wait_cb:
            return self.on_wait_cb(self, a[0], a[1])
        return 2

    def _atomic_set(self, m, a):
        m.write(a[0], struct.pack('<I', a[1] & 0xFFFFFFFF))
        return 0

    def _atomic_read(self, m, a):
        return m.u32(a[0])

    def _atomic_inc_return(self, m, a):
        v = (m.u32(a[0]) + 1) & 0xFFFFFFFF
        m.write(a[0], struct.pack('<I', v))
        return v

    def _atomic_dec_return(self, m, a):
        v = (m.u32(a[0]) - 1) & 0xFFFFFFFF
        m.write(a[0], struct.pack('<I', v))
        return v

    def _thread_create(self, m, a):
        if a[0]:
            m.write(a[0], struct.pack('<I', m.alloc(bytes(16))))
        return 0

    def _request_threaded_irq(self, m, a):
        irq, handler, thread_fn, flags = a[0], a[1], a[2], a[3]
        name_p = m.stack_arg(0)
        dev_id = m.stack_arg(1)
        name = m.cstr(name_p).decode('latin1') if name_p else ''
        self._irq_add(irq, {
            'handler': handler, 'thread_fn': thread_fn,     # less the flag 7.3's request_irq adds for every caller
            'flags': flags & ~self.layout['IRQF_COND_ONESHOT'], 'name': name, 'dev_id': dev_id,
        })
        return 0

    def _camos_irq_request(self, m, a):
        irq, handler, name_p, dev_id = a[0], a[1], a[2], a[3]
        name = m.cstr(name_p).decode('latin1') if name_p else ''
        self._irq_add(irq, {
            'handler': handler, 'thread_fn': 0,
            'flags': 0, 'name': name, 'dev_id': dev_id,
        })
        return 0

    def _free_irq(self, m, a):
        """free_irq(irq, dev_id) / CamOsIrqFree(irq, dev_id): only that dev_id's handler leaves the line."""
        line = self.irq_lines.get(a[0], [])
        for i, info in enumerate(line):
            if info['dev_id'] == a[1]:
                del line[i]
                break
        if line:
            self.irqs[a[0]] = line[-1]
        else:
            self.irq_lines.pop(a[0], None)
            self.irqs.pop(a[0], None)
        return 0

    def _queue_work_on(self, m, a):
        wq, work_ptr = a[1], a[2]
        fn_ptr = m.u32(work_ptr + 12)
        self.work_queue.append((wq, work_ptr, fn_ptr))
        return 1

    def _find_symbol(self, m, a):
        name = m.cstr(a[0]).decode('latin1')
        if name in self.exports and name in self.ko.syms:
            self.find_symbol_calls.append((name, True))
            if name not in self._ksym_cache:
                name_ptr = m.alloc(name.encode('latin1') + b'\0')
                val = self.ko.syms[name]
                self._ksym_cache[name] = m.alloc(struct.pack('<II', val, name_ptr))
            return self._ksym_cache[name]
        self.find_symbol_calls.append((name, False))
        return 0

    # ---- Device tree & clocks ----

    def _get_or_alloc_dt_node(self, compat):
        if compat not in self.dt:
            return 0
        if compat not in self._dt_node_by_compat:
            ptr = self.ko.alloc(compat.encode('latin1') + b'\0' + bytes(64))
            self._dt_node_by_compat[compat] = ptr
            self._dt_nodes[ptr] = compat
        return self._dt_node_by_compat[compat]

    def _of_find_compatible_node(self, m, a):
        compat = m.cstr(a[2]).decode('latin1') if a[2] else ''
        return self._get_or_alloc_dt_node(compat)

    def _of_find_device_by_node(self, m, a):
        compat = self._dt_nodes.get(a[0])
        if not compat:
            return 0
        pdev = self.ko.alloc(bytes(512))
        self._pdevs[pdev] = compat
        m.write(pdev + self.layout['PDEV_DEV'] + self.layout['DEV_OF_NODE'], struct.pack('<I', a[0]))
        return pdev

    def _of_match_node(self, m, a):
        """The entry of a struct of_device_id table (name 32, type 32, compatible 128, data) the node matches."""
        compat, p = self._dt_nodes.get(a[1]), a[0]
        while compat and any(m.read(p, 0xc0)):
            if m.cstr(p + 0x40).decode('latin1') == compat:
                return p
            p += 0xc4
        return 0

    def _of_device_is_available(self, m, a):
        compat = self._dt_nodes.get(a[0])
        if not compat:
            return 0
        st = self.dt[compat].get('status', 'ok')
        return 1 if st in ('ok', 'okay') else 0

    def _of_read_u32_array(self, m, a):
        compat = self._dt_nodes.get(a[0])
        prop = m.cstr(a[1]).decode('latin1') if a[1] else ''
        out_p, sz_min = a[2], a[3]
        sz_max = m.stack_arg(0)
        if not compat or prop not in self.dt[compat]:
            return -22 & 0xFFFFFFFF
        vals = self.dt[compat][prop]
        if len(vals) < sz_min:
            return -75 & 0xFFFFFFFF
        n = min(len(vals), sz_max) if sz_max else sz_min
        m.write(out_p, struct.pack(f'<{n}I', *[v & 0xFFFFFFFF for v in vals[:n]]))
        return n

    def _of_read_u32_index(self, m, a):
        compat = self._dt_nodes.get(a[0])
        prop = m.cstr(a[1]).decode('latin1') if a[1] else ''
        idx, out_p = a[2], a[3]
        if not compat or prop not in self.dt[compat]:
            return -22 & 0xFFFFFFFF
        vals = self.dt[compat][prop]
        if idx >= len(vals):
            return -75 & 0xFFFFFFFF
        m.write(out_p, struct.pack('<I', vals[idx] & 0xFFFFFFFF))
        return 0

    def _cam_of_read_u32(self, m, a):
        compat = self._dt_nodes.get(a[0])
        prop = m.cstr(a[1]).decode('latin1') if a[1] else ''
        out_p = a[2]
        if not compat or prop not in self.dt[compat]:
            return -22 & 0xFFFFFFFF
        m.write(out_p, struct.pack('<I', self.dt[compat][prop][0] & 0xFFFFFFFF))
        return 0

    def _cam_of_read_u32_array(self, m, a):
        compat = self._dt_nodes.get(a[0])
        prop = m.cstr(a[1]).decode('latin1') if a[1] else ''
        out_p, sz = a[2], a[3]
        if not compat or prop not in self.dt[compat]:
            return -22 & 0xFFFFFFFF
        vals = self.dt[compat][prop]
        if len(vals) < sz:
            return -75 & 0xFFFFFFFF
        m.write(out_p, struct.pack(f'<{sz}I', *[v & 0xFFFFFFFF for v in vals[:sz]]))
        return 0

    def _irq_of_parse_and_map(self, m, a):
        compat = self._dt_nodes.get(a[0])
        idx = a[1]
        if not compat:
            return 0
        irqs = self.dt[compat].get('interrupts', [])
        return irqs[idx] if 0 <= idx < len(irqs) else 0

    def _of_irq_to_resource(self, m, a):
        irq = self._irq_of_parse_and_map(m, a)
        if irq == 0:
            return 0
        if a[2]:
            m.write(a[2] + OFF_RES_START, struct.pack('<QQ', irq, irq))
            m.write(a[2] + OFF_RES_FLAGS, struct.pack('<I', 0x400))
        return irq

    def _of_address_to_resource(self, m, a):
        compat = self._dt_nodes.get(a[0])
        idx, res_p = a[1], a[2]
        if not compat:
            return -22 & 0xFFFFFFFF
        regs = self.dt[compat].get('reg', [])
        if idx < 0 or idx >= len(regs):
            return -22 & 0xFFFFFFFF
        start, length = regs[idx]
        m.write(res_p + OFF_RES_START, struct.pack('<QQ', start, start + length - 1))
        m.write(res_p + OFF_RES_FLAGS, struct.pack('<I', 0x200))
        self.of_reg_reads.append((compat, idx, start, length))
        return 0

    def _alloc_clk(self, name):
        """A clock the module takes by its name in the node: recorded under the test's name for it; its state kept
        under the driver's (7.3)."""
        ptr = self.ko.alloc(name.encode('latin1') + b'\0' + bytes(32))
        self._clks[ptr] = {'name': self.clock_board.get(name, name), 'id': self.clock_ids.get(name, name),
                           'rate': 432000000, 'prepared': 0, 'enabled': 0}
        return ptr

    def _of_clk_get(self, m, a):
        compat = self._dt_nodes.get(a[0])
        idx = a[1]
        if not compat:
            return (-2) & 0xFFFFFFFF
        clks = self.dt[compat].get('clocks', [])
        if idx < 0 or idx >= len(clks) or clks[idx] is None:
            return (-2) & 0xFFFFFFFF
        name = clks[idx]
        ptr = self._alloc_clk(name)
        self.clk_ops.append(('get', self._clks[ptr]['name'], idx))
        return ptr

    def _of_clk_get_by_name(self, m, a):
        compat = self._dt_nodes.get(a[0])
        want = m.cstr(a[1]).decode('latin1') if a[1] else ''
        if not compat:
            return (-2) & 0xFFFFFFFF
        clks = self.dt[compat].get('clocks', [])
        if want in clks:
            ptr = self._alloc_clk(want)
            self.clk_ops.append(('get_by_name', self._clks[ptr]['name'], 0))
            return ptr
        return (-2) & 0xFFFFFFFF

    def _of_clk_get_parent_count(self, m, a):
        compat = self._dt_nodes.get(a[0])
        if not compat:
            return 0
        return len(self.dt[compat].get('clocks', []))

    def _of_clk_get_parent_name(self, m, a):
        compat = self._dt_nodes.get(a[0])
        idx = a[1]
        if not compat:
            return 0
        clks = self.dt[compat].get('clocks', [])
        if idx < 0 or idx >= len(clks) or clks[idx] is None:
            return 0
        return m.alloc(clks[idx].encode('latin1') + b'\0')

    def _clk_prepare(self, m, a):
        c = self._clks.get(a[0])
        if c:
            c['prepared'] += 1
            self.clk_ops.append(('prepare', c['name'], c['prepared']))
        return 0

    def _clk_unprepare(self, m, a):
        c = self._clks.get(a[0])
        if c:
            c['prepared'] -= 1
            self.clk_ops.append(('unprepare', c['name'], c['prepared']))
        return 0

    def clock_mark(self):
        """A point in the generator's writes, and the clock driver's start counts there."""
        return len(self.gen_writes), dict(self._driver_counts)

    def clock_level_at(self, name, mark):
        """A generator clock as its register held it at mark."""
        reg = clock_fields()[name][0]
        old = next((was for r, was, _ in self.gen_writes[mark[0]:] if r == reg), self.riu_rd16(CLOCK_BANK, reg))
        return clock_level(name, old)

    def clocks_changed(self, mark):
        """The generator's clocks whose level changed since mark, as its registers hold them: name -> (source while it
        runs, else None; whether it runs)."""
        regs = {r for r, _, _ in self.gen_writes[mark[0]:]}
        return {n: level for n, (reg, *_) in sorted(clock_fields().items())
                if reg in regs and (level := self.clock_level(n)) != self.clock_level_at(n, mark)}

    def clock_level(self, name):
        """A generator clock as its register holds it now."""
        return clock_level(name, self.riu_rd16(CLOCK_BANK, clock_fields()[name][0]))

    def _generator_clock(self, c):
        """A clock's name in the clock generator's driver, None for a clock not in the generator; the 4.9 board names
        it CLK_<that name>."""
        name = c.get('id', c['name'])
        name = name[4:] if name.startswith('CLK_') and name[4:] in clock_fields() else name
        return name if name in clock_fields() else None

    def _driver_writes(self, name, source=None, count=0):
        """The clock driver's write of a generator clock's field, as clk-mercury6 does it (4.9's driver writes the
        same field): a source at its position, the stop bit cleared at the first start and set at the last stop. The
        count is the clock's across every handle; a stop of a clock nobody holds is refused, as the framework does.
        On 4.9 the count starts at the driver's own for a clock the board starts at boot, if it runs when first set
        (7.3's clk-mercury6 takes none)."""
        reg, shift, width, stop = clock_fields()[name]
        value = was = self.riu_rd16(CLOCK_BANK, reg)
        if source is not None and shift >= 0:
            value = value & ~((1 << width) - 1 << shift) | source << shift
        if count:
            before = self._driver_counts.get(name, int(self.k49 and name in stock_started_clocks() and
                                                        clock_level(name, was)[1]))
            self._driver_counts[name] = after = max(before + count, 0)
            if stop >= 0 and before == 0 and after > 0:
                value &= ~(1 << stop)
            elif stop >= 0 and before > 0 and after == 0:
                value |= 1 << stop
        if value != was:
            self.gen_writes.append((reg, was, False))
            self.riu_wr16(CLOCK_BANK, reg, value)

    def _clk_enable(self, m, a):
        c = self._clks.get(a[0])
        if c:
            c['enabled'] += 1
            if self._generator_clock(c):
                self._driver_writes(self._generator_clock(c), count=1)
            self.clk_ops.append(('enable', c['name'], c['enabled']))
        return 0

    def _clk_disable(self, m, a):
        c = self._clks.get(a[0])
        if c:
            c['enabled'] -= 1
            if self._generator_clock(c):
                self._driver_writes(self._generator_clock(c), count=-1)
            self.clk_ops.append(('disable', c['name'], c['enabled']))
        return 0

    def _clk_is_enabled(self, m, a):
        """A generator clock runs as its register holds it (clk-mercury6's is_enabled); another as its count."""
        c = self._clks.get(a[0])
        if not c:
            return 0
        name = self._generator_clock(c)
        return int(self.clock_level(name)[1] if name else c['enabled'] > 0)

    def _clk_set_rate(self, m, a):
        c = self._clks.get(a[0])
        if c:
            c['rate'] = a[1]
            name = self._generator_clock(c)
            source = clock_source_by_rate(name, a[1]) if name else None
            if source is not None:
                self._driver_writes(name, source=source)
            self.clk_ops.append(('set_rate', c['name'], a[1]))
        return 0

    def _clk_round_rate(self, m, a):
        return a[1]

    def _clk_get_rate(self, m, a):
        c = self._clks.get(a[0])
        return c['rate'] if c else 0

    def _clk_set_parent(self, m, a):
        c = self._clks.get(a[0])
        p = self._clks.get(a[1])
        if c:
            self.clk_ops.append(('set_parent', c['name'], p['name'] if p else a[1]))
            if p and '#' in p['name']:
                if self._generator_clock(c):
                    self._driver_writes(self._generator_clock(c), source=int(p['name'].rpartition('#')[2]))
        return 0

    def _clk_parent_by_index(self, m, a):
        """A clock's source at a position: a clk_hw whose clk is the clock named '<clock>#<position>', a generator
        clock's at its rate; the clock stands for its hw (__clk_get_hw)."""
        c = self._clks.get(a[0])
        if not c:
            return 0
        key = (c['name'], a[1])
        if key not in self._clk_sources:
            source = self._alloc_clk('%s#%d' % key)
            name = self._generator_clock(c)
            if name:            # a generator source runs at its rate in the clock driver's tables
                self._clks[source]['rate'] = _clock_tables['sources'][name].get(a[1], 0)
            self._clk_sources[key] = m.alloc(struct.pack('<III', 0, source, 0))
        return self._clk_sources[key]

    def _clk_put(self, m, a):
        c = self._clks.pop(a[0], None)
        if c:
            self.clk_ops.append(('put', c['name'], 0))
        return 0

    # ---- Devices & platform ----

    def _misc_register(self, m, a):
        ptr = a[0]
        name = m.cstr(m.u32(ptr + OFF_MISC_NAME)).decode('latin1')
        if name in self.misc_devs:
            return (-16) & 0xFFFFFFFF
        self.misc_devs[name] = {
            'ptr': ptr,
            'fops': m.u32(ptr + OFF_MISC_FOPS),
            'parent': m.u32(ptr + OFF_MISC_PARENT),
        }
        return 0

    def _misc_deregister(self, m, a):
        ptr = a[0]
        for k, v in list(self.misc_devs.items()):
            if v['ptr'] == ptr:
                del self.misc_devs[k]
        return 0

    def _alloc_chrdev_region(self, m, a):
        dev_out, baseminor, count, name_p = a[0], a[1], a[2], a[3]
        name = m.cstr(name_p).decode('latin1') if name_p else ''
        major = self._next_devt_major
        self._next_devt_major -= 1
        devt = (major << 20) | (baseminor & 0xFFFFF)
        m.write(dev_out, struct.pack('<I', devt))
        self.chr_regions[devt] = (count, name)
        return 0

    def _unregister_chrdev_region(self, m, a):
        self.chr_regions.pop(a[0], None)
        return 0

    def _cdev_alloc(self, m, a):
        return m.alloc(bytes(128))

    def _cdev_init(self, m, a):
        m.write(a[0] + 36, struct.pack('<I', a[1]))
        return 0

    def _cdev_add(self, m, a):
        cdev_p, devt, count = a[0], a[1], a[2]
        fops = m.u32(cdev_p + 36)
        self.cdevs[devt] = (cdev_p, fops, count)
        return 0

    def _cdev_del(self, m, a):
        for k, v in list(self.cdevs.items()):
            if v[0] == a[0]:
                del self.cdevs[k]
        return 0

    def _device_create(self, m, a):
        cls, parent, devt, drvdata = a[0], a[1], a[2], a[3]
        fmt_p = m.stack_arg(0)
        fmt_s = m.cstr(fmt_p).decode('latin1') if fmt_p else ''
        if '%s' in fmt_s:
            arg_p = m.stack_arg(1)
            name = fmt_s.replace('%s', m.cstr(arg_p).decode('latin1') if arg_p else '(null)', 1)
        else:
            name = fmt_s
        dev_p = m.alloc(bytes(256))
        self.devices[dev_p] = {
            'ptr': dev_p, 'cls': cls, 'devt': devt, 'name': name, 'parent': parent, 'drvdata': drvdata,
            'class_name': self.classes.get(cls, ''),
        }
        return dev_p

    def _device_destroy(self, m, a):
        # the kernel's class_find_device_by_devt: the class's first device of that number
        dev = next((p for p, d in self.devices.items() if d['cls'] == a[0] and d['devt'] == a[1]), None)
        if dev is not None:
            del self.devices[dev]
        return 0

    def _device_unregister(self, m, a):
        if self.devices.pop(a[0], None) is None:
            self.stale_unregisters.append(a[0])
        return 0

    def _device_create_file(self, m, a):
        self.dev_files.append((a[0], a[1]))
        return 0

    def _device_remove_file(self, m, a):
        self.dev_files = [x for x in self.dev_files if x != (a[0], a[1])]
        return 0

    def _class_create(self, m, a):
        name = m.cstr(a[1]).decode('latin1') if a[1] else ''
        cls_p = m.alloc(name.encode('latin1') + b'\0' + bytes(64))
        self.classes[cls_p] = name
        return cls_p

    def _class_destroy(self, m, a):
        self.classes.pop(a[0], None)
        return 0

    def _platform_driver_register(self, m, a):
        self.platform_drivers.append(a[0])
        return 0

    def _platform_driver_unregister(self, m, a):
        if a[0] in self.platform_drivers:
            self.platform_drivers.remove(a[0])
        return 0

    # ---- Platform power / MIU ----

    def _get_core_voltage(self, m, a):
        name = m.cstr(a[0]).decode('latin1') if a[0] else ''
        self.voltage_calls.append(('get', name, self.core_voltage))
        if self.core_voltage_ret == 0 and a[1]:
            m.write(a[1], struct.pack('<i', self.core_voltage))
        return self.core_voltage_ret & 0xFFFFFFFF

    def _set_core_voltage(self, m, a):
        name = m.cstr(a[0]).decode('latin1') if a[0] else ''
        self.voltage_calls.append(('set', name, a[1]))
        return 0

    def _miu_to_phys(self, m, a):
        miu = a[0] | (a[1] << 32)
        phys = miu + MIU0_PHYS_BASE
        return (phys & 0xFFFFFFFF, (phys >> 32) & 0xFFFFFFFF)

    def _phys_to_miu(self, m, a):
        phys = a[0] | (a[1] << 32)
        miu = phys - MIU0_PHYS_BASE if phys >= MIU0_PHYS_BASE else phys
        return (miu & 0xFFFFFFFF, (miu >> 32) & 0xFFFFFFFF)

    # ---- ARM EABI division ----

    def _aeabi_uidiv(self, m, a):
        return (a[0] // a[1]) if a[1] else 0

    def _aeabi_idiv(self, m, a):
        if a[1] == 0:
            return 0
        x, y = s32(a[0]), s32(a[1])
        return int(x / y) & 0xFFFFFFFF

    def _aeabi_uidivmod(self, m, a):
        if a[1] == 0:
            return (0, 0)
        return (a[0] // a[1], a[0] % a[1])

    def _aeabi_idivmod(self, m, a):
        if a[1] == 0:
            return (0, 0)
        x, y = s32(a[0]), s32(a[1])
        q = int(x / y)
        r = x - q * y
        return (q & 0xFFFFFFFF, r & 0xFFFFFFFF)

    # ARM's do_div helper: the dividend in r0:r1, the divisor in r4; the quotient back in r2:r3, the remainder in r1
    def _do_div64(self, m, a):
        from unicorn.arm_const import UC_ARM_REG_R4
        q, r = divmod(a[0] | a[1] << 32, m.u.reg_read(UC_ARM_REG_R4))
        return (a[0], r & 0xFFFFFFFF, q & 0xFFFFFFFF, q >> 32 & 0xFFFFFFFF)

    def _div64_u64(self, m, a):
        q = (a[0] | a[1] << 32) // (a[2] | a[3] << 32)
        return (q & 0xFFFFFFFF, q >> 32)

    def _div64_u64_rem(self, m, a):     # u64 div64_u64_rem(u64 dividend, u64 divisor, u64 *remainder)
        q, r = divmod(a[0] | a[1] << 32, a[2] | a[3] << 32)
        m.write(m.stack_arg(0), struct.pack('<Q', r))
        return (q & 0xFFFFFFFF, q >> 32)

    def _aeabi_uldivmod(self, m, a):
        num = a[0] | (a[1] << 32)
        den = a[2] | (a[3] << 32)
        if den == 0:
            return (0, 0, 0, 0)
        q, r = divmod(num, den)
        return (q & 0xFFFFFFFF, (q >> 32) & 0xFFFFFFFF,
                r & 0xFFFFFFFF, (r >> 32) & 0xFFFFFFFF)

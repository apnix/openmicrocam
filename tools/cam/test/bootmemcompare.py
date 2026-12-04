#!/usr/bin/env python3
"""The boot memory border of microcam_sys (kmods/microcam-sys/sys_boot.c), its answers on 4.9 against 7.3.
4.9: the stock kernel image's own boot parameter parsers (LX_MEM=, mma_heap=, mma_memblock_remove=, mmap_reserved=) and
its reservation of the heap and the logo run under unicorn on the camera's command line — the stock line with the
heap and Linux's size the installer sets (camera/install.sh) — over a model of memblock (the stock DT's memory, which prom_meminit
replaces with LX_MEM's, less the kernel image and what memblock_reserve took, searched from the top as memblock does);
the arrays they fill are the data our 4.9 border reads.
7.3: our built-in mercury6-bootmem (kernel/src), built as a module of the 7.3 tree, reads kernel/camera.dts as the
trial's build makes it, and our 7.3 border asks it.
Compared: each media heap (name, start, size), each range of Linux's memory, and each release: the name and size it
hands free_reserved_area (the virtual addresses are not compared: the kernel patches a module's phys-to-virt code at
load, the emulator does not), the pages it returns, the heap list after it, a second release, an unknown name. On 4.9
alone: a heap the stock boot found no place for is not listed and not given back.

usage: bootmemcompare.py [-v]
  needs: uv run --with-requirements tools/cam/test/requirements.txt (the pinned unicorn, pyelftools).
  Exit 0 when every case matches, 1 on any mismatch."""
import argparse
import os
import re
import struct
import sys

from unicorn.arm_const import UC_ARM_REG_R1

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
from koload import Image, Ko  # noqa: E402
import klayout  # noqa: E402
from sdmmc_pads import _cells, _fdt, _strings  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

KERNEL_IMAGE = os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'kernel-Image')
KSYMS = os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'kallsyms.txt')
# the stock bootargs (kernel-platform.md §11.1); the installer changes the heap's size and LX_MEM in it
STOCK_LINE = ('console=ttyS0,115200 root=/dev/mtdblock2 rootfstype=squashfs ro init=/linuxrc LX_MEM=0xffe0000 '
              'mma_heap=mma_heap_name0,miu=0,sz=0x9000000 mma_memblock_remove=1 cma=2M@0x23800000 '
              'mmap_reserved=fb,miu=0,sz=0x800000,max_start_off=0xF700000,max_end_off=0xFF00000')
# the stock image's code that runs: the parsers, the reservations and the library calls they make
STOCK_CODE = ('get_mma_memblock_remove', 'setup_mma_info', 'setup_mmap_reserved_info', 'deal_with_reserved_mmap',
              'deal_with_reserve_mma_heap', 'LX_MEM_setup', 'LX_MEM2_setup', 'LX_MEM3_setup', 'parse_mmaheap_config',
              'strchr', 'strncpy', 'strncmp', 'strlen', 'strstr', 'skip_spaces', 'sscanf', 'vsscanf',
              'simple_strtoull', 'simple_strtoul', 'simple_strtol', 'simple_strtoll', '_parse_integer_fixup_radix',
              '_parse_integer', 'memcmp', 'prom_meminit', 'get_boot_mem_info')
PARAMS = (('LX_MEM', 'LX_MEM_setup'), ('LX_MEM2', 'LX_MEM2_setup'), ('LX_MEM3', 'LX_MEM3_setup'),
          ('mma_heap', 'setup_mma_info'), ('mma_memblock_remove', 'get_mma_memblock_remove'),
          ('mmap_reserved', 'setup_mmap_reserved_info'))
BOOT_SZ, BOOT_N = 56, 30	# struct MMA_BootArgs_Config (§11.3), the arrays' length
PHYS = 0x20000000


def camera_line():
    """STOCK_LINE as camera/install.sh rewrites it."""
    text = open(os.path.join(REPO, 'camera/install.sh')).read()
    heap = re.search(r'^HEAP_OURS=(0x[0-9A-Fa-f]+)', text, re.M).group(1)
    lx = re.search(r'^LX_OURS=(0x[0-9A-Fa-f]+)', text, re.M).group(1)
    return re.sub(r'(mma_heap=\S*sz=)0x9000000', r'\g<1>' + heap, STOCK_LINE.replace('LX_MEM=0xffe0000', 'LX_MEM=' + lx))


def _spans():
    """[lo, hi) of each STOCK_CODE function: from its kallsyms address to the next symbol's."""
    addrs = sorted({int(line.split()[0], 16) for line in open(KSYMS)})
    at = {}
    for line in open(KSYMS):
        a, t, n = line.split()[:3]
        if t in 'tT':
            at.setdefault(n, int(a, 16))
    out = []
    for lo in sorted(at[n] for n in STOCK_CODE):
        hi = next(a for a in addrs if a > lo)
        if out and out[-1][1] == lo:	# adjacent ones as one span: Image hooks the gaps between spans
            out[-1] = (out[-1][0], hi)
        else:
            out.append((lo, hi))
    return out


class Memblock:
    """memblock as the stock early boot holds it for these calls, physical ranges [start, end)."""

    def __init__(self, image):
        end = image.syms['_end'] - 0xc0000000 + PHYS
        self.memory, self.reserved, self.calls = [(PHYS, PHYS + 0x6000000)], [(PHYS, end)], []	# the stock DT's memory

    def _edge(self, e, v):
        e.u.reg_write(UC_ARM_REG_R1, v >> 32)
        return v & 0xFFFFFFFF

    def _free(self):
        out = []
        for lo, hi in sorted(self.memory):
            if out and lo <= out[-1][1]:
                out[-1][1] = max(out[-1][1], hi)
            else:
                out.append([lo, hi])
        for r_lo, r_hi in self.reserved:
            cut = []
            for lo, hi in out:
                if r_hi <= lo or r_lo >= hi:
                    cut.append([lo, hi])
                    continue
                if lo < r_lo:
                    cut.append([lo, r_lo])
                if r_hi < hi:
                    cut.append([r_hi, hi])
            out = cut
        return out

    def add(self, e, a):
        self.calls.append(('arm_add_memory', a[0] | a[1] << 32, a[2] | a[3] << 32))
        self.memory.append((a[0] | a[1] << 32, (a[0] | a[1] << 32) + (a[2] | a[3] << 32)))
        return 0

    def reserve(self, e, a):
        base, size = a[0] | a[1] << 32, a[2] | a[3] << 32
        self.calls.append(('memblock_reserve', base, size))
        self.reserved.append((base, base + size))
        return 0

    def remove(self, e, a):
        base, size = a[0] | a[1] << 32, a[2] | a[3] << 32
        self.calls.append(('memblock_remove', base, size))
        self.memory = [(lo, hi) for lo, hi in self.memory if hi <= base or lo >= base + size] + \
                      [(lo, base) for lo, hi in self.memory if lo < base < hi] + \
                      [(base + size, hi) for lo, hi in self.memory if lo < base + size < hi]
        return 0

    def find(self, e, a):
        start, end = a[0] | a[1] << 32, a[2] | a[3] << 32
        size = e.stack_arg(0) | e.stack_arg(1) << 32
        align = e.stack_arg(2) | e.stack_arg(3) << 32
        got = 0
        for lo, hi in reversed(self._free()):
            hi, lo = min(hi, end), max(lo, start)
            top = (hi - size) & ~(align - 1)
            if hi >= size and top >= lo:
                got = top
                break
        return self._edge(e, got)


def stock_boot(line, verbose=False):
    """The stock image's parsers and reservations on `line`: (image, memblock, the printed lines)."""
    printed = []

    def printk(e, a):
        printed.append(e.cstr(a[0]).decode(errors='replace'))
        return 0

    holder = {}
    h = {'printk': printk,
         'arm_add_memory': lambda e, a: holder['mb'].add(e, a),
         'memblock_reserve': lambda e, a: holder['mb'].reserve(e, a),
         'memblock_remove': lambda e, a: holder['mb'].remove(e, a),
         'memblock_find_in_range': lambda e, a: holder['mb'].find(e, a),
         'memblock_start_of_DRAM': lambda e, a: holder['mb']._edge(e, min(m[0] for m in holder['mb'].memory)),
         'memblock_end_of_DRAM': lambda e, a: holder['mb']._edge(e, max(m[1] for m in holder['mb'].memory))}
    e = Image(KERNEL_IMAGE, KSYMS, h, _spans())
    mb = holder['mb'] = Memblock(e)
    e.write(e.syms['__pv_phys_pfn_offset'], struct.pack('<I', PHYS >> 12))	# head.S's, from where it runs
    for word in line.split():
        key, _, val = word.partition('=')
        for name, fn in PARAMS:
            if key == name:
                assert e.call(fn, [e.alloc(val.encode() + b'\0')]) == 0
    e.call('prom_meminit', [])
    e.call('deal_with_reserve_mma_heap', [])
    if verbose:
        print('stock printk:', ' | '.join(p.strip() for p in printed if p.strip()))
        print('stock memblock:', ', '.join(f'{c[0]} {c[1]:#x}+{c[2]:#x}' for c in mb.calls))
    return e, mb


def stock_arrays(e):
    """{symbol: bytes} of the data the stock kernel exports to sys."""
    out = {n: e.read(e.syms[n], BOOT_SZ * BOOT_N) for n in ('mma_config', 'mmap_reserved_config')}
    for n in ('mstar_driver_boot_mma_buffer_num', 'mstar_driver_boot_mmap_reserved_buffer_num', 'lx_mem_addr',
              'lx_mem_size', 'lx_mem2_addr', 'lx_mem2_size', 'lx_mem3_addr', 'lx_mem3_size'):
        out[n] = e.read(e.syms[n], 4)
    return out


SYS = os.path.join(REPO, 'kmods/microcam-sys')
BUILTIN = os.path.join(REPO, 'kernel/src/arch/arm/mach-mstar/mercury6-bootmem.c')
LICENSE = b'#include <linux/module.h>\nMODULE_LICENSE("GPL");\nMODULE_DESCRIPTION("bootmemcompare");\n'


def border_ko(rel):
    """sys's border (sys_boot.c) as a module of `rel`; on 7.3 with our built-in beside it (its initcall: init_module)."""
    files = {f: open(os.path.join(SYS, f), 'rb').read() for f in ('sys_boot.c', 'sys_boot.h')}
    files['license.c'] = LICENSE
    objs, renamed = 'sys_boot.o license.o', ''
    if rel != '4.9.227':
        files['mercury6-bootmem.c'] = open(BUILTIN, 'rb').read()
        objs += ' mercury6-bootmem.o'
        # the kernel the tree built has the built-in too: its exports take other names in the module
        renamed = ' '.join(f'-D{n}=t_{n}' for n in ('mc_bootmem_area', 'mc_bootmem_linux', 'mc_bootmem_release'))
    out = klayout.build(rel, 'bootmem', files, f'obj-m := bootmem.o\nbootmem-y := {objs}\n'
                        f'ccflags-y := -I{REPO}/kernel/src/include {renamed}\n')
    return os.path.join(out, 'bootmem.ko')


class Border:
    """One build of the border with the kernel under it played: the answers and what it handed free_reserved_area."""

    def answers(self):
        m, L = self.m, self.L
        a = m.alloc(bytes(L['AREA_BYTES']))
        out = {}
        for fn in ('boot_heap', 'boot_linux'):
            got = []
            while m.call(fn, [len(got), a]) & 0xFF:
                name = m.u32(a + L['AREA_NAME'])
                got.append((m.cstr(name).decode() if name else None,
                            struct.unpack('<Q', m.read(a + L['AREA_START'], 8))[0],
                            struct.unpack('<Q', m.read(a + L['AREA_SIZE'], 8))[0]))
            out[fn] = got
        return out

    def release(self, name, heap):
        self.freed = []
        r = self.m.call('boot_release', [self.m.alloc(name.encode() + b'\0'), int(heap)])
        r = r - (1 << 32) if r & 0x80000000 else r
        errno = {-self.L['ENOENT']: '-ENOENT', -self.L['EINVAL']: '-EINVAL'}
        return errno.get(r, r), self.freed

    def _free(self, m, a):
        """free_reserved_area(start, end, poison, name): its size, poison and name; the pages it frees."""
        self.freed.append((a[1] - a[0], a[2] - (1 << 32) if a[2] & 0x80000000 else a[2], m.cstr(a[3]).decode()))
        return (a[1] - a[0]) >> 12

    def _common(self):
        return {'free_reserved_area': self._free, 'strcmp': lambda m, a: (m.cstr(a[0]) > m.cstr(a[1])) -
                (m.cstr(a[0]) < m.cstr(a[1])), 'printk': lambda m, a: 0, '_printk': lambda m, a: 0,
                'memset': lambda m, a: m.write(a[0], bytes([a[1] & 0xFF]) * a[2]) or a[0]}


class Ours49(Border):
    """Our 4.9 build over the data the stock parsers filled."""

    def __init__(self, arrays):
        self.L = klayout.load('4.9.227', 'bootmem')
        self.m = Ko(border_ko('4.9.227'), self._common(), data=arrays)


class Ours73(Border):
    """Our 7.3 build: the built-in's init reads the device tree, the border asks it. The device tree calls are played
    over kernel/camera.dts as the trial's build makes it."""

    def __init__(self):
        self.L = klayout.load('7.3.6', 'bootmem')
        self.nodes, _ = _fdt(open(klayout.dtb('7.3.6', 'camera', os.path.join(REPO, 'kernel/camera.dts')),
                                  'rb').read())
        h = self._common()
        h.update({'of_find_node_opts_by_path': lambda m, a: self._node(m.cstr(a[0]).decode()),
                  'of_get_next_available_child': self._next_child,
                  'of_find_node_by_type': self._by_type,
                  'of_address_to_resource': self._resource,
                  'of_device_is_compatible': lambda m, a: int(m.cstr(a[1]).decode() in _strings(
                      self.props(a[0]).get('compatible', b''))),
                  'of_property_read_bool': lambda m, a: int(m.cstr(a[1]).decode() in self.props(a[0])),
                  'of_node_put': lambda m, a: 0, 'mutex_lock': lambda m, a: 0, 'mutex_unlock': lambda m, a: 0})
        self.at, self.path = {}, {}
        self.m = Ko(border_ko('7.3.6'), h)
        assert self.m.call('init_module', []) == 0

    def _node(self, path):
        if path not in self.nodes:
            return 0
        if path not in self.at:
            m, L = self.m, self.L
            n = bytearray(L['NODE_BYTES'])
            struct.pack_into('<I', n, L['NODE_NAME'], m.alloc(path.rsplit('/', 1)[1].split('@')[0].encode() + b'\0'))
            self.at[path] = m.alloc(bytes(n))
            self.path[self.at[path]] = path
        return self.at[path]

    def props(self, node):
        return self.nodes[self.path[node]]

    def _next_child(self, m, a):
        parent = self.path[a[0]]
        kids = [p for p in self.nodes if p.rsplit('/', 1)[0] == parent and p != parent and
                self.nodes[p].get('status', b'okay\0') in (b'okay\0', b'ok\0')]
        after = kids.index(self.path[a[1]]) + 1 if a[1] else 0
        return self._node(kids[after]) if after < len(kids) else 0

    def _by_type(self, m, a):
        want = m.cstr(a[1]) + b'\0'
        paths = list(self.nodes)
        after = paths.index(self.path[a[0]]) + 1 if a[0] else 0
        return next((self._node(p) for p in paths[after:] if self.nodes[p].get('device_type') == want), 0)

    def _resource(self, m, a):
        path, L = self.path[a[0]], self.L
        parent = self.nodes[path.rsplit('/', 1)[0] or '/']
        ac, sc = (_cells(parent.get(k, struct.pack('>I', d)))[0] for k, d in (('#address-cells', 2), ('#size-cells', 1)))
        reg = _cells(self.nodes[path].get('reg', b''))
        k = a[1] * (ac + sc)
        if k + ac + sc > len(reg):
            return -self.L['EINVAL']
        num = lambda c: sum(v << 32 * (len(c) - 1 - j) for j, v in enumerate(c))	# noqa: E731
        start, size = num(reg[k:k + ac]), num(reg[k + ac:k + ac + sc])
        fmt = '<Q' if L['PHYS_SIZE'] == 8 else '<I'
        m.write(a[2] + L['RES_START'], struct.pack(fmt, start))
        m.write(a[2] + L['RES_END'], struct.pack(fmt, start + size - 1))
        return 0


HEAP = 'mma_heap_name0'
# (case, what is done: [(name, heap)]); after each release the answers again
CASES = [
    ('answers', []),
    ('logo given back', [('fb', False)]),
    ('logo given back twice', [('fb', False), ('fb', False)]),
    ('no such reservation', [('nothing', False), ('fb', True), (HEAP, False)]),
    ('the heap given back', [(HEAP, True)]),
]
# ours on purpose: 7.3 keeps the "no-map" heap — Linux has no mapping of its pages, so they cannot enter its page
# allocator; the stock kernel frees its memblock-removed heap all the same
OURS_73 = {'the heap given back': [('-EINVAL', [])]}


# 4.9 only: a heap larger than the memory left — the stock boot finds it no place and keeps the start it set before its
# search (0xFFFFFFFF); stock mi_sys stops on it (BUG_ON), our border lists no heap and gives back nothing
UNPLACED_HEAP = '0x20000000'


def unplaced(verbose):
    """(ok, what was seen) of the 4.9 border over a boot whose heap got no place: the heap's start in the stock array,
    the heaps the border lists, a release of the heap, the heaps after it."""
    line = re.sub(r'(mma_heap=\S*sz=)0x[0-9A-Fa-f]+', r'\g<1>' + UNPLACED_HEAP, camera_line())
    e, _ = stock_boot(line, verbose)
    arrays = stock_arrays(e)
    b = Ours49(arrays)
    seen = (struct.unpack_from('<Q', arrays['mma_config'], 48)[0], b.answers()['boot_heap'], b.release(HEAP, True),
            b.answers()['boot_heap'])
    return seen == (0xFFFFFFFF, [], (0, []), []), seen


def run(case, steps, arrays):
    out = {}
    for side, make in (('4.9', lambda: Ours49(arrays)), ('7.3', Ours73)):
        b = make()
        got = [b.answers()]
        for name, heap in steps:
            got.append(b.release(name, heap))
            got.append(b.answers())
        out[side] = got
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('-v', action='store_true')
    args = ap.parse_args()
    e, _ = stock_boot(camera_line(), args.v)
    arrays = stock_arrays(e)
    bad = 0
    for case, steps in CASES:
        got = run(case, steps, arrays)
        if case in OURS_73:
            # the 7.3 releases as expected, the answers unchanged by them
            want = OURS_73[case]
            ok = got['7.3'][1::2] == want and all(a == got['7.3'][0] for a in got['7.3'][::2])
            note = f'7.3 keeps it {got["7.3"][1]}, 4.9 {got["4.9"][1]} (ours on purpose)'
        else:
            ok = got['4.9'] == got['7.3']
            note = ''
        bad += not ok
        print(f'{"ok " if ok else "BAD"} {case} {note}')
        if args.v or not ok:
            for side in ('4.9', '7.3'):
                print(f'    {side}:', re.sub(r'\b\d{4,}\b', lambda x: hex(int(x.group())), str(got[side])))
    ok, seen = unplaced(args.v)
    bad += not ok
    print(f'{"ok " if ok else "BAD"} a heap the boot found no place for (4.9) {"" if ok else seen}')
    print(f'{len(CASES) + 1 - bad} of {len(CASES) + 1} cases match')
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()

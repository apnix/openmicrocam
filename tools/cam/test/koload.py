"""Load a kernel module (.ko, ARM, Thumb-2) into unicorn and call its functions on this computer: every allocated section
at its own address, the relocations applied, each kernel symbol it imports a stub that runs a Python handler.
A call into an import without a handler stops the run with its name. Needs the unicorn requirements.txt pins (any other version stops the run) and pyelftools.
usage (as a library): m = Ko(path, handlers); a = m.alloc(bytes); r = m.call('name', [args]); m.read(a, n)
  Image(path, ksyms, handlers, (lo, hi) or [(lo, hi), …]): the stock 4.9 kernel image the same way, its code in the
  ranges run, every other kernel function a handler by its kallsyms name."""
import os
import struct
import sys

import unicorn
from elftools.elf.elffile import ELFFile
from elftools.elf.relocation import RelocationSection
from unicorn import Uc, UcError, UC_ARCH_ARM, UC_MODE_THUMB, UC_HOOK_CODE
from unicorn.arm_const import (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_SP,
                               UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_C1_C0_2, UC_ARM_REG_FPEXC)

IMAGE = 0x00100000
STUBS_SZ = 0x10000	# the imports' stubs follow the image: a Thumb BL reaches 16 MB
STACK, STACK_SZ = 0x7f000000, 0x200000
HEAP, HEAP_SZ = 0x40000000, 0x20000000
RET = 0x7ff00000
KBASE, KMAP = 0xc0000000, 0x500000	# the 4.9 kernel's text and data, loaded at 0xc0008000
def _pinned_unicorn():
    req = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'requirements.txt')
    with open(req) as f:
        want = next(l.split('==')[1].strip() for l in f if l.startswith('unicorn=='))
    if unicorn.__version__ != want:
        sys.exit(f'unicorn {unicorn.__version__}, the emulator tests need {want}: '
                 f'uv run --with-requirements {os.path.relpath(req)} python3 ...')


_pinned_unicorn()
ARGS = (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3)


def _thm_branch(at, to, link):
    off = to - (at + 4)
    s = (off >> 24) & 1
    j1 = (1 - ((off >> 23) & 1)) ^ s
    j2 = (1 - ((off >> 22) & 1)) ^ s
    hi = 0xF000 | (s << 10) | ((off >> 12) & 0x3FF)
    lo = (0xD000 if link else 0x9000) | (j1 << 13) | (j2 << 11) | ((off >> 1) & 0x7FF)
    return struct.pack('<HH', hi, lo)


def _thm_mov(word, v):
    hi, lo = struct.unpack('<HH', word)
    hi = (hi & 0xFBF0) | ((v >> 12) & 0xF) | (((v >> 11) & 1) << 10)
    lo = (lo & 0x8F00) | (((v >> 8) & 7) << 12) | (v & 0xFF)
    return struct.pack('<HH', hi, lo)


class Ko:
    def __init__(self, path, handlers, data=None, *, host=None, image_base=IMAGE, externals=None):
        """Load a module, optionally beside its already loaded suppliers in the same emulator."""
        self.h = handlers
        self.u = u = host.u if host else Uc(UC_ARCH_ARM, UC_MODE_THUMB)
        f = open(path, 'rb')
        elf = ELFFile(f)
        base, at = {}, image_base
        for i, s in enumerate(elf.iter_sections()):
            if s['sh_flags'] & 2 and s['sh_size']:
                a = max(s['sh_addralign'], 4)
                at = (at + a - 1) & ~(a - 1)
                base[i] = at
                at += s['sh_size']
        self.stubs = STUBS = (at + 0xFFF) & ~0xFFF
        u.mem_map(image_base, STUBS - image_base)
        if not host:
            u.mem_map(HEAP, HEAP_SZ)
            self.hp = HEAP
        for i, a in base.items():
            s = elf.get_section(i)
            if s['sh_type'] != 'SHT_NOBITS':
                u.mem_write(a, s.data())
        symtab = elf.get_section_by_name('.symtab')
        data_spec = dict(data or {})
        data_spec.setdefault('__stack_chk_guard', 4)
        externals = externals or {}
        self.syms, self.imports, addr = {}, {}, []
        symbol_rank = {}
        self.bindings = {}
        for k, sym in enumerate(symtab.iter_symbols()):
            sh = sym['st_shndx']
            if sh == 'SHN_UNDEF':
                if sym.name in externals:
                    v = externals[sym.name]
                    self.bindings[sym.name] = v
                elif sym.name in data_spec:
                    spec = data_spec[sym.name]
                    v = (host or self).alloc(bytes(spec) if isinstance(spec, int) else spec)
                    self.syms[sym.name] = v
                elif sym.name:
                    v = STUBS + 4 * len(self.imports)
                    self.imports[v] = sym.name
                else:
                    v = 0
            elif isinstance(sh, int) and sh in base:
                v = base[sh] + sym['st_value']
                if sym.name and sym['st_info']['type'] in ('STT_FUNC', 'STT_OBJECT'):
                    rank = {'STB_LOCAL': 0, 'STB_WEAK': 1, 'STB_GLOBAL': 2}.get(sym['st_info']['bind'], 0)
                    if rank > symbol_rank.get(sym.name, -1):
                        self.syms[sym.name] = v
                        symbol_rank[sym.name] = rank
            else:
                v = 0
            addr.append(v)
        self._next_stub = STUBS + 4 * len(self.imports)
        for s in elf.iter_sections():
            if not isinstance(s, RelocationSection) or s['sh_info'] not in base:
                continue
            tgt = base[s['sh_info']]
            for r in s.iter_relocations():
                p = tgt + r['r_offset']
                sv = addr[r['r_info_sym']]
                t = r['r_info_type']
                if t in (10, 30):			# R_ARM_THM_CALL, R_ARM_THM_JUMP24
                    u.mem_write(p, _thm_branch(p, sv & ~1, t == 10))
                elif t in (2, 38):			# R_ARM_ABS32, R_ARM_TARGET1
                    a = struct.unpack('<I', u.mem_read(p, 4))[0]
                    if sv in self.imports:		# a pointer to an import: its stub is Thumb code
                        sv |= 1
                    u.mem_write(p, struct.pack('<I', (a + sv) & 0xFFFFFFFF))
                elif t in (47, 48):			# R_ARM_THM_MOVW_ABS_NC, R_ARM_THM_MOVT_ABS
                    w = bytes(u.mem_read(p, 4))
                    hi, lo = struct.unpack('<HH', w)
                    add = ((hi & 0xF) << 12) | (((hi >> 10) & 1) << 11) | (((lo >> 12) & 7) << 8) | (lo & 0xFF)
                    if add & 0x8000:
                        add -= 0x10000
                    v = (sv + add) & 0xFFFFFFFF
                    u.mem_write(p, _thm_mov(w, v & 0xFFFF if t == 47 else v >> 16))
        f.close()
        u.mem_map(STUBS, STUBS_SZ)
        u.mem_write(STUBS, b'\x70\x47\x00\xbf' * (STUBS_SZ // 4))	# bx lr; nop
        if host:
            host.imports.update(self.imports)
            u.hook_add(UC_HOOK_CODE, host._import, begin=STUBS, end=STUBS + STUBS_SZ - 1)
            return
        u.mem_map(STACK, STACK_SZ)
        u.mem_map(RET, 0x1000)
        u.reg_write(UC_ARM_REG_C1_C0_2, u.reg_read(UC_ARM_REG_C1_C0_2) | (0xF << 20))
        u.reg_write(UC_ARM_REG_FPEXC, 0x40000000)
        self.stop = None
        u.hook_add(UC_HOOK_CODE, self._import, begin=STUBS, end=STUBS + STUBS_SZ - 1)

    def add_stub(self, name):
        """Allocate a synthetic Thumb import stub for a function pointer (returns address with bit 0 set)."""
        v = self._next_stub
        self._next_stub += 4
        self.imports[v] = name
        return v | 1

    def _import(self, u, a, size, _):
        name = self.imports.get(a & ~3)
        fn = self.h.get(name)
        if fn is None:
            self.stop = 'import ' + str(name)
            u.emu_stop()
            return
        r = fn(self, [u.reg_read(x) for x in ARGS])
        if isinstance(r, tuple):
            for reg, v in zip(ARGS, r):
                u.reg_write(reg, v & 0xFFFFFFFF)
        elif r is not None:
            u.reg_write(UC_ARM_REG_R0, r & 0xFFFFFFFF)

    def alloc(self, data, align=8):
        a = (self.hp + align - 1) & ~(align - 1)
        self.u.mem_write(a, bytes(data))
        self.hp = a + max(len(data), 1)
        return a

    def read(self, a, n):
        return bytes(self.u.mem_read(a, n))

    def write(self, a, data):
        self.u.mem_write(a, bytes(data))

    def u32(self, a):
        return struct.unpack('<I', self.read(a, 4))[0]

    def stack_arg(self, i):
        sp = self.u.reg_read(UC_ARM_REG_SP)
        return self.u32(sp + 4 * i)

    def cstr(self, a, n=4096):
        b = self.read(a, n)
        return b[:b.index(0)] if 0 in b else b

    def call(self, fn, args, limit=4_000_000_000):
        """A call from outside, or from a handler inside a running call (its stack below the caller's)."""
        u = self.u
        saved = u.reg_read(UC_ARM_REG_SP), u.reg_read(UC_ARM_REG_LR), u.reg_read(UC_ARM_REG_PC)
        top = saved[0] - 0x400 if self.depth else STACK + STACK_SZ - 0x1000
        sp = (top - 4 * len(args[4:])) & ~7
        for i, v in enumerate(args[4:]):
            u.mem_write(sp + 4 * i, struct.pack('<I', v & 0xFFFFFFFF))
        for reg, v in zip(ARGS, args[:4]):
            u.reg_write(reg, v & 0xFFFFFFFF)
        u.reg_write(UC_ARM_REG_SP, sp)
        u.reg_write(UC_ARM_REG_LR, RET | 1)
        self.stop = None
        target = fn if isinstance(fn, int) else self.syms[fn]
        self.depth += 1
        try:
            u.emu_start(target | 1, RET, count=limit)
        except UcError as e:
            raise RuntimeError(f'{fn}: {e} at pc={u.reg_read(UC_ARM_REG_PC):#x}')
        finally:
            self.depth -= 1
        if u.reg_read(UC_ARM_REG_PC) & ~1 != RET:
            raise RuntimeError(f'{fn}: stopped at {u.reg_read(UC_ARM_REG_PC):#x}: {self.stop}')
        r = u.reg_read(UC_ARM_REG_R0)
        if self.depth:
            u.reg_write(UC_ARM_REG_SP, saved[0])
            u.reg_write(UC_ARM_REG_LR, saved[1])
        return r

    depth = 0


class Image:
    """The stock kernel image in unicorn, with the API of Ko: its code in `own` (one [lo, hi) or a list) runs, a call
    to any other kernel function runs the handler of its kallsyms name (none: the run stops with the name)."""

    def __init__(self, path, ksyms, handlers, own, cover=None):
        self.h = handlers
        self.syms, self.name_at = {}, {}
        for line in open(ksyms):
            a, t, n = line.split()[:3]
            if t in 'tTwW':
                self.syms.setdefault(n, int(a, 16))
                self.name_at.setdefault(int(a, 16), n)
            elif t in 'dDbBrR':
                self.syms.setdefault(n, int(a, 16))
        spans = sorted([own] if isinstance(own[0], int) else own)
        self.u = u = Uc(UC_ARCH_ARM, UC_MODE_THUMB)
        u.mem_map(KBASE, KMAP)
        u.mem_write(0xc0008000, open(path, 'rb').read())
        for base, size in ((HEAP, HEAP_SZ), (STACK, STACK_SZ), (RET, 0x1000)):
            u.mem_map(base, size)
        u.reg_write(UC_ARM_REG_C1_C0_2, u.reg_read(UC_ARM_REG_C1_C0_2) | (0xF << 20))
        self.hp, self.stop = HEAP, None
        start = 0xc0008000
        for lo, hi in spans:
            u.hook_add(UC_HOOK_CODE, self._outside, begin=start, end=lo - 1)
            start = hi
        u.hook_add(UC_HOOK_CODE, self._outside, begin=start, end=KBASE + KMAP - 1)
        if cover is not None:
            for a, n in self.name_at.items():
                if any(lo <= a < hi for lo, hi in spans):
                    u.hook_add(UC_HOOK_CODE, lambda u, a, s, n: cover.add(n), n, begin=a, end=a)

    def _outside(self, u, a, size, _):
        name = self.name_at.get(a)
        fn = self.h.get(name)
        if fn is None:
            self.stop = f'kernel function {name or hex(a)} without a handler'
            u.emu_stop()
            return
        r = fn(self, [u.reg_read(x) for x in ARGS])
        if r is not None:
            u.reg_write(UC_ARM_REG_R0, r & 0xFFFFFFFF)
        u.reg_write(UC_ARM_REG_PC, u.reg_read(UC_ARM_REG_LR))

    alloc, read, write, u32, stack_arg, cstr = Ko.alloc, Ko.read, Ko.write, Ko.u32, Ko.stack_arg, Ko.cstr
    call, depth = Ko.call, 0

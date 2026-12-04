#!/usr/bin/env python3
"""Compare microcam-mhal's JPD block (the NJPD JPEG decoder) against the vendor's mhal.ko under Unicorn.

The same calls, inputs and start state go to both modules; compared are what each returns and writes: the MHAL
answers and output structures, the engine's registers at each trigger it acts on (and their final state), the
table memory the engine loads, the run-length words of a progressive decode, cache flushes and the caller's memory
callbacks, the interrupt's callback, the device, sysfs and procfs entries. Interrupts come from a model of the
engine while the driver waits; the pictures are made here, from random coefficients.
All 15 MHAL_JPD_* exports and the init / exit hooks are called.

usage: mhal_jpd_compare.py [--vendor KO] [--ours KO] [-k SUBSTR] [-v]
  needs: uv run --with-requirements tools/cam/test/requirements.txt (the pinned unicorn, pyelftools).
  Exits 0 when every check passes, 1 on any mismatch."""
import argparse
import os
import random
import re
import struct
import sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

# ---- JPEG facts (ITU T.81) ----

ZZ = [0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14,
      21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60,
      61, 54, 47, 55, 62, 63]		# zig-zag position -> natural (row-major) position

Q_LUMA = [16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55, 14, 13, 16, 24, 40, 57, 69, 56, 14, 17, 22,
          29, 51, 87, 80, 62, 18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92, 49, 64, 78, 87, 103,
          121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99]		# natural order
Q_CHROMA = [17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99, 99, 99, 47, 66,
            99, 99, 99, 99, 99, 99] + [99] * 32

DC_LUMA = ([0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0], list(range(12)))
DC_CHROMA = ([0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0], list(range(12)))
AC_LUMA = ([0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d], bytes.fromhex(
    '01020300041105122131410613516107227114328191a1082342b1c11552d1f02433627282090a161718191a25262728292a3435363738'
    '393a434445464748494a535455565758595a636465666768696a737475767778797a838485868788898a92939495969798999aa2a3a4a5'
    'a6a7a8a9aab2b3b4b5b6b7b8b9bac2c3c4c5c6c7c8c9cad2d3d4d5d6d7d8d9dae1e2e3e4e5e6e7e8e9eaf1f2f3f4f5f6f7f8f9fa'))
AC_CHROMA = ([0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77], bytes.fromhex(
    '000102031104052131061241510761711322328108144291a1b1c109233352f0156272d10a162434e125f11718191a262728292a353637'
    '38393a434445464748494a535455565758595a636465666768696a737475767778797a82838485868788898a92939495969798999aa2a3'
    'a4a5a6a7a8a9aab2b3b4b5b6b7b8b9bac2c3c4c5c6c7c8c9cad2d3d4d5d6d7d8d9dae2e3e4e5e6e7e8e9eaf2f3f4f5f6f7f8f9fa'))


def segment(marker, body):
    return bytes([0xFF, marker]) + struct.pack('>H', len(body) + 2) + body


def seg_dqt(tables):
    """tables: [(id, precision 0/1, 64 values in zig-zag order)]"""
    body = b''
    for tid, prec, vals in tables:
        body += bytes([prec << 4 | tid]) + (struct.pack('>64H', *vals) if prec else bytes(v & 0xFF for v in vals))
    return segment(0xDB, body)


def seg_dht(tables):
    """tables: [(class 0 DC / 1 AC, id, 16 counts, symbols)]"""
    body = b''
    for cls, tid, counts, syms in tables:
        body += bytes([cls << 4 | tid]) + bytes(counts) + bytes(syms)
    return segment(0xC4, body)


def seg_sof(marker, w, h, comps, precision=8):
    """comps: [(id, h, v, tq)]"""
    body = struct.pack('>BHHB', precision, h, w, len(comps))
    for cid, hs, vs, tq in comps:
        body += bytes([cid, hs << 4 | vs, tq])
    return segment(marker, body)


def seg_sos(comps, ss, se, ah, al):
    """comps: [(id, dc table, ac table)]"""
    body = bytes([len(comps)])
    for cid, td, ta in comps:
        body += bytes([cid, td << 4 | ta])
    return segment(0xDA, body + bytes([ss, se, ah << 4 | al]))


def seg_dri(n):
    return segment(0xDD, struct.pack('>H', n))


# ---- Huffman coding ----

def huff_codes(counts, syms):
    """symbol -> (code, length), canonical (T.81 Annex C)"""
    out, code, k = {}, 0, 0
    for length in range(1, 17):
        for _ in range(counts[length - 1]):
            out[syms[k]] = (code, length)
            code += 1
            k += 1
        code <<= 1
    return out


def huff_table_from_freq(freq):
    """Counts and symbols of a length-limited code for the symbol frequencies (T.81 Annex K.2)."""
    f = [0] * 257
    for s, n in freq.items():
        f[s] = n
    f[256] = 1		# reserves the all-ones code
    size = [0] * 257
    other = [-1] * 257
    while True:
        live = [i for i in range(257) if f[i]]
        if len(live) < 2:
            break
        live.sort(key=lambda i: (f[i], -i))
        c1, c2 = live[0], live[1]
        if c1 > c2 and f[c1] == f[c2]:
            c1, c2 = c2, c1
        f[c1] += f[c2]
        f[c2] = 0
        size[c1] += 1
        while other[c1] >= 0:
            c1 = other[c1]
            size[c1] += 1
        other[c1] = c2
        size[c2] += 1
        while other[c2] >= 0:
            c2 = other[c2]
            size[c2] += 1
    bits = [0] * 33
    for i in range(257):
        if size[i]:
            bits[size[i]] += 1
    for i in range(32, 16, -1):
        while bits[i] > 0:
            j = i - 2
            while bits[j] == 0:
                j -= 1
            bits[i] -= 2
            bits[i - 1] += 1
            bits[j + 1] += 2
            bits[j] -= 1
    i = 16
    while bits[i] == 0:
        i -= 1
    bits[i] -= 1
    syms = [s for length in range(1, 33) for s in range(256) if size[s] == length]
    return bits[1:17], syms


class BitOut:
    def __init__(self):
        self.out = bytearray()
        self.acc = 0
        self.n = 0

    def put(self, code, length):
        for i in range(length - 1, -1, -1):
            self.acc = self.acc << 1 | (code >> i & 1)
            self.n += 1
            if self.n == 8:
                self.out.append(self.acc)
                if self.acc == 0xFF:
                    self.out.append(0)
                self.acc = self.n = 0

    def flush(self):
        if self.n:
            self.put((1 << (8 - self.n)) - 1, 8 - self.n)

    def marker(self, m):
        self.flush()
        self.out += bytes([0xFF, m])


def magnitude(v):
    a = abs(v)
    return a.bit_length(), (v if v >= 0 else v + (1 << a.bit_length()) - 1)


# ---- picture model: per component a grid of 8x8 blocks of quantised coefficients in zig-zag order ----

class Picture:
    def __init__(self, w, h, comps, seed=1, density=0.25, dc_range=200, ac_range=60):
        """comps: [(id, h, v, tq)]; blocks cover whole MCUs, those past the picture are coded only in interleaved
        scans (T.81 A.2)."""
        self.w, self.h, self.comps = w, h, comps
        rnd = random.Random(seed)
        self.hmax = max(c[1] for c in comps)
        self.vmax = max(c[2] for c in comps)
        self.mcux = -(-w // (8 * self.hmax))
        self.mcuy = -(-h // (8 * self.vmax))
        self.blocks = []
        for cid, hs, vs, tq in comps:
            bx, by = self.mcux * hs, self.mcuy * vs
            grid = []
            for _ in range(bx * by):
                b = [0] * 64
                b[0] = rnd.randint(-dc_range, dc_range)
                for k in range(1, 64):
                    if rnd.random() < density * (1.0 - k / 80.0):
                        b[k] = rnd.randint(-ac_range, ac_range)
                grid.append(b)
            self.blocks.append((bx, by, grid))

    def comp_blocks(self, c):
        """blocks of component c a non-interleaved scan codes (T.81 A.2.2)"""
        _, hs, vs, _ = self.comps[c]
        cw = -(-self.w * hs // self.hmax)
        ch = -(-self.h * vs // self.vmax)
        return -(-cw // 8), -(-ch // 8)

    def mcu_order(self, scan_comps, fn, restart=0, out=None):
        """calls fn(c, block) in scan order; restart marks between restart intervals"""
        units = []
        if len(scan_comps) == 1:
            c = scan_comps[0]
            nx, ny = self.comp_blocks(c)
            bx = self.blocks[c][0]
            for y in range(ny):
                for x in range(nx):
                    units.append([(c, self.blocks[c][2][y * bx + x])])
        else:
            for my in range(self.mcuy):
                for mx in range(self.mcux):
                    u = []
                    for c in scan_comps:
                        _, hs, vs, _ = self.comps[c]
                        bx = self.blocks[c][0]
                        for y in range(vs):
                            for x in range(hs):
                                u.append((c, self.blocks[c][2][(my * vs + y) * bx + mx * hs + x]))
                    units.append(u)
        return units


class ScanCoder:
    """Entropy-codes one scan, baseline or progressive (T.81 G.1.2); counts symbols when tables are None."""

    def __init__(self, pic, comps, ss, se, ah, al, dc_tabs, ac_tabs, restart=0):
        self.pic, self.comps, self.ss, self.se, self.ah, self.al = pic, comps, ss, se, ah, al
        self.dc_tabs, self.ac_tabs, self.restart = dc_tabs, ac_tabs, restart
        self.freq = {}		# (dc|ac, comp) -> {symbol: count}

    def sym(self, kind, c, s):
        tab = (self.dc_tabs if kind == 'dc' else self.ac_tabs)
        if tab is None:
            d = self.freq.setdefault((kind, c), {})
            d[s] = d.get(s, 0) + 1
        else:
            code, length = tab[c][s]
            self.bo.put(code, length)

    def bits(self, v, n):
        if self.dc_tabs is not None or self.ac_tabs is not None:
            if n:
                self.bo.put(v & ((1 << n) - 1), n)

    def run(self):
        self.bo = BitOut()
        units = self.pic.mcu_order(self.comps, None)
        self.pred = {}
        self.eobrun = 0
        self.be = []
        rst = 0
        for i, u in enumerate(units):
            if self.restart and i and i % self.restart == 0:
                self.end_eobrun()
                self.bo.marker(0xD0 + rst)
                rst = (rst + 1) & 7
                self.pred = {}
            for c, blk in u:
                self.block(c, blk)
        self.end_eobrun()
        self.bo.flush()
        return bytes(self.bo.out)

    def block(self, c, b):
        if self.ss == 0:
            if self.ah:
                self.bits(b[0] >> self.al & 1, 1)
            else:
                v = b[0] >> self.al
                d = v - self.pred.get(c, 0)
                self.pred[c] = v
                n, m = magnitude(d)
                self.sym('dc', c, n)
                self.bits(m, n)
            if self.se == 0:
                return
            # baseline: the AC part of the same block
            self.ac_first(c, b, 1, self.se, 0, eobruns=False)
        elif self.ah == 0:
            self.ac_first(c, b, self.ss, self.se, self.al, eobruns=True)
        else:
            self.ac_refine(c, b)

    def emit_eobrun(self, c):
        if self.eobrun:
            n = self.eobrun.bit_length() - 1
            self.sym('ac', c, n << 4)
            self.bits(self.eobrun, n)
            self.eobrun = 0
            for bit in self.be:
                self.bits(bit, 1)
            self.be = []

    def end_eobrun(self):
        if self.eobrun or self.be:
            self.emit_eobrun(self.comps[0])

    def ac_first(self, c, b, ss, se, al, eobruns):
        r = 0
        for k in range(ss, se + 1):
            v = b[k]
            t = (abs(v) >> al) * (1 if v >= 0 else -1)
            if t == 0:
                r += 1
                continue
            if eobruns:
                self.emit_eobrun(c)
            while r > 15:
                self.sym('ac', c, 0xF0)
                r -= 16
            n, m = magnitude(t)
            self.sym('ac', c, r << 4 | n)
            self.bits(m, n)
            r = 0
        if r:
            if eobruns:
                self.eobrun += 1
                if self.eobrun == 0x7FFF:
                    self.emit_eobrun(c)
            else:
                self.sym('ac', c, 0)

    def ac_refine(self, c, b):
        al = self.al
        absv = [0] * 64
        eob = 0
        for k in range(self.ss, self.se + 1):
            absv[k] = abs(b[k]) >> al
            if absv[k] == 1:
                eob = k
        r = 0
        br = []
        for k in range(self.ss, self.se + 1):
            t = absv[k]
            if t == 0:
                r += 1
                continue
            while r > 15 and k <= eob:
                self.emit_eobrun(c)
                self.sym('ac', c, 0xF0)
                r -= 16
                for bit in br:
                    self.bits(bit, 1)
                br = []
            if t > 1:
                br.append(t & 1)
                continue
            self.emit_eobrun(c)
            self.sym('ac', c, r << 4 | 1)
            self.bits(0 if b[k] < 0 else 1, 1)
            for bit in br:
                self.bits(bit, 1)
            br = []
            r = 0
        if r or br:
            self.eobrun += 1
            self.be += br
            if self.eobrun == 0x7FFF or len(self.be) > 1000 - 64 + 1:
                self.emit_eobrun(c)


def encode(pic, scans, restart=0, sof=0xC0, qtabs=None, dht_mode='optimal', extra_before_sof=b'', extra_after_sof=b'',
           sof_comps=None, sof_w=None, sof_h=None, eoi=True, tids=None):
    """scans: [(component indexes, ss, se, ah, al)]. Each scan gets its own Huffman tables (optimal ones, defined
    right before it) unless dht_mode is 'standard' (the Annex K tables once) or 'none'."""
    if qtabs is None:
        qtabs = [(0, 0, [Q_LUMA[ZZ[k]] for k in range(64)]), (1, 0, [Q_CHROMA[ZZ[k]] for k in range(64)])]
    out = b'\xff\xd8' + extra_before_sof + seg_dqt(qtabs)
    comps = sof_comps or pic.comps
    out += seg_sof(sof, sof_w or pic.w, sof_h or pic.h, comps)
    out += extra_after_sof
    if restart:
        out += seg_dri(restart)
    std = None
    known = {('dc', 0): DC_LUMA, ('ac', 0): AC_LUMA, ('dc', 1): DC_CHROMA, ('ac', 1): AC_CHROMA,
             ('dc', 2): DC_CHROMA, ('ac', 2): AC_CHROMA}
    if dht_mode == 'standard':
        std = known
        used = sorted({(tids[c] if tids else (0 if c == 0 else 1)) for c in range(len(pic.comps))})
        out += seg_dht([(cls, t) + known[(kind, t)] for t in used for cls, kind in ((0, 'dc'), (1, 'ac'))])
    for cs, ss, se, ah, al in scans:
        tid = {c: (tids[c] if tids else (0 if c == 0 else 1)) for c in cs}
        if std is not None or dht_mode == 'none':
            src = known
            dct = {c: huff_codes(*src[('dc', tid[c])]) for c in cs}
            act = {c: huff_codes(*src[('ac', tid[c])]) for c in cs}
        else:
            counter = ScanCoder(pic, cs, ss, se, ah, al, None, None, restart)
            counter.run()
            dct, act, tabs = {}, {}, []
            for cls, kind in ((0, 'dc'), (1, 'ac')):
                for t in sorted(set(tid.values())):
                    freq = {}
                    for c in cs:
                        if tid[c] == t:
                            for s, n in counter.freq.get((kind, c), {}).items():
                                freq[s] = freq.get(s, 0) + n
                    if not freq:
                        continue
                    counts, syms = huff_table_from_freq(freq)
                    tabs.append((cls, t, counts, syms))
                    codes = huff_codes(counts, syms)
                    for c in cs:
                        if tid[c] == t:
                            (dct if kind == 'dc' else act)[c] = codes
            if tabs:
                out += seg_dht(tabs)
        coder = ScanCoder(pic, cs, ss, se, ah, al, dct or {c: {} for c in cs}, act or {c: {} for c in cs}, restart)
        out += seg_sos([(pic.comps[c][0], tid[c], tid[c]) for c in cs], ss, se, ah, al) + coder.run()
    return out + (b'\xff\xd9' if eoi else b'')


def baseline_scans(pic):
    return [(list(range(len(pic.comps))), 0, 63, 0, 0)]


def progressive_scans(pic):
    """libjpeg's default progression: DC first (Al 1), AC bands with successive approximation, refinements"""
    n = len(pic.comps)
    allc = list(range(n))
    s = [(allc, 0, 0, 0, 1)]
    s += [([0], 1, 5, 0, 2)]
    for c in range(1, n):
        s += [([c], 1, 63, 0, 1)]
    s += [([0], 6, 63, 0, 2), ([0], 1, 63, 2, 1), (allc, 0, 0, 1, 0)]
    for c in range(1, n):
        s += [([c], 1, 63, 1, 0)]
    s += [([0], 1, 63, 1, 0)]
    return s


# ---- the emulator side ----

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
from mhal_emu import MhalEmu, RIU_VA, riu_va, s32, fmt_c  # noqa: E402
from koload import STACK, RET  # noqa: E402
from mhal_mipitx_compare import _h_strsep, _h_camos_strtol  # noqa: E402
from unicorn import UC_HOOK_BLOCK, UC_HOOK_MEM_UNMAPPED  # noqa: E402
from unicorn.arm_const import UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_SP, UC_ARM_REG_LR  # noqa

SYSROOT = hostconf.get('MICROCAM_SYSROOT')
DEF_VENDOR = os.path.join(SYSROOT, 'miservice/modules/4.9.227/mhal.ko')
DEF_OURS = os.path.join(REPO, 'kmods/microcam-mhal/mhal.ko')
J = 0x1622
IRQ = 0x4C
DRAM_PHYS = 0x22000000
DRAM_SIZE = 0x04000000
IN_PHYS = 0x23000000
JPD_NO_PHYS = 0xFFFFFFFF	# a buffer without memory, as stock frees it
IN2_PHYS = 0x23200000
OUT_PHYS = 0x23800000
TRIG_REGS = {(J, 0x08), (J, 0x29)}
# what the engine reads when it loads its tables (J:08 bit 1) [I]: CFG0 (table count, Cr's own quantiser), CFG1 (the
# table reloads), the table addresses and HTAB_LEN, the burst; the rest is compared at the next trigger
LOAD_READS = {0x00, 0x01, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x28}
EDGES = {(J, 0x00): 0x0010, (J, 0x01): 0x0400, (J, 0x74): 0x0003, (0x1012, 0x43): 0x0080, (0x1006, 0x43): 0x0080}
PARAMS = {'support': ('g_u32ProgressiveSupport', 'mhal_param_jpd_prog_support'),
          'width': ('g_u32ProgressiveMaxWidth', 'mhal_param_jpd_prog_max_width'),
          'height': ('g_u32ProgressiveMaxHeight', 'mhal_param_jpd_prog_max_height')}


def regof(va):
    off = va - RIU_VA
    return off >> 9, (off >> 2) & 0x7F, off & 1


class Runner:
    def __init__(self, verbose=False, only=None):
        self.verbose, self.only = verbose, only
        self.passed = self.failed = 0

    def decided(self, name, why, stock, ours, want_stock, want_ours):
        """A case ours answers otherwise on purpose: the vendor's answer as recorded, ours
        as decided."""
        self.eq(f'{name} [decided: {why}]', (stock, ours), (want_stock, want_ours))

    def eq(self, name, got, want):
        if got == want:
            self.passed += 1
            if self.verbose:
                print('PASS', name)
        else:
            self.failed += 1
            if isinstance(got, (list, tuple)) and isinstance(want, (list, tuple)):
                at = next((i for i, (a, b) in enumerate(zip(got, want)) if a != b), min(len(got), len(want)))
                print(f'FAIL {name}: item {at} of {len(got)} / {len(want)}:\n'
                      f'  ours  = {short(got[at:at + 3])}\n  stock = {short(want[at:at + 3])}')
            else:
                print(f'FAIL {name}:\n  ours  = {short(got)}\n  stock = {short(want)}')

    def check(self, name, cond, detail=''):
        self.eq(name, bool(cond) or detail, True)


def short(v):
    r = repr(v)
    return r if len(r) < 1500 else r[:1500] + ' ...'


def h_sscanf(m, a):
    """the forms the block's texts take: '%u clk=%u', '%u clk=%lu', '%li %li', '%ld %ld', '%d %d'"""
    s = m.cstr(a[0]).decode('latin1')
    fmt = m.cstr(a[1]).decode('latin1')
    outs = [a[2], a[3]] + [m.stack_arg(i) for i in range(4)]
    toks = re.findall(r'%[a-z]+|[^%\s]+|\s+', fmt)
    pos, got = 0, 0
    for t in toks:
        if t.isspace():
            while pos < len(s) and s[pos].isspace():
                pos += 1
        elif t.startswith('%'):
            while pos < len(s) and s[pos].isspace():
                pos += 1
            mm = re.match(r'[-+]?\d+', s[pos:])
            if not mm:
                break
            v = int(mm.group(0))
            pos += mm.end()
            m.write(outs[got], struct.pack('<I', v & 0xFFFFFFFF))
            got += 1
        else:
            if not s.startswith(t, pos):
                break
            pos += len(t)
    return got


def h_simple_strtoul(m, a):
    """the kernel's: 0x / 0 prefixes by the base, digits up to the first that is not one, no sign, no spaces"""
    s, base = m.cstr(a[0]).decode('latin1'), a[2]
    i = 0
    if base in (0, 16) and s[:2].lower() == '0x' and len(s) > 2 and s[2].lower() in '0123456789abcdef':
        i, base = 2, 16
    elif base == 0:
        base = 8 if s[:1] == '0' else 10
    v = 0
    while i < len(s) and s[i].lower() in '0123456789abcdefghijklmnopqrstuvwxyz'[:base]:
        v = v * base + int(s[i], 36)
        i += 1
    if a[1]:
        m.write(a[1], struct.pack('<I', a[0] + i))
    return v & 0xFFFFFFFF


def h_simple_strtol(m, a):
    if m.read(a[0], 1) == b'-':
        return -h_simple_strtoul(m, [a[0] + 1, a[1], a[2]]) & 0xFFFFFFFF
    return h_simple_strtoul(m, a)


class Engine:
    """The NJPD as the test plays it: a half marked ready is read and raises its 'empty' event, the last half
    raises 'done'; each event comes as an interrupt some blocks later, while the driver waits. A script can drop
    events or put a fault in."""

    def __init__(self, j, script=None):
        self.j, self.env, self.script = j, j.env, script or {}
        env = j.env
        self.pending = []		# [blocks left, status]
        self.later = []			# events of the engine after the call returned
        self.fills = 0
        self.last = False
        self.hook = None
        env.on_mmio_write(riu_va(J, 0x08), self.on_trig)

    def on_trig(self, env, va, size, val):
        if val & 0x20:
            self.last = True
        if val & 0x18:
            self.fills += 1 if val & 0x08 else 0
        if not env.progressive_run:
            return
        drop = self.script.get('drop_fill') == self.fills
        fault = self.script.get('fault_fill') == self.fills
        for bit, ev in ((0x08, 0x40), (0x10, 0x80)):
            if val & bit:
                if fault:
                    self.queue(0x04)
                elif not drop:
                    self.queue(ev)
                    if self.last and not self.script.get('no_done'):
                        self.queue(0x01)

    def queue(self, status):
        self.pending.append([self.script.get('delay', 40), status])
        if self.hook is None:
            self.hook = self.env.u.hook_add(UC_HOOK_BLOCK, self.on_block)

    def on_block(self, uc, addr, size, ud):
        if not self.pending:
            return
        self.pending[0][0] -= 1
        if self.pending[0][0] > 0:
            return
        _, status = self.pending.pop(0)
        self.j.raise_irq(status)

    def after_call(self):
        """the engine's events still to come once the call returned, delivered in order"""
        out = []
        while self.pending:
            _, status = self.pending.pop(0)
            out.append(status)
        return out


class Jpd:
    """One module under the emulator, with a DRAM window, the caller's memory callbacks and a trace."""

    def __init__(self, ko, dt=None, msys_class=True, alloc_fail=False, map_fail=False, prog=None, script=None):
        self.trace = []			# events: ('w', reg, val, snapshot) / ('edge', ...) / ('flush', ...) / ('irq', ...)
        self.mma = []
        self.stray = []
        self.proc = []
        self.seq = []
        self.cb = []
        self.progressive_run = False
        self.alloc_fail, self.map_fail = alloc_fail, map_fail
        h = {
            'proc_mkdir': self.h_proc_mkdir, 'proc_create_data': self.h_proc_create, 'remove_proc_entry': self.h_proc_rm,
            'seq_printf': self.h_seq_printf, 'seq_puts': self.h_seq_puts, 'single_open': self.h_single_open,
            'seq_read': lambda m, a: 0, 'seq_lseek': lambda m, a: 0, 'single_release': lambda m, a: 0,
            'CamOsMemFlush': self.h_flush, 'mhal_mem_flush': self.h_flush, 'CamOsGetMonotonicTime': lambda m, a: 0,
            'CamOsGetTimeOfDay': lambda m, a: 0, 'sscanf': h_sscanf, 'arm_copy_from_user': self.h_copy, 'CamOsCopyFromUpperLayer': self.h_copy,
            'printk': self.h_print, 'CamOsPrintf': self.h_print, 'strcpy': self.h_strcpy,
            'clk_set_rate': self.h_set_rate, 'CamClkSetRate': self.h_set_rate,
            '__CamClkGetHw': lambda m, a: a[0], 'CamClkGetParentByIndex': self.h_parent,
            '__clk_get_hw': lambda m, a: a[0], 'clk_hw_get_parent_by_index': self.h_parent,
            'clk_hw_get_rate': self.h_rate, 'CamClkGetRate': self.h_rate, 'clk_get_rate': self.h_rate,
            'kmem_cache_alloc': lambda m, a: m.alloc(bytes(0x5000)),
            'strsep': _h_strsep, 'CamOsStrtol': _h_camos_strtol, 'simple_strtol': h_simple_strtol,
            'simple_strtoul': h_simple_strtoul,
        }
        if not msys_class:
            h['msys_get_sysfs_class'] = lambda m, a: 0
        data = {name: struct.pack('<I', 0) for name in ('mhal_param_jpd_prog_support',)}
        data['mhal_param_jpd_prog_max_width'] = struct.pack('<I', 1920)
        data['mhal_param_jpd_prog_max_height'] = struct.pack('<I', 1080)
        self.env = env = MhalEmu(ko, extra_handlers=h, extra_data=data, dt=dt)
        env.progressive_run = False
        env.raise_irq = self.raise_irq
        self.k = k = env.ko
        self.ours = 'jpd_mma' in k.syms or 'mhal_param_jpd_prog_support' in k.syms
        if prog:
            for key, val in prog.items():
                for name in PARAMS[key]:
                    if name in k.syms:
                        k.write(k.syms[name], struct.pack('<I', val))
        self.dram_va = (k.hp + 0xFFFFF) & ~0xFFFFF
        k.hp = self.dram_va + DRAM_SIZE
        self.dram_next = DRAM_PHYS
        self.stubs = {n: k.add_stub('test_' + n) for n in ('alloc', 'free', 'map', 'unmap', 'flushcb', 'isr')}
        self.callers = []		# (callback, return address) of each call into the test's callbacks
        for name, fn in (('alloc', self.cb_alloc), ('free', self.cb_free), ('map', self.cb_map),
                         ('unmap', self.cb_unmap), ('flushcb', self.cb_flush), ('isr', self.cb_isr)):
            k.h['test_' + name] = self.caller_noted(name, fn)
        env.u.hook_add(UC_HOOK_MEM_UNMAPPED, self.on_unmapped)
        k.h['__emu_const_udelay'] = self.h_udelay
        self.regs = {}
        env.on_mmio_write_range(RIU_VA, RIU_VA + 0x800000, self.on_write)
        self.engine = Engine(self, script)
        self.handles = {}

    # -- addresses --
    def p2v(self, phys):
        return self.dram_va + (phys - DRAM_PHYS)

    def v2p(self, va):
        if self.dram_va <= va < self.dram_va + DRAM_SIZE:
            return va - self.dram_va + DRAM_PHYS
        return ('va', va)

    # -- trace --
    def on_write(self, env, va, size, val):
        bank, reg, hi = regof(va)
        if self.engine.pending:		# the engine's next event waits for the driver to stop writing
            self.engine.pending[0][0] = self.engine.script.get('delay', 40)
        cur = self.regs.get((bank, reg), env.rd16(riu_va(bank, reg)) if False else self.regs.get((bank, reg), 0))
        new = env.rd16(riu_va(bank, reg))
        if (bank, reg) in EDGES:
            mask = EDGES[(bank, reg)]
            if (cur ^ new) & mask:
                self.trace.append(('edge', bank, reg, new & mask))
        self.regs[(bank, reg)] = new
        if (bank, reg) in TRIG_REGS:
            load = bank == J and reg == 0x08 and val & 0x02
            snap = tuple(env.rd16(riu_va(J, r)) if not load or r in LOAD_READS else 0
                         for r in range(0x80) if r not in (0x08, 0x29))
            mem = None
            if load and self.table_phys is not None:
                mem = self.k.read(self.p2v(self.table_phys), 0xC00)
            self.trace.append(('w', reg, val, snap, mem))

    def on_unmapped(self, uc, access, addr, size, value, ud):
        self.stray.append((addr, size, value))
        uc.mem_map(addr & ~0xFFF, 0x1000)
        return True

    # -- interrupt --
    def raise_irq(self, status):
        """deliver an engine event: the status register set, the handler run (nested, on its own stack)"""
        env, u = self.env, self.env.u
        env.wr16(riu_va(J, 0x2C), status)
        self.trace.append(('irq', status))
        info = env.irqs.get(IRQ)
        if not info:
            return
        ctx = u.context_save()
        u.reg_write(UC_ARM_REG_R0, IRQ)
        u.reg_write(UC_ARM_REG_R1, info['dev_id'])
        u.reg_write(UC_ARM_REG_SP, STACK + 0x80000)
        u.reg_write(UC_ARM_REG_LR, RET | 1)
        u.emu_start(info['handler'] | 1, RET)
        self.trace.append(('irq-ret', u.reg_read(UC_ARM_REG_R0)))
        u.context_restore(ctx)

    # -- imports --
    def h_set_rate(self, m, a):
        """the clock framework returns at once when the clock already runs at the rate: the clock does not see it
        (clk_core_set_rate_nolock, «bail early if nothing to do»)"""
        c = self.env._clks.get(a[0])
        if c and c['rate'] == a[1]:
            return 0
        return self.env._clk_set_rate(m, a)

    def h_print(self, m, a):
        return 0

    def h_strcpy(self, m, a):
        s = m.cstr(a[1])
        m.write(a[0], s + b'\0')
        return a[0]

    def h_parent(self, m, a):
        """a parent clock's clk_hw: its clk pointer at +4"""
        rates = getattr(self, 'parent_rates', [432000000, 384000000, 320000000])
        if a[1] >= len(rates):
            return 0
        c = self.env._alloc_clk('parent%d' % a[1])
        self.env._clks[c]['rate'] = rates[a[1]]
        hw = m.alloc(bytes(16))
        m.write(hw + 4, struct.pack('<I', c))
        self.hw_clk = getattr(self, 'hw_clk', {})
        self.hw_clk[hw] = c
        return hw

    def h_rate(self, m, a):
        c = self.env._clks.get(getattr(self, 'hw_clk', {}).get(a[0], a[0]))
        return c['rate'] if c else 0

    def h_udelay(self, m, a):
        """udelay on this kernel (ARM, HZ 100): xloops = us * UDELAY_MULT"""
        self.env.sleeps.append(("us", round(a[0] / (2147 * 100 + 483648 * 100 // 1000000))))
        return 0

    def h_flush(self, m, a):
        self.trace.append(('flush', self.v2p(a[0]), a[1]))
        return 0

    def h_copy(self, m, a):
        m.write(a[0], m.read(a[1], a[2]))
        return 0

    def h_proc_mkdir(self, m, a):
        p = m.alloc(bytes(64))
        self.proc.append(('dir', m.cstr(a[0]).decode(), self.handles.get(a[1], a[1])))
        self.handles[p] = 'dir:' + m.cstr(a[0]).decode()
        return p

    def h_proc_create(self, m, a):
        p = m.alloc(bytes(64))
        name = m.cstr(a[0]).decode()
        self.proc.append(('file', name, a[1], self.handles.get(a[2], a[2])))
        self.files = getattr(self, 'files', {})
        self.files[name] = a[3]
        return p

    def h_proc_rm(self, m, a):
        self.proc.append(('rm', m.cstr(a[0]).decode(), self.handles.get(a[1], a[1])))
        return 0

    def h_seq_printf(self, m, a):
        self.seq.append(fmt_c(m, a[1], a[2:]))
        return 0

    def h_seq_puts(self, m, a):
        self.seq.append(m.cstr(a[1]).decode('latin1'))
        return 0

    def h_single_open(self, m, a):
        self.show = (a[1], a[2])
        return 0

    # -- the caller's callbacks --
    def caller_noted(self, name, fn):
        def h(m, a):
            self.callers.append((name, m.u.reg_read(UC_ARM_REG_LR) & ~1))
            return fn(m, a)
        return h

    def cb_alloc(self, m, a):
        dev, heap, name, size = a
        out = m.stack_arg(0)
        self.mma.append(('alloc', dev, m.cstr(heap).decode() if heap else None,
                         m.cstr(name).decode() if name else None, size))
        if self.alloc_fail:
            return 1
        phys = self.dram_next
        self.dram_next += (size + 0xFFF) & ~0xFFF
        m.write(out, struct.pack('<Q', phys))
        return 0

    def cb_free(self, m, a):
        self.mma.append(('free', a[0], a[2] | a[3] << 32))
        return 0

    def cb_map(self, m, a):
        phys = a[0] | a[1] << 32
        self.mma.append(('map', phys, a[2], a[3]))
        return 0 if self.map_fail else self.p2v(phys)

    def cb_unmap(self, m, a):
        self.mma.append(('unmap', self.v2p(a[0])))
        return 0

    def cb_flush(self, m, a):
        self.mma.append(('flush', self.v2p(a[0]), a[1]))
        return 0

    def cb_isr(self, m, a):
        self.cb.append((self.handles.get(a[0], a[0]), a[1]))
        return 0

    # -- calls --
    def call(self, fn, *args, limit=2_000_000_000):
        return s32(self.env.call(fn, list(args), limit=limit))

    def alloc(self, data):
        return self.k.alloc(data)

    def u32(self, a):
        return self.k.u32(a)

    table_phys = None

    # -- the usual start: Init, the memory callbacks, device 0, one instance --
    def open(self, maxwh=(0x2000, 0x2000), pmax=None):
        self.call('MHAL_JPD_Init', 0)
        self.call('MHAL_JPD_SetParam', 0, 0xB, self.alloc(struct.pack('<5I', *(self.stubs[n] for n in (
            'alloc', 'free', 'map', 'unmap', 'flushcb')))))
        p = self.alloc(bytes(4))
        self.rc_dev = self.call('MHAL_JPD_CreateDevice', 0, p)
        self.dev = self.u32(p)
        self.handles[self.dev] = 'dev0'
        p = self.alloc(bytes(4))
        self.rc_inst = self.call('MHAL_JPD_CreateInstance', self.dev, p)
        self.inst = self.u32(p)
        self.call('MHAL_JPD_SetParam', self.inst, 0, self.alloc(struct.pack('<HH', *maxwh)))
        self.call('MHAL_JPD_SetParam', self.inst, 1, self.alloc(struct.pack('<HH', *(pmax or maxwh))))
        self.work_phys = DRAM_PHYS
        return self

    def put_input(self, data, size1=None, split=None):
        """the picture at IN_PHYS (or in two pieces); returns the MHAL_JPD_InputBuf_t bytes"""
        if split is None:
            self.k.write(self.p2v(IN_PHYS), data)
            n1 = len(data) if size1 is None else size1
            va1 = self.p2v(IN_PHYS)
            return struct.pack('<IIQIIQII', va1, 0, IN_PHYS, n1, va1 + n1, IN_PHYS + n1, 0, 0)
        self.k.write(self.p2v(IN_PHYS), data[:split])
        self.k.write(self.p2v(IN2_PHYS), data[split:])
        return struct.pack('<IIQIIQII', self.p2v(IN_PHYS), 0, IN_PHYS, split, self.p2v(IN2_PHYS), IN2_PHYS,
                           len(data) - split, 0)

    def frame(self, ib, out_size=0x40000, out_va=0, words=(0, 0, 0, 0), param4=0, mode=0):
        return (struct.pack('<II', 7, 0) + ib + struct.pack('<3II', out_va, 0, 0, 0) +
                struct.pack('<3Q', OUT_PHYS, 0, 0) + struct.pack('<3I', 0, 0, 0) + struct.pack('<4I', *words) +
                struct.pack('<III', out_size, param4, mode))

    def info(self):
        out = {}
        for pid in (0, 1, 2, 3, 4, 6, 7):
            b = self.alloc(bytes(8))
            rc = self.call('MHAL_JPD_GetParam', self.inst, pid, b)
            out[pid] = (rc, self.k.read(b, 4))
        return out

    def proc_show(self, name):
        """read a /proc/jpd file: open its fops, run the show function"""
        fops = self.files[name]
        open_fn = self.u32(fops + self.env.layout['PROC_OPEN'])
        self.show = None
        self.call(open_fn, 0, self.alloc(bytes(128)))
        if not self.show:
            return None
        self.seq = []
        seqf = self.alloc(bytes(128))
        self.call(self.show[0], seqf, 0)
        return ''.join(self.seq)

    def state_lines(self):
        """(device line, instance line) as the numbers /proc/jpd of ours shows them, read from this module's answers
        and, for "decoding" and the error, from stock's context (+0x08, +0x0c)"""
        def get(inst, pid):
            b = self.alloc(bytes(8))
            self.call('MHAL_JPD_GetParam', inst, pid, b)
            return struct.unpack('<HH', self.k.read(b, 4)) if pid != 7 else (self.u32(b),)
        n = len(self.insts)
        lines = {c: get(inst, 0) + get(inst, 1) + get(inst, 3) + get(inst, 7) +
                 (self.k.read(inst + 8, 1)[0], s32(self.u32(inst + 0xC))) for c, inst in enumerate(self.insts)}
        return (lambda: (0, J, IRQ, n)), (lambda d, c: (d, c) + lines[c])

    def proc_write(self, name, text):
        fops = self.files[name]
        write_fn = self.u32(fops + self.env.layout['PROC_WRITE'])
        b = self.alloc(text.encode() + b'\0')
        return self.call(write_fn, self.alloc(bytes(128)), b, len(text), self.alloc(bytes(8)))

    def sysfs(self):
        out = {}
        for dev_p, attr_p in self.env.dev_files:
            name_p, mode, show_p, store_p = struct.unpack('<IHxxII', self.k.read(attr_p, 16))
            out[self.k.cstr(name_p).decode()] = (dev_p, attr_p, mode, show_p, store_p)
        return out


def numbers(text):
    return [int(x, 0) for x in re.findall(r'0x[0-9a-f]+|-?\d+', text or '')]


def trace_of(j, start=0):
    """the trace from a point, with the stray writes of the stock module left out"""
    return j.trace[start:]


def final_regs(j):
    banks = {}
    for (bank, reg), v in j.regs.items():
        banks[(bank, reg)] = j.env.rd16(riu_va(bank, reg))
    return sorted(banks.items())


def pair(vendor_ko, ours_ko, **kw):
    return Jpd(vendor_ko, **kw), Jpd(ours_ko, **kw)


# ---- the pictures ----

C420 = [(1, 2, 2, 0), (2, 1, 1, 1), (3, 1, 1, 1)]
C422 = [(1, 2, 1, 0), (2, 1, 1, 1), (3, 1, 1, 1)]
C444 = [(1, 1, 1, 0), (2, 1, 1, 1), (3, 1, 1, 1)]
C440 = [(1, 1, 2, 0), (2, 1, 1, 1), (3, 1, 1, 1)]
C411 = [(1, 4, 1, 0), (2, 1, 1, 1), (3, 1, 1, 1)]
GRAY = [(1, 1, 1, 0)]


def pic(w, h, comps, seed=1, **kw):
    return Picture(w, h, comps, seed=seed, **kw)


def header_only(w, h, comps, sof=0xC0, extra=b'', dqt=True, dht=True, restart=0, ids=None):
    """a frame with tables and a scan header but a token of entropy-coded data: enough for the header reading and
    for programming the engine, which never decodes here"""
    out = b'\xff\xd8' + extra
    if dqt:
        out += seg_dqt([(0, 0, [Q_LUMA[ZZ[k]] for k in range(64)]), (1, 0, [Q_CHROMA[ZZ[k]] for k in range(64)])])
    out += seg_sof(sof, w, h, [(ids[i] if ids else c[0],) + tuple(c[1:]) for i, c in enumerate(comps)])
    if dht:
        out += seg_dht([(0, 0) + DC_LUMA, (1, 0) + AC_LUMA, (0, 1) + DC_CHROMA, (1, 1) + AC_CHROMA])
    if restart:
        out += seg_dri(restart)
    out += seg_sos([((ids[i] if ids else c[0]), 0 if i == 0 else 1, 0 if i == 0 else 1) for i, c in enumerate(comps)],
                   0, 63, 0, 0)
    return out + bytes(range(1, 200)) + b'\xff\xd9'


def baseline_corpus():
    """(name, bytes, options): options may set 'maxwh', 'dt', 'size1', 'split'"""
    out = []
    for name, comps in (('420', C420), ('422', C422), ('444', C444), ('440', C440), ('411', C411), ('gray', GRAY)):
        p = pic(48, 32, comps, seed=len(name))
        out.append(('std-' + name, encode(p, baseline_scans(p), dht_mode='standard'), {}))
        out.append(('opt-' + name, encode(p, baseline_scans(p)), {}))
    p = pic(100, 75, C420, seed=5)
    out += [('odd-100x75', encode(p, baseline_scans(p), dht_mode='standard'), {}),
            ('dri-3', encode(p, baseline_scans(p), restart=3), {}),
            ('no-dht', encode(p, baseline_scans(p), dht_mode='none'), {}),
            ('no-dqt', encode(p, baseline_scans(p), dht_mode='standard', qtabs=[]), {}),
            ('dqt-16bit', encode(p, baseline_scans(p), dht_mode='standard',
                                 qtabs=[(0, 1, [300 + k for k in range(64)]), (1, 0, [9] * 64)]), {}),
            ('dqt-own', encode(p, baseline_scans(p), dht_mode='standard', sof_comps=[(1, 2, 2, 0), (2, 1, 1, 1),
                                                                                   (3, 1, 1, 2)],
                               qtabs=[(0, 0, [1 + k for k in range(64)]), (1, 0, [200 - k for k in range(64)]),
                                      (2, 0, [3 + 2 * k for k in range(64)])]), {}),
            ('dqt-cr-as-y', encode(p, baseline_scans(p), dht_mode='standard', sof_comps=[(1, 2, 2, 1), (2, 1, 1, 0),
                                                                                       (3, 1, 1, 1)],
                                   qtabs=[(0, 0, [1 + k for k in range(64)]), (1, 0, [200 - k for k in range(64)])]),
             {}),
            ('three-tables', encode(p, baseline_scans(p), dht_mode='standard', tids=[0, 1, 2]), {}),
            ('sof1', encode(p, baseline_scans(p), dht_mode='standard', sof=0xC1), {})]
    p = pic(33, 17, C420, seed=6)
    out.append(('odd-33x17', encode(p, baseline_scans(p)), {}))
    p = pic(1, 1, GRAY, seed=7)
    out.append(('1x1', encode(p, baseline_scans(p)), {}))
    p = pic(64, 48, C420, seed=8)
    good = encode(p, baseline_scans(p), dht_mode='standard')
    exif = segment(0xE1, b'Exif\0\0' + bytes(range(256)) * 3)
    out += [('exif', encode(p, baseline_scans(p), dht_mode='standard', extra_before_sof=exif), {}),
            ('app0-com-app2', encode(p, baseline_scans(p), dht_mode='standard', extra_before_sof=segment(
                0xE0, b'JFIF\0\1\1\0\0\1\0\1\0\0') + segment(0xFE, b'comment') + segment(0xE2, bytes(40))), {}),
            ('garbage-before-soi', b'\x00\x11\xff\x00' * 100 + good, {}),
            ('eoi-before-soi', b'\x00\xff\xd9\x00' + good, {}),
            ('reserved-marker', good[:2] + b'\xff\x50' + good[2:], {}),
            ('garbage-past-4k', b'\x01' * 5000 + good, {}),
            ('no-eoi-dt-eoi', good[:-2], {'dt': {'sstar,njpd': {'EOI': [1]}}}),
            ('eoi-dt-eoi', good, {'dt': {'sstar,njpd': {'EOI': [1]}}}),
            ('split-input', good, {'split': 300}),
            ('fill-ff-before-marker', good[:2] + b'\xff\xff\xff' + good[2:], {}),
            ('ids-012', header_only(64, 48, C420, ids=[0, 1, 2]), {}),
            ('ids-567', header_only(64, 48, C420, ids=[5, 6, 7]), {}),
            ('ids-rgb', header_only(64, 48, C444, ids=[ord('R'), ord('G'), ord('B')]), {}),
            ('ids-rgb-420', header_only(64, 48, C420, ids=[ord('R'), ord('G'), ord('B')]), {}),
            ('two-comps', header_only(64, 48, [(1, 1, 1, 0), (2, 1, 1, 1)]), {}),
            ('four-comps', header_only(64, 48, [(1, 1, 1, 0), (2, 1, 1, 1), (3, 1, 1, 1), (4, 1, 1, 1)]), {}),
            ('cb-2x1', header_only(64, 48, [(1, 2, 2, 0), (2, 2, 1, 1), (3, 1, 1, 1)]), {}),
            ('y-3x1', header_only(64, 48, [(1, 3, 1, 0), (2, 1, 1, 1), (3, 1, 1, 1)]), {}),
            ('y-2x4', header_only(64, 48, [(1, 2, 4, 0), (2, 1, 1, 1), (3, 1, 1, 1)]), {}),
            ('sof3', header_only(64, 48, C420, sof=0xC3), {}),
            ('sof9', header_only(64, 48, C420, sof=0xC9), {}),
            ('sof5', header_only(64, 48, C420, sof=0xC5), {}),
            ('prog-off', header_only(64, 48, C420, sof=0xC2), {}),
            ('dac', b'\xff\xd8' + segment(0xCC, b'\0\0') + good[2:], {}),
            ('rst-before-sof', b'\xff\xd8\xff\xd0' + good[2:], {}),
            ('tem', b'\xff\xd8\xff\x01' + good[2:], {}),
            ('sos-first', b'\xff\xd8' + seg_sos([(1, 0, 0)], 0, 63, 0, 0) + good[2:], {}),
            ('eoi-first', b'\xff\xd8\xff\xd9' + good[2:], {}),
            ('precision-12', good.replace(b'\xff\xc0\x00\x11\x08', b'\xff\xc0\x00\x11\x0c', 1), {}),
            ('height-0', header_only(64, 0, C420), {}),
            ('width-0', header_only(0, 48, C420), {}),
            ('sof-len', good.replace(b'\xff\xc0\x00\x11', b'\xff\xc0\x00\x12', 1), {}),
            ('comps-5', b'\xff\xd8' + segment(0xC0, struct.pack('>BHHB', 8, 8, 8, 5) + bytes(15)) + good[2:], {}),
            ('dht-count', b'\xff\xd8' + segment(0xC4, bytes([0]) + bytes([255, 1]) + bytes(14) + bytes(256)) +
             good[2:], {}),
            ('dht-index', b'\xff\xd8' + seg_dht([(0, 9) + DC_LUMA]) + good[2:], {}),
            ('dht-class2', b'\xff\xd8' + seg_dht([(2, 1) + DC_LUMA]) + good[2:], {}),
            ('dht-dc-id5', b'\xff\xd8' + seg_dht([(0, 5) + DC_LUMA]) + good[2:], {}),
            ('dht-overrun', b'\xff\xd8' + b'\xff\xc4\x00\x0a' + bytes([0, 0, 1]) + bytes(14) + b'\x05' + good[2:],
             {}),
            ('dht-len1', b'\xff\xd8\xff\xc4\x00\x01' + good[2:], {}),
            ('dqt-id4', b'\xff\xd8' + seg_dqt([(4, 0, [1] * 64)]) + good[2:], {}),
            ('dqt-short', b'\xff\xd8\xff\xdb\x00\x30' + bytes(46) + good[2:], {}),
            ('dqt-len1', b'\xff\xd8\xff\xdb\x00\x01' + good[2:], {}),
            ('dri-len', b'\xff\xd8\xff\xdd\x00\x05\x00\x01\x00' + good[2:], {}),
            ('com-len1', b'\xff\xd8\xff\xfe\x00\x01' + good[2:], {}),
            ('app1-len1', b'\xff\xd8\xff\xe1\x00\x01' + good[2:], {}),
            ('sos-len', good.replace(b'\xff\xda\x00\x0c\x03', b'\xff\xda\x00\x0d\x03', 1), {}),
            ('sos-comp-id', good.replace(b'\xff\xda\x00\x0c\x03\x01', b'\xff\xda\x00\x0c\x03\x09', 1), {}),
            ('sos-missing-huff', good.replace(b'\xff\xda\x00\x0c\x03\x01\x00\x02\x11\x03\x11',
                                              b'\xff\xda\x00\x0c\x03\x01\x00\x02\x33\x03\x11', 1), {}),
            ('missing-quant', header_only(64, 48, [(1, 2, 2, 0), (2, 1, 1, 3), (3, 1, 1, 1)]), {}),
            ('eoi-before-sos', good[:good.index(b'\xff\xda')] + b'\xff\xd9', {}),
            ('rst-before-sos', good[:good.index(b'\xff\xda')] + b'\xff\xd3' + good[good.index(b'\xff\xda'):], {}),
            ('too-wide-420', header_only(16400, 16, C420), {}),
            ('wide-gray', header_only(49152, 8, GRAY), {}),
            ('too-wide-gray', header_only(49160, 8, GRAY), {}),
            ('wide-444', header_only(16384, 8, C444), {}),
            ('over-limit', header_only(64, 48, C420), {'maxwh': (7, 7)}),
            ('at-limit', header_only(64, 48, C420), {'maxwh': (8, 6)}),
            ('max-1fff', header_only(65528, 16, GRAY), {'maxwh': (0x1fff, 0x1fff)}),
            ('max-ffff-420', header_only(16400, 16, C420), {'maxwh': (0xffff, 0xffff)}),
            ('max-ffff-gray', header_only(49160, 8, GRAY), {'maxwh': (0xffff, 0xffff)}),
            ('max-1ffe', header_only(65528, 16, GRAY), {'maxwh': (0x1ffe, 0x1ffe)}),
            ('header-past-input', good, {'size1': 200}),
            ('header-at-half', good, {'size1': good.index(b'\xff\xda') // 2 + 7})]
    for w, h, mx in ((200, 100, (100, 100)), (201, 100, (100, 50)), (400, 64, (100, 100)), (400, 401, (100, 100)),
                     (808, 64, (100, 100)), (1000, 64, (100, 100)), (1000, 64, (200, 200)), (90, 70, (40, 40)),
                     (500, 30, (60, 60)), (330, 30, (100, 30))):
        out.append(('scale-%dx%d-max%d' % (w, h, mx[0]), header_only(w, h, C420), {'maxwh': mx}))
        out.append(('scale-422-%dx%d-max%d' % (w, h, mx[0]), header_only(w, h, C422, restart=2), {'maxwh': mx}))
    return out


def progressive_corpus():
    out = []
    for name, comps, w, h in (('420', C420, 48, 32), ('422', C422, 40, 24), ('444', C444, 24, 16),
                              ('gray', GRAY, 33, 17), ('411', C411, 64, 16), ('440', C440, 16, 32),
                              ('420-odd', C420, 50, 18), ('420-wide', C420, 200, 16)):
        p = pic(w, h, comps, seed=w + h, density=0.3)
        out.append(('prog-' + name, encode(p, progressive_scans(p), sof=0xC2), {}, p))
    p = pic(40, 32, C420, seed=11, density=0.3)
    out.append(('prog-dri', encode(p, progressive_scans(p), sof=0xC2, restart=2), {}, p))
    dri = encode(p, progressive_scans(p), sof=0xC2, restart=2)
    out.append(('prog-rst-out-of-turn', dri.replace(b'\xff\xd1', b'\xff\xd5', 1), {}, p))
    p = pic(40, 32, C420, seed=12, density=0.05)
    out.append(('prog-sparse', encode(p, progressive_scans(p), sof=0xC2), {}, p))
    p = pic(32, 16, C420, seed=13, density=0.9, ac_range=900)
    out.append(('prog-dense', encode(p, progressive_scans(p), sof=0xC2), {}, p))
    p = pic(40, 32, C420, seed=14, density=0.3)
    out.append(('prog-scaled', encode(p, progressive_scans(p), sof=0xC2), {'pmax': (3, 3)}, p))
    out.append(('prog-max-2000', encode(p, progressive_scans(p), sof=0xC2), {'pmax': (0x2000, 0x2000)}, p))
    out.append(('prog-too-big', encode(p, progressive_scans(p), sof=0xC2), {'prog': {'width': 16, 'height': 16}},
                p))
    p = pic(24, 16, C420, seed=15, density=0.3)
    bad = encode(p, [([0, 1, 2], 0, 0, 0, 1), ([0], 1, 63, 0, 0), ([0, 1], 1, 5, 0, 0)], sof=0xC2)
    out.append(('prog-ac-two-comps', bad, {}, p))
    bad = encode(p, [([0, 1, 2], 0, 0, 0, 1), ([0, 1, 2], 0, 0, 2, 0)], sof=0xC2)
    out.append(('prog-bad-refine', bad, {}, p))
    bad = encode(p, [([0, 1, 2], 0, 3, 0, 0)], sof=0xC2)
    out.append(('prog-dc-with-ac', bad, {}, p))
    return out



# ---- the comparisons ----

STATUSES = (0x000, 0x001, 0x003, 0x041, 0x0c1, 0x100, 0x101, 0x200, 0x201, 0x020, 0x401, 0x800, 0x801, 0x040, 0xfff)
PLAIN_STATUSES = tuple(st for st in STATUSES if not st & 0xa3e)	# a fault hangs the stock status query
KINDS = (0, 9, 0xD, 0xE, 5)


def mma_norm(j, start=0):
    return j.mma[start:]


def dev_view(j):
    return (sorted((d['class_name'], d['name'], d['devt']) for d in j.env.devices.values()),
            sorted(j.env.classes.values()), sorted((n, v[2]) for n, v in j.sysfs().items()), len(j.env.cdevs),
            sorted(j.env.chr_regions.items()))


def sysfs_show(j, name):
    dev_p, attr_p, _, show_p, _ = j.sysfs()[name]
    buf = j.alloc(bytes(4096))
    rc = j.call(show_p, dev_p, attr_p, buf)
    return rc, j.k.cstr(buf).decode('latin1')


def sysfs_store(j, name, text):
    dev_p, attr_p, _, _, store_p = j.sysfs()[name]
    return j.call(store_p, dev_p, attr_p, j.alloc(text.encode() + b'\0'), len(text))


def first_number(text):
    n = numbers(text)
    return n[0] if n else None


def no_stray(res, tag, o):
    res.eq(tag + ' ours writes nothing outside its memory', o.stray, [])


def suite_module(res, vk, ok, tag):
    for name, opts in (('', {}), ('no-msys-class ', {'msys_class': False}), ('no-dt-node ', {'dt': {'sstar,njpd': None}})):
        v, o = pair(vk, ok, **opts)
        res.eq(f'{tag}:ModuleInit {name}rc', o.call('DrvJPDModuleInit'), v.call('DrvJPDModuleInit'))
        res.eq(f'{tag}:ModuleInit {name}devices', dev_view(o), dev_view(v))
        res.eq(f'{tag}:ModuleInit {name}registers', o.env.mmio_writes, v.env.mmio_writes)
        res.eq(f'{tag}:ModuleInit {name}again rc', o.call('DrvJPDModuleInit'), v.call('DrvJPDModuleInit'))
        res.eq(f'{tag}:ModuleInit {name}again devices', dev_view(o), dev_view(v))
        if 'jpdclk' in v.sysfs():
            res.eq(f'{tag}:jpdclk {name}show', numbers(sysfs_show(o, 'jpdclk')[1]), numbers(sysfs_show(v, 'jpdclk')[1]))
            for text in ('0 clk=384000000', '0 clk=384000000\n', '0 clk=5 0', '0 clk=5=6', '0 clkk=8', '00 clk=1',
                         '+0 clk=4', '-0 clk=5', '0x0 clk=11', '0 clk=-5', '0 clk=0x100', '0 clk=abc', '0 clk==5',
                         '0 clk= 13', '0 clk=0', '1 clk=9', '-1 clk=10', '0  clk=2', '0\tclk=3', '0 CLK=6', '0 clk',
                         '0', '', '0 xclk=7', '0 c=14', '0 =5', 'clk=5', ' 0 clk=5', '0 clk=320000000'):
                n = len(v.env.clk_ops), len(o.env.clk_ops)
                res.eq(f'{tag}:jpdclk {name}store {text!r}', (sysfs_store(o, 'jpdclk', text), o.env.clk_ops[n[1]:]),
                       (sysfs_store(v, 'jpdclk', text), v.env.clk_ops[n[0]:]))
            v.open(), o.open()
            res.eq(f'{tag}:jpdclk {name}clock ops through CreateDevice', o.env.clk_ops, v.env.clk_ops)
        n = len(v.env.mmio_writes), len(o.env.mmio_writes)
        stock_up = dev_view(v)
        v.call('DrvJPDModuleExit'), o.call('DrvJPDModuleExit')
        res.eq(f'{tag}:ModuleExit {name}registers', o.env.mmio_writes[n[1]:], v.env.mmio_writes[n[0]:])
        # stock's exit only prints; ours takes down the device, its file, the character device and its own class
        res.decided(f'{tag}:ModuleExit {name}devices', 'the exit takes down what the init put up',
                    dev_view(v), dev_view(o), stock_up, dev_view(Jpd(ok, **opts)))
        no_stray(res, f'{tag}:module {name}', o)


def suite_device(res, vk, ok, tag):
    v, o = pair(vk, ok)
    w = Jpd(vk)		# stock without DestroyDevice(NULL)
    for j in (v, o, w):
        j.p = j.alloc(bytes(4))
    res.eq(f'{tag}:CreateDevice before Init', o.call('MHAL_JPD_CreateDevice', 0, o.p),
           v.call('MHAL_JPD_CreateDevice', 0, v.p))
    for j in (v, o, w):
        j.r = [j.call('MHAL_JPD_Init', 0), j.call('MHAL_JPD_Init', 0)]
        tab = [j.stubs[n] for n in ('alloc', 'free', 'map', 'unmap', 'flushcb')]
        j.call('MHAL_JPD_SetParam', 0, 0xB, j.alloc(struct.pack('<5I', *tab)))
        for i in range(5):
            t = list(tab)
            t[i] = 0
            j.r.append(j.call('MHAL_JPD_SetParam', 0, 0xB, j.alloc(struct.pack('<5I', *t))))
        j.r.append(j.call('MHAL_JPD_SetParam', 0, 0xB, 0))
        j.r.append(j.call('MHAL_JPD_SetParam', 0, 0xB, j.alloc(struct.pack('<5I', *tab))))
        j.r.append(j.call('MHAL_JPD_CreateDevice', 1, j.p))
        j.r.append(j.call('MHAL_JPD_CreateDevice', 2, j.p))
        j.mark = len(j.trace), len(j.mma)
        j.r.append(j.call('MHAL_JPD_CreateDevice', 0, j.p))
        j.dev = j.u32(j.p)
        j.handles[j.dev] = 'dev0'
        j.dev_buf = [e[1] for e in j.mma[j.mark[1]:] if e[0] == 'map'][-1]
    res.eq(f'{tag}:Init, SetParam 0xb, CreateDevice answers', o.r, v.r)
    res.eq(f'{tag}:CreateDevice memory callbacks', o.mma, v.mma)
    res.eq(f'{tag}:CreateDevice clock', o.env.clk_ops, v.env.clk_ops)
    res.eq(f'{tag}:CreateDevice interrupt', [(i, d['name']) for i, d in o.env.irqs.items()],
           [(i, d['name']) for i, d in v.env.irqs.items()])
    res.eq(f'{tag}:CreateDevice interrupt cookie is the device', o.env.irqs[IRQ]['dev_id'] == o.dev,
           v.env.irqs[IRQ]['dev_id'] == v.dev)
    res.eq(f'{tag}:CreateDevice engine', trace_of(o), trace_of(v))
    res.decided(f'{tag}:CreateDevice proc', 'the files 0644', v.proc, o.proc, v.proc, writable(v.proc))
    for j in (v, o, w):
        j.p2 = j.alloc(bytes(4))
        j.r = [j.call('MHAL_JPD_CreateDevice', 0, j.p2)]
        j.dev2 = j.u32(j.p2)
        j.handles[j.dev2] = 'dev0b'
    res.eq(f'{tag}:CreateDevice twice [decided: the files 0644]', (o.r, o.proc, len(o.env.irqs), o.mma),
           writable((v.r, v.proc, len(v.env.irqs), v.mma)))
    for j in (v, o, w):
        j.mark = len(j.trace), len(j.mma), len(j.env.clk_ops), len(j.proc)
        j.r = [j.call('MHAL_JPD_DestroyDevice', 0) if j is not w else None, j.call('MHAL_JPD_DestroyDevice', j.dev2)]
    eff = {j: (j.mma[j.mark[1]:], j.env.clk_ops[j.mark[2]:], j.proc[j.mark[3]:], sorted(j.env.irqs),
               trace_of(j, j.mark[0])) for j in (v, o, w)}
    # stock's DestroyDevice(NULL) frees device 0's buffer (the next destroy frees it again); ours refuses NULL
    why = 'NULL refused'
    res.decided(f'{tag}:DestroyDevice answers', why, v.r, o.r, [0, w.r[1]], [-1, w.r[1]])
    res.decided(f'{tag}:DestroyDevice effects', why, eff[v], eff[o],
                (eff[w][0] + [('free', 0, 0xFFFFFFFF)], eff[w][1], eff[v][2]) + eff[w][3:], writable(eff[w]))
    for j in (v, o, w):
        j.mark = len(j.trace), len(j.mma), len(j.env.clk_ops), len(j.proc)
        j.r = [j.call('MHAL_JPD_DestroyDevice', j.dev)]
        j.r.append(j.call('MHAL_JPD_CreateDevice', 0, j.p))
    last = {j: (j.r, j.mma[j.mark[1]:], j.env.clk_ops[j.mark[2]:], j.proc[j.mark[3]:], sorted(j.env.irqs),
                trace_of(j, j.mark[0])) for j in (v, o, w)}
    # stock keeps one intermediate buffer per device number: the second device 0 took the first one's place, so the
    # first one's destroy frees nothing; ours keeps it in the device and frees it here
    want = writable(last[w])
    freed = [e for e in last[o][1][:1] if e[0] == 'unmap'] + [('free', 0, o.dev_buf)]
    res.eq(f'{tag}:last DestroyDevice, CreateDevice again [decided: {why}; the intermediate buffer is the '
           'device\'s, held to stock without the NULL call]', last[o],
           (want[0], freed + [e for e in want[1] if e != ('free', 0, JPD_NO_PHYS)]) + want[2:])
    no_stray(res, f'{tag}:device', o)

    for name, opts in (('alloc fails', {'alloc_fail': True}), ('map fails', {'map_fail': True}),
                       ('progressive 640x480', {'prog': {'support': 1, 'width': 640, 'height': 480}}),
                       ('progressive default size', {'prog': {'support': 1}}),
                       ('no clock in the DT', {'dt': {'sstar,njpd': {'clocks': []}}}),
                       ('two clocks in the DT', {'dt': {'sstar,njpd': {'clocks': ['CKG_jpd', 'CKG_jpd2']}}}),
                       ('no interrupt in the DT', {'dt': {'sstar,njpd': {'interrupts': []}}})):
        v, o = pair(vk, ok, **opts)
        v.open(), o.open()
        res.eq(f'{tag}:CreateDevice, {name}', (o.rc_dev, o.rc_inst, o.mma, o.env.clk_ops, sorted(o.env.irqs),
                                               trace_of(o)),
               (v.rc_dev, v.rc_inst, v.mma, v.env.clk_ops, sorted(v.env.irqs), trace_of(v)))
        for j in (v, o):
            j.mark = len(j.mma), len(j.env.clk_ops)
            j.r = j.call('MHAL_JPD_DestroyDevice', j.dev)
        res.eq(f'{tag}:DestroyDevice, {name}', (o.r, o.mma[o.mark[0]:], o.env.clk_ops[o.mark[1]:], sorted(o.env.irqs)),
               (v.r, v.mma[v.mark[0]:], v.env.clk_ops[v.mark[1]:], sorted(v.env.irqs)))
    for rates in ([432000000, 384000000], [384000000, 432000000], [300000000, 200000000], [500000000, 600000000],
                  [500000000, 450000000], [432000000]):
        v, o = pair(vk, ok)
        v.parent_rates = o.parent_rates = rates
        v.open(), o.open()
        res.eq(f'{tag}:clock with parents {rates}', o.env.clk_ops, v.env.clk_ops)
        n = len(v.env.clk_ops), len(o.env.clk_ops)
        v.call('MHAL_JPD_DestroyDevice', v.dev), o.call('MHAL_JPD_DestroyDevice', o.dev)
        res.eq(f'{tag}:clock off with parents {rates}', o.env.clk_ops[n[1]:], v.env.clk_ops[n[0]:])


def suite_instances(res, vk, ok, tag):
    v, o = pair(vk, ok)
    v.open(), o.open()
    for j in (v, o):
        p = j.alloc(bytes(4))
        j.r = [j.call('MHAL_JPD_CreateInstance', 0, p), j.call('MHAL_JPD_DestroyInstance', 0)]
        hs = []
        for i in range(16):
            j.r.append(j.call('MHAL_JPD_CreateInstance', j.dev, p))
            hs.append(j.u32(p))
        j.r.append(j.call('MHAL_JPD_DestroyInstance', hs[3]))
        j.r.append(j.call('MHAL_JPD_CreateInstance', j.dev, p))
        j.r.append(j.u32(p) == hs[3])
        j.r.append(j.call('MHAL_JPD_DestroyInstance', j.inst))
        j.r.append(j.call('MHAL_JPD_CreateInstance', j.dev, p))
        j.r.append(j.call('MHAL_JPD_CreateInstance', j.dev, p))
    res.eq(f'{tag}:instances: answers, 16 slots, slot reuse', o.r, v.r)
    for j in (v, o):
        j.r = [j.call('MHAL_JPD_SetDebugLvl', 0), j.call('MHAL_JPD_SetDebugLvl', j.inst), j.call('MHAL_JPD_Decodetimes')]
    res.eq(f'{tag}:SetDebugLvl, Decodetimes', o.r, v.r)
    no_stray(res, f'{tag}:instances', o)


def suite_params(res, vk, ok, tag):
    v, o = pair(vk, ok)
    v.open(), o.open()
    vals = {0: struct.pack('<HH', 0x123, 0x456), 1: struct.pack('<HH', 0x234, 0x567), 4: struct.pack('<I', 0x89ABCDEF),
            8: struct.pack('<I', 0xE), 9: struct.pack('<I', 0x10), 10: struct.pack('<I', 0x0)}
    for j in (v, o):
        j.r = []
        for pid in range(0, 14):
            b = j.alloc(bytes(16))
            j.r.append(('get-before', pid, j.call('MHAL_JPD_GetParam', j.inst, pid, b), j.k.read(b, 8)))
        for pid in range(0, 14):
            if pid in (6, 0xB):
                continue
            j.r.append(('set', pid, j.call('MHAL_JPD_SetParam', j.inst, pid, j.alloc(vals.get(pid, bytes(8))))))
        for pid in range(0, 14):
            b = j.alloc(bytes(16))
            j.r.append(('get', pid, j.call('MHAL_JPD_GetParam', j.inst, pid, b), j.k.read(b, 8)))
        j.r += [j.call('MHAL_JPD_SetParam', 0, 0, j.alloc(bytes(8))), j.call('MHAL_JPD_SetParam', j.inst, 0, 0),
                j.call('MHAL_JPD_GetParam', 0, 0, j.alloc(bytes(8))), j.call('MHAL_JPD_GetParam', j.inst, 0, 0),
                j.call('MHAL_JPD_SetParam', 0, 7, j.alloc(bytes(8))), j.call('MHAL_JPD_GetParam', 0, 5, j.alloc(bytes(8))),
                j.call('MHAL_JPD_SetParam', j.inst, 0xFFFFFFFF, j.alloc(bytes(8)))]
    res.eq(f'{tag}:SetParam / GetParam every id', o.r, v.r)
    no_stray(res, f'{tag}:params', o)


STOCK_HIST = (r'Dev(\d+)-Ctx(\d+)', r'phyOutputBufAddr\[0\]=(0x[0-9a-f]+)', r'ERROR CODE = (-?\d+)',
              r'JPD_DbgLevel = (\d+)', r'bIsMjpeg = (\d+)', r'u8DecodeType = (\d+)', r'eOutputFmt=yuv(\d+)',
              r'eOutputMode=(\d+)', r'Scan_type = (\d+)', r'ImgWidth\s+= (\d+)', r'ImgHeight = (\d+)',
              r'OriWidth\s+= (\d+)', r'OriHeight = (\d+)', r'AlignedImgWidth = (\d+)', r'AlignedImgHeight = (\d+)',
              r'AlignedImgPitch = (\d+)', r'ScaleDown = (\d+)', r'DownScaleRatio = (\d+)', r'decode \[(\d+)\] frame')


def hist_values(text):
    """the values /proc/jpd/histdec_param shows, in one order for both modules' texts"""
    if text is None:
        return None
    if 'Extel MSG' in text:
        out = []
        for pat in STOCK_HIST:
            mm = re.search(pat, text)
            out += [int(x, 0) for x in mm.groups()] if mm else [None]
        return out
    return [int(x, 0) for x in re.findall(r'0x[0-9a-f]+|-?\d+', text)]


def proc_view(text):
    """a /proc/jpd text as what it says: null lines, a missing instance, the usage, the decode details"""
    if text is None:
        return None
    if 'Extel MSG' in text or 'output 0x' in text:
        return [('details', tuple(hist_values(text)))]
    out = []
    for line in text.splitlines():
        if line.startswith(('seq_printf', '  echo')):
            continue
        if line == 'NULL':
            out.append('null')
        elif 'Invalid Instance' in line or 'has no instance' in line:
            out.append(('missing', tuple(numbers(line))))
        elif re.match(r'device \d+( instance \d+)?: ', line):
            out.append(('state', tuple(numbers(line))))
        elif 'Please Specify' in line or 'to pick one' in line:
            out.append('usage')
        else:
            out.append(('other', line))
    return out


def writable(x):
    """A proc record list with the three /proc/jpd files open to their owner's writes"""
    if isinstance(x, list):
        return [writable(e) for e in x]
    if isinstance(x, tuple) and len(x) == 4 and x[0] == 'file' and x[2] == 0o444:
        return x[:2] + (0o644,) + x[3:]
    if isinstance(x, tuple):
        return tuple(writable(e) for e in x)
    return x


def with_state(view, dev_line, ctx_line):
    """stock's /proc/jpd view with its "NULL" lines given the state ours shows: a device line in dev_info, the chosen
    instance's line in ctx_info (stock follows its NULL with the instance's own "not one" line)"""
    if not isinstance(view, list):
        return view
    out, i = [], 0
    while i < len(view):
        if view[i] == 'null' and i + 1 < len(view) and isinstance(view[i + 1], tuple) and view[i + 1][0] == 'missing':
            out.append(('state', ctx_line(*view[i + 1][1])))
            i += 2
            continue
        out.append(('state', dev_line()) if view[i] == 'null' else view[i])
        i += 1
    return out


def histdec(j):
    j.proc_write('histdec_param', '0 0')
    return hist_values(j.proc_show('histdec_param'))


def extract(j, data, opts):
    ib = j.put_input(data, size1=opts.get('size1'), split=opts.get('split'))
    info = j.alloc(b'\xaa' * 8)
    j.mark = len(j.trace), len(j.mma)
    rc = j.call('MHAL_JPD_ExtractJpgInfo', j.inst, j.alloc(ib), info)
    return ib, (rc, j.k.read(info, 8))


def picture_state(j):
    return j.info(), histdec(j)


def cr_quant(data):
    """A picture whose third component names a table other than the second's: (its table,
    natural order, low byte; whether stock copies the second's into the third column, as it does when the third
    names the first one's table); None for every other picture."""
    tabs, comps, at, dqt = {}, [], 2, False
    while at + 4 <= len(data) and data[at] == 0xFF:
        m, n = data[at + 1], struct.unpack('>H', data[at + 2:at + 4])[0]
        body = data[at + 4:at + 2 + n]
        if m == 0xDB:
            i = 0
            while i < len(body):
                wide, tid = body[i] >> 4, body[i] & 15
                vals = body[i + 1:i + 129] if wide else body[i + 1:i + 65]
                if len(vals) < (128 if wide else 64) or tid > 3:
                    return None
                vals = struct.unpack('>64H', vals) if wide else vals
                tabs[tid] = [0] * 64
                for k in range(64):
                    tabs[tid][ZZ[k]] = vals[k] & 255
                i += 129 if wide else 65
            dqt = True
        elif m in (0xC0, 0xC1, 0xC2):
            comps = [body[8 + 3 * i] for i in range(body[5])]
        elif m == 0xDA:
            break
        at += 2 + n
    if not dqt or len(comps) < 3 or comps[2] == comps[1]:
        return None
    return tabs.get(comps[2], [0] * 64), comps[2] == comps[0]


def quant_cols(mem):
    """the three columns of the engine's quantiser table (+0x800 of a table area of 0xC00), natural order"""
    cols = [[0] * 64 for _ in range(3)]
    for k in range(64):
        for c in range(3):
            cols[c][(k & 7) * 8 + (k >> 3)] = mem[0x800 + 4 * k + c]
    return cols


def with_cr(mem, col):
    """a table area of 0xC00 with the quantiser table's Cr column (byte 2 of each entry) given, natural order"""
    out = bytearray(mem)
    for k in range(64):
        out[0x800 + 4 * k + 2] = col[(k & 7) * 8 + (k >> 3)]
    return bytes(out)


def cr_view(view, col, own_from, own_after):
    """a trace or a register list with the third quantiser column given (col; None: as it is) and J:00[7] (the third
    column used) as own_from says in the table load's snapshot and as own_after in those after it and at the end
    (None: as it is)"""
    bit = lambda v, on: v if on is None else (v & ~0x80) | (0x80 if on else 0)
    if view and isinstance(view[0][0], tuple):		# final_regs
        return [(k, bit(v, own_after)) if k == (J, 0) else (k, v) for k, v in view]
    out, phase = [], None
    for e in view:
        if e[0] == 'w':
            if (e[1], e[2]) == (8, 2):
                phase = own_from
            elif phase is not None:
                phase = own_after
            mem = e[4] if e[4] is None or col is None else with_cr(e[4], col)
            e = e[:3] + ((bit(e[3][0], phase),) + tuple(e[3][1:]), mem)
        out.append(e)
    return out


def cr_sides(view, cr):
    """Cr's own quantiser on a picture of cr_quant: (stock as recorded, ours as decided). Stock: the third column a
    copy of the second where the third names the first one's table, J:00[7] set at the table load only when it is
    not, cleared by the value the decode starts with. Ours: the third component's own table and J:00[7] throughout."""
    col, copy = cr
    cb = quant_cols(next(e[4] for e in view if e[0] == 'w' and e[4] is not None))[1] if copy and \
        not isinstance(view[0][0], tuple) else None
    return cr_view(view, cb, not copy, False), cr_view(view, col, True, True)


def _snap_at(r):
    """the index of a J register in a trace snapshot (J:08 and J:29 left out)"""
    return r - (r > 0x08) - (r > 0x29)


def stock_half(base, size):
    """stock's first half ends at the window's half, wherever it falls in a 16-byte unit (unicorn 2.1.3)"""
    return base + size // 2 - 1


def ours_half(base, size):
    """The first half ends at the window's half rounded up to a 16-byte boundary"""
    return ((base + size // 2 + 15) & ~15) - 1


def resplit(get, put, half):
    """the read window's halves as the rule `half` splits it, from the window's start, end and data start"""
    rd32 = lambda r: get(r) | get(r + 1) << 16
    base, last, first = rd32(0x12), rd32(0x18), rd32(0x10)
    if not base or not last:
        return
    end0 = half(base, last - base + 1)
    if first > end0:
        end0 = first | 0xF
    for r, v in ((0x14, end0), (0x16, end0 + 1)):
        put(r, v & 0xFFFF)
        put(r + 1, v >> 16)


def split_as(view, half):
    """a trace or a final_regs list with every read window split by the rule `half`"""
    out = []
    for e in view:
        if isinstance(e, tuple) and e and e[0] == 'w':
            snap = list(e[3])
            resplit(lambda r: snap[_snap_at(r)], lambda r, v: snap.__setitem__(_snap_at(r), v), half)
            e = e[:3] + (tuple(snap),) + e[4:]
        out.append(e)
    if view and isinstance(view[0], tuple) and len(view[0]) == 2 and isinstance(view[0][0], tuple):
        regs = dict(out)
        if all((J, r) in regs for r in (0x10, 0x11, 0x12, 0x13, 0x18, 0x19)):
            resplit(lambda r: regs.get((J, r), 0), lambda r, v: regs.__setitem__((J, r), v), half)
        out = sorted(regs.items())
    return out


def eq_engine(res, name, ours, stock, cr=None):
    """the engine's trace or registers: equal to stock's, or a decided case where ours differs on purpose
    (Cr's own quantiser, cr from cr_quant; the read window split at its half)"""
    want_stock, want_ours = cr_sides(stock, cr) if cr else (stock, stock)
    want_ours = split_as(want_ours, ours_half)
    if want_ours == stock:
        res.eq(name, ours, stock)
        return
    why = ', '.join(w for w, on in (('Cr\'s own quantiser', cr is not None),
                                    ('the half ends on 16 bytes', split_as(stock, ours_half) != stock))
                    if on)
    res.decided(name, why, stock, ours, split_as(want_stock, stock_half), want_ours)


# the pictures whose error code stock replaces -> (stock's code, the real one ours keeps)
REAL_CODE = {'header-past-input': (-216, -200), 'header-at-half': (-216, -200),	# a DHT read past the input's end
             'prog-dri': (-230, -228), 'prog-rst-out-of-turn': (-230, -228)}


def with_code(state, code):
    """a picture_state with the debug view's error code given"""
    hist = list(state[1])
    hist[3] = code
    return state[0], hist


def eq_state(res, name, ours, stock, picture):
    """The parameters and the debug view: equal to stock's, or the real error code kept"""
    if picture in REAL_CODE and stock[1] and stock[1][3] == REAL_CODE[picture][0]:
        res.decided(name, 'the real error code', stock, ours, with_code(stock, REAL_CODE[picture][0]),
                    with_code(stock, REAL_CODE[picture][1]))
    else:
        res.eq(name, ours, stock)


def suite_extract(res, vk, ok, tag, corpus):
    for name, data, opts in corpus:
        v, o = pair(vk, ok, dt=opts.get('dt'))
        v.open(opts.get('maxwh', (0x2000, 0x2000))), o.open(opts.get('maxwh', (0x2000, 0x2000)))
        vib, vr = extract(v, data, opts)
        oib, or_ = extract(o, data, opts)
        verr = histdec(v)[3]
        if vr[0] == 0 and vr[1] != b'\xaa' * 8 and verr in (-215, -222, -223):
            # stock only notes a layout the engine does not take or a table the scan names and the picture lacks
            # (the size is reported); ours fails the read, the code left the same
            res.decided(f'{tag}:{name}: ExtractJpgInfo', 'the read fails', (vr, verr),
                        (or_, histdec(o)[3]), ((0, vr[1]), verr), ((6, b'\xaa' * 8), verr))
        else:
            res.eq(f'{tag}:{name}: ExtractJpgInfo', or_, vr)
        res.eq(f'{tag}:{name}: engine after ExtractJpgInfo', trace_of(o, o.mark[0]), trace_of(v, v.mark[0]))
        eq_state(res, f'{tag}:{name}: parameters and debug view', picture_state(o), picture_state(v), name)
        res.eq(f'{tag}:{name}: intermediate buffer (Exif copy)', o.k.read(o.p2v(DRAM_PHYS), 0x400),
               v.k.read(v.p2v(DRAM_PHYS), 0x400))
        for kind in ((0, 0xD, 0xE, 5) if name.startswith(('std-', 'scale-', 'dri', 'three', 'no-d', 'dqt-')) else (0,)):
            vv, oo = pair(vk, ok, dt=opts.get('dt'))
            for j in (vv, oo):
                j.open(opts.get('maxwh', (0x2000, 0x2000)))
                if kind:
                    j.call('MHAL_JPD_SetParam', j.inst, 8, j.alloc(struct.pack('<I', kind)))
                ib, _ = extract(j, data, opts)
                if kind in (0xD, 0xE):
                    j.call('MHAL_JPD_SetParam', j.inst, 9, j.alloc(struct.pack('<I', 0x10)))
                j.table_phys = DRAM_PHYS + 0x100000 if kind == 0xD else OUT_PHYS
                j.mark = len(j.trace), len(j.mma)
                j.rc = j.call('MHAL_JPD_StartDecodeOneFrame', j.inst, j.alloc(j.frame(ib)))
            t = f'{tag}:{name} kind {kind:#x}'
            res.eq(f'{t}: StartDecodeOneFrame', oo.rc, vv.rc)
            vt, ot = trace_of(vv, vv.mark[0]), trace_of(oo, oo.mark[0])
            vhead, ohead = vv.k.read(vv.p2v(OUT_PHYS), 0xC00), oo.k.read(oo.p2v(OUT_PHYS), 0xC00)
            cr = cr_quant(data)
            eq_engine(res, f'{t}: engine at each trigger', ot, vt, cr)
            loaded = any(e[0] == 'w' and e[4] is not None for e in vt)	# kind 0xd: tables in the intermediate buffer
            if loaded and kind != 0xD and cr:
                res.decided(f'{t}: output buffer head', 'Cr\'s own quantiser', vhead, ohead,
                            with_cr(vhead, quant_cols(vhead)[1]) if cr[1] else vhead, with_cr(vhead, cr[0]))
            else:
                res.eq(f'{t}: output buffer head', ohead, vhead)
            eq_engine(res, f'{t}: engine registers after', final_regs(oo), final_regs(vv), cr)
            res.eq(f'{t}: memory callbacks', oo.mma[oo.mark[1]:], vv.mma[vv.mark[1]:])
            eq_state(res, f'{t}: parameters and debug view after', picture_state(oo), picture_state(vv), name)
            res.eq(f'{t}: delays', oo.env.sleeps, vv.env.sleeps)
            no_stray(res, t, oo)
        no_stray(res, f'{tag}:{name}', o)


def suite_decode_edges(res, vk, ok, tag):
    p = pic(64, 48, C420, seed=21)
    data = encode(p, baseline_scans(p), dht_mode='standard')
    v, o = pair(vk, ok)
    for j in (v, o):
        j.r = []
        j.call('MHAL_JPD_SetParam', 0, 0xB, j.alloc(struct.pack('<5I', *(j.stubs[n] for n in (
            'alloc', 'free', 'map', 'unmap', 'flushcb')))))
        ib = j.put_input(data)
        j.r.append(j.call('MHAL_JPD_StartDecodeOneFrame', 0, j.alloc(j.frame(ib))))
        j.open()
        j.r.append(j.call('MHAL_JPD_StartDecodeOneFrame', j.inst, 0))
        j.r.append(j.call('MHAL_JPD_StartDecodeOneFrame', 0, j.alloc(j.frame(ib))))
        j.r.append(j.call('MHAL_JPD_ExtractJpgInfo', 0, j.alloc(ib), j.alloc(bytes(8))))
        j.r.append(j.call('MHAL_JPD_ExtractJpgInfo', j.inst, 0, j.alloc(bytes(8))))
        j.r.append(j.call('MHAL_JPD_ExtractJpgInfo', j.inst, j.alloc(ib), 0))
        j.table_phys = OUT_PHYS
        j.mark = len(j.trace), len(j.mma)
        j.r.append(j.call('MHAL_JPD_StartDecodeOneFrame', j.inst, j.alloc(j.frame(ib))))
    res.eq(f'{tag}:decode without a picture read, NULL arguments', o.r, v.r)
    eq_engine(res, f'{tag}:decode without a picture read: engine', trace_of(o, o.mark[0]), trace_of(v, v.mark[0]))
    for what, kw in (('FPGA marker', {'fpga': 2}), ('param4 and words', {'frame': dict(words=(1, 2, 3, 4), param4=9,
                                                                                          mode=3, out_va=0x1234)}),
                     ('second decode', {'twice': True}), ('failed read then decode', {'bad': True})):
        v, o = pair(vk, ok)
        for j in (v, o):
            j.open()
            if 'fpga' in kw:
                j.call('MHAL_JPD_SetParam', j.inst, 10, j.alloc(struct.pack('<I', kw['fpga'])))
            src = data[:100] + b'\xff\xd9' if 'bad' in kw else data
            ib, _ = extract(j, src, {})
            j.table_phys = OUT_PHYS
            j.mark = len(j.trace), len(j.mma)
            j.r = [j.call('MHAL_JPD_StartDecodeOneFrame', j.inst, j.alloc(j.frame(ib, **kw.get('frame', {}))))]
            if 'twice' in kw:
                j.r.append(j.call('MHAL_JPD_StartDecodeOneFrame', j.inst, j.alloc(j.frame(ib))))
            j.r.append(j.info())
        res.eq(f'{tag}:{what}: answers', o.r, v.r)
        eq_engine(res, f'{tag}:{what}: engine', trace_of(o, o.mark[0]), trace_of(v, v.mark[0]))
        eq_engine(res, f'{tag}:{what}: registers', final_regs(o), final_regs(v))
        res.eq(f'{tag}:{what}: memory callbacks', o.mma[o.mark[1]:], v.mma[v.mark[1]:])
        no_stray(res, f'{tag}:{what}', o)


def suite_irq(res, vk, ok, tag):
    p = pic(64, 48, C420, seed=22)
    data = encode(p, baseline_scans(p), dht_mode='standard')
    v, o = pair(vk, ok)
    for j in (v, o):
        j.open()
        ib, _ = extract(j, data, {})
        j.r = [j.call('MHAL_JPD_RegisterIsrCallback', j.dev, j.stubs['isr'])]
        j.mark = len(j.trace)
        for st in STATUSES:
            j.raise_irq(st)
        j.r += [j.call('MHAL_JPD_UnRegisterIsrCallback', j.dev)]
        j.raise_irq(0x001)
        j.mark2 = len(j.trace)
        j.r.append(j.call('MHAL_JPD_ResetDev', j.dev, 77))
    res.eq(f'{tag}:interrupt: answers', o.r, v.r)
    res.eq(f'{tag}:interrupt: callbacks (device, status)', o.cb, v.cb)
    res.eq(f'{tag}:interrupt: events cleared', trace_of(o, o.mark)[:o.mark2 - o.mark],
           trace_of(v, v.mark)[:v.mark2 - v.mark])
    eq_engine(res, f'{tag}:ResetDev: engine', trace_of(o, o.mark2), trace_of(v, v.mark2))
    eq_engine(res, f'{tag}:ResetDev: registers', final_regs(o), final_regs(v))
    for st in PLAIN_STATUSES:
        v, o = pair(vk, ok)
        for j in (v, o):
            j.open()
            s = j.alloc(b'\xaa' * 4)
            j.r = []
            j.env.wr16(riu_va(J, 0x2C), st)
            j.r += [j.call('MHAL_JPD_CheckDecodeStatus', j.inst, s), j.k.read(s, 4)]
            ib, _ = extract(j, data, {})
            j.call('MHAL_JPD_StartDecodeOneFrame', j.inst, j.alloc(j.frame(ib)))
            j.env.wr16(riu_va(J, 0x2C), st)
            n = len(j.env.mmio_writes)
            j.r += [j.call('MHAL_JPD_CheckDecodeStatus', j.inst, s), j.k.read(s, 4)]
            j.w = j.env.mmio_writes[n:]
            j.r.append(j.info())
        res.eq(f'{tag}:CheckDecodeStatus {st:#x}', o.r, v.r)
        res.eq(f'{tag}:CheckDecodeStatus {st:#x}: register writes', o.w, v.w)
        res.eq(f'{tag}:CheckDecodeStatus {st:#x}: debug view', histdec(o), histdec(v))


def suite_proc(res, vk, ok, tag):
    p = pic(64, 48, C420, seed=23)
    data = encode(p, baseline_scans(p), dht_mode='standard')
    v, o = pair(vk, ok)
    for j in (v, o):
        j.open()
        p2 = j.alloc(bytes(4))
        j.call('MHAL_JPD_CreateInstance', j.dev, p2)
        j.insts = [j.inst, j.u32(p2)]
        j.r = [('start', proc_view(j.proc_show('dev_info')), proc_view(j.proc_show('ctx_info')),
                proc_view(j.proc_show('histdec_param')))]
        j.want = [('start', j.r[0][1], j.r[0][2], j.r[0][3], j.state_lines())] if j is v else None
        extract(j, data, {})
        for f, text in (('ctx_info', '0 0'), ('ctx_info', '0 1'), ('ctx_info', '0 2'), ('ctx_info', '1 0'),
                        ('ctx_info', '5 6'), ('ctx_info', '-1 0'), ('ctx_info', '0 -1'), ('ctx_info', '0 15'),
                        ('ctx_info', '0 16'), ('ctx_info', 'x'), ('ctx_info', '3'), ('histdec_param', '0 1'),
                        ('histdec_param', '0 0'), ('histdec_param', '1 0'), ('histdec_param', '-1 0'),
                        ('histdec_param', '0 -1'), ('histdec_param', '0 16'), ('histdec_param', '0 5'),
                        ('histdec_param', 'zz'), ('dev_info', '5 6'), ('dev_info', 'q')):
            j.r.append((f, text, j.proc_write(f, text), proc_view(j.proc_show('ctx_info')),
                        proc_view(j.proc_show('histdec_param')), proc_view(j.proc_show('dev_info'))))
            if j is v:
                j.want.append(j.r[-1] + (j.state_lines(),))
    # stock's dev_info and ctx_info print "NULL"; ours the device's and the chosen instance's state, its numbers read
    # from stock's own answers (GetParam 0, 1, 3, 7; no decode here, the error 0 of a clean read)
    stock = [e[:-1] for e in v.want]
    ours_want = []
    for e in v.want:
        dev_line, ctx_line = e[-1]
        ours_want.append(tuple(with_state(x, dev_line, ctx_line) for x in e[:-1]))
    res.decided(f'{tag}:procfs reads and writes', 'the state shown', v.r, o.r, stock, ours_want)


def suite_progressive(res, vk, ok, tag, corpus):
    for name, data, opts, _p in corpus:
        scripts = [('', {})]
        if name in ('prog-420', 'prog-420-wide', 'prog-dense'):
            scripts += [(' second fill lost', {'drop_fill': 2}), (' fault on the first fill', {'fault_fill': 1}),
                        (' no done', {'no_done': True}), (' slow engine', {'delay': 400})]
        for sname, script in scripts:
            prog = dict({'support': 1}, **opts.get('prog', {}))
            v, o = pair(vk, ok, prog=prog, script=script)
            # ours clamps the maximum 0x2000 (stock's wraps to 0, suite_prog_limit), so ours is
            # held to stock under a maximum that fits, GetParam 1 answering ours's maximum
            pmax = opts.get('pmax', (0x1000, 0x1000))
            vpmax = (0x1000, 0x1000) if pmax == (0x2000, 0x2000) else pmax
            for j, pm in ((v, vpmax), (o, pmax)):
                j.open(pmax=pm)
                j.call('MHAL_JPD_RegisterIsrCallback', j.dev, j.stubs['isr'])
                ib, j.rx = extract(j, data, opts)
                j.state1 = picture_state(j)
                j.table_phys = OUT_PHYS
                j.mark = len(j.trace), len(j.mma)
                j.progressive_run = j.env.progressive_run = True
                j.rc = j.call('MHAL_JPD_StartDecodeOneFrame', j.inst, j.alloc(j.frame(ib)))
                j.progressive_run = j.env.progressive_run = False
                j.after = j.engine.after_call()
                for st in j.after:
                    j.raise_irq(st)
            t = f'{tag}:{name}{sname}'
            if vpmax != pmax:
                t += ' [decided: held to stock under a maximum that fits]'
                v.state1[0][1] = (0, struct.pack('<HH', *pmax))
            if not sname:
                res.eq(f'{t}: ExtractJpgInfo', o.rx, v.rx)
                eq_state(res, f'{t}: parameters and debug view', o.state1, v.state1, name)
            res.eq(f'{t}: StartDecodeOneFrame', o.rc, v.rc)
            res.eq(f'{t}: engine at each trigger', trace_of(o, o.mark[0]), trace_of(v, v.mark[0]))
            if v.rx[1][:4] != b'\xaa' * 4:	# after a read that failed the stock module feeds from freed memory
                res.eq(f'{t}: delays', o.env.sleeps, v.env.sleeps)
                res.eq(f'{t}: run-length words', o.k.read(o.p2v(IN_PHYS), len(data)),
                       v.k.read(v.p2v(IN_PHYS), len(data)))
            res.eq(f'{t}: registers after', final_regs(o), final_regs(v))
            res.eq(f'{t}: memory callbacks', o.mma[o.mark[1]:], v.mma[v.mark[1]:])
            res.eq(f'{t}: callbacks', o.cb, v.cb)
            vafter = picture_state(v)
            if vpmax != pmax:
                vafter[0][1] = (0, struct.pack('<HH', *pmax))
            eq_state(res, f'{t}: parameters and debug view after', picture_state(o), vafter, name)
            no_stray(res, t, o)


def suite_prog_limit(res, vk, ok, tag, corpus):
    """Mi_jpd's progressive maximum 0x2000 gives stock a limit of 0 (eight times it, in 16
    bits) and the read fails; ours clamps it as the baseline limit and reads the picture as stock does under a
    maximum that fits (suite_progressive holds the decode to that)."""
    name, data, opts, _p = next(c for c in corpus if c[0] == 'prog-max-2000')
    got = {}
    for key, ko, pmax in (('stock', vk, 0x2000), ('ours', ok, 0x2000), ('fits', vk, 0x1000)):
        j = Jpd(ko, prog={'support': 1})
        j.open(pmax=(pmax, pmax))
        _, rx = extract(j, data, opts)
        got[key] = rx, histdec(j)
    failed = (6, b'\xaa' * 8), got['stock'][1][:3] + [-206] + got['stock'][1][4:]	# a height over the limit
    res.decided(f'{tag}:{name}: read, debug view', 'the limit clamped', got['stock'], got['ours'],
                failed, got['fits'])


def outcome(j, fn, *args, limit=2_000_000_000):
    """(the call's answer, or 'stopped' where it does not come back within the limit or faults; whether it touched
    the NULL page)"""
    n = len(j.stray)
    try:
        rc = j.call(fn, *args, limit=limit)
    except RuntimeError:
        rc = 'stopped'
    return rc, any(a < 0x1000 for a, _, _ in j.stray[n:])


def guard_view(regs):
    """the write guard J:58-5b as (on, width / 8, at the output buffer)"""
    hi, lo = regs[0] | (regs[1] & 0x1FFF) << 16, regs[2] | (regs[3] & 0x1FFF) << 16
    return bool(regs[3] & 0x2000), hi - lo, lo == OUT_PHYS >> 3


def suite_refusals(res, vk, ok, tag):
    """the decided cases where stock writes through NULL, loops without end or writes where it should not
   """
    p = pic(64, 48, C420, seed=24)
    data = encode(p, baseline_scans(p), dht_mode='standard')
    why = 'NULL refused'
    for name, fn, args in (('CreateDevice(0, NULL)', 'MHAL_JPD_CreateDevice', lambda j: (0, 0)),
                           ('CreateInstance(dev, NULL)', 'MHAL_JPD_CreateInstance', lambda j: (j.dev, 0)),
                           ('RegisterIsrCallback(NULL)', 'MHAL_JPD_RegisterIsrCallback', lambda j: (0, j.stubs['isr'])),
                           ('CheckDecodeStatus(NULL)', 'MHAL_JPD_CheckDecodeStatus', lambda j: (0, j.alloc(bytes(4))))):
        v, o = pair(vk, ok)		# each on its own: the first touch maps the NULL page
        for j in (v, o):
            j.open()
            j.r = outcome(j, fn, *args(j))
        if fn in ('MHAL_JPD_CreateDevice', 'MHAL_JPD_CreateInstance'):
            res.decided(f'{tag}:{name}: answer, NULL touched', why, v.r[1], o.r, True, (-1, False))
        else:		# stock refuses these NULLs too (emulator, 2026-11-28)
            res.eq(f'{tag}:{name}: answer, NULL touched', o.r, v.r)

    # 6: kind 9 guards the output buffer; stock guards 0x5000 bytes from the output's start, whatever its size
    why = 'kind 9 guards the output'
    v, o = pair(vk, ok)
    for j in (v, o):
        j.open()
        j.call('MHAL_JPD_SetParam', j.inst, 8, j.alloc(struct.pack('<I', 9)))
        ib, _ = extract(j, data, {})
        n = len(j.stray)
        j.call('MHAL_JPD_StartDecodeOneFrame', j.inst, j.alloc(j.frame(ib)))
        j.s = (any(OUT_PHYS <= a < OUT_PHYS + 0x100 for a, _, _ in j.stray[n:]), any(a == 0xB2 for a, _, _ in j.stray[n:]))
        j.g = guard_view([j.env.rd16(riu_va(J, r)) for r in (0x58, 0x59, 0x5A, 0x5B)])
    res.decided(f'{tag}:kind 9: write guard (on, width / 8, at the output)', why, v.g, o.g, (True, 0x5000 >> 3, True),
                (True, 0x40000 >> 3, True))
    res.eq(f'{tag}:kind 9: writes at the output phys, at 0xb2', o.s, v.s)
    res.eq(f'{tag}:kind 9: debug view', histdec(o), histdec(v))

    # 7: a fault status: stock's debug dump comes back (unicorn 2.1.3); SetParam 10 = 1 spins after the trigger
    why = 'no endless loop'
    v, o = pair(vk, ok)
    for j in (v, o):
        j.open()
        ib, _ = extract(j, data, {})
        j.call('MHAL_JPD_StartDecodeOneFrame', j.inst, j.alloc(j.frame(ib)))
        j.env.wr16(riu_va(J, 0x2C), 0x004)
        st = j.alloc(b'\xaa' * 4)
        j.mark = len(j.trace)
        j.r = outcome(j, 'MHAL_JPD_CheckDecodeStatus', j.inst, st, limit=50_000_000)[0], j.u32(st)
    res.eq(f'{tag}:CheckDecodeStatus on a fault: answer, status', o.r, v.r)
    eq_engine(res, f'{tag}:CheckDecodeStatus on a fault: engine', trace_of(o, o.mark), trace_of(v, v.mark))
    eq_engine(res, f'{tag}:CheckDecodeStatus on a fault: registers', final_regs(o), final_regs(v))
    v, o = pair(vk, ok)
    w = Jpd(vk)		# stock with SetParam 10 = 0
    for j, fpga in ((v, 1), (o, 1), (w, 0)):
        j.open()
        j.call('MHAL_JPD_SetParam', j.inst, 10, j.alloc(struct.pack('<I', fpga)))
        ib, _ = extract(j, data, {})
        j.table_phys = OUT_PHYS
        j.mark = len(j.trace)
        j.r = outcome(j, 'MHAL_JPD_StartDecodeOneFrame', j.inst, j.alloc(j.frame(ib)), limit=50_000_000)[0]
    res.decided(f'{tag}:StartDecodeOneFrame with SetParam 10 = 1', why, v.r, o.r, 'stopped', w.r)
    eq_engine(res, f'{tag}:SetParam 10 = 1: engine [decided: {why}, held to stock with 0]', trace_of(o, o.mark),
              trace_of(w, w.mark))


def run_all(res, vk, ok, tag, only=None):
    suites = [('module', lambda: suite_module(res, vk, ok, tag)),
              ('device', lambda: suite_device(res, vk, ok, tag)),
              ('instances', lambda: suite_instances(res, vk, ok, tag)),
              ('params', lambda: suite_params(res, vk, ok, tag)),
              ('extract', lambda: suite_extract(res, vk, ok, tag, baseline_corpus())),
              ('edges', lambda: suite_decode_edges(res, vk, ok, tag)),
              ('irq', lambda: suite_irq(res, vk, ok, tag)),
              ('proc', lambda: suite_proc(res, vk, ok, tag)),
              ('progressive', lambda: suite_progressive(res, vk, ok, tag, progressive_corpus())),
              ('progressive limit', lambda: suite_prog_limit(res, vk, ok, tag, progressive_corpus())),
              ('refusals', lambda: suite_refusals(res, vk, ok, tag))]
    for name, fn in suites:
        if only and only not in name:
            continue
        fn()


def main():
    ap = argparse.ArgumentParser(description='Compare the microcam-mhal JPD block against the vendor mhal.ko')
    ap.add_argument('--vendor', default=DEF_VENDOR)
    ap.add_argument('--ours', default=DEF_OURS, help='full microcam-mhal mhal.ko')
    ap.add_argument('-k', dest='only', help='run only the suites whose name has this')
    ap.add_argument('-v', '--verbose', action='store_true')
    args = ap.parse_args()
    res = Runner(args.verbose)
    run_all(res, args.vendor, args.ours, 'full', args.only)
    total = res.passed + res.failed
    print(f'mhal_jpd_compare: {res.passed} passed, {res.failed} failed (total {total})')
    sys.exit(0 if res.failed == 0 and total > 0 else 1)


if __name__ == '__main__':
    main()

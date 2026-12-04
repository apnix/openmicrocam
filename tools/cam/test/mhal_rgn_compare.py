#!/usr/bin/env python3
"""Compare microcam-mhal's RGN block against vendor mhal.ko under Unicorn.

Feeds identical calls, inputs, and initial RIU/DT/CMDQ states to both compiled ARM Thumb-2
modules via mhal_emu.py (koload.py) and compares all 42 exported RGN symbols:
  - direct RIU register access (HalRgnRead2Byte, HalRgnWrite2Byte, HalRgnWrite2ByteMsk) and
    MHAL_RGN_SetupCmdQ (0x98-byte copy, channel routing, flush ordering, NULL clear);
  - OSD routing and init/deinit refcounting (SetGopBindOsd, GetGopBindOsd, GopInit/Deinit,
    GopInitByType/DeinitByType, CoverInit/Deinit, module parameters geGopOsdFlag & gGopDmaThd);
  - all 7 cover engines x 4 layers (SetWindow, SetColor, Enable, Disable, CheckAvailable, cache);
  - all 10 hardware GOPs across SCL (0..5), DISP_CUR (6,8), and DISP_UI (7,9):
    SetPalette (RIU sequence + CCF clock bracket), SetBaseWindow (stretch ratios/remainder/clamp),
    GwinSetPixelFormat (8 formats, broadcast vs single-GWIN), GwinSetWindow (SCL vs DISP_UI
    byte-unit geometry, pitch cache), GwinSetBuffer, GwinSetBufferXoffset, GwinEnable/Disable
    (multi-GWIN OSD blender refcount + LDC 3-bit toggle), SetColorkey, SetAlphaType +
    SetArgb1555AlphaVal (shared const/alpha0 cache), SetAlphaZeroOpaque, SetOutputFormat,
    SetMirFlip, GetChipCapability, SetVideoTimingInfo, SetCscConfig, 5 ColorInverse exports;
  - /proc/mrgn/{dbglv,gop,osd,cover} lifecycle (RgnSysfsInit/DeInit), byte-for-byte show output,
    and write handlers (dbglv, csc);

Where ours answers otherwise on purpose a check marked «decided» holds both sides: what the
vendor's block does and what ours does, the latter built from a vendor run wherever the decision leaves it the same.

usage: mhal_rgn_compare.py [--vendor KO] [--ours KO] [-v]
  needs: uv run --with-requirements tools/cam/test/requirements.txt (the pinned unicorn, pyelftools).
  Exits 0 when all checks pass, 1 on any mismatch."""
import argparse
import os
import re
import struct
import sys

from unicorn.arm_const import UC_ARM_REG_LR

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
from mhal_emu import (  # noqa: E402
    MhalEmu, RIU_VA, s32,
)
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

SYSROOT = hostconf.get('MICROCAM_SYSROOT')
DEF_VENDOR = os.path.join(SYSROOT, 'miservice/modules/4.9.227/mhal.ko')
DEF_OURS = os.path.join(REPO, 'kmods/microcam-mhal/mhal.ko')

CMDQ_IFACE_BYTES = 0x98
CMDQ_FN_OFFS = (0x18, 0x1C, 0x24)

RGN_BANKS = (
    0x1137, 0x1210,
    0x1214, 0x1215, 0x1216, 0x1217, 0x1218, 0x1219, 0x12F0,
    0x1281, 0x1282, 0x1283, 0x1284, 0x1285, 0x1286, 0x1287, 0x1288, 0x1289,
    0x1291, 0x1292, 0x1293, 0x1294, 0x1295, 0x1296, 0x1297, 0x1298, 0x1299,
    0x11A1, 0x11A2, 0x11A3, 0x11A4, 0x11A5, 0x11A6,
    0x11B1, 0x11B2, 0x11B3, 0x11B4, 0x11B5, 0x11B6,
)

# Exact C printf formatter (handles '-' left-align width for %s/%d/%x/%hhx).
_CFMT_RE = re.compile(
    r'%(?P<flags>[-+#0 ]*)(?P<width>\d*|\*)(?:\.(?P<prec>\d*|\*))?'
    r'(?P<len>ll|l|hh|h|z)?(?P<spec>[diuxXpsSc%])'
)


def c_sprintf(ko, fmt_addr, reg_args):
    fmt = ko.cstr(fmt_addr).decode('latin1')
    out = []
    pos = 0
    ai = 0

    def next_u32():
        nonlocal ai
        if ai < len(reg_args):
            v = reg_args[ai]
        else:
            v = ko.stack_arg(ai - len(reg_args))
        ai += 1
        return v & 0xFFFFFFFF

    for m in _CFMT_RE.finditer(fmt):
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
        left = '-' in flags
        zero = '0' in flags and not left
        if spec == 's':
            p = next_u32()
            s = ko.cstr(p).decode('latin1') if p else '(null)'
        elif spec == 'c':
            s = chr(next_u32() & 0xFF)
        elif spec in ('d', 'i'):
            v = s32(next_u32())
            if length == 'hh':
                v = (v & 0xFF) - 256 if (v & 0x80) else (v & 0xFF)
            s = str(v)
        elif spec == 'u':
            v = next_u32()
            if length == 'hh':
                v &= 0xFF
            s = str(v)
        elif spec in ('x', 'X'):
            v = next_u32()
            if length == 'hh':
                v &= 0xFF
            s = f'{v:{spec}}'
        elif spec == 'p':
            s = f'{next_u32():08x}'
        else:
            s = m.group(0)
        if w > len(s):
            pad_ch = '0' if (zero and spec in ('d', 'i', 'u', 'x', 'X')) else ' '
            s = (s + ' ' * (w - len(s))) if left else (pad_ch * (w - len(s)) + s)
        out.append(s)
        pos = m.end()
    out.append(fmt[pos:])
    return ''.join(out)


class Runner:
    def __init__(self, verbose=False):
        self.verbose = verbose
        self.passed = 0
        self.failed = 0

    def check(self, name, cond, detail=''):
        if cond:
            self.passed += 1
            if self.verbose:
                print(f'PASS {name}' + (f' ({detail})' if detail else ''))
        else:
            self.failed += 1
            print(f'FAIL {name}: {detail}')

    def decided(self, name, why, stock, ours, want_stock, want_ours):
        """A case ours answers otherwise on purpose: the vendor's answer as it is, ours as
        decided. A want built from a vendor run keeps ours held to the vendor's everywhere the decision is silent."""
        self.eq(f'{name} [decided: {why}]', (stock, ours), (want_stock, want_ours))

    def eq(self, name, got, want):
        got, want = seen(got), seen(want)
        if got == want:
            self.passed += 1
            if self.verbose:
                print(f'PASS {name}')
        else:
            self.failed += 1
            g_s, w_s = repr(got), repr(want)
            if len(g_s) > 300:
                g_s = g_s[:300] + '...'
            if len(w_s) > 300:
                w_s = w_s[:300] + '...'
            print(f'FAIL {name}:\n  ours  = {g_s}\n  stock = {w_s}')


def make_rgn_env(ko_path, *, osd_flag=0xF5F, dma_thd=0, dt=None, set_params=True):
    """set_params=False leaves both parameters at the module's own initial values."""
    st = {
        'proc_dirs': [],      # [(name, parent_ptr, ptr)]
        'proc_files': [],     # [(name, mode, parent_ptr, fops, data, ptr)]
        'proc_removed': [],   # [(name, parent_ptr)]
        'seq_buf': [],
        'single_open_show': {},
        'cmdq_batches': [],   # [(ctx_id, [(addr24, val, mask), ...])]
        'cmdq_lrs': [],       # [lr_addr_even, ...] caller PC of WriteRegCmdqMaskMulti
        'fail': set(),        # kernel calls made to fail: 'clk_enable', 'copy_from_user', ('proc_create_data', name)
    }

    def h_proc_mkdir(m, a):
        name = m.cstr(a[0]).decode('latin1') if a[0] else ''
        ptr = m.alloc(name.encode('latin1') + b'\0' + bytes(32))
        st['proc_dirs'].append((name, a[1], ptr))
        return ptr

    def h_proc_create_data(m, a):
        name = m.cstr(a[0]).decode('latin1') if a[0] else ''
        mode, parent, fops = a[1], a[2], a[3]
        data = m.stack_arg(0)
        if ('proc_create_data', name) in st['fail']:
            return 0
        ptr = m.alloc(name.encode('latin1') + b'\0' + bytes(32))
        st['proc_files'].append((name, mode, parent, fops, data, ptr))
        return ptr

    def h_remove_proc_entry(m, a):
        name = m.cstr(a[0]).decode('latin1') if a[0] else ''
        st['proc_removed'].append((name, a[1]))
        return 0

    def h_seq_printf(m, a):
        st['seq_buf'].append(c_sprintf(m, a[1], a[2:]))
        return 0

    def h_seq_puts(m, a):
        st['seq_buf'].append(m.cstr(a[1]).decode('latin1') if a[1] else '')
        return 0

    def h_single_open(m, a):
        st['single_open_show'][a[0]] = (a[1], a[2])
        return 0

    def h_copy_from_user(m, a):
        dst, src, n = a[0], a[1], a[2]
        if 'copy_from_user' in st['fail']:
            return n
        if n:
            m.write(dst, m.read(src, n))
        return 0

    def h_strsep(m, a):
        sp = m.u32(a[0])
        if not sp:
            return 0
        s = m.cstr(sp)
        ct = m.cstr(a[1])
        for i, ch in enumerate(s):
            if ch in ct:
                m.write(sp + i, b'\0')
                m.write(a[0], struct.pack('<I', sp + i + 1))
                return sp
        m.write(a[0], struct.pack('<I', 0))
        return sp

    def cmdq_slot_handler(off):
        # One stub per slot of the consumer's table: a call records which slot ran, the table it was
        # handed (its three function pointers taken out) and, for the batch write, the batch.
        def h(m, a):
            iface = bytearray(m.read(a[0], CMDQ_IFACE_BYTES))
            for fo in CMDQ_FN_OFFS:
                iface[fo:fo + 4] = bytes(4)
            if off == 0x1C:
                body = [struct.unpack('<IHH', m.read(a[1] + i * 8, 8)) for i in range(a[2])]
                ret = a[2]
            else:
                body = (a[1], a[2], a[3])
                ret = 0
            st['cmdq_batches'].append((off, bytes(iface).hex(), body))
            st['cmdq_lrs'].append(m.u.reg_read(UC_ARM_REG_LR) & ~1)
            return ret
        return h

    extra_handlers = {
        **{f'__cmdq_slot_{off:x}': cmdq_slot_handler(off) for off in CMDQ_FN_OFFS},
        'proc_mkdir': h_proc_mkdir,
        'proc_create_data': h_proc_create_data,
        'remove_proc_entry': h_remove_proc_entry,
        'seq_printf': h_seq_printf,
        'seq_puts': h_seq_puts,
        'single_open': h_single_open,
        'seq_read': lambda m, a: 0,
        'seq_lseek': lambda m, a: 0,
        'single_release': lambda m, a: 0,
        'arm_copy_from_user': h_copy_from_user,
        'clk_enable': lambda m, a: -5 if 'clk_enable' in st['fail'] else env._clk_enable(m, a),
        'CamClkEnable': lambda m, a: -5 if 'clk_enable' in st['fail'] else env._clk_enable(m, a),
        'strsep': h_strsep,
        'CamOsPanic': lambda m, a: 0,
    }


    env = MhalEmu(ko_path, extra_handlers=extra_handlers, dt=dt)
    env.rgn = st

    if set_params:
        for sym_name, val in (
            ('mhal_param_rgn_gop_osd_flag', osd_flag),
            ('geGopOsdFlag', osd_flag),
            ('mhal_param_rgn_gop_dma_thd', dma_thd),
            ('gGopDmaThd', dma_thd),
        ):
            if sym_name in env.ko.syms:
                env.ko.write(env.ko.syms[sym_name], struct.pack('<I', val))

    # 4 consumer CMDQ tables: a byte pattern of their own, a separate stub in each function slot
    stubs = {off: env.ko.add_stub(f'__cmdq_slot_{off:x}') for off in CMDQ_FN_OFFS}
    env.cmdq_ifaces = []
    for ch in range(4):
        p = env.ko.alloc(bytes((ch * 0x40 + i) & 0xFF for i in range(CMDQ_IFACE_BYTES)))
        for off, addr in stubs.items():
            env.ko.write(p + off, struct.pack('<I', addr))
        env.ko.write(p + 0x4C, struct.pack('<I', 0xC000 + ch))
        env.cmdq_ifaces.append(p)

    return env


# What the device acts on: a run of writes is compared by the value each
# register is left with, the GOP soft-reset edges and palette strobes in their order, and the GOPs left with shadow
# writes no latch has taken; not by how many writes, in which order, or under how many latches the values came.
# [I] A latch at any of a GOP's three banks takes the whole GOP (the vendor's format write to all eight windows
# latches only the second window bank).
GOP_BASES = (0x1281, 0x1284, 0x1287, 0x1291, 0x1294, 0x1297, 0x11A1, 0x11A4, 0x11B1, 0x11B4)
GOP_OF_BANK = {b + i: b for b in GOP_BASES for i in range(3)}


def device_view(entries):
    """The device's view of (addr24, value, mask) writes in order."""
    final, events, dirty, reset = {}, [], set(), {}
    for a, v, m in entries:
        old_v, old_m = final.get(a, (0, 0))
        final[a] = ((old_v & ~m) | (v & m)) & 0xFFFF, old_m | m
        bank, reg = a >> 8, a & 0xFF
        gop = GOP_OF_BANK.get(bank)
        if gop is None:
            continue
        if reg == 0xFE:
            if m & v & 0x0100:
                dirty.discard(gop)
            continue
        if bank == gop and reg == 0x00 and m & 1 and reset.get(gop) != v & 1:
            reset[gop] = v & 1
            events.append(('reset', gop, v & 1))
        if bank == gop and reg == 0x0A and m & v & 0x0100:
            events.append(('palette', gop, final.get((gop << 8) | 0x06), final.get((gop << 8) | 0x08),
                           final[a][0] & 0xFF))
        dirty.add(gop)
    return ('seen', final, events, sorted(dirty))


def _riu_entry(off, sz, v):
    if sz == 1:
        return (off >> 1, v << 8, 0xFF00) if off & 1 else (off >> 1, v, 0x00FF)
    return (off >> 1, v, 0xFFFF)


def seen(x):
    """x with every run of RIU writes (snap_writes) and every list of CMDQ batches put as the device sees it."""
    if isinstance(x, list) and x and all(isinstance(e, tuple) and len(e) == 3 for e in x):
        if all(isinstance(e[1], str) for e in x):
            kicks, per_iface = [], {}
            for off, iface, body in x:
                if not kicks or kicks[-1] != (off, iface):
                    kicks.append((off, iface))
                if off == 0x1C:
                    per_iface.setdefault(iface, []).extend(body)
                else:
                    per_iface.setdefault(iface, []).append(('call', off, body))
            return ('batches', kicks, {k: device_view(b) if all(isinstance(e[0], int) for e in b) else b
                                       for k, b in per_iface.items()})
        if all(all(isinstance(f, int) for f in e) for e in x):
            return device_view([_riu_entry(*e) for e in x])
    if isinstance(x, tuple):
        return tuple(seen(e) for e in x)
    if isinstance(x, list):
        return [seen(e) for e in x]
    return x


def fill_rgn_banks(env, val16):
    for bank in RGN_BANKS:
        for reg in range(0x80):
            env.riu_wr16(bank, reg, val16)


def snap_touched_regs(ve, oe, also=()):
    addrs = sorted(ve.touched_mmio | oe.touched_mmio | set(also))
    return (
        {a: oe.rd16(a) for a in addrs},
        {a: ve.rd16(a) for a in addrs},
    )


def snap_writes(env):
    return [(a - RIU_VA, sz, v) for a, sz, v in env.mmio_writes]


def riu_off(bank, byte):
    """The offset in the RIU window of the register at a byte offset of a bank, as snap_writes gives it."""
    return ((bank << 8) | byte) << 1


# The two DISP_UI windows: where the vendor's init clears the pitch -> where the pitch lies.
UI_PITCH_AT = {riu_off(bank, 0x0E): riu_off(bank, 0x12) for bank in (0x11A5, 0x11B5)}
UI_PITCH_WORDS = (*UI_PITCH_AT, *UI_PITCH_AT.values())


def ui_pitch_moved(writes):
    """The vendor's writes with each UI window's pitch clearing at the pitch's own address."""
    return [(UI_PITCH_AT.get(a, a), sz, v) for a, sz, v in writes]


def ui_pitch_hits(writes):
    """How many writes go to the UI windows' (+0x0E, +0x12)."""
    return (sum(a in UI_PITCH_AT for a, _, _ in writes), sum(a in UI_PITCH_AT.values() for a, _, _ in writes))


def ui_pitch_regs_moved(regs):
    """The vendor's registers (both words alike before the call) with the clearing at the pitch's own address."""
    out = dict(regs)
    for old, new in UI_PITCH_AT.items():
        out[RIU_VA + old], out[RIU_VA + new] = regs[RIU_VA + new], regs[RIU_VA + old]
    return out


# The OSD bind bit: bank 0x1210 byte 0x10, bit 12.
BIND_AT = riu_off(0x1210, 0x10)


def bind_writes(writes):
    """The values written to the OSD bind register, in order."""
    return [v for a, _, v in writes if a == BIND_AT]


def with_bind_value(writes, value):
    """The vendor's writes with the bind register given the value of a vendor run under the mask in force."""
    return [(a, sz, value if a == BIND_AT else v) for a, sz, v in writes]


# The enable registers of the eight OSD blenders (the LDC's at 0xE2).
BLENDER_REGS = [(bank, 0xA0) for bank in range(0x1214, 0x121A)] + [(0x12F0, 0xE2)]
BLENDER_AT = {riu_off(bank, byte) for bank, byte in BLENDER_REGS}


def read_proc_file(env, fname):
    """Invoke a registered proc file's fops->open -> single_open show callback and return text."""
    for name, mode, parent, fops, data, ptr in env.rgn['proc_files']:
        if name == fname:
            open_fn = env.ko.u32(fops + env.layout['PROC_OPEN'])
            fake_file = env.ko.alloc(bytes(128))
            env.call(open_fn, [0, fake_file])
            show_fn, show_priv = env.rgn['single_open_show'][fake_file]
            env.rgn['seq_buf'].clear()
            env.call(show_fn, [0x1000, show_priv])
            return ''.join(env.rgn['seq_buf'])
    raise KeyError(f'proc file {fname} not found')


def proc_modes_writable(files):
    """The vendor's (name, mode) list with the two files that take writes open to their owner's."""
    return [(n, 0o644 if n in ('dbglv', 'gop') else m) for n, m in files]


def files_then_dir(names):
    """Removed proc names as the files' set and the directory's place after them."""
    return sorted(n for n in names if n != 'mrgn'), [i for i, n in enumerate(names) if n == 'mrgn'] == [len(names) - 1]


def cover_text_renamed(text):
    """The vendor's /proc/mrgn/cover with its last three engines under the ports they are."""
    for old, new in (('Port4', 'DIVP'), ('DIP', 'Port4'), ('LDC', 'Port5')):
        text = text.replace(f'COVER_{old}-', f'COVER_{new}-')
    return text


def cover_port_of(text, x):
    """The engine name above the /proc/mrgn/cover row whose X is x."""
    port = None
    for line in text.splitlines():
        head = re.match(r'-+COVER_(\w+?)-+$', line)
        if head:
            port = head.group(1)
        elif line.split()[1:2] == [str(x)]:
            return port
    return None


def write_proc_file(env, fname, payload):
    for name, mode, parent, fops, data, ptr in env.rgn['proc_files']:
        if name == fname:
            wr_fn = env.ko.u32(fops + env.layout['PROC_WRITE'])
            buf = env.ko.alloc(payload + b'\0')
            return s32(env.call(wr_fn, [0, buf, len(payload), 0]))
    raise KeyError(f'proc file {fname} not found')


def outcome(env, fn, args):
    """The call's return value, or 'fault' where it reads or writes unmapped memory."""
    try:
        return s32(env.call(fn, args))
    except RuntimeError as exc:
        if '_UNMAPPED' not in str(exc):
            raise
        return 'fault'


# Every export that takes a GOP id, with the arguments after it ('rect' and 'csc' stand for pointers to such structs).
GOP_CALLS = (
    ('GopCheckAvailable', ()), ('GopSetPalette', (1, 2, 3, 4, 1)), ('GopSetBaseWindow', ('rect', 'rect')),
    ('GopSetMirFlip', (1,)), ('GopGwinSetPixelFormat', (0, 1)), ('GopGwinSetWindow', (0, 16, 16, 32, 0, 0)),
    ('GopGwinSetBufferXoffset', (0, 2)), ('GopGwinSetBuffer', (0, 0x20000000, 0)), ('GopGwinEnable', (0,)),
    ('GopGwinDisable', (0,)), ('GopSetColorkey', (1, 1, 2, 3)), ('GopSetAlphaType', (0, 0, 0x80)),
    ('GopSetArgb1555AlphaVal', (0, 0, 0x80)), ('GopSetAlphaZeroOpaque', (1, 0, 0)), ('GopSetOutputFormat', (1,)),
    ('GopSetVideoTimingInfo', ('rect',)), ('GopSetCscConfig', ('csc',)), ('GopSetColorInverseEnable', (1,)),
    ('GopSetColorInverseParam', (0, 'rect')), ('GopSetColorInverseUpdate', ()),
    ('GopWriteColorInverseData', (0, 4, 'rect')), ('GopReadColorInverseData', (0, 4, 'rect')),
)


def gop_call_args(env, gop, tail):
    def arg(x):
        if x == 'rect':
            return env.ko.alloc(struct.pack('<4I', 0, 0, 64, 64))
        if x == 'csc':
            return env.ko.alloc(struct.pack('<IBxxxI', 1, 10, env.ko.alloc(bytes(20))))
        return x
    return [gop, *(arg(x) for x in tail)]


def run_rgn_suite(res, vendor_ko, ours_ko, *, tag='rgn'):
    """Compare all 42 exported RGN functions between vendor_ko and ours_ko."""
    def pair(**kw):
        ve = make_rgn_env(vendor_ko, **kw)
        oe = make_rgn_env(ours_ko, **kw)
        return ve, oe

    # 1. MHAL_RGN_GetChipCapability (all 9 cap types x 9 formats)
    ve, oe = pair()
    for cap in range(9):
        o_vals = [s32(oe.call('MHAL_RGN_GetChipCapability', [cap, fmt])) for fmt in range(9)]
        v_vals = [s32(ve.call('MHAL_RGN_GetChipCapability', [cap, fmt])) for fmt in range(9)]
        res.eq(f'{tag}:GetChipCapability(cap={cap})', o_vals, v_vals)

    # 2. Direct RIU register access: HalRgnRead2Byte, HalRgnWrite2Byte, HalRgnWrite2ByteMsk
    ve, oe = pair()
    for e in (ve, oe):
        e.riu_wr16(0x1281, 0x10, 0xAAAA)
        e.riu_wr16(0x1281, 0x11, 0x5566)
    res.eq(f'{tag}:HalRgnRead2Byte', oe.call('HalRgnRead2Byte', [0x128120]),
           ve.call('HalRgnRead2Byte', [0x128120]))
    ve.clear_trace(); oe.clear_trace()
    for e in (ve, oe):
        e.call('HalRgnWrite2Byte', [0x128120, 0x1234, 4])
        e.call('HalRgnWrite2ByteMsk', [0x128120, 0x00F0, 0x003C, 4])
        e.call('HalRgnWrite2Byte', [0x128123, 0x00AA, 4])  # odd byte address
        e.call('HalRgnWrite2ByteMsk', [0x128123, 0x0055, 0x000F, 4])
    res.eq(f'{tag}:HalRgn direct writes', snap_writes(oe), snap_writes(ve))
    res.eq(f'{tag}:HalRgnRead2Byte after Msk', oe.call('HalRgnRead2Byte', [0x128120]),
           ve.call('HalRgnRead2Byte', [0x128120]))

    # 3. Init / Deinit variants (GopInitByType 0/1/2, GopInit, CoverInit) on 0x0000 and 0xFFFF RIU
    for fill in (0x0000, 0xFFFF):
        for fn, args in (
            ('MHAL_RGN_GopInitByType', [0]),
            ('MHAL_RGN_GopInitByType', [1]),
            ('MHAL_RGN_GopInitByType', [2]),
            ('MHAL_RGN_GopInit', []),
            ('MHAL_RGN_CoverInit', []),
        ):
            ve, oe = pair()
            fill_rgn_banks(ve, fill); fill_rgn_banks(oe, fill)
            ve.clear_trace(); oe.clear_trace()
            ve.touched_mmio.clear(); oe.touched_mmio.clear()
            or_ = s32(oe.call(fn, args))
            vr = s32(ve.call(fn, args))
            res.eq(f'{tag}:{fn}{args} fill={fill:#x} ret', or_, vr)
            # the UI windows' pitch words are read also where neither side wrote them
            o_regs, v_regs = snap_touched_regs(ve, oe, (RIU_VA + a for a in UI_PITCH_WORDS))
            o_seq, v_seq = snap_writes(oe), snap_writes(ve)
            if fn == 'MHAL_RGN_GopInit' or (fn, args) == ('MHAL_RGN_GopInitByType', [1]):
                why = 'the UI pitch cleared where it lies'
                res.decided(f'{tag}:{fn}{args} fill={fill:#x} final regs', why,
                            [(v_regs[RIU_VA + a] & 0x07FF, v_regs[RIU_VA + b] & 0x07FF)
                             for a, b in UI_PITCH_AT.items()],
                            o_regs, [(0, fill & 0x07FF)] * 2, ui_pitch_regs_moved(v_regs))
                res.decided(f'{tag}:{fn}{args} fill={fill:#x} exact write seq', why,
                            ui_pitch_hits(v_seq), (ui_pitch_hits(o_seq), o_seq),
                            (2, 0), ((0, 2), ui_pitch_moved(v_seq)))
            else:
                res.eq(f'{tag}:{fn}{args} fill={fill:#x} final regs', o_regs, v_regs)
                res.eq(f'{tag}:{fn}{args} fill={fill:#x} exact write seq', o_seq, v_seq)

    # The pitch of a UI window after a re-init: the vendor leaves the one set before in the register, ours clears it
    for gop in (9, 11):
        pitch = riu_off(0x11A5 if gop == 9 else 0x11B5, 0x12)
        other = pitch - riu_off(0, 0x12) + riu_off(0, 0x0E)
        ve, oe = pair()
        got = []
        for e in (ve, oe):
            e.call('MHAL_RGN_GopInit')
            e.wr16(RIU_VA + other, 0x07FF)
            e.call('MHAL_RGN_GopGwinSetWindow', [gop, 0, 640, 360, 2560, 0, 0])
            before = e.rd16(RIU_VA + pitch)
            e.call('MHAL_RGN_GopInitByType', [1])
            got.append((before, e.rd16(RIU_VA + pitch), e.rd16(RIU_VA + other)))
        (v_set, v_pitch, v_other), (o_set, o_pitch, o_other) = got
        res.decided(f'{tag}:UI pitch across re-init(g={gop})', 'the UI pitch cleared where it lies',
                    (v_set, v_pitch, v_other), (o_set, o_pitch, o_other),
                    (2560 >> 4, v_set, 0), (v_set, v_other, 0x07FF))

    # 4. Module parameters at init: custom gGopDmaThd, invalid geGopOsdFlag, valid 0xF6F / 0xFCF
    for label, flag, thd in (
        ('dma_thd_5a', 0xF5F, 0x5A),
        ('invalid_flag_reset', 0x123, 0),
        ('flag_ldc_f6f', 0xF6F, 0x20),
        ('flag_vpe5_fcf', 0xFCF, 0x80),
    ):
        ve, oe = pair(osd_flag=flag, dma_thd=thd)
        fill_rgn_banks(ve, 0xFFFF); fill_rgn_banks(oe, 0xFFFF)
        ve.clear_trace(); oe.clear_trace()
        ve.touched_mmio.clear(); oe.touched_mmio.clear()
        ve.call('MHAL_RGN_GopInitByType', [0])
        oe.call('MHAL_RGN_GopInitByType', [0])
        o_regs, v_regs = snap_touched_regs(ve, oe)
        if label == 'invalid_flag_reset':
            # the vendor writes the bit of the invalid mask, then picks 0xF5F; ours writes the bit of 0xF5F
            eff, _ = pair(osd_flag=0xF5F, dma_thd=thd)
            fill_rgn_banks(eff, 0xFFFF)
            eff.call('MHAL_RGN_GopInitByType', [0])
            bind_va = RIU_VA + BIND_AT
            res.decided(f'{tag}:param_{label} final regs', 'the mask chosen before its bit is written',
                        (v_regs[bind_va] & 0x1000, eff.rd16(bind_va) & 0x1000), o_regs,
                        (0x1000, 0), {**v_regs, bind_va: eff.rd16(bind_va)})
        else:
            res.eq(f'{tag}:param_{label} final regs', o_regs, v_regs)
        vp, op = ve.ko.alloc(bytes(4)), oe.ko.alloc(bytes(4))
        ve.call('MHAL_RGN_GetGopBindOsd', [vp])
        oe.call('MHAL_RGN_GetGopBindOsd', [op])
        res.eq(f'{tag}:param_{label} GetGopBindOsd', oe.ko.u32(op), ve.ko.u32(vp))

    # 5. SetGopBindOsd, GetGopBindOsd, GopCheckAvailable, CoverCheckAvailable
    ve, oe = pair()
    ve.call('MHAL_RGN_GopInit'); oe.call('MHAL_RGN_GopInit')
    for m in (0x000, 0xFFF, 0xF5F, 0xF6F, 0xFCF):
        ve.clear_trace(); oe.clear_trace()
        or_ = s32(oe.call('MHAL_RGN_SetGopBindOsd', [m]))
        vr = s32(ve.call('MHAL_RGN_SetGopBindOsd', [m]))
        res.eq(f'{tag}:SetGopBindOsd({m:#x}) ret', or_, vr)
        res.eq(f'{tag}:SetGopBindOsd({m:#x}) writes', snap_writes(oe), snap_writes(ve))
        vp, op = ve.ko.alloc(bytes(4)), oe.ko.alloc(bytes(4))
        res.eq(f'{tag}:GetGopBindOsd({m:#x}) ret',
               s32(oe.call('MHAL_RGN_GetGopBindOsd', [op])),
               s32(ve.call('MHAL_RGN_GetGopBindOsd', [vp])))
        res.eq(f'{tag}:GetGopBindOsd({m:#x}) val', oe.ko.u32(op), ve.ko.u32(vp))
        res.eq(f'{tag}:GopCheckAvailable({m:#x})',
               [s32(oe.call('MHAL_RGN_GopCheckAvailable', [g])) for g in range(12)],
               [s32(ve.call('MHAL_RGN_GopCheckAvailable', [g])) for g in range(12)])
    res.eq(f'{tag}:CoverCheckAvailable(0..8)',
           [s32(oe.call('MHAL_RGN_CoverCheckAvailable', [c])) for c in range(9)],
           [s32(ve.call('MHAL_RGN_CoverCheckAvailable', [c])) for c in range(9)])

    # Before GopInit the id map is the vendor's: every id of the table stands for HAL GOP 0
    for g in range(12):
        ve, oe = pair()
        got = []
        for e in (ve, oe):
            rets = [outcome(e, 'MHAL_RGN_' + fn, gop_call_args(e, g, tail)) for fn, tail in GOP_CALLS
                    if fn in ('GopCheckAvailable', 'GopSetColorkey', 'GopGwinSetBuffer', 'GopGwinEnable')]
            got.append((rets, snap_writes(e)))
        res.eq(f'{tag}:before GopInit, gop {g}', got[1], got[0])

    # A GOP id past the table: the vendor reads past it and mostly goes on (or faults), ours refuses and writes nothing
    for inited in (False, True):
        for g in (12, 13, 64, 0xFFFFFFFF):
            for fn, tail in GOP_CALLS:
                ve, oe = pair()
                for e in (ve, oe):
                    if inited:
                        e.call('MHAL_RGN_GopInit')
                    e.clear_trace()
                vr = outcome(ve, 'MHAL_RGN_' + fn, gop_call_args(ve, g, tail))
                ro = outcome(oe, 'MHAL_RGN_' + fn, gop_call_args(oe, g, tail))
                want = 0
                if 'ColorInverse' in fn and g == 12:
                    want = -1
                elif not inited and fn in ('GopSetAlphaType', 'GopSetArgb1555AlphaVal'):
                    want = 'fault'
                res.decided(f'{tag}:{fn}(gop={g:#x}, inited={inited})', 'an id past the table refused',
                            vr, (ro, snap_writes(oe)), want, (-1, []))

    # NULL pointers: the vendor faults, ours refuses (or, where it reads nothing, does nothing)
    for fn, args, ours_ret in (
        ('GetGopBindOsd', (0,), -1),
        ('GopSetBaseWindow', (0, 0, 'rect'), -1),
        ('GopSetBaseWindow', (0, 'rect', 0), -1),
        ('GopSetVideoTimingInfo', (0, 0), -1),
        ('GopSetCscConfig', (0, 0), -1),
        ('GopSetCscConfig', (0, 'csc_null_coef'), 0),
        ('GopWriteColorInverseData', (0, 0, 4, 0), 0),
    ):
        ve, oe = pair()
        got = []
        for e in (ve, oe):
            e.call('MHAL_RGN_GopInit')
            e.clear_trace()
            a = [e.ko.alloc(struct.pack('<4I', 0, 0, 64, 64)) if x == 'rect' else
                 e.ko.alloc(struct.pack('<IBxxxI', 1, 10, 0)) if x == 'csc_null_coef' else x for x in args]
            got.append(outcome(e, 'MHAL_RGN_' + fn, a))
        res.decided(f'{tag}:{fn}{args}', 'NULL does not stop the kernel',
                    got[0], (got[1], snap_writes(oe)), 'fault', (ours_ret, []))

    # 6. SetupCmdQ + CMDQ batching, deep copy, routing, overflow, and multi-user Deinit lifecycle
    ve, oe = pair()
    for e in (ve, oe):
        e.call('MHAL_RGN_CoverInit')
        e.call('MHAL_RGN_GopInitByType', [0])
        e.call('MHAL_RGN_GopInitByType', [1])
    res.eq(f'{tag}:SetupCmdQ(0..5) ret',
           [s32(oe.call('MHAL_RGN_SetupCmdQ', [oe.cmdq_ifaces[i] if i < 4 else oe.cmdq_ifaces[0], i])) for i in range(6)],
           [s32(ve.call('MHAL_RGN_SetupCmdQ', [ve.cmdq_ifaces[i] if i < 4 else ve.cmdq_ifaces[0], i])) for i in range(6)])
    # Mutate caller's struct after SetupCmdQ to prove 0x98-byte deep copy
    for e in (ve, oe):
        e.ko.write(e.cmdq_ifaces[0] + 0x4C, struct.pack('<I', 0xBAD00000))
        e.clear_trace(); e.rgn['cmdq_batches'].clear()
        e.call('MHAL_RGN_GopGwinEnable', [0, 0])
    res.eq(f'{tag}:CMDQ deep copy + GopGwinEnable',
           (snap_writes(oe), oe.rgn['cmdq_batches']),
           (snap_writes(ve), ve.rgn['cmdq_batches']))

    # HalRgnWrite2Byte / Write2ByteMsk via CMDQ + CoverDeinit flush-before-teardown
    for e in (ve, oe):
        e.clear_trace(); e.rgn['cmdq_batches'].clear()
        e.call('HalRgnWrite2ByteMsk', [0x128120, 0xABCD, 0x00F0, 0])
        e.call('HalRgnWrite2Byte', [0x128122, 0x1234, 0])
        e.call('MHAL_RGN_CoverDeinit')
    res.eq(f'{tag}:CoverDeinit flushes pending CMDQ + direct RIU reset',
           (snap_writes(oe), oe.rgn['cmdq_batches']),
           (snap_writes(ve), ve.rgn['cmdq_batches']))

    # After CoverDeinit, Gop0 and Gop1 still active -> CMDQ stays on
    for e in (ve, oe):
        e.clear_trace(); e.rgn['cmdq_batches'].clear()
        e.call('MHAL_RGN_GopGwinEnable', [9, 0])
    res.eq(f'{tag}:CMDQ still active after CoverDeinit',
           (snap_writes(oe), oe.rgn['cmdq_batches']),
           (snap_writes(ve), ve.rgn['cmdq_batches']))

    # GopDeinitByType(0) while Gop1 still active -> direct reset, CMDQ stays on
    for e in (ve, oe):
        e.clear_trace(); e.rgn['cmdq_batches'].clear()
        e.call('MHAL_RGN_GopDeinitByType', [0])
    res.eq(f'{tag}:GopDeinitByType(0) partial',
           (snap_writes(oe), oe.rgn['cmdq_batches']),
           (snap_writes(ve), ve.rgn['cmdq_batches']))

    # GopDeinitByType(1) (last user) -> resets geGopOsdFlag=0xF5F, tears down CMDQ
    for e in (ve, oe):
        e.clear_trace(); e.rgn['cmdq_batches'].clear()
        e.call('MHAL_RGN_GopDeinitByType', [1])
    # the blender disables of the same call with no queue installed: ours writes them ahead of the bind bit
    direct, _ = pair()
    direct.call('MHAL_RGN_GopInitByType', [1])
    direct.clear_trace()
    direct.call('MHAL_RGN_GopDeinitByType', [1])
    blenders = [w for w in snap_writes(direct) if w[0] in BLENDER_AT]
    v_seq = snap_writes(ve)
    want_seq = ui_pitch_moved(v_seq)
    at = next(i for i, w in enumerate(want_seq) if w[0] == BIND_AT)
    want_seq[at:at] = blenders
    res.decided(f'{tag}:GopDeinitByType(1) last', 'UI pitch in place, blenders off directly',
                (ui_pitch_hits(v_seq), [w for w in v_seq if w[0] in BLENDER_AT], bool(blenders)),
                (snap_writes(oe), oe.rgn['cmdq_batches']),
                ((2, 0), [], True), (want_seq, ve.rgn['cmdq_batches']))
    for e in (ve, oe):
        e.clear_trace(); e.rgn['cmdq_batches'].clear()
        e.call('HalRgnWrite2Byte', [0x128120, 0x7777, 0])
    res.eq(f'{tag}:After last deinit direct RIU',
           (snap_writes(oe), oe.rgn['cmdq_batches']),
           (snap_writes(ve), ve.rgn['cmdq_batches']))

    # SetupCmdQ(NULL, ch) clears installed slot; exact 32-entry CMDQ batch compare
    ve, oe = pair()
    for e in (ve, oe):
        e.call('MHAL_RGN_GopInit')
        e.call('MHAL_RGN_SetupCmdQ', [e.cmdq_ifaces[0], 0])
        e.clear_trace(); e.rgn['cmdq_batches'].clear()
        for i in range(32):
            e.call('HalRgnWrite2Byte', [0x128120 + i * 2, 0x100 + i, 0])
        e.call('MHAL_RGN_GopSetMirFlip', [0, 0])  # triggers flush
    res.eq(f'{tag}:CMDQ full 32-entry batch',
           oe.rgn['cmdq_batches'], ve.rgn['cmdq_batches'])
    # Past 32 writes the vendor runs over its buffer and hands the whole run out as one batch; ours hands a full
    # batch out ahead of the next write: the same table, slot and writes in order, 32 at most at a time
    for n in (33, 64, 70):
        for e in (ve, oe):
            e.clear_trace(); e.rgn['cmdq_batches'].clear()
            for i in range(n):
                e.call('HalRgnWrite2Byte', [0x128120 + i * 2, 0x200 + i, 0])
        sent_early = (len(ve.rgn['cmdq_batches']), len(oe.rgn['cmdq_batches']))
        for e in (ve, oe):
            e.call('MHAL_RGN_GopSetMirFlip', [0, 0])
        off, iface, body = ve.rgn['cmdq_batches'][0]
        res.decided(f'{tag}:CMDQ {n} writes', 'a full batch goes out, no write lost',
                    (len(ve.rgn['cmdq_batches']), len(body), sent_early[0], snap_writes(ve)),
                    (oe.rgn['cmdq_batches'], sent_early[1], snap_writes(oe)),
                    (1, n, 0, []),
                    ([(off, iface, body[i:i + 32]) for i in range(0, n, 32)], (n - 1) // 32, []))
    for e in (ve, oe):
        e.call('MHAL_RGN_SetupCmdQ', [0, 0])
        e.clear_trace(); e.rgn['cmdq_batches'].clear()
        e.call('HalRgnWrite2Byte', [0x128120, 0x5555, 0])
    res.eq(f'{tag}:SetupCmdQ(NULL) clears slot',
           (snap_writes(oe), oe.rgn['cmdq_batches']),
           (snap_writes(ve), ve.rgn['cmdq_batches']))

    # Legacy GopInit + GopDeinit & Cover-alive GopDeinitByType(0) reset of geGopOsdFlag
    ve, oe = pair()
    for e in (ve, oe):
        e.call('MHAL_RGN_GopInit')
        e.call('MHAL_RGN_SetGopBindOsd', [0xF6F])
        e.clear_trace()
        e.call('MHAL_RGN_GopDeinit')
    # the bind write of the same deinit with the mask 0xF5F all along
    eff, _ = pair()
    eff.call('MHAL_RGN_GopInit')
    eff.clear_trace()
    eff.call('MHAL_RGN_GopDeinit')
    eff_bind = bind_writes(snap_writes(eff))
    v_seq = snap_writes(ve)
    res.decided(f'{tag}:GopDeinit legacy writes', 'UI pitch in place, mask reset before its bit',
                (ui_pitch_hits(v_seq), bind_writes(v_seq), eff_bind), snap_writes(oe),
                ((2, 0), [0x1000], [0]), with_bind_value(ui_pitch_moved(v_seq), eff_bind[0]))
    vp, op = ve.ko.alloc(bytes(4)), oe.ko.alloc(bytes(4))
    ve.call('MHAL_RGN_GetGopBindOsd', [vp]); oe.call('MHAL_RGN_GetGopBindOsd', [op])
    res.eq(f'{tag}:GopDeinit resets geGopOsdFlag', oe.ko.u32(op), ve.ko.u32(vp))

    ve, oe = pair()
    for e in (ve, oe):
        e.call('MHAL_RGN_CoverInit')
        e.call('MHAL_RGN_GopInitByType', [0])
        e.call('MHAL_RGN_SetGopBindOsd', [0xF6F])
        e.clear_trace()
        e.call('MHAL_RGN_GopDeinitByType', [0])
    eff, _ = pair()
    eff.call('MHAL_RGN_CoverInit')
    eff.call('MHAL_RGN_GopInitByType', [0])
    eff.clear_trace()
    eff.call('MHAL_RGN_GopDeinitByType', [0])
    eff_bind = bind_writes(snap_writes(eff))
    v_seq = snap_writes(ve)
    res.decided(f'{tag}:GopDeinitByType(0) with Cover alive writes',
                'the mask reset before its bit is written',
                (bind_writes(v_seq), eff_bind), snap_writes(oe),
                ([0x1000], [0]), with_bind_value(v_seq, eff_bind[0]))
    vp, op = ve.ko.alloc(bytes(4)), oe.ko.alloc(bytes(4))
    ve.call('MHAL_RGN_GetGopBindOsd', [vp]); oe.call('MHAL_RGN_GetGopBindOsd', [op])
    res.eq(f'{tag}:GopDeinitByType(0) with Cover alive resets geGopOsdFlag', oe.ko.u32(op), ve.ko.u32(vp))

    # A teardown with queues installed. The vendor's GopDeinit writes the blender disables to
    # the registers; its GopDeinitByType puts them into the queues, which the last user drops and which otherwise
    # hold them until the next call that flushes. Ours writes them to the registers in both.
    on_regs = ((0x1214, 0xA0), (0x1219, 0xA0), (0x1217, 0xA0))      # the blenders of GOPs 0, 4 and 3
    all_blenders = sorted((bank << 8) | byte for bank, byte in BLENDER_REGS)
    for label, covers, by_type, queue_lives in (
        ('GopDeinit, last user', False, False, False),
        ('GopDeinit, covers alive', True, False, True),
        ('GopDeinitByType(0), last user', False, True, False),
        ('GopDeinitByType(0), covers alive', True, True, True),
    ):
        ve, oe = pair()
        direct, _ = pair()      # the vendor with no queue installed
        for e in (ve, oe, direct):
            if covers:
                e.call('MHAL_RGN_CoverInit')
            e.call(*(('MHAL_RGN_GopInitByType', [0]) if by_type else ('MHAL_RGN_GopInit', [])))
            for g in (0, 4, 3):
                e.call('MHAL_RGN_GopGwinEnable', [g, 0])
        for e in (ve, oe):
            for ch in range(4):
                e.call('MHAL_RGN_SetupCmdQ', [e.cmdq_ifaces[ch], ch])
        for e in (ve, oe, direct):
            e.clear_trace(); e.rgn['cmdq_batches'].clear()
            e.call(*(('MHAL_RGN_GopDeinitByType', [0]) if by_type else ('MHAL_RGN_GopDeinit', [])))
        v_seq, o_seq, d_seq = snap_writes(ve), snap_writes(oe), snap_writes(direct)
        v_on, o_on = ([e.rd16(RIU_VA + riu_off(*r)) & 1 for r in on_regs] for e in (ve, oe))
        v_sent, o_sent = ve.rgn['cmdq_batches'][:], oe.rgn['cmdq_batches'][:]
        if by_type:
            res.decided(f'{tag}:CMDQ {label}', 'the blenders go off in the registers',
                        (v_on, v_seq == [w for w in d_seq if w[0] not in BLENDER_AT], v_sent),
                        (o_on, o_seq, o_sent), ([1, 1, 1], True, []), ([0, 0, 0], d_seq, []))
        else:
            res.decided(f'{tag}:CMDQ {label}', 'the UI pitch cleared where it lies',
                        (v_on, v_sent), (o_on, o_seq, o_sent),
                        ([0, 0, 0], []), ([0, 0, 0], ui_pitch_moved(v_seq), []))
        # the next flushing call: a queue that outlives the teardown still takes writes, a dropped one no longer
        for e in (ve, oe):
            e.clear_trace(); e.rgn['cmdq_batches'].clear()
            e.call('HalRgnWrite2Byte', [0x128120, 0x4321, 0])
            e.call('MHAL_RGN_GopSetMirFlip', [0, 0])
        v_next = (snap_writes(ve), ve.rgn['cmdq_batches'])
        o_next = (snap_writes(oe), oe.rgn['cmdq_batches'])
        if by_type and queue_lives:
            kept = []
            for off, iface, body in v_next[1]:
                rest = [w for w in body if w[0] not in all_blenders]
                if rest:
                    kept.append((off, iface, rest))
            res.decided(f'{tag}:CMDQ {label}, the next flush', 'nothing of the teardown left queued',
                        sorted({w[0] for _, _, body in v_next[1] for w in body if w[0] in all_blenders}), o_next,
                        all_blenders, (v_next[0], kept))
        else:
            res.eq(f'{tag}:CMDQ {label}, the next flush', o_next, v_next)

    # CMDQ channel routing across all 12 MHAL GOPs (under 3 masks), SetGopBindOsd, and 7 Covers
    for mask, gops in ((0xF5F, (0, 1, 2, 3, 4, 6, 8, 9, 10, 11)), (0xF6F, (5,)), (0xFCF, (7,))):
        ve, oe = pair(osd_flag=mask)
        for e in (ve, oe):
            e.call('MHAL_RGN_GopInit')
            for ch in range(4):
                e.call('MHAL_RGN_SetupCmdQ', [e.cmdq_ifaces[ch], ch])
        for g in gops:
            for e in (ve, oe):
                e.clear_trace(); e.rgn['cmdq_batches'].clear()
                e.call('MHAL_RGN_GopGwinEnable', [g, 0])
            res.eq(f'{tag}:CMDQ route mask={mask:#x} gop={g} Enable',
                   (snap_writes(oe), oe.rgn['cmdq_batches']),
                   (snap_writes(ve), ve.rgn['cmdq_batches']))
        for e in (ve, oe):
            e.clear_trace(); e.rgn['cmdq_batches'].clear()
            e.call('MHAL_RGN_SetGopBindOsd', [0xF6F if mask != 0xF6F else 0xF5F])
        res.eq(f'{tag}:CMDQ route SetGopBindOsd from {mask:#x}',
               (snap_writes(oe), oe.rgn['cmdq_batches']),
               (snap_writes(ve), ve.rgn['cmdq_batches']))

    # 7. Cover API (all 7 engines x 4 layers, CMDQ 0 vs 1, colour byte order, cache skip, invalid ids)
    ve, oe = pair()
    for e in (ve, oe):
        e.call('MHAL_RGN_CoverInit')
        for ch in range(4):
            e.call('MHAL_RGN_SetupCmdQ', [e.cmdq_ifaces[ch], ch])
    for c in range(8):
        for layer in (0, 3, 4):
            for e in (ve, oe):
                e.clear_trace(); e.rgn['cmdq_batches'].clear()
            o_rets = (
                s32(oe.call('MHAL_RGN_CoverSetWindow', [c, layer, 10 + c, 20 + layer, 100, 200])),
                s32(oe.call('MHAL_RGN_CoverSetColor', [c, layer, 0x112233 + c])),
                s32(oe.call('MHAL_RGN_CoverEnable', [c, layer])),
                s32(oe.call('MHAL_RGN_CoverEnable', [c, layer])),   # cached no-op
                s32(oe.call('MHAL_RGN_CoverSetWindow', [c, layer, 10 + c, 20 + layer, 100, 200])),  # cached
                s32(oe.call('MHAL_RGN_CoverSetColor', [c, layer, 0x112233 + c])),  # cached
                s32(oe.call('MHAL_RGN_CoverDisable', [c, layer])),
                s32(oe.call('MHAL_RGN_CoverDisable', [c, layer])),  # cached no-op
            )
            v_rets = (
                s32(ve.call('MHAL_RGN_CoverSetWindow', [c, layer, 10 + c, 20 + layer, 100, 200])),
                s32(ve.call('MHAL_RGN_CoverSetColor', [c, layer, 0x112233 + c])),
                s32(ve.call('MHAL_RGN_CoverEnable', [c, layer])),
                s32(ve.call('MHAL_RGN_CoverEnable', [c, layer])),
                s32(ve.call('MHAL_RGN_CoverSetWindow', [c, layer, 10 + c, 20 + layer, 100, 200])),
                s32(ve.call('MHAL_RGN_CoverSetColor', [c, layer, 0x112233 + c])),
                s32(ve.call('MHAL_RGN_CoverDisable', [c, layer])),
                s32(ve.call('MHAL_RGN_CoverDisable', [c, layer])),
            )
            res.eq(f'{tag}:Cover(c={c},l={layer}) rets+cmdq',
                   (o_rets, oe.rgn['cmdq_batches']),
                   (v_rets, ve.rgn['cmdq_batches']))

    # 8. GopSetPalette (RIU sequence, GOP 5 ext reg, CCF clock bracket on 3-clk, 4-clk, and missing DT)
    for dt_label, dt_ov in (
        ('dt3', None),
        ('dt4', {'sigmastar,gop': {'status': 'ok', 'clocks': ['CLK_gop', 'CLK_fclk1', 'CLK_ldcfeye', 'CLK_disp']}}),
        ('dt_none', {'sigmastar,gop': None}),
    ):
        for mask, gop in ((0xF5F, 0), (0xF5F, 4), (0xF6F, 5), (0xFCF, 7), (0xF5F, 8), (0xF5F, 9)):
            ve, oe = pair(osd_flag=mask, dt=dt_ov)
            once, _ = pair(osd_flag=mask, dt=dt_ov)     # a vendor run without the repeated index 0
            for e in (ve, oe, once):
                e.call('MHAL_RGN_GopInit')
                for ch in range(4):
                    e.call('MHAL_RGN_SetupCmdQ', [e.cmdq_ifaces[ch], ch])
            first_take = []
            held = [[0, 0], [0, 0]]     # the vendor's and ours: prepares and enables not yet given back
            for step, idx in enumerate((255, 0, 0, 1, 255, 255)):
                repeat = step == 2
                for e in (ve, oe, once):
                    e.clear_trace(); e.rgn['cmdq_batches'].clear()
                call = [gop, 0x80, 0x11, 0x22, 0x33, idx]
                or_ = s32(oe.call('MHAL_RGN_GopSetPalette', call))
                vr = s32(ve.call('MHAL_RGN_GopSetPalette', call))
                if not repeat:
                    once.call('MHAL_RGN_GopSetPalette', call)
                got = (or_, snap_writes(oe), oe.rgn['cmdq_batches'], oe.clk_ops)
                for left, e in zip(held, (ve, oe)):
                    ops = [op for op, _, _ in e.clk_ops]
                    left[0] += ops.count('prepare') - ops.count('unprepare')
                    left[1] += ops.count('enable') - ops.count('disable')
                name = f'{tag}:Palette({dt_label},g={gop},step={step},i={idx})'
                if step == 1:
                    first_take = [op for op, _, _ in ve.clk_ops]
                if repeat and first_take:
                    res.decided(name, 'a repeated index 0 takes no clock again',
                                [op for op, _, _ in ve.clk_ops], got,
                                first_take, (vr, snap_writes(ve), ve.rgn['cmdq_batches'], []))
                else:
                    res.eq(name, got, (vr, snap_writes(ve), ve.rgn['cmdq_batches'], [] if repeat else once.clk_ops))
            if not first_take:      # no DT node, or no clock at this GOP's index
                res.eq(f'{tag}:Palette({dt_label},g={gop}) clocks left on', held[1], held[0])
            else:
                res.decided(f'{tag}:Palette({dt_label},g={gop}) clocks left on',
                            'a repeated index 0 takes no clock again',
                            held[0], held[1], [1, 1], [0, 0])

    # 9. GopSetBaseWindow (SCL, DISP_CUR, DISP0_UI, DISP1_UI across all scale cases + repeat cache)
    scale_cases = (
        ('1to1', (0, 0, 1920, 1080), (0, 0, 1920, 1080)),
        ('up_4k', (10, 20, 1600, 900), (0, 0, 3840, 2160)),
        ('up_rem', (4, 8, 100, 50), (0, 0, 333, 177)),
        ('odd_w', (0, 0, 101, 50), (0, 0, 200, 100)),
        ('h_up_v_eq', (0, 0, 100, 100), (0, 0, 200, 100)),
        ('h_eq_v_up', (0, 0, 100, 100), (0, 0, 100, 200)),
        ('h_up_v_down', (0, 0, 100, 200), (0, 0, 200, 100)),
        ('h_down_v_up', (0, 0, 200, 100), (0, 0, 100, 200)),
        ('down', (0, 0, 1920, 1080), (0, 0, 960, 540)),
        ('zero_src', (0, 0, 0, 0), (0, 0, 100, 100)),
        ('zero_dst', (0, 0, 100, 100), (0, 0, 0, 0)),
    )
    for gop in (0, 8, 9, 11):
        ve, oe = pair()
        ve.call('MHAL_RGN_GopInit'); oe.call('MHAL_RGN_GopInit')
        for cname, src, dst in scale_cases:
            vps, vpd = ve.ko.alloc(struct.pack('<4I', *src)), ve.ko.alloc(struct.pack('<4I', *dst))
            ops, opd = oe.ko.alloc(struct.pack('<4I', *src)), oe.ko.alloc(struct.pack('<4I', *dst))
            ve.clear_trace(); oe.clear_trace()
            or1 = s32(oe.call('MHAL_RGN_GopSetBaseWindow', [gop, ops, opd]))
            vr1 = s32(ve.call('MHAL_RGN_GopSetBaseWindow', [gop, vps, vpd]))
            w1_o, w1_v = snap_writes(oe), snap_writes(ve)
            # Repeat call (cache hit)
            ve.clear_trace(); oe.clear_trace()
            or2 = s32(oe.call('MHAL_RGN_GopSetBaseWindow', [gop, ops, opd]))
            vr2 = s32(ve.call('MHAL_RGN_GopSetBaseWindow', [gop, vps, vpd]))
            res.eq(f'{tag}:BaseWin(g={gop},{cname})',
                   (or1, w1_o, or2, snap_writes(oe)),
                   (vr1, w1_v, vr2, snap_writes(ve)))

    # 10. GopGwinSetPixelFormat (formats 0..8 on SCL=0, CUR=8, UI=9; multi-GWIN cache; invalid gwin)
    for gop in (0, 8, 9):
        for fmt in range(9):
            ve, oe = pair()
            fill_rgn_banks(ve, 0xFFFF); fill_rgn_banks(oe, 0xFFFF)
            ve.call('MHAL_RGN_GopInit'); oe.call('MHAL_RGN_GopInit')
            ve.clear_trace(); oe.clear_trace()
            or1 = s32(oe.call('MHAL_RGN_GopGwinSetPixelFormat', [gop, 0, fmt]))
            vr1 = s32(ve.call('MHAL_RGN_GopGwinSetPixelFormat', [gop, 0, fmt]))
            w1_o, w1_v = snap_writes(oe), snap_writes(ve)
            ve.clear_trace(); oe.clear_trace()
            or2 = s32(oe.call('MHAL_RGN_GopGwinSetPixelFormat', [gop, 0, fmt]))
            vr2 = s32(ve.call('MHAL_RGN_GopGwinSetPixelFormat', [gop, 0, fmt]))
            res.eq(f'{tag}:SetPixelFmt(g={gop},f={fmt})',
                   (or1, w1_o, or2, snap_writes(oe)),
                   (vr1, w1_v, vr2, snap_writes(ve)))
    # Multi-GWIN format cache independence on SCL (gwin 0 then gwin 1 same format)
    ve, oe = pair()
    ve.call('MHAL_RGN_GopInit'); oe.call('MHAL_RGN_GopInit')
    ve.call('MHAL_RGN_GopGwinSetPixelFormat', [0, 0, 1])
    oe.call('MHAL_RGN_GopGwinSetPixelFormat', [0, 0, 1])
    ve.clear_trace(); oe.clear_trace()
    oe.call('MHAL_RGN_GopGwinSetPixelFormat', [0, 1, 1])
    ve.call('MHAL_RGN_GopGwinSetPixelFormat', [0, 1, 1])
    res.eq(f'{tag}:SetPixelFmt gwin1 after gwin0', snap_writes(oe), snap_writes(ve))

    # 11. GopGwinSetWindow (SCL=0, CUR=8, UI=9 across all 8 formats + edge geometries + pitch cache)
    for gop in (0, 8, 9):
        for fmt in range(8):
            ve, oe = pair()
            fill_rgn_banks(ve, 0xFFFF); fill_rgn_banks(oe, 0xFFFF)
            ve.call('MHAL_RGN_GopInit'); oe.call('MHAL_RGN_GopInit')
            ve.call('MHAL_RGN_GopGwinSetPixelFormat', [gop, 0, fmt])
            oe.call('MHAL_RGN_GopGwinSetPixelFormat', [gop, 0, fmt])
            ve.clear_trace(); oe.clear_trace()
            or1 = s32(oe.call('MHAL_RGN_GopGwinSetWindow', [gop, 0, 100, 50, 320, 15, 7]))
            vr1 = s32(ve.call('MHAL_RGN_GopGwinSetWindow', [gop, 0, 100, 50, 320, 15, 7]))
            w1_o, w1_v = snap_writes(oe), snap_writes(ve)
            # Repeat: coords always written, pitch skipped
            ve.clear_trace(); oe.clear_trace()
            oe.call('MHAL_RGN_GopGwinSetWindow', [gop, 0, 100, 50, 320, 15, 7])
            ve.call('MHAL_RGN_GopGwinSetWindow', [gop, 0, 100, 50, 320, 15, 7])
            res.eq(f'{tag}:GwinSetWindow(g={gop},f={fmt})',
                   (or1, w1_o, snap_writes(oe)),
                   (vr1, w1_v, snap_writes(ve)))
        # Zero & overflow coords
        for label, args in (
            ('zero', [gop, 0, 0, 0, 0, 0, 0]),
            ('x10_w0', [gop, 0, 0, 0, 64, 10, 20]),
            ('wrap_4k', [gop, 0, 4096, 4096, 0x10000, 100, 100]),
        ):
            ve, oe = pair()
            ve.call('MHAL_RGN_GopInit'); oe.call('MHAL_RGN_GopInit')
            ve.clear_trace(); oe.clear_trace()
            or_ = s32(oe.call('MHAL_RGN_GopGwinSetWindow', args))
            vr = s32(ve.call('MHAL_RGN_GopGwinSetWindow', args))
            res.eq(f'{tag}:GwinSetWindow(g={gop},{label})',
                   (or_, snap_writes(oe)), (vr, snap_writes(ve)))

    # 12. GopGwinSetBuffer & GopGwinSetBufferXoffset
    for gop in (0, 8, 9):
        ve, oe = pair()
        fill_rgn_banks(ve, 0xFFFF); fill_rgn_banks(oe, 0xFFFF)
        ve.call('MHAL_RGN_GopInit'); oe.call('MHAL_RGN_GopInit')
        for addr_lo, addr_hi in ((0x23456780, 0), (0x23456780, 0), (0x1234567F, 1)):
            ve.clear_trace(); oe.clear_trace()
            or_ = s32(oe.call('MHAL_RGN_GopGwinSetBuffer', [gop, 0, addr_lo, addr_hi]))
            vr = s32(ve.call('MHAL_RGN_GopGwinSetBuffer', [gop, 0, addr_lo, addr_hi]))
            res.eq(f'{tag}:SetBuffer(g={gop},{addr_lo:#x})',
                   (or_, snap_writes(oe)), (vr, snap_writes(ve)))
        for xoff in (15, 15, 0xFF):
            ve.clear_trace(); oe.clear_trace()
            or_ = s32(oe.call('MHAL_RGN_GopGwinSetBufferXoffset', [gop, 0, xoff]))
            vr = s32(ve.call('MHAL_RGN_GopGwinSetBufferXoffset', [gop, 0, xoff]))
            res.eq(f'{tag}:SetBufferXoff(g={gop},{xoff:#x})',
                   (or_, snap_writes(oe)), (vr, snap_writes(ve)))

    # 13. GopGwinEnable / GopGwinDisable + OSD blenders (including LDC 12F0:E2 & multi-GWIN refcount)
    for mask, gops in ((0xF5F, (0, 1, 2, 3, 4, 6, 8, 9, 10, 11)), (0xF6F, (5,)), (0xFCF, (7,))):
        for gop in gops:
            ve, oe = pair(osd_flag=mask)
            fill_rgn_banks(ve, 0xFFFF); fill_rgn_banks(oe, 0xFFFF)
            ve.call('MHAL_RGN_GopInit'); oe.call('MHAL_RGN_GopInit')
            for step, fn in (('en1', 'MHAL_RGN_GopGwinEnable'),
                             ('en2_cached', 'MHAL_RGN_GopGwinEnable'),
                             ('dis1', 'MHAL_RGN_GopGwinDisable'),
                             ('dis2_cached', 'MHAL_RGN_GopGwinDisable')):
                ve.clear_trace(); oe.clear_trace()
                or_ = s32(oe.call(fn, [gop, 0]))
                vr = s32(ve.call(fn, [gop, 0]))
                res.eq(f'{tag}:GwinEnDis(m={mask:#x},g={gop},{step})',
                       (or_, snap_writes(oe)), (vr, snap_writes(ve)))
    # Multi-GWIN blender lifetime on SCL GOP 0
    ve, oe = pair()
    ve.call('MHAL_RGN_GopInit'); oe.call('MHAL_RGN_GopInit')
    for fn, gw in (
        ('MHAL_RGN_GopGwinEnable', 0),
        ('MHAL_RGN_GopGwinEnable', 5),
        ('MHAL_RGN_GopGwinDisable', 1),  # off gwin while 0 and 5 are on
        ('MHAL_RGN_GopGwinDisable', 0),  # 5 still on -> blender stays on
        ('MHAL_RGN_GopGwinDisable', 5),  # last -> blender off BEFORE gwin 5 off
    ):
        ve.clear_trace(); oe.clear_trace()
        oe.call(fn, [0, gw]); ve.call(fn, [0, gw])
        res.eq(f'{tag}:multiGwin {fn}(0,{gw})', snap_writes(oe), snap_writes(ve))

    # A refused enable leaves the blender off: the next good one writes what the vendor writes on a fresh port
    for mask, gop, bad, blender in ((0xF5F, 0, 255, (0x1214, 0xA0)), (0xF6F, 5, 8, (0x12F0, 0xE2)),
                                    (0xF5F, 4, 9, (0x1219, 0xA0)), (0xF5F, 9, 1, None), (0xF5F, 8, 7, None)):
        ve, oe = pair(osd_flag=mask)
        fresh, _ = pair(osd_flag=mask)
        for e in (ve, oe, fresh):
            e.call('MHAL_RGN_GopInit')
            e.clear_trace()
        vr = s32(ve.call('MHAL_RGN_GopGwinEnable', [gop, bad]))
        or_ = s32(oe.call('MHAL_RGN_GopGwinEnable', [gop, bad]))
        on = [e.rd16(RIU_VA + riu_off(*blender)) & 1 if blender else None for e in (ve, oe)]
        res.decided(f'{tag}:GwinEnable(m={mask:#x},g={gop},w={bad})',
                    'a window that is not there refused',
                    (vr, on[0]), (or_, snap_writes(oe), on[1]),
                    (0, 1 if blender else None), (-1, [], 0 if blender else None))
        oe.clear_trace(); fresh.clear_trace()
        res.eq(f'{tag}:GwinEnable(m={mask:#x},g={gop},0) after a refused one',
               (s32(oe.call('MHAL_RGN_GopGwinEnable', [gop, 0])), snap_writes(oe)),
               (s32(fresh.call('MHAL_RGN_GopGwinEnable', [gop, 0])), snap_writes(fresh)))

    # 14. Colorkey, AlphaType, Argb1555AlphaVal, AlphaZeroOpaque, OutputFormat, MirFlip
    for gop in (0, 8, 9):
        ve, oe = pair()
        fill_rgn_banks(ve, 0xFFFF); fill_rgn_banks(oe, 0xFFFF)
        ve.call('MHAL_RGN_GopInit'); oe.call('MHAL_RGN_GopInit')
        for ck_args in ((1, 0x11, 0x22, 0x33), (1, 0x11, 0x22, 0x33),
                        (0, 0x44, 0x55, 0x66), (0, 0x44, 0x55, 0x66),
                        (0, 0x77, 0x88, 0x99), (1, 0x77, 0x88, 0x99)):
            ve.clear_trace(); oe.clear_trace()
            or_ = s32(oe.call('MHAL_RGN_GopSetColorkey', [gop, *ck_args]))
            vr = s32(ve.call('MHAL_RGN_GopSetColorkey', [gop, *ck_args]))
            res.eq(f'{tag}:Colorkey(g={gop},{ck_args})',
                   (or_, snap_writes(oe)), (vr, snap_writes(ve)))

        # AlphaType + Argb1555AlphaVal shared cache interaction
        alpha_seq = (
            ('MHAL_RGN_GopSetAlphaType', [gop, 0, 0, 0x55]),
            ('MHAL_RGN_GopSetAlphaType', [gop, 0, 0, 0x55]),
            ('MHAL_RGN_GopSetArgb1555AlphaVal', [gop, 0, 0, 0x55]),
            ('MHAL_RGN_GopSetArgb1555AlphaVal', [gop, 0, 0, 0x66]),
            ('MHAL_RGN_GopSetAlphaType', [gop, 0, 0, 0x66]),
            ('MHAL_RGN_GopSetAlphaType', [gop, 0, 1, 0x99]),
            ('MHAL_RGN_GopSetAlphaType', [gop, 0, 1, 0xAA]),
            ('MHAL_RGN_GopSetAlphaType', [gop, 0, 1, 0x66]),
            ('MHAL_RGN_GopSetAlphaType', [gop, 0, 0, 0x66]),
            ('MHAL_RGN_GopSetAlphaType', [gop, 0, 2, 0x10]),
            ('MHAL_RGN_GopSetArgb1555AlphaVal', [gop, 0, 1, 0xBB]),
            ('MHAL_RGN_GopSetArgb1555AlphaVal', [gop, 0, 1, 0xBB]),
            ('MHAL_RGN_GopSetArgb1555AlphaVal', [gop, 0, 2, 0xCC]),
        )
        pixel_writes = []
        for idx, (fn, a) in enumerate(alpha_seq):
            ve.clear_trace(); oe.clear_trace()
            or_ = s32(oe.call(fn, a))
            vr = s32(ve.call(fn, a))
            if idx == 5:    # constant -> per pixel
                pixel_writes = snap_writes(ve)
            if idx == 6:    # per pixel again with another value: the vendor writes the same words once more
                res.decided(f'{tag}:Alpha(g={gop},step={idx},{fn})',
                            'per pixel the value changes nothing',
                            (vr, snap_writes(ve), bool(pixel_writes)), (or_, snap_writes(oe)),
                            (0, pixel_writes, True), (0, []))
                continue
            res.eq(f'{tag}:Alpha(g={gop},step={idx},{fn})',
                   (or_, snap_writes(oe)), (vr, snap_writes(ve)))

        # OutputFormat + persistence across Deinit/Init
        for outf in (0, 1, 2, 0):
            ve.clear_trace(); oe.clear_trace()
            or_ = s32(oe.call('MHAL_RGN_GopSetOutputFormat', [gop, outf]))
            vr = s32(ve.call('MHAL_RGN_GopSetOutputFormat', [gop, outf]))
            res.eq(f'{tag}:OutputFmt(g={gop},f={outf})',
                   (or_, snap_writes(oe)), (vr, snap_writes(ve)))
        for mf in (0, 1, 2, 3, 4):
            res.eq(f'{tag}:MirFlip(g={gop},m={mf})',
                   s32(oe.call('MHAL_RGN_GopSetMirFlip', [gop, mf])),
                   s32(ve.call('MHAL_RGN_GopSetMirFlip', [gop, mf])))

    # The same with a command queue installed: nothing goes into it
    ve, oe = pair()
    for e in (ve, oe):
        e.call('MHAL_RGN_GopInit')
        e.call('MHAL_RGN_SetupCmdQ', [e.cmdq_ifaces[0], 0])
    got = []
    for e in (ve, oe):
        sent = []
        for val in (0x99, 0xAA):
            e.clear_trace(); e.rgn['cmdq_batches'].clear()
            e.call('MHAL_RGN_GopSetAlphaType', [0, 0, 1, val])
            sent.append(list(e.rgn['cmdq_batches']))
        got.append(sent)
    (v_first, v_again), (o_first, o_again) = got
    res.decided(f'{tag}:Alpha per pixel through CMDQ', 'per pixel the value changes nothing',
                (bool(v_first), v_again), (o_first, o_again), (True, v_first), (v_first, []))

    # SetAlphaZeroOpaque across all GOP kinds x en x const_alpha x fmt
    for gop in (0, 6, 8, 9, 10, 11):
        ve, oe = pair()
        ve.call('MHAL_RGN_GopInit'); oe.call('MHAL_RGN_GopInit')
        for en in (0, 1):
            for ca in (0, 1):
                for fmt in (0, 1, 5):
                    ve.clear_trace(); oe.clear_trace()
                    or_ = s32(oe.call('MHAL_RGN_GopSetAlphaZeroOpaque', [gop, en, ca, fmt]))
                    vr = s32(ve.call('MHAL_RGN_GopSetAlphaZeroOpaque', [gop, en, ca, fmt]))
                    res.eq(f'{tag}:AlphaZeroOpaque(g={gop},en={en},ca={ca},f={fmt})',
                           (or_, snap_writes(oe)), (vr, snap_writes(ve)))

    # OutputFormat persistence across GopDeinit -> GopInitByType(0) + SetGopBindOsd
    ve, oe = pair()
    for e in (ve, oe):
        e.call('MHAL_RGN_GopInit')
        e.call('MHAL_RGN_GopSetOutputFormat', [0, 0])
        e.call('MHAL_RGN_GopSetOutputFormat', [9, 1])
        e.call('MHAL_RGN_GopDeinit')
        e.clear_trace()
        e.call('MHAL_RGN_GopInitByType', [0])
        e.call('MHAL_RGN_SetGopBindOsd', [0xF6F])
    res.eq(f'{tag}:OutputFmt persists across Deinit/Init/BindOsd',
           snap_writes(oe), snap_writes(ve))

    # 15. VideoTimingInfo, CscConfig, ColorInverse (5), and invalid/unbound GOP + OOB GWIN checks
    ve, oe = pair()
    ve.call('MHAL_RGN_GopInit'); oe.call('MHAL_RGN_GopInit')
    vt_raw = struct.pack('<6HBB', 2200, 1125, 192, 41, 1920, 1080, 0, 1)
    v_vt, o_vt = ve.ko.alloc(vt_raw), oe.ko.alloc(vt_raw)
    res.eq(f'{tag}:SetVideoTimingInfo(0 / unmap 5)',
           (s32(oe.call('MHAL_RGN_GopSetVideoTimingInfo', [0, o_vt])),
            s32(oe.call('MHAL_RGN_GopSetVideoTimingInfo', [5, o_vt]))),
           (s32(ve.call('MHAL_RGN_GopSetVideoTimingInfo', [0, v_vt])),
            s32(ve.call('MHAL_RGN_GopSetVideoTimingInfo', [5, v_vt]))))
    v_cf = ve.ko.alloc(struct.pack('<10H', *range(1, 11)))
    o_cf = oe.ko.alloc(struct.pack('<10H', *range(1, 11)))
    for g, mode, cnt in ((0, 0, 10), (0, 1, 10), (0, 1, 10), (0, 2, 10), (0, 3, 10), (0, 1, 9), (5, 1, 10)):
        vc = ve.ko.alloc(struct.pack('<IBxxxI', mode, cnt, v_cf))
        oc = oe.ko.alloc(struct.pack('<IBxxxI', mode, cnt, o_cf))
        res.eq(f'{tag}:SetCscConfig(g={g},m={mode},n={cnt})',
               s32(oe.call('MHAL_RGN_GopSetCscConfig', [g, oc])),
               s32(ve.call('MHAL_RGN_GopSetCscConfig', [g, vc])))
    v_buf, o_buf = ve.ko.alloc(bytes(64)), oe.ko.alloc(bytes(64))
    for g in (0, 5, 9, 12):
        res.eq(f'{tag}:ColorInverse(g={g})',
               (s32(oe.call('MHAL_RGN_GopSetColorInverseEnable', [g, 1])),
                s32(oe.call('MHAL_RGN_GopSetColorInverseParam', [g, 0, o_buf])),
                s32(oe.call('MHAL_RGN_GopSetColorInverseUpdate', [g])),
                s32(oe.call('MHAL_RGN_GopWriteColorInverseData', [g, 0, 4, o_buf])),
                s32(oe.call('MHAL_RGN_GopReadColorInverseData', [g, 0, 4, o_buf]))),
               (s32(ve.call('MHAL_RGN_GopSetColorInverseEnable', [g, 1])),
                s32(ve.call('MHAL_RGN_GopSetColorInverseParam', [g, 0, v_buf])),
                s32(ve.call('MHAL_RGN_GopSetColorInverseUpdate', [g])),
                s32(ve.call('MHAL_RGN_GopWriteColorInverseData', [g, 0, 4, v_buf])),
                s32(ve.call('MHAL_RGN_GopReadColorInverseData', [g, 0, 4, v_buf]))))

    # Invalid/unbound GOP (5 under 0xF5F) and OOB GWIN (8 on SCL, 1 on DISP) on every GOP export
    vw, ow = ve.ko.alloc(struct.pack('<4I', 0, 0, 64, 64)), oe.ko.alloc(struct.pack('<4I', 0, 0, 64, 64))
    invalid_calls = (
        ('MHAL_RGN_GopSetPalette', lambda e, g, w: [g, 1, 2, 3, 4, 1]),
        ('MHAL_RGN_GopSetBaseWindow', lambda e, g, w: [g, ow if e is oe else vw, ow if e is oe else vw]),
        ('MHAL_RGN_GopSetMirFlip', lambda e, g, w: [g, 1]),
        ('MHAL_RGN_GopGwinSetPixelFormat', lambda e, g, w: [g, w, 1]),
        ('MHAL_RGN_GopGwinSetWindow', lambda e, g, w: [g, w, 16, 16, 32, 0, 0]),
        ('MHAL_RGN_GopGwinSetBufferXoffset', lambda e, g, w: [g, w, 2]),
        ('MHAL_RGN_GopGwinSetBuffer', lambda e, g, w: [g, w, 0x20000000, 0]),
        ('MHAL_RGN_GopGwinEnable', lambda e, g, w: [g, w]),
        ('MHAL_RGN_GopGwinDisable', lambda e, g, w: [g, w]),
        ('MHAL_RGN_GopSetColorkey', lambda e, g, w: [g, 1, 1, 2, 3]),
        ('MHAL_RGN_GopSetAlphaType', lambda e, g, w: [g, w, 0, 0x80]),
        ('MHAL_RGN_GopSetArgb1555AlphaVal', lambda e, g, w: [g, w, 0, 0x80]),
        ('MHAL_RGN_GopSetAlphaZeroOpaque', lambda e, g, w: [g, 1, 0, 0]),
        ('MHAL_RGN_GopSetOutputFormat', lambda e, g, w: [g, 1]),
    )
    for fn, mkargs in invalid_calls:
        for label, g, w in (('unmap5', 5, 0), ('scl_gwin8', 0, 8), ('disp_gwin1', 9, 1)):
            ve.clear_trace(); oe.clear_trace()
            or_ = s32(oe.call(fn, mkargs(oe, g, w)))
            vr = s32(ve.call(fn, mkargs(ve, g, w)))
            if fn == 'MHAL_RGN_GopGwinEnable' and label != 'unmap5':
                # the vendor takes the call and, on a port with a blender, turns it on; ours refuses first
                blender = [(riu_off(0x1214, 0xA0), 2, 1)] if label == 'scl_gwin8' else []
                res.decided(f'{tag}:invalid {fn}({label})', 'a window that is not there refused',
                            (vr, snap_writes(ve)), (or_, snap_writes(oe)), (0, blender), (-1, []))
                continue
            res.eq(f'{tag}:invalid {fn}({label})',
                   (or_, snap_writes(oe)), (vr, snap_writes(ve)))

    # 16. Procfs: RgnSysfsInit / DeInit, exact /proc/mrgn/{dbglv,osd,cover,gop} output & writes
    ve, oe = pair()
    for e in (ve, oe):
        e.call('RgnSysfsInit')
        e.call('RgnSysfsInit')  # idempotent
    res.eq(f'{tag}:RgnSysfsInit dirs',
           [(n, p) for n, p, _ in oe.rgn['proc_dirs']],
           [(n, p) for n, p, _ in ve.rgn['proc_dirs']])
    v_modes = [(n, m) for n, m, _, _, _, _ in ve.rgn['proc_files']]
    res.decided(f'{tag}:RgnSysfsInit files+modes', 'the owner writes the files that take writes',
                [m for _, m in v_modes], sorted((n, m) for n, m, _, _, _, _ in oe.rgn['proc_files']),
                [0o444] * 4, sorted(proc_modes_writable(v_modes)))

    # Populate rich state across GOPs, all 8 formats, stretch window, colorkey, covers, and bind mask
    for e in (ve, oe):
        e.call('MHAL_RGN_GopInit')
        e.call('MHAL_RGN_CoverInit')
        e.call('MHAL_RGN_SetGopBindOsd', [0xF6F])
        ps = e.ko.alloc(struct.pack('<4I', 10, 20, 1600, 900))
        pd = e.ko.alloc(struct.pack('<4I', 0, 0, 3840, 2160))
        e.call('MHAL_RGN_GopSetBaseWindow', [9, ps, pd])
        e.call('MHAL_RGN_GopSetColorkey', [0, 1, 0x12, 0x34, 0x56])
        for fmt in range(8):
            e.call('MHAL_RGN_GopGwinSetPixelFormat', [0, fmt, fmt])
            e.call('MHAL_RGN_GopGwinSetWindow', [0, fmt, 128 + fmt * 8, 64, 512, fmt * 4, fmt * 2])
            e.call('MHAL_RGN_GopGwinSetBuffer', [0, fmt, 0x20100000 + fmt * 0x10000, 0])
            e.call('MHAL_RGN_GopGwinSetBufferXoffset', [0, fmt, fmt + 1])
            e.call('MHAL_RGN_GopSetAlphaType', [0, fmt, fmt & 1, 0x40 + fmt])
            e.call('MHAL_RGN_GopSetArgb1555AlphaVal', [0, fmt, 1, 0xA0 + fmt])
            e.call('MHAL_RGN_GopGwinEnable', [0, fmt])
        e.call('MHAL_RGN_GopGwinEnable', [5, 0])
        e.call('MHAL_RGN_GopGwinEnable', [9, 0])
        for c in (0, 4, 5, 6):
            e.call('MHAL_RGN_CoverSetWindow', [c, 1, 10 + c, 20, 80, 40])
            e.call('MHAL_RGN_CoverSetColor', [c, 1, 0xAA0000 | (c << 8) | 0x55])
            e.call('MHAL_RGN_CoverEnable', [c, 1])

    for fname in ('dbglv', 'osd', 'gop'):
        res.eq(f'{tag}:/proc/mrgn/{fname} show',
               read_proc_file(oe, fname), read_proc_file(ve, fname))
    v_cover, o_cover = read_proc_file(ve, 'cover'), read_proc_file(oe, 'cover')
    res.eq(f'{tag}:/proc/mrgn/cover show, the vendor\'s with the ports renamed', o_cover, cover_text_renamed(v_cover))
    # the covers set above on the public engines DIVP, VPE_PORT4 and VPE_PORT5 stand at X 14, 15 and 16
    res.decided(f'{tag}:/proc/mrgn/cover port names', 'each cover under its own port',
                [cover_port_of(v_cover, x) for x in (14, 15, 16)],
                [cover_port_of(o_cover, x) for x in (14, 15, 16)],
                ['Port4', 'DIP', 'LDC'], ['DIVP', 'Port4', 'Port5'])

    # Write dbglv & gop csc
    # The vendor parses dbglv as hex (CamOsStrtol base 16) from at most 15 bytes and returns their length.
    for payload in (b'5\n', b'0x1f\n', b'10\n', b'ff\n', b'7z\n', b'zz\n', b' 3\n', b'+4\n', b'-1\n',
                    b'-0x2\n', b'123\n', b'0\n', b'00000000000000a1\n'):
        res.eq(f'{tag}:/proc/mrgn/dbglv write {payload!r} ret',
               write_proc_file(oe, 'dbglv', payload),
               write_proc_file(ve, 'dbglv', payload))
        res.eq(f'{tag}:/proc/mrgn/dbglv show after {payload!r}',
               read_proc_file(oe, 'dbglv'), read_proc_file(ve, 'dbglv'))

    for payload in (b'csc 0 r2y 1 2 3 4 5 6 7 8 9 a\n', b'csc 0 y2r 1 2 3 4 5 6 7 8 9 a\n',
                    b'csc 0 bad\n', b'unknown\n'):
        res.eq(f'{tag}:/proc/mrgn/gop write {payload!r} ret',
               write_proc_file(oe, 'gop', payload),
               write_proc_file(ve, 'gop', payload))

    # RgnSysfsDeInit + repeat + re-init
    for e in (ve, oe):
        e.call('RgnSysfsDeInit')
        e.call('RgnSysfsDeInit')
    # the files in any order, then their directory
    res.eq(f'{tag}:RgnSysfsDeInit removed names',
           files_then_dir([n for n, _ in oe.rgn['proc_removed']]),
           files_then_dir([n for n, _ in ve.rgn['proc_removed']]))
    for e in (ve, oe):
        e.call('RgnSysfsInit')
    res.eq(f'{tag}:RgnSysfsInit re-init file count',
           len(oe.rgn['proc_files']), len(ve.rgn['proc_files']))

    run_followed_cases(res, pair, tag)


def run_followed_cases(res, pair, tag):
    """Where ours does as stock does."""
    def both(steps):
        ve, oe = pair()
        for e in (ve, oe):
            steps(e)
        return ve, oe

    def queues(e):
        for ch in range(4):
            e.call('MHAL_RGN_SetupCmdQ', [e.cmdq_ifaces[ch], ch])

    def after(e, *calls):
        e.clear_trace(); e.rgn['cmdq_batches'].clear()
        for fn, args in calls:
            e.call(fn, args)

    def got(e):
        return snap_writes(e), e.rgn['cmdq_batches']

    probe = (('MHAL_RGN_GopGwinEnable', [0, 0]), ('MHAL_RGN_CoverSetColor', [0, 0, 0x102030]))
    # a start drops the installed queues: GopInit again, GopInitByType beside a cover user, CoverInit beside GOP users
    for label, steps in (
        ('GopInit again', lambda e: (e.call('MHAL_RGN_GopInit'), queues(e), e.call('MHAL_RGN_GopInit'))),
        ('GopInitByType(0) with covers', lambda e: (e.call('MHAL_RGN_CoverInit'), queues(e),
                                                    e.call('MHAL_RGN_GopInitByType', [0]))),
        ('CoverInit with GOPs', lambda e: (e.call('MHAL_RGN_GopInit'), queues(e), e.call('MHAL_RGN_CoverInit'))),
    ):
        ve, oe = both(steps)
        for e in (ve, oe):
            after(e, *probe)
        res.eq(f'{tag}:stock {label}: queues dropped', got(oe), got(ve))
    # GopDeinit under a GopInitByType(1) user: the blenders off and the mask back to 0xF5F
    ve, oe = both(lambda e: (e.call('MHAL_RGN_GopInitByType', [1]), e.call('MHAL_RGN_GopInit'),
                             e.call('MHAL_RGN_SetGopBindOsd', [0xF6F]), e.call('MHAL_RGN_GopGwinEnable', [0, 0])))
    for e in (ve, oe):
        after(e, ('MHAL_RGN_GopDeinit', []))
    flags = []
    for e in (ve, oe):
        p = e.ko.alloc(bytes(4))
        e.call('MHAL_RGN_GetGopBindOsd', [p])
        flags.append(e.ko.u32(p))
    res.eq(f'{tag}:stock GopDeinit under GopInitByType(1)',
           ([w for w in snap_writes(oe) if w[0] in BLENDER_AT], flags[1]),
           ([w for w in snap_writes(ve) if w[0] in BLENDER_AT], flags[0]))
    # SetPalette sends what waits in the queues
    ve, oe = both(lambda e: (e.call('MHAL_RGN_GopInit'), queues(e)))
    for e in (ve, oe):
        e.rgn['cmdq_batches'].clear()
        e.call('HalRgnWrite2Byte', [0x128120, 0x4242, 0])
        e.call('MHAL_RGN_GopSetPalette', [0, 1, 2, 3, 4, 7])
    res.eq(f'{tag}:stock SetPalette flushes', oe.rgn['cmdq_batches'], ve.rgn['cmdq_batches'])
    # the colour-key enable byte kept as given
    ve, oe = both(lambda e: (e.call('MHAL_RGN_GopInit'), e.call('RgnSysfsInit'),
                             e.call('MHAL_RGN_GopSetColorkey', [0, 2, 1, 2, 3])))
    res.eq(f'{tag}:stock colour-key byte 2', read_proc_file(oe, 'gop'), read_proc_file(ve, 'gop'))
    # the UI upscaler: equal empty sizes step one pixel, values kept to 13 bits
    for cname, src, dst in (('empty', (0, 0, 0, 0), (0, 0, 0, 0)), ('wide', (0, 0, 5000, 3000), (0, 0, 9000, 8500))):
        ve, oe = both(lambda e: e.call('MHAL_RGN_GopInit'))
        for e in (ve, oe):
            e.clear_trace()
            e.call('MHAL_RGN_GopSetBaseWindow', [9, e.ko.alloc(struct.pack('<4I', *src)),
                                                 e.ko.alloc(struct.pack('<4I', *dst))])
        res.eq(f'{tag}:stock UI stretch {cname}', snap_writes(oe), snap_writes(ve))
    # which table function sends a write to the queue: write_reg for a word, write_mask for a masked write;
    # a NULL table empties only a slot whose table has write_mask
    for gone in (0x18, 0x24):
        ve, oe = both(lambda e: e.call('MHAL_RGN_GopInit'))
        for e in (ve, oe):
            t = e.ko.alloc(bytes(e.ko.read(e.cmdq_ifaces[0], CMDQ_IFACE_BYTES)))
            e.ko.write(t + gone, bytes(4))
            e.call('MHAL_RGN_SetupCmdQ', [t, 0])
            after(e, ('HalRgnWrite2Byte', [0x128120, 0x1111, 0]), ('HalRgnWrite2ByteMsk', [0x128122, 0x2222, 0xFF00, 0]),
                  ('MHAL_RGN_GopSetMirFlip', [0, 0]))
        res.eq(f'{tag}:stock queue choice without +{gone:#x}', got(oe), got(ve))
        for e in (ve, oe):
            e.call('MHAL_RGN_SetupCmdQ', [0, 0])
            after(e, ('HalRgnWrite2Byte', [0x128124, 0x3333, 0]), ('MHAL_RGN_GopSetMirFlip', [0, 0]))
        res.eq(f'{tag}:stock SetupCmdQ(NULL) without +{gone:#x}', got(oe), got(ve))
    # the debug level back to 0 at the proc files' start and end
    ve, oe = both(lambda e: (e.call('RgnSysfsInit'), write_proc_file(e, 'dbglv', b'5'), e.call('RgnSysfsDeInit'),
                             e.call('RgnSysfsInit')))
    res.eq(f'{tag}:stock dbglv cleared', read_proc_file(oe, 'dbglv'), read_proc_file(ve, 'dbglv'))
    # a csc command: words between single spaces, the last character cut; a command taken sends what waits
    coefs = b' 1 2 3 4 5 6 7 8 9 a'
    ve, oe = both(lambda e: (e.call('MHAL_RGN_GopInit'), queues(e), e.call('RgnSysfsInit')))
    for payload in (b'csc 0 r2y' + coefs + b'\n', b'csc 0 r2y' + coefs, b'csc 0 r2y' + coefs + b'0',
                    b'csc  0 r2y' + coefs + b'\n', b'csc 0 r2y' + coefs + b' \n', b'csc\t0 r2y' + coefs + b'\n',
                    b'csc 0 r2y' + coefs + b'\r\n', b'csc 0 r2y' + coefs + b' b\n',
                    b'csc 9 y2r' + coefs + b'\n', b'csc\n', b'csc', b'\n'):
        for e in (ve, oe):
            e.rgn['cmdq_batches'].clear()
            e.call('HalRgnWrite2Byte', [0x128120, 0x4242, 0])
        res.eq(f'{tag}:stock gop write {payload!r}',
               (write_proc_file(oe, 'gop', payload), oe.rgn['cmdq_batches']),
               (write_proc_file(ve, 'gop', payload), ve.rgn['cmdq_batches']))
    # a text that cannot be read: the length written answered, nothing done
    for e in (ve, oe):
        e.rgn['fail'].add('copy_from_user')
        e.rgn['cmdq_batches'].clear()
        e.call('HalRgnWrite2Byte', [0x128120, 0x4242, 0])
    res.eq(f'{tag}:stock gop write unreadable',
           (write_proc_file(oe, 'gop', b'csc 0 r2y' + coefs + b'\n'), oe.rgn['cmdq_batches']),
           (write_proc_file(ve, 'gop', b'csc 0 r2y' + coefs + b'\n'), ve.rgn['cmdq_batches']))
    # a clock that does not start is unprepared
    ve, oe = both(lambda e: (e.call('MHAL_RGN_GopInit'), e.rgn['fail'].add('clk_enable'), e.clk_ops.clear(),
                             e.call('MHAL_RGN_GopSetPalette', [0, 1, 2, 3, 4, 0])))
    res.eq(f'{tag}:stock palette clock not enabled', oe.clk_ops, ve.clk_ops)
    # a proc file that cannot be made: the files made before it taken back, the directory left
    def live(e):
        made = sorted(n for n, *_ in e.rgn['proc_files'])
        gone = [n for n, _ in e.rgn['proc_removed']]
        return [n for n in made if n not in gone], [n for n, *_ in e.rgn['proc_dirs']]
    for name in ('dbglv', 'gop', 'osd', 'cover'):
        ve, oe = both(lambda e: (e.rgn['fail'].add(('proc_create_data', name)), e.call('RgnSysfsInit')))
        if name == 'dbglv':
            res.eq(f'{tag}:stock proc file {name} not made', live(oe), live(ve))
        else:   # stock takes back «dbglvl», a name it never made, so its dbglv stays
            res.decided(f'{tag}:proc file {name} not made', 'the first file taken back too', live(ve), live(oe),
                        (['dbglv'], ['mrgn']), ([], ['mrgn']))


def main():
    ap = argparse.ArgumentParser(description='Compare microcam-mhal RGN block against vendor mhal.ko')
    ap.add_argument('--vendor', default=DEF_VENDOR, help='vendor mhal.ko path')
    ap.add_argument('--ours', default=DEF_OURS, help='our full mhal.ko')
    ap.add_argument('-v', '--verbose', action='store_true')
    args = ap.parse_args()

    res = Runner(verbose=args.verbose)
    run_rgn_suite(res, args.vendor, args.ours, tag='full-rgn')

    print(f'\nSUMMARY: {res.passed} passed, {res.failed} failed')
    sys.exit(1 if res.failed else 0)


if __name__ == '__main__':
    main()

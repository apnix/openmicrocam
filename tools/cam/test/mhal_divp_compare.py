#!/usr/bin/env python3
"""Compare microcam-mhal's DIVP block against vendor mhal.ko under Unicorn.

A check marked «decided» is a case ours answers otherwise on purpose: both sides are checked.
Feeds identical calls, inputs, and initial RIU/DT/CMDQ states to both compiled ARM Thumb-2
modules via mhal_emu.py (koload.py) and compares all 14 exported DIVP symbols:
  - MHAL_DIVP_Init / DeInit (RIU CSC/DMA/input-src programming, 128-entry HVSP filter SRAM
    sequence and tap tables, DT caching, CCF clock enable/round/set_rate/disable with
    drv_divp_os.gDivpClk and clkRateEn, forceDipr interaction);
  - MHAL_DIVP_GetChipCapbility, MHAL_DIVP_CaptureTiming, MHAL_DIVP_GetIrqNum;
  - MHAL_DIVP_CreateInstance / DestroyInstance (34-slot pool, slot reuse, open-count
    teardown triggering HAL deinit on last destroy, overflow behavior);
  - MHAL_DIVP_SetAttr (TNR, DI, ROTATE 0/90/180/270, CROP, MIRROR, SRC, and ROTATE<->MIRROR
    XOR state machine including non-boolean mirror bytes);
  - MHAL_DIVP_EnableFrameDoneIsr, MHAL_DIVP_CleanFrameDoneIsr, MHAL_DIVP_WaitCmdQFrameDone
    (strict wait_event before queued ISR clear, invalid event rejection);
  - MHAL_DIVP_ProcessDramData (direct RIU and CMDQ paths, hardware reset/trigger ordering,
    all (irq_en, input_src) pairs, all 21 input & output pixel formats, 90/270 rotation,
    H-mirror & V-flip address arithmetic on aligned/unaligned widths, crop, DDA scaling +
    refinement loop + ddaOutSize overrides, HVSP ratios & 0x17fda8 / 2048px filter selection,
    RDMA window bounds, and exhaustive HAL_DIVP_CheckLimitation boundaries);
  - /proc/divp/{dbglvl,info,forceDipr,ddaOutSize,clkRateEn} lifecycle (DRV_DIVP_PROC_Init/DeInit),
    exact byte-for-byte seq_file show output, and write handlers.

usage: mhal_divp_compare.py [--vendor KO] [--ours KO] [-v]
  needs: uv run --with-requirements tools/cam/test/requirements.txt (the pinned unicorn, pyelftools).
  Exits 0 when all checks pass, 1 on any mismatch."""
import argparse
import os
import re
import struct
import sys

from unicorn import UcError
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
DEF_KSYMS = os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'kallsyms.txt')

DIVP_BANKS = (0x1210, 0x1211, 0x1213, 0x1219, 0x121F, 0x1225, 0x1226)
_CFMT_RE = re.compile(
    r'%(?P<flags>[-+#0 ]*)(?P<width>\d*|\*)(?:\.(?P<prec>\d*|\*))?'
    r'(?P<len>ll|l|hh|h|z)?(?P<spec>[diuxXpsSc%])'
)


def c_sprintf(ko, fmt_addr, reg_args):
    """Exact C printf formatter handling left-align, zero-pad, and safe bad-ptr guard."""
    fmt = ko.cstr(fmt_addr).decode('latin1')
    out, pos, ai = [], 0, 0

    def next_u32():
        nonlocal ai
        v = reg_args[ai] if ai < len(reg_args) else ko.stack_arg(ai - len(reg_args))
        ai += 1
        return v & 0xFFFFFFFF

    def next_u64():
        nonlocal ai
        if ai & 1:
            ai += 1
        lo = next_u32()
        hi = next_u32()
        return lo | (hi << 32)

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
            if not p:
                s = '(null)'
            else:
                try:
                    s = ko.cstr(p).decode('latin1')
                except UcError:
                    s = f'<bad:{p:#x}>'
        elif spec == 'c':
            s = chr(next_u32() & 0xFF)
        elif spec in ('d', 'i'):
            if length == 'll':
                v = next_u64()
                if v & (1 << 63):
                    v -= 1 << 64
            else:
                v = s32(next_u32())
            s = str(v)
        elif spec == 'u':
            v = next_u64() if length == 'll' else next_u32()
            s = str(v)
        elif spec in ('x', 'X'):
            v = next_u64() if length == 'll' else next_u32()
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


WHY_DEV1 = 'device 1 refused: Mercury6 has one DIP'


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


def make_divp_env(ko_path, *, divp_clk=432000000, dt=None,
                  round_rate_fn=None, set_params=True):
    """set_params=False leaves gDivpClk at the module's own initial value."""
    st = {
        'proc_dirs': [],      # [(name, parent_ptr, ptr)]
        'proc_files': [],     # [(name, mode, parent_ptr, fops, data, ptr)]
        'proc_removed': [],   # [(name, parent_ptr)]
        'seq_buf': [],
        'single_open_show': {},
        'cmdq_events': [],    # [('wr', addr24, val, mask) | ('wait', ev)]
        'cmdq_lrs': [],       # [('wr'|'wait', lr_even)]
        'cmdq_wait_ret': 0,
        'round_rate_calls': [],
        'of_find_calls': [],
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
        if n:
            m.write(dst, m.read(src, n))
        return 0

    def h_sscanf(m, a):
        buf = m.cstr(a[0]).decode('latin1')
        fmt = m.cstr(a[1]).decode('latin1')
        tokens = buf.strip().split()
        specs = re.findall(r'%[l]*[diuxX]', fmt)
        matched = 0
        for idx, sp in enumerate(specs):
            if idx >= len(tokens):
                break
            base = 0 if sp.endswith('i') else (16 if sp.endswith(('x', 'X')) else 10)
            try:
                val = int(tokens[idx], base)
            except ValueError:
                break
            dst = a[2 + idx] if (2 + idx) < len(a) else m.stack_arg(2 + idx - len(a))
            m.write(dst, struct.pack('<I', val & 0xFFFFFFFF))
            matched += 1
        return matched

    def h_mono(m, a):
        if a[0]:
            m.write(a[0], struct.pack('<II', 100, 5000))
        return 0

    def h_cmdq_wr(m, a):
        st['cmdq_events'].append(('wr', a[1], a[2] & 0xFFFF, a[3] & 0xFFFF))
        st['cmdq_lrs'].append(('wr', m.u.reg_read(UC_ARM_REG_LR) & ~1))
        return 0

    def h_cmdq_wt(m, a):
        st['cmdq_events'].append(('wait', a[1]))
        st['cmdq_lrs'].append(('wait', m.u.reg_read(UC_ARM_REG_LR) & ~1))
        return st['cmdq_wait_ret'] & 0xFFFFFFFF

    def h_round_rate(m, a):
        st['round_rate_calls'].append(a[1])
        return round_rate_fn(a[1]) if round_rate_fn else a[1]

    extra_handlers = {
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
        'sscanf': h_sscanf,
        'CamOsGetMonotonicTime': h_mono,
        'ktime_get_ts64': lambda m, a: (m.write(a[0], struct.pack('<qii', 100, 5000, 0)), 0)[1],
        'CamOsPanic': lambda m, a: 0,
        'clk_round_rate': h_round_rate,
        'CamClkRoundRate': h_round_rate,
        '__divp_cmdq_wr': h_cmdq_wr,
        '__divp_cmdq_wt': h_cmdq_wt,
    }


    env = MhalEmu(ko_path, extra_handlers=extra_handlers, dt=dt)
    # Safe printf formatter so vendor's %s-with-int bug on invalid dev_id does not fault.
    env.ko.h['CamOsPrintf'] = lambda m, a: (env.logs.append(c_sprintf(m, a[0], a[1:])), 0)[1]
    env.ko.h['printk'] = lambda m, a: (env.logs.append(c_sprintf(m, a[0], a[1:])), 0)[1]
    orig_find = env.ko.h['of_find_compatible_node']

    def h_of_find(m, a):
        st['of_find_calls'].append(m.cstr(a[2]).decode('latin1') if a[2] else '')
        return orig_find(m, a)

    env.ko.h['of_find_compatible_node'] = h_of_find
    env.divp = st

    if set_params:
        for sym in ('mhal_param_divp_clk', 'gDivpClk'):
            if sym in env.ko.syms:
                env.ko.write(env.ko.syms[sym], struct.pack('<I', divp_clk))

    cmdq = env.ko.alloc(bytes(0x98))
    env.ko.write(cmdq + 0x18, struct.pack('<I', env.ko.add_stub('__divp_cmdq_wr')))
    env.ko.write(cmdq + 0x30, struct.pack('<I', env.ko.add_stub('__divp_cmdq_wt')))
    env.cmdq = cmdq
    return env


def fill_divp_banks(env, pattern):
    for bank in DIVP_BANKS:
        for reg in range(0x80):
            env.riu_wr16(bank, reg, pattern)


def snap_divp_banks(env):
    out = {}
    for bank in DIVP_BANKS:
        for reg in range(0x80):
            out[(bank, reg)] = env.riu_rd16(bank, reg)
    return out


def pack_in(y=0x20000000, c=0x20100000, v=0x20200000, w=640, h=480,
            stride=1280, fmt=0, crop=(0, 0, 0, 0)):
    buf = bytearray(0x50)
    struct.pack_into('<QQQ', buf, 0x00, y, c, v)
    struct.pack_into('<HHH', buf, 0x1C, w, h, stride)
    struct.pack_into('<I', buf, 0x30, fmt)
    struct.pack_into('<HHHH', buf, 0x3C, *crop)
    return bytes(buf)


def pack_out(y=0x21000000, c=0x21100000, v=0x21200000, w=640, h=480,
             stride=1280, fmt=0):
    buf = bytearray(0x40)
    struct.pack_into('<QQQ', buf, 0x00, y, c, v)
    struct.pack_into('<HHH', buf, 0x1C, w, h, stride)
    struct.pack_into('<I', buf, 0x28, fmt)
    return bytes(buf)


def read_proc_file(env, fname):
    fops = next(f[3] for f in env.divp['proc_files'] if f[0] == fname)
    open_fn = env.ko.u32(fops + env.layout['PROC_OPEN'])
    fake_file = env.ko.alloc(bytes(128))
    env.call(open_fn, [0, fake_file])
    show_fn, priv = env.divp['single_open_show'][fake_file]
    env.divp['seq_buf'].clear()
    env.call(show_fn, [0x1000, priv])
    return ''.join(env.divp['seq_buf'])


def write_proc_file(env, fname, payload: bytes):
    fops = next(f[3] for f in env.divp['proc_files'] if f[0] == fname)
    wr_fn = env.ko.u32(fops + env.layout['PROC_WRITE'])
    buf = env.ko.alloc(payload + b'\0')
    ppos = env.ko.alloc(bytes(8))
    return s32(env.call(wr_fn, [0, buf, len(payload), ppos]))


def extract_hvsp_sram_taps(mmio_writes):
    """The filter SRAM entries the strobe latched, in order: [(idx, w0, w1, b4), ...]. A 121F:82 write with 0x0301
    latches the entry written since the last latch; one with no entry written since only opens the SRAM."""
    taps = []
    cur_idx = None
    cur = {}
    for va, sz, val in mmio_writes:
        off = va - RIU_VA
        bank, reg = off >> 9, (off & 0x1FF) >> 1
        if bank != 0x121F:
            continue
        if reg == 0x84:
            cur_idx = val & 0xFF
            cur = {}
        elif reg in (0x86, 0x87, 0x88):
            cur[reg] = val & (0xFF if reg == 0x88 else 0xFFFF)
        elif reg == 0x82 and (val & 0x0301) == 0x0301 and cur:
            taps.append((cur_idx, cur.get(0x86), cur.get(0x87), cur.get(0x88)))
            cur = {}
    return taps


def is_cmdq_mark(addr, val, mask):
    """The writes the engine acts on at once: the reset (1210:02), the starts (1210:26, 1225:02 bit 0 set,
    1226:00 bit 0 set) and the frame-done clear (1210:5E)."""
    if addr in (0x121002, 0x121026, 0x12105E):
        return True
    return addr in (0x122502, 0x122600) and mask & val & 1


def cmdq_effect(events):
    """What the engine acts on in a CMDQ event list: segments between the marks (is_cmdq_mark) and the waits, each
    {register: [(value, mask)]}; a write to a field the register's last write in the segment did not touch joins
    it. Between two marks the engine is stopped: the order of the setup writes is not seen."""
    segs, cur = [], {}

    def close(sep):
        segs.append((dict(sorted(cur.items())), sep))
        cur.clear()

    for ev in events:
        if ev[0] != 'wr':
            close(ev)
            continue
        _, addr, val, mask = ev
        if is_cmdq_mark(addr, val, mask):
            close(('wr', addr, val & mask, mask))
            continue
        h = cur.setdefault(addr, [])
        if h and not (h[-1][1] & mask):
            h[-1] = (h[-1][0] | (val & mask), h[-1][1] | mask)
        elif not h or h[-1] != (val & mask, mask):
            h.append((val & mask, mask))
    if cur:
        close(None)
    return segs


def fmt_bpp_caller(fmt):
    if fmt in (0, 4, 14, 15, 16):
        return 2
    if fmt in (1, 2):
        return 4
    return 1


def call_or_fault(env, fn, args):
    """The call's result, or 'fault' when it reads or writes unmapped memory (an oops on the camera)."""
    try:
        return s32(env.call(fn, args))
    except RuntimeError as e:
        if 'UC_ERR_' not in str(e) or 'UNMAPPED' not in str(e):
            raise
        return 'fault'


def info_stats(text):
    """(FinalChnId, {ChnId: FrameCnt}) of /proc/divp/info, and the text with those two fields masked."""
    lines = text.split('\n')
    dev = next(i for i, ln in enumerate(lines) if 'FinalChnId' in ln) + 1
    final = int(lines[dev].split()[0])
    lines[dev] = re.sub(r'\d+', '#', lines[dev], count=1)
    counts = {}
    i = next(i for i, ln in enumerate(lines) if 'FrameCnt' in ln) + 1
    while not lines[i].startswith('---'):
        cols = lines[i].split()
        counts[int(cols[0])] = int(cols[-1])
        lines[i] = re.sub(r'\d+( *)$', r'#\1', lines[i])
        i += 1
    return (final, counts), '\n'.join(lines)


def run_divp_suite(res, vendor_ko, ours_ko, tag='divp'):
    """Compare all 14 exported DIVP functions between vendor_ko and ours_ko."""
    def pair(**kw):
        ve = make_divp_env(vendor_ko, **kw)
        oe = make_divp_env(ours_ko, **kw)
        return ve, oe

    # 1. GetChipCapbility & CaptureTiming
    ve, oe = pair()
    vc, oc = ve.ko.alloc(bytes(4)), oe.ko.alloc(bytes(4))
    for dev in (0, 1, 2, -1):
        ve.ko.write(vc, struct.pack('<I', 0xDEAD))
        oe.ko.write(oc, struct.pack('<I', 0xDEAD))
        vr = s32(ve.call('MHAL_DIVP_GetChipCapbility', [dev & 0xFFFFFFFF, vc]))
        or_ = s32(oe.call('MHAL_DIVP_GetChipCapbility', [dev & 0xFFFFFFFF, oc]))
        if dev == 1:
            res.decided(f'{tag}:GetChipCapbility(dev=1)', WHY_DEV1, (vr, ve.ko.u32(vc)), (or_, oe.ko.u32(oc)),
                        (0, 7), (-1, 0xDEAD))
        else:
            res.eq(f'{tag}:GetChipCapbility(dev={dev})', (or_, oe.ko.u32(oc)), (vr, ve.ko.u32(vc)))
    res.eq(f'{tag}:GetChipCapbility(0, NULL)',
           s32(oe.call('MHAL_DIVP_GetChipCapbility', [0, 0])),
           s32(ve.call('MHAL_DIVP_GetChipCapbility', [0, 0])))
    ve.clear_trace(); oe.clear_trace()
    res.eq(f'{tag}:CaptureTiming',
           (s32(oe.call('MHAL_DIVP_CaptureTiming', [0, 0, 0, 0])), oe.mmio_writes),
           (s32(ve.call('MHAL_DIVP_CaptureTiming', [0, 0, 0, 0])), ve.mmio_writes))

    # 2. GetIrqNum (default DT and custom IRQ, before and after Init)
    why_irq = '0 when the number is obtained, an error without the node or the output pointer'
    for irq_val in (0x5F, 0x73):
        ve, oe = pair(dt={'sstar,dip': {'status': 'ok', 'interrupts': [irq_val], 'clocks': ['CLK_fclk1']}})
        vi, oi = ve.ko.alloc(struct.pack('<I', 0xDEAD)), oe.ko.alloc(struct.pack('<I', 0xDEAD))
        vr = s32(ve.call('MHAL_DIVP_GetIrqNum', [vi]))
        or_ = s32(oe.call('MHAL_DIVP_GetIrqNum', [oi]))
        v_got = (vr, ve.ko.u32(vi))
        res.decided(f'{tag}:GetIrqNum(irq={irq_val:#x}, pre-init)', why_irq, v_got,
                    (or_, oe.ko.u32(oi)), (-1,) + v_got[1:], (0,) + v_got[1:])
        ve.call('MHAL_DIVP_Init', [0])
        oe.call('MHAL_DIVP_Init', [0])
        ve.ko.write(vi, struct.pack('<I', 0xBEEF))
        oe.ko.write(oi, struct.pack('<I', 0xBEEF))
        vr2 = s32(ve.call('MHAL_DIVP_GetIrqNum', [vi]))
        or2 = s32(oe.call('MHAL_DIVP_GetIrqNum', [oi]))
        v_got = (vr2, ve.ko.u32(vi))
        res.decided(f'{tag}:GetIrqNum(irq={irq_val:#x}, post-init)', why_irq, v_got,
                    (or2, oe.ko.u32(oi)), (-1,) + v_got[1:], (0,) + v_got[1:])

    # No interrupt in the node: no number was obtained, both fail
    ve, oe = pair(dt={'sstar,dip': {'status': 'ok', 'interrupts': [], 'clocks': ['CLK_fclk1']}})
    vi, oi = ve.ko.alloc(struct.pack('<I', 0xDEAD)), oe.ko.alloc(struct.pack('<I', 0xDEAD))
    vr = s32(ve.call('MHAL_DIVP_GetIrqNum', [vi]))
    or_ = s32(oe.call('MHAL_DIVP_GetIrqNum', [oi]))
    res.eq(f'{tag}:GetIrqNum(no interrupt in node)', (or_, oe.ko.u32(oi)), (vr, ve.ko.u32(vi)))
    # Missing node and NULL output: the vendor faults, ours returns an error
    ve, oe = pair(dt={'sstar,dip': None})
    vi, oi = ve.ko.alloc(struct.pack('<I', 0xDEAD)), oe.ko.alloc(struct.pack('<I', 0xDEAD))
    res.decided(f'{tag}:GetIrqNum(missing DT node)', why_irq,
                call_or_fault(ve, 'MHAL_DIVP_GetIrqNum', [vi]),
                (call_or_fault(oe, 'MHAL_DIVP_GetIrqNum', [oi]), oe.ko.u32(oi)), 'fault', (-1, 0xDEAD))
    ve, oe = pair()
    res.decided(f'{tag}:GetIrqNum(NULL)', why_irq,
                call_or_fault(ve, 'MHAL_DIVP_GetIrqNum', [0]),
                call_or_fault(oe, 'MHAL_DIVP_GetIrqNum', [0]), 'fault', -1)

    # Invalid device id: the vendor hands the number to %s (the harness marks the pointer), ours prints it
    for fn in ('MHAL_DIVP_GetChipCapbility', 'MHAL_DIVP_DeInit'):
        for dev in (2, 7, 0xFFFFFFFF):
            ve, oe = pair()
            got = []
            for e, rx in ((ve, r'Dev Id <(.*)> not support'), (oe, r'invalid device (\S+)')):
                e.logs.clear()
                ret = s32(e.call(fn, [dev, e.ko.alloc(bytes(4))]))
                got.append((ret, re.findall(rx, ''.join(e.logs))))
            v_got, o_got = got
            res.decided(f'{tag}:{fn}({dev:#x}) message', 'a bad device number is printed as a number',
                        v_got, o_got, (v_got[0], [f'<bad:{dev:#x}>']), (v_got[0], [str(dev)]))

    # 3. Init / DeInit with 0xAAAA and 0x5555 pre-fill (verifies every RMW mask + 128 HVSP taps)
    for pat in (0xAAAA, 0x5555):
        ve, oe = pair()
        fill_divp_banks(ve, pat); fill_divp_banks(oe, pat)
        ve.clear_trace(); oe.clear_trace()
        res.eq(f'{tag}:Init(2) invalid',
               s32(oe.call('MHAL_DIVP_Init', [2])), s32(ve.call('MHAL_DIVP_Init', [2])))
        res.eq(f'{tag}:Init(0, pat={pat:#x}) ret',
               s32(oe.call('MHAL_DIVP_Init', [0])), s32(ve.call('MHAL_DIVP_Init', [0])))
        res.eq(f'{tag}:Init(0, pat={pat:#x}) final RIU', snap_divp_banks(oe), snap_divp_banks(ve))
        res.eq(f'{tag}:Init(0, pat={pat:#x}) 128 HVSP taps',
               extract_hvsp_sram_taps(oe.mmio_writes), extract_hvsp_sram_taps(ve.mmio_writes))
        res.eq(f'{tag}:Init(0, pat={pat:#x}) clk_ops', oe.clk_ops, ve.clk_ops)

        # Second Init uses cached DT node (no extra of_find_compatible_node)
        ve.divp['of_find_calls'].clear(); oe.divp['of_find_calls'].clear()
        ve.call('MHAL_DIVP_Init', [0]); oe.call('MHAL_DIVP_Init', [0])
        res.eq(f'{tag}:2nd Init DT cache', oe.divp['of_find_calls'], ve.divp['of_find_calls'])

        # DeInit invalid & valid
        res.eq(f'{tag}:DeInit(2) invalid',
               s32(oe.call('MHAL_DIVP_DeInit', [2])), s32(ve.call('MHAL_DIVP_DeInit', [2])))
        fill_divp_banks(ve, pat); fill_divp_banks(oe, pat)
        ve.clear_trace(); oe.clear_trace()
        res.eq(f'{tag}:DeInit(0, pat={pat:#x}) ret',
               s32(oe.call('MHAL_DIVP_DeInit', [0])), s32(ve.call('MHAL_DIVP_DeInit', [0])))
        res.eq(f'{tag}:DeInit(0, pat={pat:#x}) final RIU', snap_divp_banks(oe), snap_divp_banks(ve))
        res.eq(f'{tag}:DeInit(0, pat={pat:#x}) clk_ops', oe.clk_ops, ve.clk_ops)

        # Re-Init after DeInit re-queries DT
        ve.divp['of_find_calls'].clear(); oe.divp['of_find_calls'].clear()
        ve.call('MHAL_DIVP_Init', [0]); oe.call('MHAL_DIVP_Init', [0])
        res.eq(f'{tag}:re-Init after DeInit DT lookup',
               oe.divp['of_find_calls'], ve.divp['of_find_calls'])

    # Followed as stock: a negative forced DDA size is shown signed; a step beyond 32 bits is shown whole; sizes
    # run together in a 5-digit column; a channel destroyed twice leaves the open count at 0. Ours as before: a
    # stride of 0x8000 or more is an unsigned count (as stock divides it)
    for name, in_b, out_b, dda in [
        ('stride 0x8020', pack_in(w=640, h=480, stride=0x8020, fmt=0), pack_out(w=640, h=480, stride=1280), b'0 0\n'),
        ('step beyond 32 bits', pack_in(w=640, h=480, stride=1280), pack_out(w=640, h=2, stride=1280), b'0 65535\n'),
        ('negative DDA size', pack_in(w=640, h=480, stride=1280), pack_out(w=320, h=240, stride=640), b'-1 -1\n'),
    ]:
        ve, oe = pair()
        for e in (ve, oe):
            e.call('DRV_DIVP_PROC_Init'); e.call('MHAL_DIVP_Init', [0])
            pp = e.ko.alloc(bytes(4))
            e.call('MHAL_DIVP_CreateInstance', [0, 4096, 2160, 0, 0, 0, pp])
            e.ctx = e.ko.u32(pp)
            write_proc_file(e, 'ddaOutSize', dda)
            e.divp['cmdq_events'].clear()
            e.ret = s32(e.call('MHAL_DIVP_ProcessDramData', [e.ctx, e.ko.alloc(in_b), e.ko.alloc(out_b), e.cmdq]))
        res.eq(f'{tag}:stock {name}', (oe.ret, cmdq_effect(oe.divp['cmdq_events']), read_proc_file(oe, 'info'),
                                       read_proc_file(oe, 'ddaOutSize')),
               (ve.ret, cmdq_effect(ve.divp['cmdq_events']), read_proc_file(ve, 'info'),
                read_proc_file(ve, 'ddaOutSize')))
    vc, oc = ve.ctx, oe.ctx
    for e, c in ((ve, vc), (oe, oc)):
        e.clear_trace()
        e.got = [s32(e.call('MHAL_DIVP_DestroyInstance', [c])) for _ in range(2)]
    res.eq(f'{tag}:stock destroyed twice', (oe.got, snap_divp_banks(oe), read_proc_file(oe, 'info')),
           (ve.got, snap_divp_banks(ve), read_proc_file(ve, 'info')))

    why_clk = 'DIVP takes one enable per device and releases only what it took'
    # 4. Clocks: clkRateEn=1 with custom gDivpClk & custom round_rate, 0 clocks, 2 clocks
    for label, dt_clks, clk_val, rr_ret in [
        ('rateEn_custom', ['CLK_fclk1', 'CLK_aux'], 312000000, 320000000),
        ('zero_clocks', [], 432000000, 433000000),
    ]:
        ve, oe = pair(
            dt={'sstar,dip': {'status': 'ok', 'interrupts': [0x5F], 'clocks': dt_clks}},
            divp_clk=clk_val,
            round_rate_fn=lambda req, r=rr_ret: r,
        )
        for e in (ve, oe):
            e.call('DRV_DIVP_PROC_Init')
            write_proc_file(e, 'clkRateEn', b'1\n')
            e.clear_trace()
            e.divp['round_rate_calls'].clear()
            e.call('MHAL_DIVP_Init', [0])
        res.eq(f'{tag}:clk {label} round_rate args',
               oe.divp['round_rate_calls'], ve.divp['round_rate_calls'])
        res.eq(f'{tag}:clk {label} Init clk_ops', oe.clk_ops, ve.clk_ops)
        ve.clear_trace(); oe.clear_trace()
        ve.call('MHAL_DIVP_DeInit', [0]); oe.call('MHAL_DIVP_DeInit', [0])
        if len(dt_clks) > 1:
            own = [x for x in ve.clk_ops if x[1] == dt_clks[0]]
            res.check(f'{tag}:clk {label} vendor disables the clock it never took',
                      ('disable', dt_clks[1], -1) in ve.clk_ops, repr(ve.clk_ops))
            res.decided(f'{tag}:clk {label} DeInit clk_ops', why_clk, ve.clk_ops, oe.clk_ops,
                        own + [x for x in ve.clk_ops if x[1] != dt_clks[0]], own)
        else:
            res.eq(f'{tag}:clk {label} DeInit clk_ops', oe.clk_ops, ve.clk_ops)

    # 4b. Repeated and unpaired Init / DeInit: each device holds at most one enable and gives back only that
    def clk_steps(e, steps):
        out = []
        for fn, dev in steps:
            e.clear_trace()
            e.call('MHAL_DIVP_' + fn, [dev])
            out.append(list(e.clk_ops))
        return out

    def held(per_step):
        return [sum({'enable': 1, 'disable': -1}.get(x[0], 0) for ops in per_step[:i + 1] for x in ops)
                for i in range(len(per_step))]

    def no_on(ops):
        return [x for x in ops if x[0] not in ('prepare', 'enable')]

    def no_off(ops):
        return []

    for label, steps, changed, v_held, o_held in [
        ('Init Init DeInit', [('Init', 0), ('Init', 0), ('DeInit', 0)], {1: no_on}, [1, 2, 1], [1, 1, 0]),
        ('DeInit first', [('DeInit', 0), ('Init', 0)], {0: no_off}, [-1, 0], [0, 1]),
        ('Init DeInit DeInit', [('Init', 0), ('DeInit', 0), ('DeInit', 0)], {2: no_off}, [1, 0, -1], [1, 0, 0]),
        ('Init DeInit Init', [('Init', 0), ('DeInit', 0), ('Init', 0)], {}, [1, 0, 1], [1, 0, 1]),
    ]:
        ve, oe = pair()
        v_ops, o_ops = clk_steps(ve, steps), clk_steps(oe, steps)
        for i, (v, o) in enumerate(zip(v_ops, o_ops)):
            if i in changed:
                res.decided(f'{tag}:clk {label} step {i}', why_clk, v, o, v, changed[i](v))
            else:
                res.eq(f'{tag}:clk {label} step {i}', o, v)
        if changed:
            res.decided(f'{tag}:clk {label} enables held', why_clk, held(v_ops), held(o_ops), v_held, o_held)
        else:
            res.eq(f'{tag}:clk {label} enables held', held(o_ops), held(v_ops))

    two = [('Init', 0), ('Init', 1), ('DeInit', 1), ('DeInit', 0)]
    ve, oe = pair()
    v_ops, o_ops = clk_steps(ve, two), clk_steps(oe, two)
    res.decided(f'{tag}:clk two devices', WHY_DEV1, (v_ops, held(v_ops)), (o_ops, held(o_ops)),
                (v_ops, [1, 2, 1, 0]), ([v_ops[0], [], [], v_ops[3]], [1, 1, 1, 0]))

    # The rate is still set by every Init, also one that already holds the clock
    ve, oe = pair(divp_clk=312000000)
    for e in (ve, oe):
        e.call('DRV_DIVP_PROC_Init')
        write_proc_file(e, 'clkRateEn', b'1\n')
    v_ops, o_ops = clk_steps(ve, [('Init', 0)] * 2), clk_steps(oe, [('Init', 0)] * 2)
    res.eq(f'{tag}:clk 2nd Init round_rate args', oe.divp['round_rate_calls'], ve.divp['round_rate_calls'])
    res.decided(f'{tag}:clk 2nd Init with rate', why_clk, v_ops[1], o_ops[1], v_ops[1], no_on(v_ops[1]))
    res.check(f'{tag}:clk 2nd Init sets the rate', any(x[0] == 'set_rate' for x in o_ops[1]))

    # 5. CreateInstance / DestroyInstance (normal teardown, 34 slots + 35th overflow, slot reuse, NULL)
    ve, oe = pair()
    for e in (ve, oe):
        e.call('DRV_DIVP_PROC_Init')
        e.call('MHAL_DIVP_Init', [0])
    vpp, opp = ve.ko.alloc(bytes(4)), oe.ko.alloc(bytes(4))
    res.eq(f'{tag}:CreateInstance(dev=2)',
           s32(oe.call('MHAL_DIVP_CreateInstance', [2, 640, 480, 0, 0, 0, opp])),
           s32(ve.call('MHAL_DIVP_CreateInstance', [2, 640, 480, 0, 0, 0, vpp])))
    res.eq(f'{tag}:DestroyInstance(NULL)',
           s32(oe.call('MHAL_DIVP_DestroyInstance', [0])),
           s32(ve.call('MHAL_DIVP_DestroyInstance', [0])))

    # Create 2, destroy 1 (no HAL deinit), destroy last (triggers HAL deinit)
    vc_pair, oc_pair = [], []
    for i in range(2):
        res.eq(f'{tag}:Create #{i}',
               s32(oe.call('MHAL_DIVP_CreateInstance', [0, 1920, 1080, 0x1000, 0x2000, i, opp])),
               s32(ve.call('MHAL_DIVP_CreateInstance', [0, 1920, 1080, 0x1000, 0x2000, i, vpp])))
        vc_pair.append(ve.ko.u32(vpp)); oc_pair.append(oe.ko.u32(opp))
    fill_divp_banks(ve, 0xAAAA); fill_divp_banks(oe, 0xAAAA)
    ve.clear_trace(); oe.clear_trace()
    res.eq(f'{tag}:Destroy first of 2',
           (s32(oe.call('MHAL_DIVP_DestroyInstance', [oc_pair[0]])), list(oe.mmio_writes)),
           (s32(ve.call('MHAL_DIVP_DestroyInstance', [vc_pair[0]])), list(ve.mmio_writes)))
    res.eq(f'{tag}:Destroy last of 2',
           (s32(oe.call('MHAL_DIVP_DestroyInstance', [oc_pair[1]])), snap_divp_banks(oe)),
           (s32(ve.call('MHAL_DIVP_DestroyInstance', [vc_pair[1]])), snap_divp_banks(ve)))

    # Fill all 34 slots + 35th overflow + destroy slot 17 + reuse slot 17
    v_ctxs, o_ctxs = [], []
    for i in range(34):
        vr = s32(ve.call('MHAL_DIVP_CreateInstance', [0, 640, 480, 0, 0, i, vpp]))
        or_ = s32(oe.call('MHAL_DIVP_CreateInstance', [0, 640, 480, 0, 0, i, opp]))
        v_ctxs.append(ve.ko.u32(vpp)); o_ctxs.append(oe.ko.u32(opp))
        if or_ != vr:
            res.eq(f'{tag}:Create34 #{i}', or_, vr)
    res.eq(f'{tag}:Create34 all succeeded', len(o_ctxs), len(v_ctxs))
    res.eq(f'{tag}:Create 35th overflow',
           s32(oe.call('MHAL_DIVP_CreateInstance', [0, 640, 480, 0, 0, 34, opp])),
           s32(ve.call('MHAL_DIVP_CreateInstance', [0, 640, 480, 0, 0, 34, vpp])))
    res.eq(f'{tag}:Destroy slot 17',
           s32(oe.call('MHAL_DIVP_DestroyInstance', [o_ctxs[17]])),
           s32(ve.call('MHAL_DIVP_DestroyInstance', [v_ctxs[17]])))
    res.eq(f'{tag}:Recreate into slot 17',
           s32(oe.call('MHAL_DIVP_CreateInstance', [0, 640, 480, 0, 0, 99, opp])),
           s32(ve.call('MHAL_DIVP_CreateInstance', [0, 640, 480, 0, 0, 99, vpp])))
    res.eq(f'{tag}:info after 34-slot reuse',
           read_proc_file(oe, 'info'), read_proc_file(ve, 'info'))

    # 5b. A refused create (no free channel) does not count as an open: the last destroy still deinits the HAL
    def fill_and_destroy(e, refused):
        pp = e.ko.alloc(bytes(4))
        e.call('MHAL_DIVP_Init', [0])
        ctxs = []
        for i in range(34):
            e.call('MHAL_DIVP_CreateInstance', [0, 640, 480, 0, 0, i, pp])
            ctxs.append(e.ko.u32(pp))
        rets = [s32(e.call('MHAL_DIVP_CreateInstance', [0, 640, 480, 0, 0, 34, pp])) for _ in range(refused)]
        fill_divp_banks(e, 0xAAAA)
        before = snap_divp_banks(e)
        for c in ctxs:
            e.call('MHAL_DIVP_DestroyInstance', [c])
        return rets, before, snap_divp_banks(e)

    for refused in (1, 3):
        ve, oe = pair()
        ref, _ = pair()
        v_rets, v_before, v_after = fill_and_destroy(ve, refused)
        o_rets, _, o_after = fill_and_destroy(oe, refused)
        _, _, clean_after = fill_and_destroy(ref, 0)
        res.eq(f'{tag}:{refused} refused create(s) ret', o_rets, v_rets)
        res.check(f'{tag}:clean teardown writes the HAL deinit', clean_after != v_before)
        res.decided(f'{tag}:teardown after {refused} refused create(s)', 'only a create that gets a channel counts',
                    v_after, o_after, v_before, clean_after)

    # NULL arguments: the vendor faults, ours returns an error and touches nothing
    why_null = 'NULL checks kept'
    def null_pair():
        ve, oe = pair()
        got = []
        for e in (ve, oe):
            e.call('MHAL_DIVP_Init', [0])
            pp = e.ko.alloc(bytes(4))
            e.call('MHAL_DIVP_CreateInstance', [0, 640, 480, 0, 0, 0, pp])
            got.append((e, e.ko.u32(pp), e.ko.alloc(pack_in()), e.ko.alloc(pack_out()), e.cmdq))
        return got

    for label, fn, mk in [
        ('CreateInstance(NULL ctx_out)', 'CreateInstance', lambda c, i, o, q: [0, 640, 480, 0, 0, 0, 0]),
        ('SetAttr(TNR, NULL)', 'SetAttr', lambda c, i, o, q: [c, 0, 0]),
        ('SetAttr(DI, NULL)', 'SetAttr', lambda c, i, o, q: [c, 1, 0]),
        ('SetAttr(ROTATE, NULL)', 'SetAttr', lambda c, i, o, q: [c, 2, 0]),
        ('SetAttr(MIRROR, NULL)', 'SetAttr', lambda c, i, o, q: [c, 4, 0]),
        ('SetAttr(SRC, NULL)', 'SetAttr', lambda c, i, o, q: [c, 5, 0]),
        ('ProcessDramData(NULL ctx)', 'ProcessDramData', lambda c, i, o, q: [0, i, o, q]),
        ('ProcessDramData(NULL in)', 'ProcessDramData', lambda c, i, o, q: [c, 0, o, q]),
        ('ProcessDramData(NULL out)', 'ProcessDramData', lambda c, i, o, q: [c, i, 0, q]),
        ('WaitCmdQFrameDone(NULL)', 'WaitCmdQFrameDone', lambda c, i, o, q: [0, 0x11]),
    ]:
        got = []
        for e, *a in null_pair():
            e.clear_trace(); e.divp['cmdq_events'].clear()
            got.append((call_or_fault(e, 'MHAL_DIVP_' + fn, mk(*a)),
                        list(e.mmio_writes), list(e.divp['cmdq_events'])))
        res.decided(f'{tag}:{label}', why_null, got[0][0], got[1], 'fault', (-1, [], []))
    # CROP carries no value: both answer it without reading the pointer
    got = [call_or_fault(e, 'MHAL_DIVP_SetAttr', [c, 3, 0]) for e, c, *_ in null_pair()]
    res.eq(f'{tag}:SetAttr(CROP, NULL)', got[1], got[0])

    # 6. EnableFrameDoneIsr, CleanFrameDoneIsr, WaitCmdQFrameDone
    for pat in (0xAAAA, 0x5555):
        ve, oe = pair()
        fill_divp_banks(ve, pat); fill_divp_banks(oe, pat)
        ve.clear_trace(); oe.clear_trace()
        res.eq(f'{tag}:EnableFrameDoneIsr(1)',
               s32(oe.call('MHAL_DIVP_EnableFrameDoneIsr', [1])),
               s32(ve.call('MHAL_DIVP_EnableFrameDoneIsr', [1])))
        res.eq(f'{tag}:CleanFrameDoneIsr(pat={pat:#x}) ret',
               s32(oe.call('MHAL_DIVP_CleanFrameDoneIsr')),
               s32(ve.call('MHAL_DIVP_CleanFrameDoneIsr')))
        res.eq(f'{tag}:CleanFrameDoneIsr(pat={pat:#x}) RIU',
               snap_divp_banks(oe), snap_divp_banks(ve))

    ve, oe = pair()
    for ev in (0x10, 0x11, 0x12):
        for wret in (0, -1, 22):
            ve.divp['cmdq_wait_ret'] = wret; oe.divp['cmdq_wait_ret'] = wret
            ve.divp['cmdq_events'].clear(); oe.divp['cmdq_events'].clear()
            vr = s32(ve.call('MHAL_DIVP_WaitCmdQFrameDone', [ve.cmdq, ev]))
            or_ = s32(oe.call('MHAL_DIVP_WaitCmdQFrameDone', [oe.cmdq, ev]))
            name = f'{tag}:WaitCmdQFrameDone(ev={ev:#x},wret={wret})'
            v_got = (vr, list(ve.divp['cmdq_events']))
            o_got = (or_, list(oe.divp['cmdq_events']))
            if ev == 0x11 and wret:
                res.check(f'{name} vendor queued the wait and the clear',
                          [x[0] for x in v_got[1]] == ['wait', 'wr'], repr(v_got))
                res.decided(name, 'a refused wait is returned and the ISR clear is not queued',
                            v_got, o_got, (0,) + v_got[1:], (wret, v_got[1][:1]))
            else:
                res.eq(name, o_got, v_got)

    # 7. SetAttr (all types + ROTATE/MIRROR XOR state machine)
    ve, oe = pair()
    for e in (ve, oe):
        e.call('DRV_DIVP_PROC_Init')
        e.call('MHAL_DIVP_Init', [0])
    vpp, opp = ve.ko.alloc(bytes(4)), oe.ko.alloc(bytes(4))
    ve.call('MHAL_DIVP_CreateInstance', [0, 4096, 2160, 0, 0, 0, vpp])
    oe.call('MHAL_DIVP_CreateInstance', [0, 4096, 2160, 0, 0, 0, opp])
    vc, oc = ve.ko.u32(vpp), oe.ko.u32(opp)
    vp, op = ve.ko.alloc(bytes(16)), oe.ko.alloc(bytes(16))

    res.eq(f'{tag}:SetAttr(NULL)',
           s32(oe.call('MHAL_DIVP_SetAttr', [0, 0, op])),
           s32(ve.call('MHAL_DIVP_SetAttr', [0, 0, vp])))
    for attr_t, val in [(0, 0), (0, 1), (1, 0), (1, 1), (3, 0), (5, 2), (5, 0), (6, 0), (99, 0)]:
        ve.ko.write(vp, struct.pack('<I', val))
        oe.ko.write(op, struct.pack('<I', val))
        res.eq(f'{tag}:SetAttr(t={attr_t},v={val})',
               s32(oe.call('MHAL_DIVP_SetAttr', [oc, attr_t, op])),
               s32(ve.call('MHAL_DIVP_SetAttr', [vc, attr_t, vp])))

    def run_both_proc(v_e, o_e, v_c, o_c, in_b, out_b, use_cmdq=True):
        vip, vop = v_e.ko.alloc(in_b), v_e.ko.alloc(out_b)
        oip, oop = o_e.ko.alloc(in_b), o_e.ko.alloc(out_b)
        v_e.divp['cmdq_events'].clear(); o_e.divp['cmdq_events'].clear()
        v_e.clear_trace(); o_e.clear_trace()
        vr = s32(v_e.call('MHAL_DIVP_ProcessDramData', [v_c, vip, vop, v_e.cmdq if use_cmdq else 0]))
        or_ = s32(o_e.call('MHAL_DIVP_ProcessDramData', [o_c, oip, oop, o_e.cmdq if use_cmdq else 0]))
        return vr, or_

    # ROTATE <-> MIRROR sequences verified via ProcessDramData CMDQ & /proc/divp/info
    for sname, ops in [
        ('mir10_rot180_rot0', [(4, b'\x01\x00'), (2, 2), (2, 0)]),
        ('rot180_mir10_mir01', [(2, 2), (4, b'\x01\x00'), (4, b'\x00\x01')]),
        ('rot90_mir11_rot180', [(2, 1), (4, b'\x01\x01'), (2, 2)]),
        ('rot180_rot180_rot0', [(2, 2), (2, 2), (2, 0)]),
        ('mir20_rot180_rot0', [(4, b'\x02\x00'), (2, 2), (2, 0)]),
    ]:
        for t, val in ops:
            raw = val if isinstance(val, bytes) else struct.pack('<I', val)
            ve.ko.write(vp, raw); oe.ko.write(op, raw)
            vr = s32(ve.call('MHAL_DIVP_SetAttr', [vc, t, vp]))
            or_ = s32(oe.call('MHAL_DIVP_SetAttr', [oc, t, op]))
            res.eq(f'{tag}:SetAttr {sname} ({t},{val!r})', or_, vr)
        vr, or_ = run_both_proc(ve, oe, vc, oc, pack_in(), pack_out())
        res.eq(f'{tag}:SetAttr {sname} process', (or_, cmdq_effect(oe.divp['cmdq_events'])), (vr, cmdq_effect(ve.divp['cmdq_events'])))
        res.eq(f'{tag}:SetAttr {sname} info', read_proc_file(oe, 'info'), read_proc_file(ve, 'info'))
    # Reset mirror/rot to 0
    ve.ko.write(vp, b'\x00\x00'); oe.ko.write(op, b'\x00\x00')
    ve.call('MHAL_DIVP_SetAttr', [vc, 4, vp]); oe.call('MHAL_DIVP_SetAttr', [oc, 4, op])

    # 8. ProcessDramData: Direct RIU (0xAAAA & 0x5555) + CMDQ + ordering invariants
    for pat in (0xAAAA, 0x5555):
        ve, oe = pair()
        for e in (ve, oe):
            e.call('MHAL_DIVP_Init', [0])
            fill_divp_banks(e, pat)
            e.call('MHAL_DIVP_EnableFrameDoneIsr', [1])
        vpp, opp = ve.ko.alloc(bytes(4)), oe.ko.alloc(bytes(4))
        ve.call('MHAL_DIVP_CreateInstance', [0, 4096, 2160, 0, 0, 0, vpp])
        oe.call('MHAL_DIVP_CreateInstance', [0, 4096, 2160, 0, 0, 0, opp])
        vr, or_ = run_both_proc(ve, oe, ve.ko.u32(vpp), oe.ko.u32(opp),
            pack_in(y=0x20001000, c=0x20102000, w=640, h=480, stride=640, fmt=11),
            pack_out(y=0x21001000, c=0x21102000, w=320, h=240, stride=640, fmt=0),
            use_cmdq=False)
        res.eq(f'{tag}:Process direct RIU (pat={pat:#x}) ret', or_, vr)
        res.eq(f'{tag}:Process direct RIU (pat={pat:#x}) regs', snap_divp_banks(oe), snap_divp_banks(ve))

    # Shared env for exhaustive CMDQ matrix comparisons
    ve, oe = pair()
    for e in (ve, oe):
        e.call('DRV_DIVP_PROC_Init')
        e.call('MHAL_DIVP_Init', [0])
    vpp, opp = ve.ko.alloc(bytes(4)), oe.ko.alloc(bytes(4))
    ve.call('MHAL_DIVP_CreateInstance', [0, 8192, 8192, 0, 0, 0, vpp])
    oe.call('MHAL_DIVP_CreateInstance', [0, 8192, 8192, 0, 0, 0, opp])
    vc, oc = ve.ko.u32(vpp), oe.ko.u32(opp)
    vp, op = ve.ko.alloc(bytes(16)), oe.ko.alloc(bytes(16))

    # 8a. (irq_en, input_src) matrix + hardware reset/trigger ordering check
    for irq in (0, 1):
        ve.call('MHAL_DIVP_EnableFrameDoneIsr', [irq])
        oe.call('MHAL_DIVP_EnableFrameDoneIsr', [irq])
        for src in (0, 1, 2, 3):
            ve.ko.write(vp, struct.pack('<I', src)); oe.ko.write(op, struct.pack('<I', src))
            ve.call('MHAL_DIVP_SetAttr', [vc, 5, vp]); oe.call('MHAL_DIVP_SetAttr', [oc, 5, op])
            vr, or_ = run_both_proc(ve, oe, vc, oc, pack_in(), pack_out())
            res.eq(f'{tag}:Process irq={irq} src={src}',
                   (or_, cmdq_effect(oe.divp['cmdq_events'])), (vr, cmdq_effect(ve.divp['cmdq_events'])))
            # Verify hardware-dictated ordering: reset 1 -> 0 at start, trigger(s) at very end
            ev = oe.divp['cmdq_events']
            rst1 = next(i for i, x in enumerate(ev) if x == ('wr', 0x121002, 0x0010, 0x0010))
            rst0 = next(i for i, x in enumerate(ev) if x == ('wr', 0x121002, 0x0000, 0x0010))
            res.check(f'{tag}:Order irq={irq} src={src} reset-pulse & trigger-last',
                      rst1 < rst0 and (ev[-2:] == [('wr', 0x122502, 1, 1), ('wr', 0x121026, 1, 1)]
                                       if src == 0 else ev[-1] == ('wr', 0x122502, 1, 1)))
    ve.ko.write(vp, struct.pack('<I', 0)); oe.ko.write(op, struct.pack('<I', 0))
    ve.call('MHAL_DIVP_SetAttr', [vc, 5, vp]); oe.call('MHAL_DIVP_SetAttr', [oc, 5, op])

    # 8b. All 21 input and 21 output pixel formats
    for fmt in range(21):
        bpp = fmt_bpp_caller(fmt)
        vr, or_ = run_both_proc(ve, oe, vc, oc,
            pack_in(w=640, h=480, stride=640 * bpp, fmt=fmt),
            pack_out(w=640, h=480, stride=1280, fmt=0))
        res.eq(f'{tag}:Process in_fmt={fmt}',
               (or_, cmdq_effect(oe.divp['cmdq_events'])), (vr, cmdq_effect(ve.divp['cmdq_events'])))
        out_st = 640 if fmt == 19 else 640 * bpp
        vr, or_ = run_both_proc(ve, oe, vc, oc,
            pack_in(w=640, h=480, stride=1280, fmt=0),
            pack_out(w=640, h=480, stride=out_st, fmt=fmt))
        res.eq(f'{tag}:Process out_fmt={fmt}',
               (or_, cmdq_effect(oe.divp['cmdq_events'])), (vr, cmdq_effect(ve.divp['cmdq_events'])))

    # 8c. Rotation 90 & 270 across irq=0/1 and all 4 valid formats (0, 1, 4, 11)
    def replay_cmdq_regs(events, init_val):
        regs = {}
        for item in events:
            if item[0] == 'wr':
                _, addr, val, msk = item
                cur = regs.get(addr, init_val)
                regs[addr] = (cur & ~msk) | (val & msk)
        return regs

    for rot in (1, 3):
        ve.ko.write(vp, struct.pack('<I', rot)); oe.ko.write(op, struct.pack('<I', rot))
        ve.call('MHAL_DIVP_SetAttr', [vc, 2, vp]); oe.call('MHAL_DIVP_SetAttr', [oc, 2, op])
        for irq in (0, 1):
            ve.call('MHAL_DIVP_EnableFrameDoneIsr', [irq]); oe.call('MHAL_DIVP_EnableFrameDoneIsr', [irq])
            for fmt in (0, 1, 4, 11):
                bpp = fmt_bpp_caller(fmt)
                vr, or_ = run_both_proc(ve, oe, vc, oc,
                    pack_in(y=0x20001000, c=0x20102000, v=0x20203000, w=640, h=480, stride=640 * bpp, fmt=fmt),
                    pack_out(y=0x21001000, c=0x21102000, v=0x21203000, w=480, h=640, stride=480 * bpp, fmt=fmt))
                oe_ev, ve_ev = oe.divp['cmdq_events'], ve.divp['cmdq_events']
                res.eq(f'{tag}:Rotate rot={rot} irq={irq} fmt={fmt} ret+regs(AA/55)',
                       (or_, replay_cmdq_regs(oe_ev, 0xAAAA), replay_cmdq_regs(oe_ev, 0x5555)),
                       (vr, replay_cmdq_regs(ve_ev, 0xAAAA), replay_cmdq_regs(ve_ev, 0x5555)))
                rst1 = next(i for i, x in enumerate(oe_ev) if x == ('wr', 0x121002, 0x0010, 0x0010))
                rst0 = next(i for i, x in enumerate(oe_ev) if x == ('wr', 0x121002, 0x0000, 0x0010))
                res.check(f'{tag}:Rotate rot={rot} irq={irq} fmt={fmt} order(reset->cfg->1226:00)',
                          rst1 < rst0 and oe_ev[-1] == ('wr', 0x122600, 1, 1))
    ve.ko.write(vp, struct.pack('<I', 0)); oe.ko.write(op, struct.pack('<I', 0))
    ve.call('MHAL_DIVP_SetAttr', [vc, 2, vp]); oe.call('MHAL_DIVP_SetAttr', [oc, 2, op])

    # 8d. Mirror / Flip address arithmetic (aligned ow=32 vs unaligned ow=34, 4 formats)
    for fmt in (0, 1, 11, 19):
        bpp = fmt_bpp_caller(fmt)
        for ow in (32, 34):
            for h, v in ((0, 0), (1, 0), (0, 1), (1, 1)):
                ve.ko.write(vp, bytes([h, v])); oe.ko.write(op, bytes([h, v]))
                ve.call('MHAL_DIVP_SetAttr', [vc, 4, vp]); oe.call('MHAL_DIVP_SetAttr', [oc, 4, op])
                vr, or_ = run_both_proc(ve, oe, vc, oc,
                    pack_in(w=640, h=480, stride=1280, fmt=0),
                    pack_out(y=0x21000000, c=0x21100000, w=ow, h=20, stride=128 * bpp, fmt=fmt))
                res.eq(f'{tag}:Mirror fmt={fmt} ow={ow} H={h} V={v}',
                       (or_, cmdq_effect(oe.divp['cmdq_events'])), (vr, cmdq_effect(ve.divp['cmdq_events'])))
    ve.ko.write(vp, bytes([0, 0])); oe.ko.write(op, bytes([0, 0]))
    ve.call('MHAL_DIVP_SetAttr', [vc, 4, vp]); oe.call('MHAL_DIVP_SetAttr', [oc, 4, op])

    why_crop = 'a crop that is on has a size and lies inside the input, else the frame is refused'
    # 8e. Scaling, DDA refinement, HVSP filter threshold (exact 0x17fda8 & wide 2048px), crop, RDMA window
    for label, ifmt, iw, ih, ofmt, ow, oh, crop in [
        ('1to1', 0, 640, 480, 0, 640, 480, (0, 0, 0, 0)),
        ('upscale', 0, 640, 480, 0, 1920, 1080, (0, 0, 0, 0)),
        ('down_1.4x', 0, 640, 480, 0, 460, 344, (0, 0, 0, 0)),
        ('down_exact_thd', 0, 2624, 1024, 0, 1750, 1024, (0, 0, 0, 0)),
        ('down_above_thd_2048', 0, 2048, 1024, 0, 1364, 682, (0, 0, 0, 0)),
        ('down_above_thd_2064', 0, 2064, 1024, 0, 1376, 682, (0, 0, 0, 0)),
        ('down_2x_wide', 0, 3840, 2160, 0, 2560, 1440, (0, 0, 0, 0)),
        ('down_H_gt4x', 0, 1920, 480, 0, 320, 480, (0, 0, 0, 0)),
        ('down_V_gt4x', 0, 1920, 1080, 0, 1920, 200, (0, 0, 0, 0)),
        ('down_HV_gt4x_refine', 0, 3840, 2160, 0, 320, 180, (0, 0, 0, 0)),
        ('inW_gt4096_out3840', 0, 4224, 1080, 0, 3840, 1080, (0, 0, 0, 0)),
        ('inW_gt4096_out1920', 0, 4224, 1080, 0, 1920, 1080, (0, 0, 0, 0)),
        ('inW_gt4096_out2048', 0, 4224, 1080, 0, 2048, 1080, (0, 0, 0, 0)),
        ('crop_and_scale', 11, 1920, 1080, 0, 160, 90, (16, 8, 960, 540)),
        ('crop_x_nonzero_full', 0, 640, 480, 0, 640, 480, (16, 0, 640, 480)),
        ('crop_zero_full', 0, 640, 480, 0, 640, 480, (0, 0, 640, 480)),
        ('crop_x2_wh0', 0, 640, 480, 0, 640, 480, (2, 0, 0, 0)),
        ('rdma_odd_h_nv12', 11, 16, 3, 0, 16, 4, (0, 0, 0, 0)),
        ('rdma_even_h_nv12', 11, 16, 4, 0, 16, 4, (0, 0, 0, 0)),
        ('rdma_odd_h_yuyv', 0, 16, 3, 0, 16, 4, (0, 0, 0, 0)),
    ]:
        ibpp, obpp = fmt_bpp_caller(ifmt), fmt_bpp_caller(ofmt)
        ost = ((ow + 15) & ~15) * obpp
        vr, or_ = run_both_proc(ve, oe, vc, oc,
            pack_in(w=iw, h=ih, stride=iw * ibpp, fmt=ifmt, crop=crop),
            pack_out(w=ow, h=oh, stride=ost, fmt=ofmt))
        v_got = (vr, cmdq_effect(ve.divp['cmdq_events']))
        o_got = (or_, cmdq_effect(oe.divp['cmdq_events']))
        if label in ('crop_x_nonzero_full', 'crop_x2_wh0'):
            res.check(f'{tag}:Scale {label} vendor starts the frame', bool(v_got[1]))
            res.decided(f'{tag}:Scale {label}', why_crop, v_got, o_got, (0,) + v_got[1:], (0xFF, []))
        else:
            res.eq(f'{tag}:Scale {label}', o_got, v_got)

    # 8e2. Crop bounds on a 640x480 input: inside and the vendor's "no crop" forms as the vendor, the rest refused
    for crop, inside in [
        ((320, 240, 320, 240), True), ((0, 0, 640, 0), True), ((0, 0, 0, 480), True), ((0, 0, 0, 0), True),
        ((322, 240, 320, 240), False), ((320, 242, 320, 240), False), ((0, 0, 642, 240), False),
        ((0, 0, 320, 482), False), ((65534, 0, 4, 240), False), ((0, 0, 0, 240), False), ((0, 0, 320, 0), False),
        ((0, 2, 0, 480), False), ((2, 0, 320, 0), False), ((0, 2, 640, 480), False),
    ]:
        vr, or_ = run_both_proc(ve, oe, vc, oc,
            pack_in(w=640, h=480, stride=1280, crop=crop), pack_out(w=320, h=240, stride=640))
        v_got = (vr, cmdq_effect(ve.divp['cmdq_events']))
        o_got = (or_, cmdq_effect(oe.divp['cmdq_events']))
        if inside:
            res.check(f'{tag}:Crop {crop} accepted', v_got[0] == 0 and bool(v_got[1]), repr(v_got[0]))
            res.eq(f'{tag}:Crop {crop}', o_got, v_got)
        else:
            res.check(f'{tag}:Crop {crop} vendor starts the frame', bool(v_got[1]), repr(v_got[0]))
            res.decided(f'{tag}:Crop {crop}', why_crop, v_got, o_got, (0,) + v_got[1:], (0xFF, []))

    # 8f. ddaOutSize override & forceDipr skip
    for dda_txt in (b'320 0\n', b'0 240\n', b'320 240\n', b'0 0\n'):
        write_proc_file(ve, 'ddaOutSize', dda_txt)
        write_proc_file(oe, 'ddaOutSize', dda_txt)
        vr, or_ = run_both_proc(ve, oe, vc, oc, pack_in(), pack_out())
        res.eq(f'{tag}:ddaOutSize {dda_txt.strip().decode()}',
               (or_, cmdq_effect(oe.divp['cmdq_events'])), (vr, cmdq_effect(ve.divp['cmdq_events'])))

    # 8g. Exhaustive HAL_DIVP_CheckLimitation boundaries
    def chk_lim(label, *, src=0, rot=0, mir=(0, 0),
                iy=0x20000000, ic=0x20100000, iw=640, ih=480, istr=None, ifmt=0, crop=(0, 0, 0, 0),
                oy=0x21000000, oc_=0x21100000, ow=640, oh=480, ostr=None, ofmt=0):
        for e, c, p_ in ((ve, vc, vp), (oe, oc, op)):
            e.ko.write(p_, struct.pack('<I', src)); e.call('MHAL_DIVP_SetAttr', [c, 5, p_])
            e.ko.write(p_, struct.pack('<I', rot)); e.call('MHAL_DIVP_SetAttr', [c, 2, p_])
            e.ko.write(p_, bytes(mir)); e.call('MHAL_DIVP_SetAttr', [c, 4, p_])
        ibpp, obpp = fmt_bpp_caller(ifmt), fmt_bpp_caller(ofmt)
        vr, or_ = run_both_proc(ve, oe, vc, oc,
            pack_in(y=iy, c=ic, w=iw, h=ih, stride=(iw * ibpp if istr is None else istr), fmt=ifmt, crop=crop),
            pack_out(y=oy, c=oc_, w=ow, h=oh, stride=(ow * obpp if ostr is None else ostr), fmt=ofmt))
        # The writes before the trigger come in an order the hardware does not set (rotation writes its
        # address pairs in another order than stock): compared as the state they leave, as in 8c.
        oe_ev, ve_ev = oe.divp['cmdq_events'], ve.divp['cmdq_events']
        res.eq(f'{tag}:Lim {label}',
               (or_, cmdq_effect(oe_ev)),
               (vr, cmdq_effect(ve_ev)))

    for lbl, kw in [
        ('src4', {'src': 4}),
        ('inY_unalign_src0', {'iy': 0x20000004}),
        ('inY_unalign_src1', {'src': 1, 'iy': 0x20000004}),
        ('inC_unalign_nv12', {'ifmt': 11, 'ic': 0x20100004}),
        ('inC_unalign_nv12_src1', {'src': 1, 'ifmt': 11, 'ic': 0x20100004}),
        ('outY_unalign', {'oy': 0x21000004}),
        ('outC_unalign_nv12', {'ofmt': 11, 'oc_': 0x21100004}),
        ('outC_unalign_fmt19', {'ofmt': 19, 'oc_': 0x21100004, 'ostr': 640}),
        ('min_inW_14', {'iw': 14, 'istr': 32}),
        ('min_inH_1', {'iw': 16, 'ih': 1, 'ow': 16, 'oh': 2}),
        ('min_outW_14', {'iw': 16, 'ih': 2, 'ow': 14, 'oh': 2, 'ostr': 32}),
        ('min_outH_1', {'iw': 16, 'ih': 2, 'ow': 16, 'oh': 1}),
        ('min_inPitch_14_src0', {'iw': 16, 'ih': 16, 'istr': 28}),
        ('min_inPitch_14_src1', {'src': 1, 'iw': 16, 'ih': 16, 'istr': 28}),
        ('min_outPitch_14', {'iw': 16, 'ih': 16, 'ostr': 28}),
        ('max_nv12_inW_4224', {'ifmt': 11, 'iw': 4224, 'istr': 4224}),
        ('max_nv12_inW_4240', {'ifmt': 11, 'iw': 4240, 'istr': 4240}),
        ('max_nv12_cropW_4240', {'ifmt': 11, 'iw': 4224, 'istr': 4224, 'crop': (0, 0, 4240, 480)}),
        ('max_nv12_outW_4096', {'ofmt': 11, 'ow': 4096, 'ostr': 4096}),
        ('max_nv12_outW_4112', {'ofmt': 11, 'ow': 4112, 'ostr': 4112}),
        ('crop_odd_x', {'crop': (1, 0, 320, 240)}),
        ('crop_odd_y', {'crop': (0, 1, 320, 240)}),
        ('crop_odd_w', {'crop': (0, 0, 319, 240)}),
        ('crop_odd_h', {'crop': (0, 0, 320, 239)}),
        ('align_inW_24', {'iw': 24, 'istr': 64}),
        ('align_outW_17', {'ow': 17, 'ostr': 64}),
        ('align_outW_18', {'ow': 18, 'ostr': 64}),
        ('align_inPitch_24', {'iw': 16, 'istr': 48}),
        ('align_outPitch_24', {'ow': 16, 'ostr': 48}),
        ('align_fmt19_64', {'ofmt': 19, 'ow': 64, 'ostr': 64}),
        ('align_fmt19_128', {'ofmt': 19, 'ow': 64, 'ostr': 128}),
        ('scale_8192_2_ok', {'iw': 16, 'ih': 8192, 'ow': 16, 'oh': 2}),
        ('scale_8193_2_fail', {'iw': 16, 'ih': 8193, 'ow': 16, 'oh': 2}),
        ('scale_12288_3_ok', {'iw': 16, 'ih': 12288, 'ow': 16, 'oh': 3}),
        ('scale_12289_3_fail', {'iw': 16, 'ih': 12289, 'ow': 16, 'oh': 3}),
        ('rot1_crop_fail', {'rot': 1, 'iw': 640, 'ih': 480, 'ow': 480, 'oh': 640, 'crop': (0, 0, 320, 240)}),
        ('rot1_scale_fail', {'rot': 1, 'iw': 640, 'ih': 480, 'ow': 320, 'oh': 640}),
        ('rot1_mirH_fail', {'rot': 1, 'mir': (1, 0), 'iw': 640, 'ih': 480, 'ow': 480, 'oh': 640}),
        ('rot1_mirV_fail', {'rot': 1, 'mir': (0, 1), 'iw': 640, 'ih': 480, 'ow': 480, 'oh': 640}),
        ('rot1_fmt_mismatch', {'rot': 1, 'ifmt': 0, 'ofmt': 11, 'iw': 640, 'ih': 480, 'ow': 480, 'oh': 640}),
        ('rot1_src1_fail', {'rot': 1, 'src': 1, 'iw': 640, 'ih': 480, 'ow': 480, 'oh': 640}),
        ('rot1_inW_8192_ok', {'rot': 1, 'iw': 8192, 'ih': 16, 'ow': 16, 'oh': 8192}),
        ('rot1_inW_8194_fail', {'rot': 1, 'iw': 8194, 'ih': 16, 'ow': 16, 'oh': 8194}),
        ('rot1_inW_14_fail', {'rot': 1, 'iw': 14, 'ih': 16, 'istr': 32, 'ow': 16, 'oh': 14, 'ostr': 32}),
        ('rot1_odd_inW', {'rot': 1, 'iw': 17, 'ih': 16, 'istr': 32, 'ow': 16, 'oh': 17, 'ostr': 32}),
        ('rot1_yuyv_pitch24_ok', {'rot': 1, 'iw': 16, 'ih': 16, 'istr': 48, 'ow': 16, 'oh': 16, 'ostr': 48}),
        ('rot1_yuyv_pitch20_fail', {'rot': 1, 'iw': 16, 'ih': 16, 'istr': 40, 'ow': 16, 'oh': 16, 'ostr': 48}),
        ('rot1_argb_pitch20_ok', {'rot': 1, 'ifmt': 1, 'ofmt': 1, 'iw': 16, 'ih': 16, 'istr': 80, 'ow': 16, 'oh': 16, 'ostr': 80}),
        ('rot1_argb_pitch18_fail', {'rot': 1, 'ifmt': 1, 'ofmt': 1, 'iw': 16, 'ih': 16, 'istr': 72, 'ow': 16, 'oh': 16, 'ostr': 80}),
        ('rot1_nv12_pitch24_fail', {'rot': 1, 'ifmt': 11, 'ofmt': 11, 'iw': 16, 'ih': 16, 'istr': 24, 'ow': 16, 'oh': 16, 'ostr': 32}),
        ('rot1_nv12_pitch32_ok', {'rot': 1, 'ifmt': 11, 'ofmt': 11, 'iw': 16, 'ih': 16, 'istr': 32, 'ow': 16, 'oh': 16, 'ostr': 32}),
        ('rot1_nv21_fail', {'rot': 1, 'ifmt': 12, 'ofmt': 12, 'iw': 640, 'ih': 480, 'ow': 480, 'oh': 640}),
        ('rot1_uyvy_fail', {'rot': 1, 'ifmt': 14, 'ofmt': 14, 'iw': 640, 'ih': 480, 'ow': 480, 'oh': 640}),
        ('rot1_abgr_fail', {'rot': 1, 'ifmt': 2, 'ofmt': 2, 'iw': 640, 'ih': 480, 'ow': 480, 'oh': 640}),
    ]:
        chk_lim(lbl, **kw)

    # 9. /proc/divp/* lifecycle, exact shows, writes, forceDipr skip
    ve, oe = pair()
    for e in (ve, oe):
        e.call('DRV_DIVP_PROC_Init')
        e.call('DRV_DIVP_PROC_Init')  # idempotent
    res.eq(f'{tag}:proc dirs', [(n, p) for n, p, _ in oe.divp['proc_dirs']],
           [(n, p) for n, p, _ in ve.divp['proc_dirs']])
    why_proc = 'the owner may write; a command is taken whole or refused'
    v_modes = [(n, m) for n, m, _, _, _, _ in ve.divp['proc_files']]
    # the order the files are made in is not seen: compared as sets
    res.decided(f'{tag}:proc files+modes', why_proc,
                sorted(v_modes), sorted((n, m) for n, m, _, _, _, _ in oe.divp['proc_files']),
                sorted((n, 0o444) for n, _ in v_modes), sorted((n, m if n == 'info' else 0o644) for n, m in v_modes))

    for fn in ('dbglvl', 'info', 'forceDipr', 'ddaOutSize', 'clkRateEn'):
        res.eq(f'{tag}:proc {fn} initial show', read_proc_file(oe, fn), read_proc_file(ve, fn))

    # Writes both take: decimal, hex, empty, the longest length, a NUL inside
    fill_divp_banks(ve, 0xAAAA); fill_divp_banks(oe, 0xAAAA)
    for fn, pl in [
        ('dbglvl', b'3\n'), ('dbglvl', b'0x2\n'),
        ('dbglvl', b''), ('dbglvl', b'0x0001\n'), ('dbglvl', b'0\n'),
        ('forceDipr', b'1\n'), ('forceDipr', b'0\n'),
        ('ddaOutSize', b'320 240\n'), ('ddaOutSize', b'0x100 0x80\n'),
        ('ddaOutSize', b'0x0140 0x00f0\n'), ('ddaOutSize', b'0 0\n'),
        ('clkRateEn', b'1\n'), ('clkRateEn', b'0\n'),
        ('dbglvl', b'5\x007\n'), ('ddaOutSize', b'64 32\x00junk\n'), ('dbglvl', b'0\n'),
    ]:
        ve.clear_trace(); oe.clear_trace()
        vr = write_proc_file(ve, fn, pl)
        or_ = write_proc_file(oe, fn, pl)
        if b'\0' in pl:
            res.decided(f'{tag}:proc write {fn}({pl!r}) ret', why_proc, vr, or_, pl.index(0), len(pl))
        else:
            res.eq(f'{tag}:proc write {fn}({pl!r}) ret', or_, vr)
        res.eq(f'{tag}:proc show {fn} after {pl!r}', read_proc_file(oe, fn), read_proc_file(ve, fn))
        if fn == 'forceDipr':
            res.eq(f'{tag}:proc forceDipr({pl!r}) RIU', snap_divp_banks(oe), snap_divp_banks(ve))

    # Writes over the length the vendor cuts at: ours takes a command whole up to 31 bytes (`same` is the short
    # command that means the same, given to a vendor for what ours must end in), refuses (-EINVAL, nothing changes)
    # one that is longer or not a number (`same` None)
    for fn, pl, same in [
        ('dbglvl', b'bad\n', None), ('dbglvl', b'0x00002\n', b'0x2\n'), ('dbglvl', b'0x' + b'0' * 30 + b'1\n', None),
        ('forceDipr', b'12345678\n', b'78\n'), ('forceDipr', b'no\n', None),
        ('ddaOutSize', b'100\n', None), ('ddaOutSize', b'a b\n', None), ('ddaOutSize', b'0x00140 0x00f0\n', b'320 240\n'),
        ('ddaOutSize', b'1234567890123456\n', None),
        ('clkRateEn', b'12345678\n', b'78\n'), ('clkRateEn', b'on\n', None),
    ]:
        envs = [make_divp_env(vendor_ko), make_divp_env(vendor_ko), *pair()]   # cut ref, same ref, vendor, ours
        for e in envs:
            e.call('DRV_DIVP_PROC_Init')
            write_proc_file(e, fn, b'5 6\n' if fn == 'ddaOutSize' else b'0\n')
            fill_divp_banks(e, 0xAAAA)
        ref, ref_same, v_e, o_e = envs
        state = lambda e: (read_proc_file(e, fn), snap_divp_banks(e))
        before = state(v_e)
        res.eq(f'{tag}:proc refused {fn}({pl!r}) state before', state(o_e), before)
        cut = min(len(pl), 14 if fn == 'ddaOutSize' else 7)
        write_proc_file(ref, fn, pl[:cut])
        if same:
            write_proc_file(ref_same, fn, same)
        vr, or_ = write_proc_file(v_e, fn, pl), write_proc_file(o_e, fn, pl)
        res.decided(f'{tag}:proc write {fn}({pl!r})', why_proc, (vr,) + state(v_e), (or_,) + state(o_e),
                    (cut,) + state(ref), (len(pl),) + state(ref_same) if same else (-22,) + before)

    # forceDipr=1 skips _SetInputSrc during Init & Process
    write_proc_file(ve, 'forceDipr', b'1\n')
    write_proc_file(oe, 'forceDipr', b'1\n')
    fill_divp_banks(ve, 0xAAAA); fill_divp_banks(oe, 0xAAAA)
    ve.call('MHAL_DIVP_Init', [0]); oe.call('MHAL_DIVP_Init', [0])
    res.eq(f'{tag}:Init with forceDipr=1 RIU', snap_divp_banks(oe), snap_divp_banks(ve))
    vpp, opp = ve.ko.alloc(bytes(4)), oe.ko.alloc(bytes(4))
    ve.call('MHAL_DIVP_CreateInstance', [0, 4096, 2160, 0, 0, 0, vpp])
    oe.call('MHAL_DIVP_CreateInstance', [0, 4096, 2160, 0, 0, 0, opp])
    vc, oc = ve.ko.u32(vpp), oe.ko.u32(opp)
    vp, op = ve.ko.alloc(struct.pack('<I', 1)), oe.ko.alloc(struct.pack('<I', 1))
    ve.call('MHAL_DIVP_SetAttr', [vc, 5, vp]); oe.call('MHAL_DIVP_SetAttr', [oc, 5, op])
    vr, or_ = run_both_proc(ve, oe, vc, oc, pack_in(), pack_out())
    res.eq(f'{tag}:Process(src=1) with forceDipr=1',
           (or_, cmdq_effect(oe.divp['cmdq_events'])), (vr, cmdq_effect(ve.divp['cmdq_events'])))

    # Rich /proc/divp/info across multiple slots (direct + CMDQ, rot + crop + scale + mirror + tiled)
    write_proc_file(ve, 'forceDipr', b'0\n')
    write_proc_file(oe, 'forceDipr', b'0\n')
    ve.call('MHAL_DIVP_EnableFrameDoneIsr', [1]); oe.call('MHAL_DIVP_EnableFrameDoneIsr', [1])
    ve.call('MHAL_DIVP_CreateInstance', [0, 4096, 2160, 0, 0, 1, vpp])
    oe.call('MHAL_DIVP_CreateInstance', [0, 4096, 2160, 0, 0, 1, opp])
    vc1, oc1 = ve.ko.u32(vpp), oe.ko.u32(opp)
    ve.ko.write(vp, struct.pack('<I', 2)); oe.ko.write(op, struct.pack('<I', 2))
    ve.call('MHAL_DIVP_SetAttr', [vc1, 2, vp]); oe.call('MHAL_DIVP_SetAttr', [oc1, 2, op])
    run_both_proc(ve, oe, vc1, oc1,
        pack_in(y=0x20123450, c=0x20abcdef, w=3840, h=2160, stride=3840 * 4, fmt=1, crop=(100, 200, 3000, 1800)),
        pack_out(y=0x21123450, c=0x21abcde0, w=320, h=180, stride=384, fmt=19))
    ve.call('MHAL_DIVP_CleanFrameDoneIsr'); oe.call('MHAL_DIVP_CleanFrameDoneIsr')
    res.eq(f'{tag}:proc info rich', read_proc_file(oe, 'info'), read_proc_file(ve, 'info'))

    # A refused frame: the vendor counts it in /proc/divp/info, ours does not; dbglvl=7 exercises trace logs
    write_proc_file(ve, 'dbglvl', b'7\n'); write_proc_file(oe, 'dbglvl', b'7\n')
    ve.call('MHAL_DIVP_GetIrqNum', [ve.ko.alloc(bytes(4))])
    oe.call('MHAL_DIVP_GetIrqNum', [oe.ko.alloc(bytes(4))])
    ve.call('MHAL_DIVP_Init', [0]); oe.call('MHAL_DIVP_Init', [0])
    before, _ = info_stats(read_proc_file(ve, 'info'))
    res.eq(f'{tag}:stats before the refused frame', info_stats(read_proc_file(oe, 'info'))[0], before)
    slot = ve.ko.read(vc + 4, 1)[0]
    vr_f, or_f = run_both_proc(ve, oe, vc, oc,
        pack_in(), pack_out(y=0x21000004))       # an output address off the 16-byte grid
    res.eq(f'{tag}:failed CheckLim ret', or_f, vr_f)
    res.check(f'{tag}:failed CheckLim refused', vr_f == 0xFF, f'ret={vr_f}')
    (v_st, v_rest), (o_st, o_rest) = (info_stats(read_proc_file(e, 'info')) for e in (ve, oe))
    res.eq(f'{tag}:failed CheckLim info but the statistics', o_rest, v_rest)
    res.check(f'{tag}:refused frame is on another channel than the last', before[0] != slot)
    res.decided(f'{tag}:failed CheckLim FinalChnId & FrameCnt', 'the statistics count accepted frames only',
                v_st, o_st, (slot, {**before[1], slot: before[1][slot] + 1}), before)
    # Direct RIU with dbglvl=7
    vr_d, or_d = run_both_proc(ve, oe, vc, oc, pack_in(), pack_out(), use_cmdq=False)
    res.eq(f'{tag}:direct RIU with dbglvl=7 ret', or_d, vr_d)
    res.check(f'{tag}:dbglvl=7 emitted debug traces', len(oe.logs) > 0)
    write_proc_file(ve, 'dbglvl', b'0\n'); write_proc_file(oe, 'dbglvl', b'0\n')

    # DeInit (idempotent) + re-init
    for e in (ve, oe):
        e.call('DRV_DIVP_PROC_DeInit')
        e.call('DRV_DIVP_PROC_DeInit')
    # the files in any order, the directory after them
    removed = lambda e: (sorted(n for n, _ in e.divp['proc_removed'][:-1]), e.divp['proc_removed'][-1][0])
    res.eq(f'{tag}:proc DeInit removed', removed(oe), removed(ve))
    ve.call('DRV_DIVP_PROC_Init'); oe.call('DRV_DIVP_PROC_Init')
    res.eq(f'{tag}:proc re-Init count', len(oe.divp['proc_files']), len(ve.divp['proc_files']))

    run_log_cases(res, vendor_ko, ours_ko, tag)

    # 10. dev=1: the vendor's takes it and writes its record over the debug level and the DDA size; ours refuses it
    def dev1(e):
        e.call('DRV_DIVP_PROC_Init')
        p1 = e.ko.alloc(bytes(4))
        rcs = (s32(e.call('MHAL_DIVP_Init', [1])),
               s32(e.call('MHAL_DIVP_CreateInstance', [1, 640, 480, 0, 0, 0, p1])),
               s32(e.call('MHAL_DIVP_DeInit', [1])))
        return rcs + (read_proc_file(e, 'ddaOutSize'), read_proc_file(e, 'dbglvl')), e.ko.u32(p1)

    dda0 = 'Set DDA output size (default=0)\necho [width] [height]\nCurrent: 0 x 0\n'
    dbg0 = '0: disbale, 1: message 1, 2: register, 7: all\ndbglvl = 0x0000\n'
    v1, v_inst = dev1(make_divp_env(vendor_ko))
    o1, _ = dev1(make_divp_env(ours_ko))
    # the vendor's: record 1's open count in the debug level, its first channel pointer in the DDA width
    v_want = (0, 0, 0, dda0.replace('0 x 0', f'{v_inst} x 0'), dbg0.replace('0x0000', '0x0001'))
    res.decided(f'{tag}:dev=1 Init, CreateInstance, DeInit', WHY_DEV1, v1, o1, v_want, (-1, -1, -1, dda0, dbg0))


def run_log_cases(res, vendor_ko, ours_ko, tag):
    """Followed as stock: what the logs say and when, in our own words; the registers read before each write."""
    def both(fn, **kw):
        out = []
        for ko in (vendor_ko, ours_ko):
            e = make_divp_env(ko, **kw)
            e.call('DRV_DIVP_PROC_Init')
            out.append((e, fn(e)))
        return out

    def channel(e):
        e.call('MHAL_DIVP_Init', [0])
        pp = e.ko.alloc(bytes(4))
        e.call('MHAL_DIVP_CreateInstance', [0, 4096, 2160, 0, 0, 0, pp])
        return e.ko.u32(pp)

    # a refused frame: one line each time
    def refused(e):
        c = channel(e)
        e.logs.clear()
        for _ in range(2):
            e.call('MHAL_DIVP_ProcessDramData', [c, e.ko.alloc(pack_in()), e.ko.alloc(pack_out(y=0x21000004)), e.cmdq])
        return len(e.logs)
    (_, v), (_, o) = both(refused)
    res.eq(f'{tag}:stock log lines for two refused frames', o, v)

    # dbglvl 3 at Init: one SRAM entry logged per load step, no per-write log during the load, bit 1 kept after it
    def init_dbg(e):
        write_proc_file(e, 'dbglvl', b'3\n')
        e.logs.clear()
        e.call('MHAL_DIVP_Init', [0])
        return read_proc_file(e, 'dbglvl')
    (ve, v), (oe, o) = both(init_dbg)
    sram = lambda e: sum(1 for l in e.logs if l.startswith(('[VSP] Val12', '[HSP] Val12')) or 'filter sram' in l)
    def per_write(e):
        got = []
        for l in e.logs:
            m = re.search(r'riu -w 0x(\w+) 0x(\w+)', l) or re.search(r'mhal-divp: riu (\w+) <- (\w+)', l)
            if m:
                got.append((int(m[1], 16), int(m[2], 16)))
        return sorted(got)

    res.eq(f'{tag}:stock dbglvl 3 at Init: SRAM entries, writes logged, dbglvl after',
           (sram(oe), per_write(oe), o), (sram(ve), per_write(ve), v))
    res.check(f'{tag}:stock dbglvl 3 at Init logs all 128 SRAM entries', sram(oe) == 128, f'{sram(oe)}')

    # dbglvl 1 with clkRateEn 0: the clock rate is asked once, for the log
    def clk_log(e):
        write_proc_file(e, 'dbglvl', b'1\n')
        write_proc_file(e, 'clkRateEn', b'0\n')
        e.call('MHAL_DIVP_Init', [0])
        return e.divp['round_rate_calls']
    (_, v), (_, o) = both(clk_log)
    res.eq(f'{tag}:stock dbglvl 1 clkRateEn 0: clk_round_rate calls', o, v)

    # PROC Init / DeInit: a line when it makes or removes the files, none when there is nothing to do
    def proc_lines(e):
        e.logs.clear()
        got = []
        for fn in ('DRV_DIVP_PROC_DeInit', 'DRV_DIVP_PROC_DeInit', 'DRV_DIVP_PROC_Init', 'DRV_DIVP_PROC_Init'):
            n = len(e.logs)
            e.call(fn)
            got.append(len(e.logs) - n)
        return got
    (_, v), (_, o) = both(proc_lines)
    res.eq(f'{tag}:stock PROC DeInit, DeInit, Init, Init: log lines each', o, v)

    # one file not made: the files made are removed, the directory stays; a second Init makes all again
    def proc_fail(e):
        e.call('DRV_DIVP_PROC_DeInit')
        st = e.divp
        st['proc_dirs'].clear(); st['proc_files'].clear(); st['proc_removed'].clear()
        made = e.ko.h['proc_create_data']
        e.ko.h['proc_create_data'] = lambda m, a: 0 if m.cstr(a[0]) == b'forceDipr' else made(m, a)
        e.call('DRV_DIVP_PROC_Init')
        e.ko.h['proc_create_data'] = made
        # the files are made in another order: all made are removed, forceDipr is not among them
        first = sorted(n for n, *_ in st['proc_files']) == sorted(n for n, _ in st['proc_removed'])
        made_before = len(st['proc_files'])
        e.call('DRV_DIVP_PROC_Init')
        return first, [n for n, *_ in st['proc_dirs']], sorted(n for n, *_ in st['proc_files'][made_before:])
    (_, v), (_, o) = both(proc_fail)
    res.eq(f'{tag}:stock PROC Init with forceDipr refused, then again', o, v)

    # the moment a frame starts and its interrupt is cleared, under bit 1
    def moments(e):
        write_proc_file(e, 'dbglvl', b'2\n')
        c = channel(e)
        e.logs.clear()
        e.call('MHAL_DIVP_ProcessDramData', [c, e.ko.alloc(pack_in()), e.ko.alloc(pack_out()), e.cmdq])
        e.call('MHAL_DIVP_CleanFrameDoneIsr')
        got = []
        for l in e.logs:
            m = re.match(r'// \[(\d+)\](\w+)', l) or re.search(r'mhal-divp: (frame[\w -]*?) at \d+\.(\d+)', l)
            if m and m.re.pattern.startswith('//'):
                got.append(({'_HAL_DIVP_Trigger': 'start', 'HAL_DIVP_CleanFrameDoneIsr': 'clear'}[m[2]], int(m[1])))
            elif m:
                got.append(({'frame started': 'start', 'frame-done cleared': 'clear'}[m[1]], int(m[2])))
        return got
    (_, v), (_, o) = both(moments)
    res.eq(f'{tag}:stock dbglvl 2: the start and clear moments logged', o, v)
    res.check(f'{tag}:stock dbglvl 2 moments seen', v == [('start', 5000), ('clear', 5000)], f'{v}')

    # every register write reads the register first: the same registers read, Init and a direct frame
    def reads(e):
        e.clear_trace()
        c = channel(e)
        e.call('MHAL_DIVP_ProcessDramData', [c, e.ko.alloc(pack_in()), e.ko.alloc(pack_out()), 0])
        e.call('MHAL_DIVP_CleanFrameDoneIsr')
        return sorted({va - RIU_VA for va, _ in e.mmio_reads})
    (_, v), (_, o) = both(reads)
    res.eq(f'{tag}:stock registers read (Init, direct frame, clear)', o, v)


def main():
    ap = argparse.ArgumentParser(description='Compare microcam-mhal DIVP block against vendor mhal.ko')
    ap.add_argument('--vendor', default=DEF_VENDOR, help='vendor mhal.ko path')
    ap.add_argument('--ours', default=DEF_OURS, help='our full mhal.ko')
    ap.add_argument('-v', '--verbose', action='store_true')
    args = ap.parse_args()

    res = Runner(verbose=args.verbose)
    run_divp_suite(res, args.vendor, args.ours, tag='full-divp')

    print(f'\nSUMMARY: {res.passed} passed, {res.failed} failed')
    sys.exit(1 if res.failed else 0)


if __name__ == '__main__':
    main()

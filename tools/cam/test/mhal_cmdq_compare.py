#!/usr/bin/env python3
"""Compare microcam-mhal's CMDQ block against vendor mhal.ko under Unicorn.

Feeds identical calls, inputs, and initial RIU/DT/memory states to both compiled ARM
Thumb-2 modules via mhal_emu.py (koload.py) and compares all 21 exported CMDQ symbols,
the non-exported ISP entry point MHAL_CMDQ_GetSysCmdqServiceBufferDirectMode, all 23
hardware service vtable slots, all 10 MemScript vtable slots, all 7 /proc/cmdq/* files,
and the shared IRQ handler:
  - MHAL_CMDQ_GetCmdqHWNumber, GetFreeId, GetSpecificId, ReleaseId;
  - MHAL_CMDQ_InitCmdqMmapInfo, DeinitCmdqMmapInfo, GetSysCmdqService,
    ReleaseSysCmdqService (best-fit pool split/coalescing, tail-16B zeroing, MIU1 bit 31,
    global + per-engine RIU init/teardown, DT clk/IRQ);
  - All 23 HW vtable slots: CheckBufAvailable (pre-kick, post-kick, wrap, mid-wait
    progress, 151-retry timeout), WriteDummy/ReadDummy, WriteReg/Mask/Multi/MaskMulti,
    PollRegBits, PollRegBits_ByTime, CmdDelay (timeout factorization at 432/216/0 MHz),
    AddWaitEvent (all 16 table entries + 0x11 + 99 + unknown), ClearTriggerEvent,
    AbortCmdqBuffer, CmdqResetEngine, ReadStatusCmdq (all reg3d error opcodes),
    KickOffCmdq (odd/even pad, ring wrap, error-status abort), KickOffCmdqByTag,
    IsCmdqEmptyIdle (1-byte write), GetCurrentCmdqNumber, GetAppDummyRegAddr,
    SetWeight (engines 0..4), forceRIU=1 mode, Reg/DelCmdqIsrCallback + deferred IRQ;
  - DirectMode (Get/ReleaseSysCmdqServiceBufferDirectMode), HostControlSlave (odd/even
    pad, cache-line flush, 7 host commands), HostAddWaitSlaveIdle, DirectModeEarlyRun /
    GetEarlyRunStatus / DirectModeEarlyRunStop + handoff into GetSysCmdqService,
    DirectModeByteModeCmd;
  - MemScript (Create/DestoryMemoryScriptCmdq, GetMemCmdqBufAddr, DupMemScriptInfo,
    Begin/EndPartialUpdate, all 10 vtable slots, HW-slot cross-calls, KickOffMemScriptCmdq,
    32-context limit);
  - /proc/cmdq/{dbglvl,engdump,finalcmd,dumpcmd,irqevt,stat,dumpall} creation, exact
    seq_file output, write parsing + return lengths (incl. NUL/overlong), teardown.

usage: mhal_cmdq_compare.py [--vendor KO] [--ours KO] [-v]
  needs: uv run --with-requirements tools/cam/test/requirements.txt (the pinned unicorn, pyelftools).
  Exits 0 when all checks pass, 1 on any mismatch."""
import argparse
import hashlib
import os
import re
import struct
import sys

from unicorn import UC_ERR_READ_UNMAPPED, UC_ERR_WRITE_UNMAPPED, UcError
from unicorn.arm_const import UC_ARM_REG_LR

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
from mhal_emu import (  # noqa: E402
    MhalEmu, riu_va, s32,
)
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

SYSROOT = hostconf.get('MICROCAM_SYSROOT')
DEF_VENDOR = os.path.join(SYSROOT, 'miservice/modules/4.9.227/mhal.ko')
DEF_OURS = os.path.join(REPO, 'kmods/microcam-mhal/mhal.ko')
DEF_KSYMS = os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'kallsyms.txt')

CMDQ_BANKS = (0x1120, 0x1123, 0x1124, 0x1125, 0x1126, 0x1127, 0x1128, 0x1129)
ALL_BANKS = (0x1001, 0x1201) + CMDQ_BANKS
# Offsets in struct cq_iface (MHAL_CMDQ_CmdqInterface_t, 0x98 bytes)
OFF_CHECK_AVAIL = 0x0C
OFF_WRITE_DUMMY = 0x10
OFF_READ_DUMMY = 0x14
OFF_WRITE_MASK = 0x18
OFF_WRITE_MASK_MULTI = 0x1C
OFF_SCRIPT_MASK_MULTI = 0x20
OFF_WRITE_REG = 0x24
OFF_WRITE_MULTI = 0x28
OFF_POLL_BITS = 0x2C
OFF_ADD_WAIT = 0x30
OFF_ABORT_BUF = 0x34
OFF_RESET_ENG = 0x38
OFF_READ_STATUS = 0x3C
OFF_KICK_OFF = 0x40
OFF_CLEAR_TRIGGER = 0x44
OFF_IS_IDLE = 0x48
OFF_CTX = 0x4C
OFF_KICK_BY_TAG = 0x50
OFF_CMD_DELAY = 0x54
OFF_CUR_CMD_CNT = 0x58
OFF_POLL_BY_TIME = 0x5C
OFF_APP_DUMMY_ADDR = 0x60
OFF_SET_WEIGHT = 0x64
OFF_KICK_SCRIPT = 0x68
OFF_GET_CUR_POS = 0x6C
OFF_SCRIPT_ABORT = 0x70
OFF_SEEK_POS = 0x74
OFF_GET_USED_SIZE = 0x78
OFF_SCRIPT_WAIT = 0x7C
OFF_SCRIPT_POLL = 0x80
OFF_WRITE_SEQ = 0x84
OFF_WRITE_SEQ_MASK = 0x88
OFF_TYPE = 0x8C
OFF_REG_ISR_CB = 0x90
OFF_DEL_ISR_CB = 0x94

_CFMT_RE = re.compile(
    r'%(?P<flags>[-+#0 ]*)(?P<width>\d*|\*)(?:\.(?P<prec>\d*|\*))?'
    r'(?P<len>ll|l|hh|h|z)?(?P<spec>[diuxXpsSc%])'
)


def c_sprintf(ko, fmt_addr, reg_args):
    """ARM EABI printf formatter supporting left-align, zero-pad, and safe ptr reads."""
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


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        while True:
            chunk = f.read(65536)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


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

    def eq(self, name, got, want):
        if got == want:
            self.passed += 1
            if self.verbose:
                print(f'PASS {name}')
        else:
            self.failed += 1
            g_s, w_s = repr(got), repr(want)
            if len(g_s) > 320:
                g_s = g_s[:320] + '...'
            if len(w_s) > 320:
                w_s = w_s[:320] + '...'
            print(f'FAIL {name}:\n  ours  = {g_s}\n  stock = {w_s}')


def make_cmdq_env(ko_path, *, dt=None, clk_hz=None, map_early_phys=False):
    """Create a fresh Unicorn MhalEmu tailored for CMDQ testing."""
    st = {
        'proc_dirs': [],          # [(name, parent_ptr, ptr)]
        'proc_files': [],         # [(name, mode, parent_ptr, fops, data, ptr)]
        'proc_fail': set(),       # names proc_create_data refuses
        'proc_removed': [],       # [(name, parent_ptr)]
        'seq_buf': [],
        'single_open_show': {},
        'shared_irqs': {},        # irq -> [{'handler', 'thread_fn', 'flags', 'name', 'dev_id'}]
        'irq_events': [],         # [('req'|'free', irq, name, dev_id)]
        'flushes': [],            # [('pipe'|'mem', va, sz)]
        'dmem_allocs': [],        # [(name, sz, va, phys, miu)]
        'dmem_releases': [],      # [(va, sz)]
        'caches': {},             # cache_ptr -> elem_sz
        'err_cb_calls': [],       # [(eng_id, lr_even)]
        'time_sec': 100,
        'time_usec': 250000,
        'dmem_next_phys': 0x26000000,
    }

    def h_proc_mkdir(m, a):
        name = m.cstr(a[0]).decode('latin1') if a[0] else ''
        ptr = m.alloc(name.encode('latin1') + b'\0' + bytes(32))
        st['proc_dirs'].append((name, a[1], ptr))
        return ptr

    def h_proc_create_data(m, a):
        name = m.cstr(a[0]).decode('latin1') if a[0] else ''
        if name in st['proc_fail']:
            return 0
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

    def h_memdup_user_nul(m, a):
        return m.alloc(m.read(a[0], a[1]) + b'\0')

    def h_strim(m, a):
        text = m.cstr(a[0])
        start = len(text) - len(text.lstrip())
        end = len(text.rstrip())
        if start < len(text):
            m.write(a[0] + end, b'\0')
        return a[0] + start

    def h_strpbrk(m, a):
        accept = set(m.cstr(a[1]))
        index = next((i for i, b in enumerate(m.cstr(a[0])) if b in accept), None)
        return 0 if index is None else a[0] + index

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

    def h_req_threaded_irq(m, a):
        irq, handler, thread_fn, flags = a[0], a[1], a[2], a[3]
        name_p = m.stack_arg(0)
        dev_id = m.stack_arg(1)
        name = m.cstr(name_p).decode('latin1') if name_p else ''
        if st.get('irq_refuse'):
            return (-16) & 0xFFFFFFFF
        entry = {
            'handler': handler, 'thread_fn': thread_fn,
            'flags': flags, 'name': name, 'dev_id': dev_id,
        }
        st['shared_irqs'].setdefault(irq, []).append(entry)
        st['irq_events'].append(('req', irq, name, dev_id))
        env.irqs[irq] = entry
        return 0

    def h_camos_irq_req(m, a):
        irq, handler, name_p, dev_id = a[0], a[1], a[2], a[3]
        name = m.cstr(name_p).decode('latin1') if name_p else ''
        if st.get('irq_refuse'):
            return (-16) & 0xFFFFFFFF
        entry = {
            'handler': handler, 'thread_fn': 0,
            'flags': 0, 'name': name, 'dev_id': dev_id,
        }
        st['shared_irqs'].setdefault(irq, []).append(entry)
        st['irq_events'].append(('req', irq, name, dev_id))
        env.irqs[irq] = entry
        return 0

    def h_free_irq(m, a):
        irq, dev_id = a[0], a[1]
        lst = st['shared_irqs'].get(irq, [])
        st['shared_irqs'][irq] = [e for e in lst if e['dev_id'] != dev_id]
        st['irq_events'].append(('free', irq, '', dev_id))
        st['free_at'] = len(env.mmio_writes)
        if not st['shared_irqs'][irq]:
            env.irqs.pop(irq, None)
        return 0

    def h_pipe_flush(m, a):
        st['flushes'].append(('pipe', 0, 0))
        return 0

    def h_mem_flush(m, a):
        st['flushes'].append(('mem', a[0], a[1]))
        return 0

    def h_dmem_alloc(m, a):
        name = m.cstr(a[0]).decode('latin1') if a[0] else ''
        sz = a[1]
        va = m.alloc(bytes([st.get('dmem_fill', 0)]) * max(sz, 64))
        phys = st['dmem_next_phys']
        st['dmem_next_phys'] += ((max(sz, 64) + 0xFFF) & ~0xFFF)
        miu = phys - 0x20000000
        m.write(a[2], struct.pack('<I', va))
        m.write(a[3], struct.pack('<I', phys))
        m.write(m.stack_arg(0), struct.pack('<I', miu))
        st['dmem_allocs'].append((name, sz, va, phys, miu))
        return 0

    def h_dmem_release(m, a):
        st['dmem_releases'].append((a[0], a[1]))
        return 0

    def h_ccreate(m, a):
        st['caches'][a[0]] = a[2]
        m.write(a[0], struct.pack('<I', a[0]))
        return 0

    def h_calloc(m, a):
        return m.alloc(bytes(max(st['caches'].get(a[0], 64), 64)))

    def h_gettime(m, a):
        if a[0]:
            m.write(a[0], struct.pack('<II', st['time_sec'], st['time_usec']))
        return 0

    def h_err_cb(m, a):
        st['err_cb_calls'].append((s32(a[0]), m.u.reg_read(UC_ARM_REG_LR) & ~1))
        return 0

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
        'memdup_user_nul': h_memdup_user_nul,
        'strim': h_strim,
        'strpbrk': h_strpbrk,
        'kstrtouint': lambda m, a: env._kstrtoul(m, a),
        'sscanf': h_sscanf,
        'request_threaded_irq': h_req_threaded_irq,
        'CamOsIrqRequest': h_camos_irq_req,
        'free_irq': h_free_irq,
        'CamOsIrqFree': h_free_irq,
        'Chip_Flush_MIU_Pipe': h_pipe_flush,
        'CamOsMiuPipeFlush': h_pipe_flush,
        'CamOsMemFlush': h_mem_flush,
        'CamOsDirectMemAlloc': h_dmem_alloc,
        'CamOsDirectMemRelease': h_dmem_release,
        'CamOsDirectMemPhysToMiu': lambda m, a: (a[0] - 0x20000000) if a[0] >= 0x20000000 else a[0],
        'CamOsDirectMemMiuToPhys': lambda m, a: (a[0] + 0x20000000) & 0xFFFFFFFF,
        'CamOsMemPhysToMiu': lambda m, a: (a[0] - 0x20000000) if a[0] >= 0x20000000 else a[0],
        'CamOsMemMiuToPhys': lambda m, a: (a[0] + 0x20000000) & 0xFFFFFFFF,
        'CamOsMemCacheCreate': h_ccreate,
        'CamOsMemCacheAlloc': h_calloc,
        'CamOsMemCacheFree': lambda m, a: 0,
        'CamOsMemCacheDestroy': lambda m, a: 0,
        'CamOsGetTimeOfDay': h_gettime,
        'CamOsGetMonotonicTime': h_gettime,
        'do_gettimeofday': h_gettime,
        'CamOsPanic': lambda m, a: 0,
        'dump_stack': lambda m, a: 0,
        '__cmdq_err_cb': h_err_cb,
    }

    env = MhalEmu(ko_path, extra_handlers=extra_handlers, dt=dt)
    env.ko.h['CamOsPrintf'] = lambda m, a: (env.logs.append(c_sprintf(m, a[0], a[1:])), 0)[1]
    env.ko.h['printk'] = lambda m, a: (env.logs.append(c_sprintf(m, a[0], a[1:])), 0)[1]

    if clk_hz is not None:
        env.ko.h['clk_get_rate'] = lambda m, a: clk_hz
        env.ko.h['CamClkGetRate'] = lambda m, a: clk_hz

    if map_early_phys:
        env.ko.u.mem_map(0x25000000, 0x10000)

    env.cq = st
    env.err_cb_stub = env.ko.add_stub('__cmdq_err_cb')
    return env


def fire_shared_irq(env, irq):
    """Dispatch all registered handlers on a shared IRQ line (never auto-fired)."""
    handlers = list(env.cq['shared_irqs'].get(irq, ()))
    if not handlers:
        raise KeyError(f'no IRQ handler registered for irq {irq}')
    rets = []
    for info in handlers:
        r = env.call(info['handler'], [irq, info['dev_id']])
        if r == 2 and info['thread_fn']:
            r = env.call(info['thread_fn'], [irq, info['dev_id']])
        rets.append(r)
    return rets


def riu_image(writes):
    """The registers a run wrote and the value each was left with: a setup whose order is ours compares by this."""
    image = {}
    for va, _size, val in writes:
        image[va] = val
    return image


def snapshot_banks(env, banks=ALL_BANKS):
    """Return non-zero 16-bit registers across selected RIU banks."""
    snap = {}
    for b in banks:
        regs = {}
        for r in range(0x80):
            v = env.riu_rd16(b, r)
            if v:
                regs[r] = v
        if regs:
            snap[b] = regs
    return snap


def init_pool(env, miu_addr=0x05000000, size=0x4000, fill=0):
    buf_va = env.ko.alloc(bytes([fill]) * size)
    mm = env.ko.alloc(struct.pack('<BBBBIIIII', 0, 0, 0, 0, miu_addr, buf_va, size, 16, 0))
    ret = s32(env.call('MHAL_CMDQ_InitCmdqMmapInfo', [mm]))
    return ret, buf_va, miu_addr


def get_service(env, eng_id, size=0x400, align=16, force_riu=0):
    desc = env.ko.alloc(struct.pack('<IH', size, align))
    return env.call('MHAL_CMDQ_GetSysCmdqService', [eng_id, desc, force_riu])


def call_slot(env, ifc, off, args=()):
    fn = env.ko.u32(ifc + off)
    if not fn:
        raise RuntimeError(f'NULL vtable slot at +{off:#x}')
    return env.call(fn, [ifc] + list(args))


def read_proc_file(env, fname):
    fops = next(f for n, _, _, f, _, _ in reversed(env.cq['proc_files']) if n == fname)
    open_fn = env.ko.u32(fops + env.layout['PROC_OPEN'])
    fake_file = env.ko.alloc(bytes(128))
    env.call(open_fn, [0, fake_file])
    show_fn, show_priv = env.cq['single_open_show'][fake_file]
    env.cq['seq_buf'].clear()
    env.call(show_fn, [0x1000, show_priv])
    return ''.join(env.cq['seq_buf'])


def write_proc_file(env, fname, payload):
    fops = next(f for n, _, _, f, _, _ in reversed(env.cq['proc_files']) if n == fname)
    wr_fn = env.ko.u32(fops + env.layout['PROC_WRITE'])
    ubuf = env.ko.alloc(payload + b'\0')
    ppos = env.ko.alloc(bytes(8))
    return s32(env.call(wr_fn, [0, ubuf, len(payload), ppos]))


def normalize_proc_text(txt, pool_va):
    """Mask heap virtual addresses (which depend on module image size) in proc dumps."""
    hex_lo = f'{pool_va:08x}'
    txt = txt.replace(f'0x{hex_lo}', '0x<POOL_VA>')
    txt = txt.replace(f'0x{hex_lo.upper()}', '0x<POOL_VA>')
    # Also normalize slot virtual pointers inside Command[0xXXXXXXXX] in /proc/cmdq/stat
    def repl_cmd(m):
        addr = int(m.group(1), 16)
        if pool_va <= addr < pool_va + 0x10000:
            return f'Command[+0x{addr - pool_va:04x}]'
        return m.group(0)
    return re.sub(r'Command\[0x([0-9a-fA-F]{8})\]', repl_cmd, txt)


def cmdq_outcome(call):
    try:
        return call()
    except RuntimeError as exc:
        if isinstance(exc.__context__, UcError) and exc.__context__.errno in (
                UC_ERR_READ_UNMAPPED, UC_ERR_WRITE_UNMAPPED):
            return 'unmapped memory access'
        raise


def run_cmdq_suite(res, vendor_ko, ours_ko, *, tag='full-cmdq'):
    """Compare vendor mhal.ko against ours_ko across every CMDQ subsystem."""

    def pair(dt=None, clk_hz=None, map_early_phys=False):
        ve = make_cmdq_env(vendor_ko, dt=dt, clk_hz=clk_hz, map_early_phys=map_early_phys)
        oe = make_cmdq_env(ours_ko, dt=dt, clk_hz=clk_hz, map_early_phys=map_early_phys)
        return ve, oe

    # --- Group A: HW count & ID allocator ---
    ve, oe = pair()
    res.eq(f'{tag}:GetCmdqHWNumber',
           oe.call('MHAL_CMDQ_GetCmdqHWNumber'),
           ve.call('MHAL_CMDQ_GetCmdqHWNumber'))
    o_ids = [s32(oe.call('MHAL_CMDQ_GetFreeId')) for _ in range(10)]
    v_ids = [s32(ve.call('MHAL_CMDQ_GetFreeId')) for _ in range(10)]
    res.eq(f'{tag}:GetFreeId x10 (8 + 2 full)', o_ids, v_ids)
    oe.call('MHAL_CMDQ_ReleaseId', [3]); ve.call('MHAL_CMDQ_ReleaseId', [3])
    res.eq(f'{tag}:GetSpecificId(3) after release',
           s32(oe.call('MHAL_CMDQ_GetSpecificId', [3])),
           s32(ve.call('MHAL_CMDQ_GetSpecificId', [3])))
    res.eq(f'{tag}:GetSpecificId(3) busy',
           s32(oe.call('MHAL_CMDQ_GetSpecificId', [3])),
           s32(ve.call('MHAL_CMDQ_GetSpecificId', [3])))
    for bad in (-1, 8, 99):
        res.eq(f'{tag}:GetSpecificId({bad}) invalid',
               s32(oe.call('MHAL_CMDQ_GetSpecificId', [bad])),
               s32(ve.call('MHAL_CMDQ_GetSpecificId', [bad])))
        oe.call('MHAL_CMDQ_ReleaseId', [bad]); ve.call('MHAL_CMDQ_ReleaseId', [bad])
    oe.call('MHAL_CMDQ_ReleaseId', [5]); ve.call('MHAL_CMDQ_ReleaseId', [5])
    oe.call('MHAL_CMDQ_ReleaseId', [2]); ve.call('MHAL_CMDQ_ReleaseId', [2])
    res.eq(f'{tag}:GetFreeId picks lowest free (2, 5, -1)',
           [s32(oe.call('MHAL_CMDQ_GetFreeId')) for _ in range(3)],
           [s32(ve.call('MHAL_CMDQ_GetFreeId')) for _ in range(3)])

    # --- Group B: Pool mmap lifecycle, split/coalescing, MIU1, init/teardown ---
    ve, oe = pair()
    res.eq(f'{tag}:GetSysCmdqService before InitMmap',
           bool(get_service(oe, 0)), bool(get_service(ve, 0)))
    res.eq(f'{tag}:DeinitMmap before InitMmap',
           s32(oe.call('MHAL_CMDQ_DeinitCmdqMmapInfo')),
           s32(ve.call('MHAL_CMDQ_DeinitCmdqMmapInfo')))

    o_r, o_pva, _ = init_pool(oe, miu_addr=0x05000000, size=0x1000, fill=0xCC)
    v_r, v_pva, _ = init_pool(ve, miu_addr=0x05000000, size=0x1000, fill=0xCC)
    res.eq(f'{tag}:InitCmdqMmapInfo first', o_r, v_r)
    res.eq(f'{tag}:InitCmdqMmapInfo idempotent second',
           s32(oe.call('MHAL_CMDQ_InitCmdqMmapInfo',
                       [oe.ko.alloc(struct.pack('<BBBBIIIII', 0, 0, 0, 0, 0x05000000, o_pva, 0x1000, 16, 0))])),
           s32(ve.call('MHAL_CMDQ_InitCmdqMmapInfo',
                       [ve.ko.alloc(struct.pack('<BBBBIIIII', 0, 0, 0, 0, 0x05000000, v_pva, 0x1000, 16, 0))])))

    # Invalid IDs and align=0 / size=0 (vendor crashes on signed id < 0; tested in [ours-only])
    for bad_id in (8, 99):
        res.eq(f'{tag}:GetSysCmdqService bad id {bad_id}',
               bool(get_service(oe, bad_id)), bool(get_service(ve, bad_id)))
    for sz, al in ((0, 16), (0x100, 0)):
        ve2, oe2 = pair()
        init_pool(ve2); init_pool(oe2)
        res.eq(f'{tag}:GetSysCmdqService reject size={sz} align={al}',
               bool(get_service(oe2, 0, size=sz, align=al)),
               bool(get_service(ve2, 0, size=sz, align=al)))
    for sz, al in ((8, 16), (15, 16), (24, 16)):
        ve2, oe2 = pair()
        init_pool(ve2, fill=0xAA); init_pool(oe2, fill=0xAA)
        os2 = get_service(oe2, 0, size=sz, align=al)
        vs2 = get_service(ve2, 0, size=sz, align=al)
        res.eq(f'{tag}:GetSysCmdqService rounded size={sz} align={al} ok', bool(os2), bool(vs2))
        res.eq(f'{tag}:GetSysCmdqService rounded size={sz} reg04..09',
               [oe2.riu_rd16(0x1120, r) for r in range(4, 10)],
               [ve2.riu_rd16(0x1120, r) for r in range(4, 10)])

    # First service: exact RIU state, tail-16B zeroing, IRQ registration, proc creation
    oe.clear_trace(); ve.clear_trace()
    o_tail = oe.ko.read(o_pva + 0x3F0, 0x10)
    os0 = get_service(oe, 0, size=0x400, align=16)
    vs0 = get_service(ve, 0, size=0x400, align=16)
    res.check(f'{tag}:GetSysCmdqService(0) non-NULL', os0 != 0 and vs0 != 0)
    res.eq(f'{tag}:GetSysCmdqService(0) RIU bank state',
           snapshot_banks(oe), snapshot_banks(ve))
    def poll_timer_writes(env):
        addresses = {riu_va(0x1120, r) for r in (0x4A, 0x4B)}
        return [write for write in env.mmio_writes if write[0] in addresses]

    # decided: the timer's 0xFF covers the ratio's 0x0F, so reg 4a is written once with stock's value
    res.eq(f'{tag}:decided poll timer and ratio: one write of the same value',
           poll_timer_writes(oe), poll_timer_writes(ve)[-2:])
    # decided: the ring's last 16 bytes are not cleared; the engine never reads past the write pointer
    res.eq(f'{tag}:decided GetSysCmdqService(0) leaves the ring tail as it was',
           oe.ko.read(o_pva + 0x3F0, 0x10), o_tail)
    res.eq(f'{tag}:GetSysCmdqService(0) IRQ line & name',
           [(k, irq, nm) for k, irq, nm, _ in oe.cq['irq_events']],
           [(k, irq, nm) for k, irq, nm, _ in ve.cq['irq_events']])
    res.eq(f'{tag}:GetSysCmdqService(0) duplicate rejected',
           bool(get_service(oe, 0, size=0x200)), bool(get_service(ve, 0, size=0x200)))
    res.eq(f'{tag}:DeinitMmap refused while active',
           s32(oe.call('MHAL_CMDQ_DeinitCmdqMmapInfo')),
           s32(ve.call('MHAL_CMDQ_DeinitCmdqMmapInfo')))

    # Best-fit split & coalescing: 0=0x400, 1=0x200, 2=0x400, 3=0x200 (leaves 0x400)
    os1 = get_service(oe, 1, size=0x200); vs1 = get_service(ve, 1, size=0x200)
    os2 = get_service(oe, 2, size=0x400); vs2 = get_service(ve, 2, size=0x400)
    os3 = get_service(oe, 3, size=0x200); vs3 = get_service(ve, 3, size=0x200)
    res.check(f'{tag}:pool alloc 4 engines ok', all((os1, vs1, os2, vs2, os3, vs3)))
    # Release eng 0 (0x400) and eng 2 (0x400), then alloc eng 4 (0x200) -> best-fit
    oe.call('MHAL_CMDQ_ReleaseSysCmdqService', [0]); ve.call('MHAL_CMDQ_ReleaseSysCmdqService', [0])
    oe.call('MHAL_CMDQ_ReleaseSysCmdqService', [2]); ve.call('MHAL_CMDQ_ReleaseSysCmdqService', [2])
    os4 = get_service(oe, 4, size=0x200); vs4 = get_service(ve, 4, size=0x200)
    res.eq(f'{tag}:pool best-fit eng4 reg04..09',
           [oe.riu_rd16(CMDQ_BANKS[4], r) for r in range(4, 10)],
           [ve.riu_rd16(CMDQ_BANKS[4], r) for r in range(4, 10)])
    # Release eng 1 -> coalesces free chunks; release 3, 4 -> full 0x1000 coalesced!
    for eid in (1, 3, 4):
        oe.call('MHAL_CMDQ_ReleaseSysCmdqService', [eid])
        ve.call('MHAL_CMDQ_ReleaseSysCmdqService', [eid])
    os_big = get_service(oe, 5, size=0x1000); vs_big = get_service(ve, 5, size=0x1000)
    res.eq(f'{tag}:pool full coalesce alloc 0x1000 ok', bool(os_big), bool(vs_big))
    res.eq(f'{tag}:pool full coalesce eng5 reg04..09',
           [oe.riu_rd16(CMDQ_BANKS[5], r) for r in range(4, 10)],
           [ve.riu_rd16(CMDQ_BANKS[5], r) for r in range(4, 10)])
    oe.call('MHAL_CMDQ_ReleaseSysCmdqService', [5]); ve.call('MHAL_CMDQ_ReleaseSysCmdqService', [5])
    res.eq(f'{tag}:DeinitMmap succeeds after all released',
           s32(oe.call('MHAL_CMDQ_DeinitCmdqMmapInfo')),
           s32(ve.call('MHAL_CMDQ_DeinitCmdqMmapInfo')))

    # MIU1 bit 31 handling
    ve, oe = pair()
    init_pool(ve, miu_addr=0x85000000, size=0x1000)
    init_pool(oe, miu_addr=0x85000000, size=0x1000)
    os0 = get_service(oe, 0, size=0x400); vs0 = get_service(ve, 0, size=0x400)
    res.eq(f'{tag}:MIU1 bit31 reg10 & reg04..09',
           [oe.riu_rd16(0x1120, r) for r in (4, 5, 6, 7, 8, 9, 0x10)],
           [ve.riu_rd16(0x1120, r) for r in (4, 5, 6, 7, 8, 9, 0x10)])
    call_slot(oe, os0, OFF_WRITE_REG, [0x120004, 0x1234])
    call_slot(ve, vs0, OFF_WRITE_REG, [0x120004, 0x1234])
    call_slot(oe, os0, OFF_KICK_OFF)
    call_slot(ve, vs0, OFF_KICK_OFF)
    # Set hw read ptr (reg0a/0b) to start>>4 (0x00500000 without bit31)
    for e in (oe, ve):
        e.riu_wr16(0x1120, 0x0A, 0x0000); e.riu_wr16(0x1120, 0x0B, 0x0050)
    res.eq(f'{tag}:MIU1 CheckBufAvailable restores bit31',
           s32(call_slot(oe, os0, OFF_CHECK_AVAIL, [4])),
           s32(call_slot(ve, vs0, OFF_CHECK_AVAIL, [4])))

    # --- Group C: All 23 HW vtable slots & command encoding ---
    ve, oe = pair()
    _, v_pva, _ = init_pool(ve, size=0x2000)
    _, o_pva, _ = init_pool(oe, size=0x2000)
    vs0 = get_service(ve, 0, size=0x400)
    os0 = get_service(oe, 0, size=0x400)

    # Compare vtable layout (which slots are populated + type field)
    res.eq(f'{tag}:HW vtable populated slot mask',
           [o for o in range(0, 0x98, 4) if o != OFF_CTX and oe.ko.u32(os0 + o) != 0],
           [o for o in range(0, 0x98, 4) if o != OFF_CTX and ve.ko.u32(vs0 + o) != 0])
    res.eq(f'{tag}:HW vtable type', oe.ko.u32(os0 + OFF_TYPE), ve.ko.u32(vs0 + OFF_TYPE))

    # WriteReg, WriteMask (partial & 0xFFFF), WriteDummy, PollRegBits (eq=1/0)
    for e, s in ((ve, vs0), (oe, os0)):
        call_slot(e, s, OFF_WRITE_REG, [0x120010, 0xBEEF])
        call_slot(e, s, OFF_WRITE_MASK, [0x120012, 0x00A5, 0x00FF])
        call_slot(e, s, OFF_WRITE_MASK, [0x120014, 0x55AA, 0xFFFF])
        call_slot(e, s, OFF_WRITE_DUMMY, [0xCAFE])
        call_slot(e, s, OFF_POLL_BITS, [0x120016, 0x0004, 0x0004, 1])
        call_slot(e, s, OFF_POLL_BITS, [0x120018, 0x0008, 0x0018, 0])
    res.eq(f'{tag}:single-cmd batch cur_cmd_cnt',
           call_slot(oe, os0, OFF_CUR_CMD_CNT), call_slot(ve, vs0, OFF_CUR_CMD_CNT))
    res.eq(f'{tag}:single-cmd ring bytes including vendor full-write masks',
           oe.ko.read(o_pva, 48), ve.ko.read(v_pva, 48))

    # WriteRegCmdqMaskMulti & WriteRegCmdqMulti
    o_mm = oe.ko.alloc(struct.pack('<IHHIHH', 0x120020, 0x1111, 0x00FF, 0x120022, 0x2222, 0xFFFF))
    v_mm = ve.ko.alloc(struct.pack('<IHHIHH', 0x120020, 0x1111, 0x00FF, 0x120022, 0x2222, 0xFFFF))
    res.eq(f'{tag}:WriteRegCmdqMaskMulti ret',
           call_slot(oe, os0, OFF_WRITE_MASK_MULTI, [o_mm, 2]),
           call_slot(ve, vs0, OFF_WRITE_MASK_MULTI, [v_mm, 2]))
    o_wm = oe.ko.alloc(struct.pack('<IIII', 0x120024, 0x3333, 0x120026, 0x4444))
    v_wm = ve.ko.alloc(struct.pack('<IIII', 0x120024, 0x3333, 0x120026, 0x4444))
    res.eq(f'{tag}:WriteRegCmdqMulti ret',
           call_slot(oe, os0, OFF_WRITE_MULTI, [o_wm, 2]),
           call_slot(ve, vs0, OFF_WRITE_MULTI, [v_wm, 2]))
    res.eq(f'{tag}:multi-cmd ring bytes including vendor full-write masks',
           oe.ko.read(o_pva, 80), ve.ko.read(v_pva, 80))

    # ReadDummyRegCmdq & GetAppDummyRegAddr
    for e in (ve, oe):
        e.riu_wr16(0x1120, 0x78, 0x4321)
    o_du = oe.ko.alloc(bytes(4)); v_du = ve.ko.alloc(bytes(4))
    res.eq(f'{tag}:ReadDummy ret',
           s32(call_slot(oe, os0, OFF_READ_DUMMY, [o_du])),
           s32(call_slot(ve, vs0, OFF_READ_DUMMY, [v_du])))
    res.eq(f'{tag}:ReadDummy val', oe.ko.read(o_du, 2), ve.ko.read(v_du, 2))
    res.eq(f'{tag}:GetAppDummyRegAddr(0)',
           s32(call_slot(oe, os0, OFF_APP_DUMMY_ADDR)),
           s32(call_slot(ve, vs0, OFF_APP_DUMMY_ADDR)))

    # AbortCmdqBuffer rewinds write_miu to fire_miu
    res.eq(f'{tag}:AbortCmdqBuffer ret',
           s32(call_slot(oe, os0, OFF_ABORT_BUF)), s32(call_slot(ve, vs0, OFF_ABORT_BUF)))
    res.eq(f'{tag}:AbortCmdqBuffer cur_cmd_cnt == 0',
           call_slot(oe, os0, OFF_CUR_CMD_CNT), call_slot(ve, vs0, OFF_CUR_CMD_CNT))

    # AddWaitEventCmd (all 16 table entries + 0x11 + 99 + unknown 1234) & ClearTriggerEvent
    trig_events = (25, 30, 31, 32, 22, 21, 29, 33, 34, 7, 35, 36, 37, 38, 26, 1, 0x11, 99, 1234)
    ve_t, oe_t = pair()
    _, vp_t, _ = init_pool(ve_t, size=0x2000)
    _, op_t, _ = init_pool(oe_t, size=0x2000)
    vs_t = get_service(ve_t, 0, size=0x1000)
    os_t = get_service(oe_t, 0, size=0x1000)
    o_rets = [s32(call_slot(oe_t, os_t, OFF_ADD_WAIT, [ev])) for ev in trig_events]
    v_rets = [s32(call_slot(ve_t, vs_t, OFF_ADD_WAIT, [ev])) for ev in trig_events]
    res.eq(f'{tag}:AddWaitEvent rets (19 events)', o_rets, v_rets)
    res.eq(f'{tag}:ClearTriggerEvent ret',
           s32(call_slot(oe_t, os_t, OFF_CLEAR_TRIGGER)),
           s32(call_slot(ve_t, vs_t, OFF_CLEAR_TRIGGER)))
    total_bytes = (len(trig_events) * 5 + 4) * 8
    res.eq(f'{tag}:AddWaitEvent+ClearTrigger exact ring bytes ({total_bytes}B)',
           oe_t.ko.read(op_t, total_bytes), ve_t.ko.read(vp_t, total_bytes))

    # CmdDelay & PollRegBits_ByTime across 432MHz, 216MHz, and 0MHz (fallback to 432)
    for label, hz in (('432MHz', 432000000), ('216MHz', 216000000), ('0Hz-default', 0)):
        ve_d, oe_d = pair(clk_hz=hz)
        _, vp_d, _ = init_pool(ve_d, size=0x2000)
        _, op_d, _ = init_pool(oe_d, size=0x2000)
        vs_d = get_service(ve_d, 0, size=0x1000)
        os_d = get_service(oe_d, 0, size=0x1000)
        ns_cases = (0, 100, 10000, 500000, 12345678, 50000000, 0xFFFFFFFF)
        for ns in ns_cases:
            call_slot(oe_d, os_d, OFF_CMD_DELAY, [ns])
            call_slot(ve_d, vs_d, OFF_CMD_DELAY, [ns])
            call_slot(oe_d, os_d, OFF_POLL_BY_TIME, [0x120040, 0x0001, 0x0003, 1, ns])
            call_slot(ve_d, vs_d, OFF_POLL_BY_TIME, [0x120040, 0x0001, 0x0003, 1, ns])
            call_slot(oe_d, os_d, OFF_POLL_BY_TIME, [0x120042, 0x0002, 0x00FF, 0, ns])
            call_slot(ve_d, vs_d, OFF_POLL_BY_TIME, [0x120042, 0x0002, 0x00FF, 0, ns])
        nbytes = len(ns_cases) * (9 + 5 + 5) * 8
        res.eq(f'{tag}:CmdDelay+PollByTime ({label}) ring bytes ({nbytes}B)',
               oe_d.ko.read(op_d, nbytes), ve_d.ko.read(vp_d, nbytes))

    # KickOffCmdq (odd pad, even no-pad, wrap-around, error abort) & KickOffCmdqByTag
    ve_k, oe_k = pair()
    _, vp_k, _ = init_pool(ve_k, size=0x400)
    _, op_k, _ = init_pool(oe_k, size=0x400)
    vs_k = get_service(ve_k, 0, size=0x80)  # 16 cmd slots (end = start + 0x70)
    os_k = get_service(oe_k, 0, size=0x80)
    # Odd (3 cmds -> pads to 4)
    for i in range(3):
        call_slot(oe_k, os_k, OFF_WRITE_REG, [0x120000 + i * 2, 0x100 + i])
        call_slot(ve_k, vs_k, OFF_WRITE_REG, [0x120000 + i * 2, 0x100 + i])
    oe_k.clear_trace(); ve_k.clear_trace()
    oe_k.cq['flushes'].clear(); ve_k.cq['flushes'].clear()
    res.eq(f'{tag}:KickOff odd (3->4) ret',
           s32(call_slot(oe_k, os_k, OFF_KICK_OFF)),
           s32(call_slot(ve_k, vs_k, OFF_KICK_OFF)))
    res.eq(f'{tag}:KickOff odd ring bytes', oe_k.ko.read(op_k, 0x80), ve_k.ko.read(vp_k, 0x80))
    res.eq(f'{tag}:KickOff odd RIU writes', oe_k.mmio_writes, ve_k.mmio_writes)
    res.eq(f'{tag}:KickOff odd pipe flush', oe_k.cq['flushes'], ve_k.cq['flushes'])

    # Simulate hardware read pointer initialized at ring start before subsequent writes
    for e in (oe_k, ve_k):
        e.riu_wr16(0x1120, 0x0A, 0x0000); e.riu_wr16(0x1120, 0x0B, 0x0050)

    # Even (2 cmds -> no pad)
    for i in range(2):
        call_slot(oe_k, os_k, OFF_WRITE_REG, [0x120010 + i * 2, 0x200 + i])
        call_slot(ve_k, vs_k, OFF_WRITE_REG, [0x120010 + i * 2, 0x200 + i])
    res.eq(f'{tag}:KickOff even (2) ret',
           s32(call_slot(oe_k, os_k, OFF_KICK_OFF)),
           s32(call_slot(ve_k, vs_k, OFF_KICK_OFF)))

    # Advance hw read pointer to current fire_miu (0x05000030 -> >>4 = 0x00500003) before wrap
    for e in (oe_k, ve_k):
        e.riu_wr16(0x1120, 0x0A, 0x0003); e.riu_wr16(0x1120, 0x0B, 0x0050)

    # Wrap around ring (write 12 more cmds -> crosses 0x80 boundary back to 0x00)
    for i in range(12):
        call_slot(oe_k, os_k, OFF_WRITE_REG, [0x120030 + i * 2, 0x300 + i])
        call_slot(ve_k, vs_k, OFF_WRITE_REG, [0x120030 + i * 2, 0x300 + i])
    oe_k.clear_trace(); ve_k.clear_trace()
    res.eq(f'{tag}:KickOff wrap-around ret',
           s32(call_slot(oe_k, os_k, OFF_KICK_OFF)),
           s32(call_slot(ve_k, vs_k, OFF_KICK_OFF)))
    res.eq(f'{tag}:KickOff wrap-around ring bytes', oe_k.ko.read(op_k, 0x80), ve_k.ko.read(vp_k, 0x80))
    res.eq(f'{tag}:KickOff wrap-around RIU writes', oe_k.mmio_writes, ve_k.mmio_writes)

    # Advance hw read pointer to new fire_miu (0x05000010 -> >>4 = 0x00500001)
    for e in (oe_k, ve_k):
        e.riu_wr16(0x1120, 0x0A, 0x0001); e.riu_wr16(0x1120, 0x0B, 0x0050)

    # KickOffCmdqByTag calls CamOsMemFlush
    call_slot(oe_k, os_k, OFF_WRITE_REG, [0x120050, 0x7777])
    call_slot(ve_k, vs_k, OFF_WRITE_REG, [0x120050, 0x7777])
    oe_k.cq['flushes'].clear(); ve_k.cq['flushes'].clear()
    res.eq(f'{tag}:KickOffByTag ret',
           s32(call_slot(oe_k, os_k, OFF_KICK_BY_TAG, [0x42])),
           s32(call_slot(ve_k, vs_k, OFF_KICK_BY_TAG, [0x42])))
    res.eq(f'{tag}:KickOffByTag flush kind & size',
           [(k, sz) for k, _, sz in oe_k.cq['flushes']],
           [(k, sz) for k, _, sz in ve_k.cq['flushes']])

    # KickOff error-status abort: reg44=0x0100 with reg3d=0x00 does NOT abort; with reg3d=0x20 DOES abort
    for e in (oe_k, ve_k):
        e.riu_wr16(0x1120, 0x44, 0x0100)
        e.riu_wr16(0x1120, 0x3D, 0x00)
    call_slot(oe_k, os_k, OFF_WRITE_REG, [0x12005E, 0x8887])
    call_slot(ve_k, vs_k, OFF_WRITE_REG, [0x12005E, 0x8887])
    res.eq(f'{tag}:KickOff reg44=0x100 r3d=0x00 does not abort',
           s32(call_slot(oe_k, os_k, OFF_KICK_OFF)),
           s32(call_slot(ve_k, vs_k, OFF_KICK_OFF)))
    for e in (oe_k, ve_k):
        e.riu_wr16(0x1120, 0x44, 0x0100)
        e.riu_wr16(0x1120, 0x3D, 0x20)
    call_slot(oe_k, os_k, OFF_WRITE_REG, [0x120060, 0x8888])
    call_slot(ve_k, vs_k, OFF_WRITE_REG, [0x120060, 0x8888])
    oe_k.clear_trace(); ve_k.clear_trace()
    res.eq(f'{tag}:KickOff error-status abort ret',
           s32(call_slot(oe_k, os_k, OFF_KICK_OFF)),
           s32(call_slot(ve_k, vs_k, OFF_KICK_OFF)))
    res.eq(f'{tag}:KickOff error-status no RIU writes', oe_k.mmio_writes, ve_k.mmio_writes)
    for e in (oe_k, ve_k):
        e.riu_wr16(0x1120, 0x44, 0x0000)
        e.riu_wr16(0x1120, 0x3D, 0x00)

    # CheckBufAvailable: pre-kick, rd==wr, wr>rd, wr<rd (wrapped), mid-wait progress, timeout
    ve_c, oe_c = pair()
    init_pool(ve_c, size=0x400); init_pool(oe_c, size=0x400)
    vs_c = get_service(ve_c, 0, size=0x80)  # 16 slots
    os_c = get_service(oe_c, 0, size=0x80)
    # Pre-kick: put junk in reg0a/0b and verify pre-kick ignores it (no latch)
    for e in (ve_c, oe_c):
        e.riu_wr16(0x1120, 0x0A, 0x1234); e.riu_wr16(0x1120, 0x0B, 0x0050)
    call_slot(oe_c, os_c, OFF_WRITE_REG, [0x120000, 1])
    call_slot(ve_c, vs_c, OFF_WRITE_REG, [0x120000, 1])
    oe_c.clear_trace(); ve_c.clear_trace()
    res.eq(f'{tag}:CheckBufAvailable pre-kick',
           s32(call_slot(oe_c, os_c, OFF_CHECK_AVAIL, [4])),
           s32(call_slot(ve_c, vs_c, OFF_CHECK_AVAIL, [4])))
    res.eq(f'{tag}:CheckBufAvailable pre-kick no RIU latch', oe_c.mmio_writes, ve_c.mmio_writes)

    # Kick 4 cmds -> write_miu = start + 0x20
    for _ in range(3):
        call_slot(oe_c, os_c, OFF_WRITE_REG, [0x120000, 2])
        call_slot(ve_c, vs_c, OFF_WRITE_REG, [0x120000, 2])
    call_slot(oe_c, os_c, OFF_KICK_OFF); call_slot(ve_c, vs_c, OFF_KICK_OFF)
    for label, rd_s4 in (('rd==wr', 0x00500002), ('wr>rd', 0x00500000), ('wr<rd', 0x00500005)):
        for e in (ve_c, oe_c):
            e.riu_wr16(0x1120, 0x0A, rd_s4 & 0xFFFF)
            e.riu_wr16(0x1120, 0x0B, rd_s4 >> 16)
        res.eq(f'{tag}:CheckBufAvailable post-kick {label}',
               s32(call_slot(oe_c, os_c, OFF_CHECK_AVAIL, [2])),
               s32(call_slot(ve_c, vs_c, OFF_CHECK_AVAIL, [2])))

    # Mid-wait hardware progress: advance reg0a on 3rd reg03 latch write
    def attach_progress_hook(env):
        cnt = [0]
        def on_wr(e, addr, sz, val):
            if val & 0x0100:
                cnt[0] += 1
                if cnt[0] >= 3:
                    e.riu_wr16(0x1120, 0x0A, 0x0002)  # rd == wr -> 16 free
        env.on_mmio_write(riu_va(0x1120, 0x03), on_wr)

    for e in (ve_c, oe_c):
        e.riu_wr16(0x1120, 0x0A, 0x0003)  # wr < rd, (0x30 - 0x20)/8 = 2 free (< 10 needed)
        e.riu_wr16(0x1120, 0x0B, 0x0050)
        attach_progress_hook(e)
        e.clear_trace()
    res.eq(f'{tag}:CheckBufAvailable mid-wait progress ret',
           s32(call_slot(oe_c, os_c, OFF_CHECK_AVAIL, [10])),
           s32(call_slot(ve_c, vs_c, OFF_CHECK_AVAIL, [10])))
    res.eq(f'{tag}:CheckBufAvailable mid-wait sleep count',
           oe_c.sleeps, ve_c.sleeps)

    # Full timeout (151 x msleep(10) -> returns 0)
    ve_to, oe_to = pair()
    init_pool(ve_to, size=0x400); init_pool(oe_to, size=0x400)
    vs_to = get_service(ve_to, 0, size=0x80)
    os_to = get_service(oe_to, 0, size=0x80)
    call_slot(oe_to, os_to, OFF_WRITE_REG, [0x120000, 1])
    call_slot(ve_to, vs_to, OFF_WRITE_REG, [0x120000, 1])
    call_slot(oe_to, os_to, OFF_KICK_OFF); call_slot(ve_to, vs_to, OFF_KICK_OFF)
    for e in (ve_to, oe_to):
        e.riu_wr16(0x1120, 0x0A, 0x0002)  # 1 slot free, ask for 12
        e.riu_wr16(0x1120, 0x0B, 0x0050)
        e.clear_trace()
    res.eq(f'{tag}:CheckBufAvailable timeout ret',
           s32(call_slot(oe_to, os_to, OFF_CHECK_AVAIL, [12])),
           s32(call_slot(ve_to, vs_to, OFF_CHECK_AVAIL, [12])))
    res.eq(f'{tag}:CheckBufAvailable timeout sleeps', oe_to.sleeps, ve_to.sleeps)

    # CmdqResetEngine
    oe_c.clear_trace(); ve_c.clear_trace()
    res.eq(f'{tag}:CmdqResetEngine ret',
           s32(call_slot(oe_c, os_c, OFF_RESET_ENG)),
           s32(call_slot(ve_c, vs_c, OFF_RESET_ENG)))
    res.eq(f'{tag}:CmdqResetEngine RIU writes', oe_c.mmio_writes, ve_c.mmio_writes)
    oe_c.clear_trace(); ve_c.clear_trace()
    res.eq(f'{tag}:CheckBufAvailable after ResetEngine (pre-kick)',
           s32(call_slot(oe_c, os_c, OFF_CHECK_AVAIL, [4])),
           s32(call_slot(ve_c, vs_c, OFF_CHECK_AVAIL, [4])))
    res.eq(f'{tag}:CheckBufAvailable after ResetEngine no RIU latch',
           oe_c.mmio_writes, ve_c.mmio_writes)

    # ReadStatusCmdq (raw + bit8 with all reg3d opcodes) & IsCmdqEmptyIdle (1-byte write)
    o_st = oe_c.ko.alloc(bytes(4)); v_st = ve_c.ko.alloc(bytes(4))
    for r45, r3d in ((0x0800, 0), (0x0100, 0xB0), (0x0100, 0x30),
                     (0x0100, 0x20), (0x0100, 0x10), (0x0100, 0xFF), (0x0905, 0x20)):
        for e in (ve_c, oe_c):
            e.riu_wr16(0x1120, 0x45, r45); e.riu_wr16(0x1120, 0x3D, r3d)
        call_slot(oe_c, os_c, OFF_READ_STATUS, [o_st])
        call_slot(ve_c, vs_c, OFF_READ_STATUS, [v_st])
        res.eq(f'{tag}:ReadStatus r45={r45:#x} r3d={r3d:#x}',
               oe_c.ko.u32(o_st), ve_c.ko.u32(v_st))

    for r45 in (0x0000, 0x0800):
        for e in (ve_c, oe_c):
            e.riu_wr16(0x1120, 0x45, r45)
        o_idb = oe_c.ko.alloc(b'\xA5\xA5\xA5\xA5')
        v_idb = ve_c.ko.alloc(b'\xA5\xA5\xA5\xA5')
        call_slot(oe_c, os_c, OFF_IS_IDLE, [o_idb])
        call_slot(ve_c, vs_c, OFF_IS_IDLE, [v_idb])
        res.eq(f'{tag}:IsCmdqEmptyIdle r45={r45:#x} (1-byte write)',
               oe_c.ko.read(o_idb, 4), ve_c.ko.read(v_idb, 4))

    # SetWeight replaces the selected nibble and leaves adjacent bits intact.
    ve_w, oe_w = pair()
    init_pool(ve_w, size=0x2000); init_pool(oe_w, size=0x2000)
    v_svcs = [get_service(ve_w, i, size=0x200) for i in range(5)]
    o_svcs = [get_service(oe_w, i, size=0x200) for i in range(5)]
    oe_w.clear_trace(); ve_w.clear_trace()
    for env in (oe_w, ve_w):
        for reg in (0x51, 0x52):
            env.riu_wr16(0x1120, reg, 0xA0B0)
    for i, w in ((0, 5), (1, 10), (2, 3), (3, 12), (4, 7),
                 (0, 2), (1, 1), (2, 0), (3, 4)):
        res.eq(f'{tag}:SetWeight(eng={i}, w={w:#x}) ret',
               s32(call_slot(oe_w, o_svcs[i], OFF_SET_WEIGHT, [w])),
               s32(call_slot(ve_w, v_svcs[i], OFF_SET_WEIGHT, [w])))
    res.eq(f'{tag}:SetWeight enable bit',
           oe_w.riu_rd16(0x1120, 0x50), ve_w.riu_rd16(0x1120, 0x50))
    for side, env, expected in (('vendor', ve_w, [0xABB7, 0xACB3]),
                                ('ours', oe_w, [0xA1B2, 0xA4B0])):
        res.eq(f'{tag}:decided SetWeight lowers all four weights {side}',
               [env.riu_rd16(0x1120, r) for r in (0x51, 0x52)], expected)

    # forceRIU = 1: the Multi return counts queued commands (none).
    ve_f, oe_f = pair()
    init_pool(ve_f, size=0x1000); init_pool(oe_f, size=0x1000)
    vs_f = get_service(ve_f, 0, size=0x400, force_riu=1)
    os_f = get_service(oe_f, 0, size=0x400, force_riu=1)
    oe_f.clear_trace(); ve_f.clear_trace()
    res.eq(f'{tag}:forceRIU CheckBufAvailable',
           s32(call_slot(oe_f, os_f, OFF_CHECK_AVAIL, [77])),
           s32(call_slot(ve_f, vs_f, OFF_CHECK_AVAIL, [77])))
    call_slot(oe_f, os_f, OFF_WRITE_REG, [0x120004, 0x1234])
    call_slot(ve_f, vs_f, OFF_WRITE_REG, [0x120004, 0x1234])
    call_slot(oe_f, os_f, OFF_WRITE_MASK, [0x120004, 0x00AA, 0x00FF])
    call_slot(ve_f, vs_f, OFF_WRITE_MASK, [0x120004, 0x00AA, 0x00FF])
    o_fmm = oe_f.ko.alloc(struct.pack('<IHH', 0x120006, 0x0F0F, 0x0FFF))
    v_fmm = ve_f.ko.alloc(struct.pack('<IHH', 0x120006, 0x0F0F, 0x0FFF))
    queued = call_slot(ve_f, vs_f, OFF_WRITE_MASK_MULTI, [v_fmm, 1])
    res.eq(f'{tag}:forceRIU WriteMaskMulti stays as vendor',
           call_slot(oe_f, os_f, OFF_WRITE_MASK_MULTI, [o_fmm, 1]), queued)
    res.eq(f'{tag}:forceRIU WriteMaskMulti vendor queues zero commands', queued, 0)
    o_fwm = oe_f.ko.alloc(struct.pack('<II', 0x120008, 0x5678))
    v_fwm = ve_f.ko.alloc(struct.pack('<II', 0x120008, 0x5678))
    queued = call_slot(ve_f, vs_f, OFF_WRITE_MULTI, [v_fwm, 1])
    res.eq(f'{tag}:forceRIU WriteMulti stays as vendor',
           call_slot(oe_f, os_f, OFF_WRITE_MULTI, [o_fwm, 1]), queued)
    res.eq(f'{tag}:forceRIU WriteMulti vendor queues zero commands', queued, 0)
    call_slot(oe_f, os_f, OFF_WRITE_DUMMY, [0x9999])
    call_slot(ve_f, vs_f, OFF_WRITE_DUMMY, [0x9999])
    o_fi = oe_f.ko.alloc(b'\xAA\xAA'); v_fi = ve_f.ko.alloc(b'\xAA\xAA')
    call_slot(oe_f, os_f, OFF_IS_IDLE, [o_fi]); call_slot(ve_f, vs_f, OFF_IS_IDLE, [v_fi])
    res.eq(f'{tag}:forceRIU IsIdle', oe_f.ko.read(o_fi, 2), ve_f.ko.read(v_fi, 2))
    res.eq(f'{tag}:forceRIU no-op slots',
           [s32(call_slot(oe_f, os_f, OFF_POLL_BITS, [0x120000, 1, 1, 1])),
            s32(call_slot(oe_f, os_f, OFF_ADD_WAIT, [25])),
            s32(call_slot(oe_f, os_f, OFF_ABORT_BUF)),
            s32(call_slot(oe_f, os_f, OFF_RESET_ENG)),
            s32(call_slot(oe_f, os_f, OFF_KICK_OFF)),
            s32(call_slot(oe_f, os_f, OFF_CLEAR_TRIGGER)),
            s32(call_slot(oe_f, os_f, OFF_KICK_BY_TAG, [1])),
            s32(call_slot(oe_f, os_f, OFF_CMD_DELAY, [1000])),
            call_slot(oe_f, os_f, OFF_CUR_CMD_CNT),
            s32(call_slot(oe_f, os_f, OFF_POLL_BY_TIME, [0x120000, 1, 1, 1, 1000]))],
           [s32(call_slot(ve_f, vs_f, OFF_POLL_BITS, [0x120000, 1, 1, 1])),
            s32(call_slot(ve_f, vs_f, OFF_ADD_WAIT, [25])),
            s32(call_slot(ve_f, vs_f, OFF_ABORT_BUF)),
            s32(call_slot(ve_f, vs_f, OFF_RESET_ENG)),
            s32(call_slot(ve_f, vs_f, OFF_KICK_OFF)),
            s32(call_slot(ve_f, vs_f, OFF_CLEAR_TRIGGER)),
            s32(call_slot(ve_f, vs_f, OFF_KICK_BY_TAG, [1])),
            s32(call_slot(ve_f, vs_f, OFF_CMD_DELAY, [1000])),
            call_slot(ve_f, vs_f, OFF_CUR_CMD_CNT),
            s32(call_slot(ve_f, vs_f, OFF_POLL_BY_TIME, [0x120000, 1, 1, 1, 1000]))])
    res.eq(f'{tag}:forceRIU RIU writes', oe_f.mmio_writes, ve_f.mmio_writes)

    # RegCmdqIsrCallback / DelCmdqIsrCallback + deferred shared IRQ dispatch
    ve_i, oe_i = pair()
    init_pool(ve_i, size=0x1000); init_pool(oe_i, size=0x1000)
    vs_i0 = get_service(ve_i, 0, size=0x200); os_i0 = get_service(oe_i, 0, size=0x200)
    vs_i1 = get_service(ve_i, 1, size=0x200); os_i1 = get_service(oe_i, 1, size=0x200)
    res.eq(f'{tag}:RegIsrCallback(0) ret',
           s32(call_slot(oe_i, os_i0, OFF_REG_ISR_CB, [oe_i.err_cb_stub])),
           s32(call_slot(ve_i, vs_i0, OFF_REG_ISR_CB, [ve_i.err_cb_stub])))
    res.eq(f'{tag}:RegIsrCallback(1) ret',
           s32(call_slot(oe_i, os_i1, OFF_REG_ISR_CB, [oe_i.err_cb_stub])),
           s32(call_slot(ve_i, vs_i1, OFF_REG_ISR_CB, [ve_i.err_cb_stub])))
    # Deferred: callback NOT invoked before fire_shared_irq
    res.eq(f'{tag}:IRQ deferred before fire', oe_i.cq['err_cb_calls'], ve_i.cq['err_cb_calls'])
    # Fire IRQ 0x31 with error only on engine 1 (bank 0x1123)
    for e in (ve_i, oe_i):
        e.riu_wr16(0x1120, 0x44, 0x0000)
        e.riu_wr16(0x1123, 0x44, 0x0100)
        e.riu_wr16(0x1123, 0x3D, 0x30)  # poll-eq timeout
        e.riu_wr16(0x1123, 0x40, 0xABCD)
        e.clear_trace()
    fire_shared_irq(oe_i, 0x31); fire_shared_irq(ve_i, 0x31)
    res.eq(f'{tag}:IRQ err_cb engine ids fired',
           [eid for eid, _ in oe_i.cq['err_cb_calls']],
           [eid for eid, _ in ve_i.cq['err_cb_calls']])
    res.eq(f'{tag}:IRQ ack reg48 on eng1',
           oe_i.riu_rd16(0x1123, 0x48), ve_i.riu_rd16(0x1123, 0x48))
    # Delete callback on eng 1 -> next error IRQ does not invoke err_cb
    oe_i.cq['err_cb_calls'].clear(); ve_i.cq['err_cb_calls'].clear()
    res.eq(f'{tag}:DelIsrCallback(1) ret',
           s32(call_slot(oe_i, os_i1, OFF_DEL_ISR_CB)),
           s32(call_slot(ve_i, vs_i1, OFF_DEL_ISR_CB)))
    fire_shared_irq(oe_i, 0x31); fire_shared_irq(ve_i, 0x31)
    res.eq(f'{tag}:IRQ after DelIsrCallback no call',
           oe_i.cq['err_cb_calls'], ve_i.cq['err_cb_calls'])

    # --- Group D: DirectMode, Host/Slave, EarlyRun, ByteMode ---
    ve_dm, oe_dm = pair()
    res.eq(f'{tag}:DirectMode before InitMmap',
           bool(oe_dm.call('MHAL_CMDQ_GetSysCmdqServiceBufferDirectMode', [2, 0])),
           bool(ve_dm.call('MHAL_CMDQ_GetSysCmdqServiceBufferDirectMode', [2, 0])))
    _, vp_dm, _ = init_pool(ve_dm, size=0x1000)
    _, op_dm, _ = init_pool(oe_dm, size=0x1000)
    vs_host = get_service(ve_dm, 0, size=0x400)
    os_host = get_service(oe_dm, 0, size=0x400)
    oe_dm.clear_trace(); ve_dm.clear_trace()
    os_dm = oe_dm.call('MHAL_CMDQ_GetSysCmdqServiceBufferDirectMode', [2, 0])
    vs_dm = ve_dm.call('MHAL_CMDQ_GetSysCmdqServiceBufferDirectMode', [2, 0])
    res.eq(f'{tag}:DirectMode(2, 0) non-NULL', bool(os_dm), bool(vs_dm))
    res.eq(f'{tag}:DirectMode(2, 0) RIU bank state',
           snapshot_banks(oe_dm), snapshot_banks(ve_dm))

    # HostControlSlave (odd ncmds=3 and even ncmds=4 across identical cache-line offsets) & HostAddWaitSlaveIdle
    o_base = (oe_dm.ko.alloc(b'\xEE' * 0x400) + 63) & ~63
    v_base = (ve_dm.ko.alloc(b'\xEE' * 0x400) + 63) & ~63
    for off, ncmds in ((0, 3), (24, 3), (24, 4), (56, 4)):
        o_sb = o_base + off
        v_sb = v_base + off
        oe_dm.ko.write(o_sb, b'\xEE' * 0x80)
        ve_dm.ko.write(v_sb, b'\xEE' * 0x80)
        oe_dm.cq['flushes'].clear(); ve_dm.cq['flushes'].clear()
        res.eq(f'{tag}:HostControlSlave off={off} ncmds={ncmds} ret',
               s32(oe_dm.call('MHAL_CMDQ_HostControlSlave', [os_host, o_sb, 0x27000000, ncmds, 2])),
               s32(ve_dm.call('MHAL_CMDQ_HostControlSlave', [vs_host, v_sb, 0x27000000, ncmds, 2])))
        res.eq(f'{tag}:HostControlSlave off={off} ncmds={ncmds} slave pad bytes',
               oe_dm.ko.read(o_sb, 64), ve_dm.ko.read(v_sb, 64))
        res.eq(f'{tag}:HostControlSlave off={off} ncmds={ncmds} flush alignment/size',
               [(k, (va - o_sb) if k == 'mem' else va, sz) for k, va, sz in oe_dm.cq['flushes']],
               [(k, (va - v_sb) if k == 'mem' else va, sz) for k, va, sz in ve_dm.cq['flushes']])
    res.eq(f'{tag}:HostAddWaitSlaveIdle(2) ret',
           s32(oe_dm.call('MHAL_CMDQ_HostAddWaitSlaveIdle', [os_host, 2])),
           s32(ve_dm.call('MHAL_CMDQ_HostAddWaitSlaveIdle', [vs_host, 2])))
    # decided: the reset's clear of reg 31 bit 0 carries 0 where stock carries the masked-off 0xFFFE
    def reset_low_as_zero(ring):
        out = bytearray(ring)
        for at in range(0, len(out), 8):
            lo, hi = struct.unpack_from('<II', out, at)
            if hi >> 24 == 0x10 and (hi & 0x7F) == 0x31 and lo == 0xFFFEFFFE:
                struct.pack_into('<I', out, at, 0x0000FFFE)
        return bytes(out)
    res.eq(f'{tag}:decided HostControlSlave+WaitSlaveIdle host ring bytes (29 cmds)',
           oe_dm.ko.read(op_dm, 29 * 8), reset_low_as_zero(ve_dm.ko.read(vp_dm, 29 * 8)))

    oe_dm.clear_trace(); ve_dm.clear_trace()
    oe_dm.call('MHAL_CMDQ_ReleaseSysCmdqServiceBufferDirectMode', [2])
    ve_dm.call('MHAL_CMDQ_ReleaseSysCmdqServiceBufferDirectMode', [2])
    res.eq(f'{tag}:ReleaseDirectMode(2) RIU writes', oe_dm.mmio_writes, ve_dm.mmio_writes)

    # DirectModeEarlyRun, GetEarlyRunStatus, DirectModeEarlyRunStop, handoff into GetSysCmdqService
    ve_er, oe_er = pair(map_early_phys=True)
    # Size zero is covered by the decided error handling cases.
    for bad_sz in (8, 24):
        om = oe_er.ko.alloc(struct.pack('<BBBBIIIII', 0, 0, 0, 0, 0x05000000, 0x25000000, bad_sz, 16, 0))
        vm = ve_er.ko.alloc(struct.pack('<BBBBIIIII', 0, 0, 0, 0, 0x05000000, 0x25000000, bad_sz, 16, 0))
        res.eq(f'{tag}:DirectModeEarlyRun reject size={bad_sz}',
               s32(oe_er.call('MHAL_CMDQ_DirectModeEarlyRun', [0, om])),
               s32(ve_er.call('MHAL_CMDQ_DirectModeEarlyRun', [0, vm])))
    om_va = oe_er.ko.alloc(bytes(0x100))
    om = oe_er.ko.alloc(struct.pack('<BBBBIIIII', 0, 0, 0, 0, 0x05000000, om_va, 0x100, 16, 0))
    vm_va = ve_er.ko.alloc(bytes(0x100))
    vm = ve_er.ko.alloc(struct.pack('<BBBBIIIII', 0, 0, 0, 0, 0x05000000, vm_va, 0x100, 16, 0))
    oe_er.clear_trace(); ve_er.clear_trace()
    res.eq(f'{tag}:DirectModeEarlyRun(0) ret',
           s32(oe_er.call('MHAL_CMDQ_DirectModeEarlyRun', [0, om])),
           s32(ve_er.call('MHAL_CMDQ_DirectModeEarlyRun', [0, vm])))
    sentinel = ve_er.ko.read(0x250000F0, 16)
    res.check(f'{tag}:EarlyRun vendor writes completion sentinel', sentinel[:4] == b'\0\0\x5a\xa5')
    res.eq(f'{tag}:decided EarlyRun sentinel through kernel VA',
           oe_er.ko.read(om_va + 0xF0, 16), sentinel)
    res.eq(f'{tag}:decided EarlyRun leaves physical alias untouched',
           oe_er.ko.read(0x250000F0, 16), bytes(16))
    res.eq(f'{tag}:EarlyRun flushes each side through its write address',
           (oe_er.cq['flushes'][-1], ve_er.cq['flushes'][-1]),
           (('mem', om_va, 0x100), ('mem', 0x25000000, 0x100)))

    ve_nomap, oe_nomap = pair(map_early_phys=True)
    for env, expected in ((ve_nomap, 0), (oe_nomap, -1)):
        desc = env.ko.alloc(struct.pack('<BBBBIIIII', 0, 0, 0, 0,
                                        0x05000000, 0, 0x100, 16, 0))
        res.eq(f'{tag}:decided EarlyRun without kernel VA ({expected})',
               s32(env.call('MHAL_CMDQ_DirectModeEarlyRun', [0, desc])), expected)
    res.eq(f'{tag}:EarlyRun without kernel VA does not touch RIU',
           oe_nomap.mmio_writes, [])
    res.eq(f'{tag}:DirectModeEarlyRun RIU bank state',
           snapshot_banks(oe_er), snapshot_banks(ve_er))
    for r45 in (0x0000, 0x0800):
        oe_er.riu_wr16(0x1120, 0x45, r45); ve_er.riu_wr16(0x1120, 0x45, r45)
        res.eq(f'{tag}:GetEarlyRunStatus(0) r45={r45:#x}',
               oe_er.call('MHAL_CMDQ_GetEarlyRunStatus', [0]),
               ve_er.call('MHAL_CMDQ_GetEarlyRunStatus', [0]))
    res.eq(f'{tag}:GetEarlyRunStatus(3) inactive',
           oe_er.call('MHAL_CMDQ_GetEarlyRunStatus', [3]),
           ve_er.call('MHAL_CMDQ_GetEarlyRunStatus', [3]))
    res.eq(f'{tag}:GetEarlyRunStatus(9) out-of-range',
           oe_er.call('MHAL_CMDQ_GetEarlyRunStatus', [9]),
           ve_er.call('MHAL_CMDQ_GetEarlyRunStatus', [9]))

    # EarlyRunStop
    oe_er.clear_trace(); ve_er.clear_trace()
    res.eq(f'{tag}:DirectModeEarlyRunStop(0) ret',
           s32(oe_er.call('MHAL_CMDQ_DirectModeEarlyRunStop', [0])),
           s32(ve_er.call('MHAL_CMDQ_DirectModeEarlyRunStop', [0])))
    # decided: the trigger-bus clear writes reg 54 alone; stock's pair write also puts 0x0002 in reg 55
    r55 = riu_va(0x1120, 0x55)
    res.eq(f'{tag}:decided DirectModeEarlyRunStop RIU writes but reg 55',
           [w for w in oe_er.mmio_writes if w[0] != r55], [w for w in ve_er.mmio_writes if w[0] != r55])
    res.eq(f'{tag}:decided DirectModeEarlyRunStop keeps reg 55',
           {w[2] for w in oe_er.mmio_writes if w[0] == r55} <= {0}, True)
    oe_er.riu_wr16(0x1120, 0x45, 0x0000); ve_er.riu_wr16(0x1120, 0x45, 0x0000)
    res.eq(f'{tag}:GetEarlyRunStatus after Stop',
           oe_er.call('MHAL_CMDQ_GetEarlyRunStatus', [0]),
           ve_er.call('MHAL_CMDQ_GetEarlyRunStatus', [0]))

    # EarlyRun -> GetSysCmdqService waits for reg78 == 0xA55A
    ve_eh, oe_eh = pair(map_early_phys=True)
    om2_va = oe_eh.ko.alloc(bytes(0x100))
    om2 = oe_eh.ko.alloc(struct.pack('<BBBBIIIII', 0, 0, 0, 0, 0x05000000, om2_va, 0x100, 16, 0))
    vm2_va = ve_eh.ko.alloc(bytes(0x100))
    vm2 = ve_eh.ko.alloc(struct.pack('<BBBBIIIII', 0, 0, 0, 0, 0x05000000, vm2_va, 0x100, 16, 0))
    oe_eh.call('MHAL_CMDQ_DirectModeEarlyRun', [1, om2])
    ve_eh.call('MHAL_CMDQ_DirectModeEarlyRun', [1, vm2])
    init_pool(oe_eh); init_pool(ve_eh)
    def attach_early_done(env):
        n = [0]
        def on_rd(e, addr, sz):
            n[0] += 1
            if n[0] >= 4:
                e.riu_wr16(0x1123, 0x78, 0xA55A)
        env.on_mmio_read(riu_va(0x1123, 0x78), on_rd)
    attach_early_done(oe_eh); attach_early_done(ve_eh)
    oe_eh.clear_trace(); ve_eh.clear_trace()
    res.eq(f'{tag}:EarlyRun->GetSysCmdqService handoff ok',
           bool(get_service(oe_eh, 1, size=0x200)),
           bool(get_service(ve_eh, 1, size=0x200)))
    res.eq(f'{tag}:EarlyRun->GetSysCmdqService poll sleeps',
           oe_eh.sleeps, ve_eh.sleeps)
    res.eq(f'{tag}:EarlyRun->GetSysCmdqService register image', riu_image(oe_eh.mmio_writes),
           riu_image(ve_eh.mmio_writes))
    # the handoff happens once: the engine's next service does not wait for the early run again
    for e in (oe_eh, ve_eh):
        e.call('MHAL_CMDQ_ReleaseSysCmdqService', [1])
        e.riu_wr16(0x1123, 0x78, 0x0000)
        e.clear_trace()
    res.eq(f'{tag}:EarlyRun handoff once: next GetSysCmdqService',
           (bool(get_service(oe_eh, 1, size=0x200)), oe_eh.sleeps, riu_image(oe_eh.mmio_writes)),
           (bool(get_service(ve_eh, 1, size=0x200)), ve_eh.sleeps, riu_image(ve_eh.mmio_writes)))

    # a second service while the first is held: no setup of every engine again, only its own
    ve_2, oe_2 = pair()
    init_pool(ve_2); init_pool(oe_2)
    get_service(ve_2, 0, size=0x200); get_service(oe_2, 0, size=0x200)
    ve_2.clear_trace(); oe_2.clear_trace()
    res.eq(f'{tag}:GetSysCmdqService(2) while 0 is held: register image',
           (bool(get_service(oe_2, 2, size=0x200)), riu_image(oe_2.mmio_writes)),
           (bool(get_service(ve_2, 2, size=0x200)), riu_image(ve_2.mmio_writes)))

    # The engine layer as stock: a refused IRQ fails the service and leaves the engine free
    ve_q, oe_q = pair()
    init_pool(ve_q); init_pool(oe_q)
    # stock's MDrvCmdqInit frees the engine and answers NULL, which its GetSysCmdqService then writes through
    for e in (ve_q, oe_q):
        e.cq['irq_refuse'] = True
    try:
        get_service(ve_q, 1, size=0x200)
        stock_fault = False
    except RuntimeError:
        stock_fault = True
    res.check(f'{tag}:stock faults on a refused IRQ', stock_fault)
    res.eq(f'{tag}:refused IRQ fails GetSysCmdqService(1)', bool(get_service(oe_q, 1, size=0x200)), False)
    ve_q, _ = pair()
    init_pool(ve_q)
    for e in (ve_q, oe_q):
        e.cq['irq_refuse'] = False
    res.eq(f'{tag}:GetSysCmdqService(1) after the refused IRQ',
           bool(get_service(oe_q, 1, size=0x200)), bool(get_service(ve_q, 1, size=0x200)))
    # the IRQ acknowledges in reg 48 what it decoded, with every error kind when it is an error
    ack_regs = {riu_va(0x1123, r) for r in (0x48, 0x49)}
    for e in (ve_q, oe_q):
        e.riu_wr16(0x1123, 0x48, 0x0020); e.riu_wr16(0x1123, 0x3D, 0x0010); e.riu_wr16(0x1123, 0x44, 0x0108)
        e.clear_trace()
        fire_shared_irq(e, [irq for k, irq, *_ in e.cq['irq_events'] if k == 'req'][-1])
    res.eq(f'{tag}:IRQ acknowledge writes',
           [w for w in oe_q.mmio_writes if w[0] in ack_regs], [w for w in ve_q.mmio_writes if w[0] in ack_regs])
    # the command engine 1 stopped on is read through engine 0's debug port
    dbg_regs = {riu_va(b, r) for b in (0x1120, 0x1123) for r in range(0x3E, 0x44)}
    for e in (ve_q, oe_q):
        e.clear_trace()
        read_proc_file(e, 'finalcmd')
    res.eq(f'{tag}:finalcmd debug-port writes for engine 1',
           [w for w in oe_q.mmio_writes if w[0] in dbg_regs], [w for w in ve_q.mmio_writes if w[0] in dbg_regs])
    # release frees the IRQ before it stops the engine
    for e in (ve_q, oe_q):
        e.clear_trace()
        e.call('MHAL_CMDQ_ReleaseSysCmdqService', [1])
    res.eq(f'{tag}:ReleaseSysCmdqService(1) writes before free_irq',
           oe_q.mmio_writes[:oe_q.cq['free_at']], ve_q.mmio_writes[:ve_q.cq['free_at']])
    # a wait on several trigger bits is named by its highest, as stock's crash analysis does
    oe_q.logs.clear()
    oe_q.call('cq_proc_dump_cmd_printk', [0x0000FFFC, 0x20000000])
    res.check(f'{tag}:wait on bits 0|1 named by bit 1', any('bit=1 ev=isp-vsync' in t for t in oe_q.logs))


    # The ring as stock
    ve_r, oe_r = pair()
    _, vp_r, _ = init_pool(ve_r, size=0x400); _, op_r, _ = init_pool(oe_r, size=0x400)
    vs_r = get_service(ve_r, 0, size=0x80); os_r = get_service(oe_r, 0, size=0x80)
    ring = {'vendor': (ve_r, vs_r, vp_r), 'ours': (oe_r, os_r, op_r)}

    def both(fn):
        return {side: fn(*ring[side]) for side in ('vendor', 'ours')}

    def same(name, fn):
        got = both(fn)
        res.eq(f'{tag}:{name}', got['ours'], got['vendor'])

    # each operation takes the engine's lock around each command it queues
    def locks(off, args):
        def run(e, s, p):
            e.clear_trace()
            call_slot(e, s, off, args)
            return [op for op, _ in e.mutex_ops]
        return run
    for label, off, args in (('WriteRegCmdq', OFF_WRITE_REG, [0x120004, 1]),
                             ('WriteRegCmdqMask', OFF_WRITE_MASK, [0x120004, 1, 0x00FF]),
                             ('WriteDummyRegCmdq', OFF_WRITE_DUMMY, [7]),
                             ('ReadDummyRegCmdq', OFF_READ_DUMMY, [vp_r + 0x3F0]),
                             ('CmdqPollRegBits', OFF_POLL_BITS, [0x120004, 1, 1, 1]),
                             ('CmdqAddWaitEventCmd', OFF_ADD_WAIT, [0]),
                             ('ClearTriggerEvent', OFF_CLEAR_TRIGGER, []),
                             ('CmdDelay', OFF_CMD_DELAY, [1000]),
                             ('CmdqPollRegBits_ByTime', OFF_POLL_BY_TIME, [0x120004, 1, 1, 1, 1000]),
                             ('ReadStatusCmdq', OFF_READ_STATUS, [vp_r + 0x3F0]),
                             ('IsCmdqEmptyIdle', OFF_IS_IDLE, [vp_r + 0x3F0]),
                             ('GetAppDummyRegAddr', OFF_APP_DUMMY_ADDR, []),
                             ('KickOffCmdq', OFF_KICK_OFF, []),
                             ('CmdqAbortBuffer', OFF_ABORT_BUF, []),
                             ('CmdqResetEngine', OFF_RESET_ENG, [])):
        if label in ('ReadDummyRegCmdq', 'ReadStatusCmdq', 'IsCmdqEmptyIdle'):
            got = {sd: locks(off, [ring[sd][2] + 0x3F0])(*ring[sd]) for sd in ring}
            res.eq(f'{tag}:{label} engine lock', got['ours'], got['vendor'])
        else:
            same(f'{label} engine lock', locks(off, args))
    # CmdDelay puts back the interrupt mask the engine had
    def delay_mask(e, s, p):
        e.riu_wr16(0x1120, 0x47, 0x1234)
        call_slot(e, s, OFF_RESET_ENG)
        call_slot(e, s, OFF_CMD_DELAY, [1000])
        return e.ko.read(p, 9 * 8)
    same('CmdDelay restores a changed interrupt mask', delay_mask)
    # an odd count is rounded up to a whole line: 3 free slots do not hold 3 commands
    def odd_room(e, s, p):
        call_slot(e, s, OFF_RESET_ENG)
        for i in range(12):
            call_slot(e, s, OFF_WRITE_REG, [0x120000, i])
        call_slot(e, s, OFF_KICK_OFF)
        e.riu_wr16(0x1120, 0x0A, (0x05000000 + 0x70) >> 4 & 0xFFFF)
        e.riu_wr16(0x1120, 0x0B, (0x05000000 + 0x70) >> 20)
        for i in range(1):
            call_slot(e, s, OFF_WRITE_REG, [0x120000, i])
        e.clear_trace()
        return [s32(call_slot(e, s, OFF_CHECK_AVAIL, [n])) for n in (1, 2, 3)], len(e.sleeps)
    same('CheckBufAvailable rounds an odd count up', odd_room)
    # a read pointer a line past the ring's end is off the ring
    def rd_past_end(e, s, p):
        call_slot(e, s, OFF_RESET_ENG)
        call_slot(e, s, OFF_WRITE_REG, [0x120000, 1])
        call_slot(e, s, OFF_KICK_OFF)
        e.riu_wr16(0x1120, 0x0A, (0x05000000 + 0x80) >> 4 & 0xFFFF)
        e.riu_wr16(0x1120, 0x0B, (0x05000000 + 0x80) >> 20)
        e.clear_trace()
        return s32(call_slot(e, s, OFF_CHECK_AVAIL, [1])), len(e.sleeps)
    same('CheckBufAvailable with the read pointer past the end', rd_past_end)
    # a multi-write writes what fits past a reserve of four and answers the count written
    def multi_part(e, s, p):
        call_slot(e, s, OFF_RESET_ENG)
        items = e.ko.alloc(b''.join(struct.pack('<II', 0x120000 + 2 * i, i) for i in range(20)))
        masked = e.ko.alloc(b''.join(struct.pack('<IHH', 0x120000 + 2 * i, i, 0x0F0F) for i in range(20)))
        r1 = s32(call_slot(e, s, OFF_WRITE_MULTI, [items, 20]))
        call_slot(e, s, OFF_RESET_ENG)
        r2 = s32(call_slot(e, s, OFF_WRITE_MASK_MULTI, [masked, 20]))
        return r1, r2, e.ko.read(p, 0x80), len(e.sleeps)
    same('WriteRegCmdqMulti/MaskMulti past the free slots', multi_part)
    # the kick pads first, then reads the error: a refused kick leaves the pad queued; by tag reads reg 45
    def kick_refused(e, s, p):
        call_slot(e, s, OFF_RESET_ENG)
        call_slot(e, s, OFF_WRITE_REG, [0x120000, 1])
        e.riu_wr16(0x1120, 0x44, 0x0100)
        e.clear_trace()
        r = s32(call_slot(e, s, OFF_KICK_OFF))
        w = [x for x in e.mmio_writes if x[0] in {riu_va(0x1120, 0x03)}]
        e.riu_wr16(0x1120, 0x44, 0x0000)
        e.riu_wr16(0x1120, 0x45, 0x0100)
        r_tag = s32(call_slot(e, s, OFF_KICK_BY_TAG, [1]))
        return r, w, e.ko.read(p, 0x10), s32(call_slot(e, s, OFF_CUR_CMD_CNT)), r_tag
    same('KickOffCmdq refused by an error, KickOffCmdqByTag by reg 45', kick_refused)
    # commands are counted as they are queued, also those aborted before a kick
    def stat_counts(e, s, p):
        call_slot(e, s, OFF_RESET_ENG)
        e.riu_wr16(0x1120, 0x45, 0x0000)
        call_slot(e, s, OFF_WRITE_REG, [0x120000, 1])
        call_slot(e, s, OFF_KICK_OFF)
        e.call('MHAL_CMDQ_InitCmdqMmapInfo', [e.ko.alloc(bytes(28))])
        call_slot(e, s, OFF_WRITE_REG, [0x120000, 1])
        call_slot(e, s, OFF_POLL_BITS, [0x120000, 1, 1, 0])
        call_slot(e, s, OFF_ABORT_BUF)
        txt = read_proc_file(e, 'stat')
        return txt[txt.index('CMD statistics'):txt.index('[CMDQ', txt.index('CMD statistics'))] if '[CMDQ' in txt[txt.index('CMD statistics'):] else txt[txt.index('CMD statistics'):]
    same('stat counts queued and aborted commands', stat_counts)
    # a second InitCmdqMmapInfo starts the statistics again
    def stat_reinit(e, s, p):
        call_slot(e, s, OFF_WRITE_REG, [0x120000, 1])
        call_slot(e, s, OFF_KICK_OFF)
        e.call('MHAL_CMDQ_InitCmdqMmapInfo', [e.ko.alloc(bytes(28))])
        return normalize_proc_text(read_proc_file(e, 'stat'), p)
    same('stat after a second InitCmdqMmapInfo', stat_reinit)
    # HostControlSlave refuses a slave buffer off a 16-byte line
    same('HostControlSlave with an unaligned slave buffer',
         lambda e, s, p: s32(e.call('MHAL_CMDQ_HostControlSlave', [s, e.ko.alloc(bytes(64)), 0x27000008, 3, 2])))
    # abort before the first kick: stock sets the write pointer to 0 and its next command lands outside the ring
    def abort_first(e):
        _, pool, _ = init_pool(e, size=0x400)
        svc = get_service(e, 0, size=0x80)
        call_slot(e, svc, OFF_ABORT_BUF)
        call_slot(e, svc, OFF_WRITE_REG, [0x120000, 0x5A5A])
        return e.ko.read(pool, 4)
    ve_ab, oe_ab = pair()
    res.eq(f'{tag}:decided write after an abort before the first kick, stock faults',
           cmdq_outcome(lambda: abort_first(ve_ab)), 'unmapped memory access')
    res.eq(f'{tag}:decided write after an abort before the first kick lands at the ring start',
           abort_first(oe_ab), struct.pack('<I', 0x5A5A0000 | 0xFFFF))

    # a second early run leaves the global setup alone
    ve_e2, oe_e2 = pair(map_early_phys=True)
    e2 = {}
    for side, e in (('vendor', ve_e2), ('ours', oe_e2)):
        va = e.ko.alloc(bytes(0x100)) if side == 'ours' else 0x25000000
        mm = e.ko.alloc(struct.pack('<BBBBIIIII', 0, 0, 0, 0, 0x05000000, va, 0x100, 16, 0))
        e.call('MHAL_CMDQ_DirectModeEarlyRun', [0, mm])
        e.call('MHAL_CMDQ_DirectModeEarlyRunStop', [0])
        e.clear_trace()
        e.call('MHAL_CMDQ_DirectModeEarlyRun', [1, mm])
        e2[side] = riu_image(e.mmio_writes)
    res.eq(f'{tag}:second DirectModeEarlyRun register image', e2['ours'], e2['vendor'])
    # the direct-mode service queues in its ring whatever force_riu asks
    ve_f, oe_f = pair()
    dm = {}
    for side, e in (('vendor', ve_f), ('ours', oe_f)):
        init_pool(e)
        svc = e.call("MHAL_CMDQ_GetSysCmdqServiceBufferDirectMode", [2, 1])
        e.clear_trace()
        dm[side] = (s32(call_slot(e, svc, OFF_WRITE_REG, [0x120004, 0x1234])), riu_image(e.mmio_writes), len(e.sleeps))
    res.eq(f'{tag}:direct mode with force_riu=1 WriteRegCmdq', dm['ours'], dm['vendor'])

    # MemScript as stock
    def ms_case(fn):
        ve_m, oe_m = pair()
        got = {}
        for side, e in (('vendor', ve_m), ('ours', oe_m)):
            init_pool(e)
            got[side] = cmdq_outcome(lambda: fn(e))
        return got['ours'], got['vendor']

    def ms_create(e, size, fill=0):
        e.cq['dmem_fill'] = fill
        # each script its own DMEM name: CamOs, like ours, refuses a name it holds
        name = b's%d' % len(e.cq['dmem_allocs'])
        desc = name.ljust(32, b'\0') + struct.pack('<HH', size, 16)
        ifc = e.call('MHAL_CMDQ_CreateMemoryScriptCmdq', [e.ko.alloc(desc)])
        e.cq['dmem_fill'] = 0
        return ifc, (e.cq['dmem_allocs'][-1][2] if ifc else 0)

    res.eq(f'{tag}:CreateMemoryScriptCmdq of 8 bytes', *ms_case(lambda e: bool(ms_create(e, 8)[0])))
    res.eq(f'{tag}:CreateMemoryScriptCmdq clears its buffer',
           *ms_case(lambda e: (lambda r: e.ko.read(r[1], 0x40))(ms_create(e, 0x40, 0xAA))))

    def dup_cut(e):
        src, sva = ms_create(e, 0x100)
        for i in range(12):
            call_slot(e, src, OFF_WRITE_SEQ, [0x120000 + 2 * i, i + 1, 0x100 + i])
        dst, dva = ms_create(e, 0x40)
        r = s32(e.call('MHAL_CMDQ_DupMemScriptInfo', [dst, src]))
        return r, e.ko.read(dva, 0x40), s32(call_slot(e, dst, OFF_GET_CUR_POS)), s32(call_slot(e, dst, OFF_GET_USED_SIZE))
    res.eq(f'{tag}:DupMemScriptInfo into a smaller script', *ms_case(dup_cut))

    def cur_pos_bad(e):
        ifc, _ = ms_create(e, 0x100)
        fake = e.ko.alloc(e.ko.read(ifc, 0x98)[:OFF_CTX] + bytes(4) + e.ko.read(ifc, 0x98)[OFF_CTX + 4:])
        return s32(call_slot(e, fake, OFF_GET_CUR_POS))
    res.eq(f'{tag}:GetCurPos on a script without its context', *ms_case(cur_pos_bad))

    def mask_multi_seq0(e):
        ifc, _ = ms_create(e, 0x100)
        items = e.ko.alloc(struct.pack('<HHIHH', 1, 0, 0x120000, 1, 0xFFFF) + struct.pack('<HHIHH', 0, 0, 0x120002, 2, 0xFFFF))
        return s32(call_slot(e, ifc, OFF_SCRIPT_MASK_MULTI, [items, 2]))
    res.eq(f'{tag}:MemScript WriteRegCmdqMaskMulti with a seq of 0', *ms_case(mask_multi_seq0))

    def wait_byte(e):
        ifc, va = ms_create(e, 0x100)
        call_slot(e, ifc, OFF_SCRIPT_WAIT, [1, 0x103])
        return e.ko.read(va, 0x30)
    res.eq(f'{tag}:MemCmdqAddWaitEventCmd takes the event low byte', *ms_case(wait_byte))

    # the engine interface's WriteRegCmdq, mask write, poll, wait and abort take a script too
    def hw_slot(e, off, ifc, args=()):
        hw = e.cq.get('ms_hw') or e.cq.setdefault('ms_hw', get_service(e, 0, size=0x100))
        return e.call(e.ko.u32(hw + off), [ifc, *args])

    # only WriteRegCmdq goes to the partial update's key; the mask write, the poll and the wait go at the position
    def partial_hooks(e):
        ifc, va = ms_create(e, 0x100)
        for v in (0x11, 0x44):
            e.call('MHAL_CMDQ_BeginPartialUpdate', [ifc, 0x120000, 1, 1])
            hw_slot(e, OFF_WRITE_REG, ifc, [0x120000, v])
            hw_slot(e, OFF_WRITE_MASK, ifc, [0x120002, v + 1, 0x00FF])
            hw_slot(e, OFF_POLL_BITS, ifc, [0x120004, v + 2, 0xFFFF, 1])
            hw_slot(e, OFF_ADD_WAIT, ifc, [1])
            e.call('MHAL_CMDQ_EndPartialUpdate', [ifc])
        return e.ko.read(va, 0x100), s32(call_slot(e, ifc, OFF_GET_CUR_POS)), s32(call_slot(e, ifc, OFF_GET_USED_SIZE))
    res.eq(f'{tag}:MemScript partial update keys only WriteRegCmdq', *ms_case(partial_hooks))

    # every script operation takes the script's lock
    def ms_locks(e):
        ifc, _ = ms_create(e, 0x100)
        dst, _ = ms_create(e, 0x100)
        items = e.ko.alloc(struct.pack('<HHIHH', 3, 0, 0x120008, 1, 0xFFFF))
        hw_slot(e, OFF_WRITE_MASK, ifc, [0x120000, 1, 0x00FF])
        got = []
        for fn in (lambda: e.call('MHAL_CMDQ_BeginPartialUpdate', [ifc, 0x120000, 1, 1]),
                   lambda: hw_slot(e, OFF_WRITE_REG, ifc, [0x120000, 1]),
                   lambda: e.call('MHAL_CMDQ_EndPartialUpdate', [ifc]),
                   lambda: hw_slot(e, OFF_WRITE_REG, ifc, [0x120000, 1]),
                   lambda: hw_slot(e, OFF_WRITE_MASK, ifc, [0x120000, 1, 0x00FF]),
                   lambda: hw_slot(e, OFF_POLL_BITS, ifc, [0x120000, 1, 1, 1]),
                   lambda: hw_slot(e, OFF_ADD_WAIT, ifc, [1]),
                   lambda: call_slot(e, ifc, OFF_WRITE_SEQ, [0x120000, 2, 1]),
                   lambda: call_slot(e, ifc, OFF_WRITE_SEQ_MASK, [0x120000, 2, 1, 0x00FF]),
                   lambda: call_slot(e, ifc, OFF_SCRIPT_POLL, [0x120000, 1, 2, 1, 1]),
                   lambda: call_slot(e, ifc, OFF_SCRIPT_WAIT, [2, 1]),
                   lambda: call_slot(e, ifc, OFF_SCRIPT_MASK_MULTI, [items, 1]),
                   lambda: call_slot(e, ifc, OFF_SEEK_POS, [0xFFFFFFFF]),
                   lambda: e.call('MHAL_CMDQ_DupMemScriptInfo', [dst, ifc]),
                   lambda: call_slot(e, ifc, OFF_SCRIPT_ABORT)):
            e.clear_trace()
            fn()
            got.append([op for op, _ in e.mutex_ops])
        return got
    res.eq(f'{tag}:MemScript operations take the script lock', *ms_case(ms_locks))

    # commands placed without a key do not lengthen a script; an abort empties it and leaves the partial update on
    def ms_plain_abort(e):
        ifc, va = ms_create(e, 0x100)
        for v in (1, 2, 3):
            hw_slot(e, OFF_WRITE_REG, ifc, [0x120000, v])
        plain = s32(call_slot(e, ifc, OFF_GET_CUR_POS)), s32(call_slot(e, ifc, OFF_GET_USED_SIZE))
        e.call('MHAL_CMDQ_BeginPartialUpdate', [ifc, 0x120000, 1, 1])
        hw_slot(e, OFF_WRITE_REG, ifc, [0x120000, 4])
        call_slot(e, ifc, OFF_SCRIPT_ABORT)
        for v in (5, 6):
            hw_slot(e, OFF_WRITE_REG, ifc, [0x120000, v])
        return plain, e.ko.read(va, 0x20), s32(call_slot(e, ifc, OFF_GET_CUR_POS)), s32(call_slot(e, ifc, OFF_GET_USED_SIZE))
    res.eq(f'{tag}:MemScript plain writes and abort in a partial update', *ms_case(ms_plain_abort))

    # a wait needs room for itself; its four clearing writes are left out when they do not fit
    def ms_wait_room(off, args):
        def run(e):
            ifc, va = ms_create(e, 0x28)
            r = hw_slot(e, off, ifc, args) if off == OFF_ADD_WAIT else call_slot(e, ifc, off, args)
            return (s32(r), e.ko.read(va, 0x28), s32(call_slot(e, ifc, OFF_GET_CUR_POS)),
                    s32(call_slot(e, ifc, OFF_GET_USED_SIZE)))
        return run
    res.eq(f'{tag}:CmdqAddWaitEventCmd in a nearly full script', *ms_case(ms_wait_room(OFF_ADD_WAIT, [1])))
    ours, stock = ms_case(ms_wait_room(OFF_SCRIPT_WAIT, [1, 1]))
    res.eq(f'{tag}:decided MemCmdqAddWaitEventCmd in a nearly full script vendor', stock, 'unmapped memory access')
    res.eq(f'{tag}:decided MemCmdqAddWaitEventCmd in a nearly full script ours: the wait alone',
           (ours[0], ours[2], ours[3]), (0, 8, 8))

    # the mask multi-write goes in batches of the free slots past a reserve of four
    def ms_multi_batch(e):
        ifc, va = ms_create(e, 0x40)
        items = e.ko.alloc(b''.join(struct.pack('<HHIHH', i + 1, 0, 0x120000 + 2 * i, i, 0xFFFF) for i in range(6)))
        return s32(call_slot(e, ifc, OFF_SCRIPT_MASK_MULTI, [items, 6])), e.ko.read(va, 0x40)
    res.eq(f'{tag}:MemScript WriteRegCmdqMaskMulti past the free slots', *ms_case(ms_multi_batch))

    # a full script refuses the command; stock first sleeps 1.5 s, though nothing can free a script while it is locked
    full = {}
    for side, e in zip(('vendor', 'ours'), pair()):
        init_pool(e)
        ifc, va = ms_create(e, 0x20)
        rets = [cmdq_outcome(lambda: s32(hw_slot(e, OFF_WRITE_REG, ifc, [0x120000, v]))) for v in (1, 2, 3)]
        full[side] = (rets, e.ko.read(va, 0x20), s32(call_slot(e, ifc, OFF_GET_CUR_POS))), len(e.sleeps)
    res.eq(f'{tag}:MemScript full', full['ours'][0], full['vendor'][0])
    res.check(f'{tag}:decided MemScript full: stock sleeps, ours not', full['vendor'][1] > 100 and full['ours'][1] == 0)

    # the kick fires up to the script's position, leaves the engine counted as not kicked, refuses an error and
    # programs a forced-RIU engine without kicking it
    def ms_kick(e):
        hw = get_service(e, 0, size=0x100)
        forced = get_service(e, 1, size=0x100, force_riu=1)
        ifc, va = ms_create(e, 0x100)
        for i in range(3):
            call_slot(e, ifc, OFF_WRITE_SEQ, [0x120000 + 2 * i, i + 1, i])
        kick = e.ko.u32(ifc + OFF_KICK_SCRIPT)
        got = []

        def kick_on(svc):
            e.clear_trace()
            got.append((s32(e.call(kick, [svc, ifc])), riu_image(e.mmio_writes)))
        kick_on(hw)
        kick_on(hw)
        call_slot(e, ifc, OFF_SEEK_POS, [8])
        kick_on(hw)
        e.riu_wr16(0x1120, 0x44, 0x0100)
        kick_on(hw)
        e.riu_wr16(0x1120, 0x44, 0x0000)
        kick_on(forced)
        return got, e.ko.read(va, 0x40)
    res.eq(f'{tag}:KickOffMemScriptCmdq', *ms_case(ms_kick))

    # DirectModeByteModeCmd
    for eid, sel in ((0, 0), (0, 1), (0, 2), (0, 3), (7, 2), (-1, 0), (8, 0)):
        ob = oe_er.ko.alloc(bytes(8)); vb = ve_er.ko.alloc(bytes(8))
        res.eq(f'{tag}:DirectModeByteModeCmd(id={eid}, sel={sel}) ret',
               s32(oe_er.call('MHAL_CMDQ_DirectModeByteModeCmd', [eid, sel, ob])),
               s32(ve_er.call('MHAL_CMDQ_DirectModeByteModeCmd', [eid, sel, vb])))
        res.eq(f'{tag}:DirectModeByteModeCmd(id={eid}, sel={sel}) bytes',
               oe_er.ko.read(ob, 8), ve_er.ko.read(vb, 8))

    # --- Group E: MemScript (all 6 exports + all 10 vtable slots + HW cross-calls) ---
    ve_m, oe_m = pair()
    sreq_o = oe_m.ko.alloc(b'scriptA\0'.ljust(32, b'\0') + struct.pack('<HH', 0x200, 16))
    sreq_v = ve_m.ko.alloc(b'scriptA\0'.ljust(32, b'\0') + struct.pack('<HH', 0x200, 16))
    res.eq(f'{tag}:CreateMemScript before InitMmap',
           bool(oe_m.call('MHAL_CMDQ_CreateMemoryScriptCmdq', [sreq_o])),
           bool(ve_m.call('MHAL_CMDQ_CreateMemoryScriptCmdq', [sreq_v])))
    init_pool(oe_m, size=0x2000); init_pool(ve_m, size=0x2000)
    oms1 = oe_m.call('MHAL_CMDQ_CreateMemoryScriptCmdq', [sreq_o])
    vms1 = ve_m.call('MHAL_CMDQ_CreateMemoryScriptCmdq', [sreq_v])
    # the second its own DMEM name: CamOs, like ours, refuses a name it holds
    for e, req in ((oe_m, sreq_o), (ve_m, sreq_v)):
        e.ko.write(req, b'scriptB\0')
    oms2 = oe_m.call('MHAL_CMDQ_CreateMemoryScriptCmdq', [sreq_o])
    vms2 = ve_m.call('MHAL_CMDQ_CreateMemoryScriptCmdq', [sreq_v])
    res.check(f'{tag}:CreateMemScript x2 ok', all((oms1, vms1, oms2, vms2)))
    res.eq(f'{tag}:MemScript vtable populated slot mask',
           [o for o in range(0, 0x98, 4) if o != OFF_CTX and oe_m.ko.u32(oms1 + o) != 0],
           [o for o in range(0, 0x98, 4) if o != OFF_CTX and ve_m.ko.u32(vms1 + o) != 0])
    res.eq(f'{tag}:MemScript type == 1',
           oe_m.ko.u32(oms1 + OFF_TYPE), ve_m.ko.u32(vms1 + OFF_TYPE))

    # GetMemCmdqBufAddr returns phys
    o_pa = oe_m.ko.alloc(bytes(4)); v_pa = ve_m.ko.alloc(bytes(4))
    res.eq(f'{tag}:GetMemCmdqBufAddr ret',
           s32(oe_m.call('MHAL_CMDQ_GetMemCmdqBufAddr', [oms1, o_pa])),
           s32(ve_m.call('MHAL_CMDQ_GetMemCmdqBufAddr', [vms1, v_pa])))
    res.eq(f'{tag}:GetMemCmdqBufAddr phys', oe_m.ko.u32(o_pa), ve_m.ko.u32(v_pa))

    # Script vtable slots: write_seq, write_seq_mask, script_mask_multi, poll, wait, in-place overwrite
    o_va1 = oe_m.cq['dmem_allocs'][0][2]
    v_va1 = ve_m.cq['dmem_allocs'][0][2]
    o_va2 = oe_m.cq['dmem_allocs'][1][2]
    v_va2 = ve_m.cq['dmem_allocs'][1][2]

    for e, ms in ((oe_m, oms1), (ve_m, vms1)):
        call_slot(e, ms, OFF_WRITE_SEQ, [0x120004, 1, 0x1111])
        call_slot(e, ms, OFF_WRITE_SEQ_MASK, [0x120006, 2, 0x0022, 0x00FF])
        call_slot(e, ms, OFF_WRITE_SEQ_MASK, [0x120008, 3, 0x3333, 0xFFFF])
        arr = e.ko.alloc(struct.pack('<HHIHHHHIHH',
                                     4, 0, 0x12000A, 0x4444, 0x00FF,
                                     5, 0, 0x12000C, 0x5555, 0xFFFF))
        call_slot(e, ms, OFF_SCRIPT_MASK_MULTI, [arr, 2])
        call_slot(e, ms, OFF_SCRIPT_POLL, [0x12000E, 0x0001, 6, 0x0003, 1])
        call_slot(e, ms, OFF_SCRIPT_POLL, [0x120010, 0x0002, 7, 0x000F, 0])
        call_slot(e, ms, OFF_SCRIPT_WAIT, [8, 25])
        # In-place update of existing (0x120004, seq=1) -> does not grow used size!
        call_slot(e, ms, OFF_WRITE_SEQ, [0x120004, 1, 0x9999])
    res.eq(f'{tag}:MemScript used_size after keyed ops + overwrite',
           s32(call_slot(oe_m, oms1, OFF_GET_USED_SIZE)),
           s32(call_slot(ve_m, vms1, OFF_GET_USED_SIZE)))
    res.eq(f'{tag}:MemScript cur_pos after overwrite',
           call_slot(oe_m, oms1, OFF_GET_CUR_POS),
           call_slot(ve_m, vms1, OFF_GET_CUR_POS))
    used1 = s32(call_slot(ve_m, vms1, OFF_GET_USED_SIZE))
    res.eq(f'{tag}:MemScript buffer bytes ({used1}B)',
           oe_m.ko.read(o_va1, used1), ve_m.ko.read(v_va1, used1))

    # SeekToNextWritePos edge cases
    for pos in (0, 8, 0xFFFFFFFF, 4, 0x200 - 16, 0x200 - 8, 0x200):
        # Start each failure with matching cursors.
        if pos >= 0x200 - 16 and pos != 0xFFFFFFFF:
            call_slot(oe_m, oms1, OFF_SEEK_POS, [8])
            call_slot(ve_m, vms1, OFF_SEEK_POS, [8])
        before = call_slot(oe_m, oms1, OFF_GET_CUR_POS)
        res.eq(f'{tag}:MemScript Seek({pos:#x}) ret',
               s32(call_slot(oe_m, oms1, OFF_SEEK_POS, [pos])),
               s32(call_slot(ve_m, vms1, OFF_SEEK_POS, [pos])))
        actual = call_slot(oe_m, oms1, OFF_GET_CUR_POS)
        stock = call_slot(ve_m, vms1, OFF_GET_CUR_POS)
        if pos in (0x200 - 16, 0x200 - 8):
            res.eq(f'{tag}:decided MemScript failed Seek({pos:#x}) vendor cursor', stock, pos)
            res.eq(f'{tag}:decided MemScript failed Seek({pos:#x}) ours cursor', actual, before)
        else:
            res.eq(f'{tag}:MemScript Seek({pos:#x}) cur_pos', actual, stock)
    call_slot(oe_m, oms1, OFF_SEEK_POS, [0xFFFFFFFF])
    call_slot(ve_m, vms1, OFF_SEEK_POS, [0xFFFFFFFF])

    # DupMemScriptInfo(dst=ms2, src=ms1)
    res.eq(f'{tag}:DupMemScriptInfo ret',
           s32(oe_m.call('MHAL_CMDQ_DupMemScriptInfo', [oms2, oms1])),
           s32(ve_m.call('MHAL_CMDQ_DupMemScriptInfo', [vms2, vms1])))
    res.eq(f'{tag}:DupMemScriptInfo used_size & cur_pos',
           (s32(call_slot(oe_m, oms2, OFF_GET_USED_SIZE)), call_slot(oe_m, oms2, OFF_GET_CUR_POS)),
           (s32(call_slot(ve_m, vms2, OFF_GET_USED_SIZE)), call_slot(ve_m, vms2, OFF_GET_CUR_POS)))
    res.eq(f'{tag}:DupMemScriptInfo buffer bytes',
           oe_m.ko.read(o_va2, used1), ve_m.ko.read(v_va2, used1))

    # Partial update + HW-slot cross-calls on MemScript handle
    os_hw = get_service(oe_m, 0, size=0x400)
    vs_hw = get_service(ve_m, 0, size=0x400)
    res.eq(f'{tag}:BeginPartialUpdate(lookup=1) ret',
           s32(oe_m.call('MHAL_CMDQ_BeginPartialUpdate', [oms1, 0x120006, 2, 1])),
           s32(ve_m.call('MHAL_CMDQ_BeginPartialUpdate', [vms1, 0x120006, 2, 1])))
    # Invoke HW vtable write_mask / write_reg / poll / wait on ms1 handle
    for slot, args in ((OFF_WRITE_MASK, [0x120006, 0x0077, 0x00FF]),
                       (OFF_WRITE_REG, [0x120070, 0xABCD]),
                       (OFF_POLL_BITS, [0x120072, 1, 1, 1]),
                       (OFF_ADD_WAIT, [30])):
        fn_o = oe_m.ko.u32(os_hw + slot)
        fn_v = ve_m.ko.u32(vs_hw + slot)
        res.eq(f'{tag}:HW slot +{slot:#x} on MemScript ret',
               s32(oe_m.call(fn_o, [oms1] + args)),
               s32(ve_m.call(fn_v, [vms1] + args)))
    res.eq(f'{tag}:EndPartialUpdate ret',
           s32(oe_m.call('MHAL_CMDQ_EndPartialUpdate', [oms1])),
           s32(ve_m.call('MHAL_CMDQ_EndPartialUpdate', [vms1])))
    used_after = s32(call_slot(ve_m, vms1, OFF_GET_USED_SIZE))
    res.eq(f'{tag}:MemScript after partial update (lookup=1) bytes ({used_after}B)',
           oe_m.ko.read(o_va1, used_after), ve_m.ko.read(v_va1, used_after))

    # Partial update with lookup=0 overwrites sequentially from matched offset
    res.eq(f'{tag}:BeginPartialUpdate(lookup=0) ret',
           s32(oe_m.call('MHAL_CMDQ_BeginPartialUpdate', [oms2, 0x120004, 1, 0])),
           s32(ve_m.call('MHAL_CMDQ_BeginPartialUpdate', [vms2, 0x120004, 1, 0])))
    for addr, val in ((0x120004, 0x5555), (0x120099, 0x6666)):
        oe_m.call(oe_m.ko.u32(os_hw + OFF_WRITE_REG), [oms2, addr, val])
        ve_m.call(ve_m.ko.u32(vs_hw + OFF_WRITE_REG), [vms2, addr, val])
    oe_m.call('MHAL_CMDQ_EndPartialUpdate', [oms2])
    ve_m.call('MHAL_CMDQ_EndPartialUpdate', [vms2])
    used2 = s32(call_slot(ve_m, vms2, OFF_GET_USED_SIZE))
    res.eq(f'{tag}:MemScript after partial update (lookup=0) bytes ({used2}B)',
           oe_m.ko.read(o_va2, used2), ve_m.ko.read(v_va2, used2))

    # Non-script HW slots reject type==1 with -1
    o_tmp = oe_m.ko.alloc(bytes(8)); v_tmp = ve_m.ko.alloc(bytes(8))
    for slot, oargs, vargs in (
        (OFF_WRITE_DUMMY, [1], [1]),
        (OFF_READ_DUMMY, [o_tmp], [v_tmp]),
        (OFF_RESET_ENG, [], []),
        (OFF_READ_STATUS, [o_tmp], [v_tmp]),
        (OFF_KICK_OFF, [], []),
        (OFF_CLEAR_TRIGGER, [], []),
        (OFF_IS_IDLE, [o_tmp], [v_tmp]),
        (OFF_KICK_BY_TAG, [1], [1]),
    ):
        res.eq(f'{tag}:HW slot +{slot:#x} rejects MemScript',
               s32(oe_m.call(oe_m.ko.u32(os_hw + slot), [oms1] + oargs)),
               s32(ve_m.call(ve_m.ko.u32(vs_hw + slot), [vms1] + vargs)))

    # KickOffMemScriptCmdq: odd cmd count (returns 1) and even cmd count (returns 0)
    oe_m.clear_trace(); ve_m.clear_trace()
    kfn_o = oe_m.ko.u32(oms1 + OFF_KICK_SCRIPT)
    kfn_v = ve_m.ko.u32(vms1 + OFF_KICK_SCRIPT)
    res.eq(f'{tag}:KickOffMemScriptCmdq(ms1) ret',
           s32(oe_m.call(kfn_o, [os_hw, oms1])),
           s32(ve_m.call(kfn_v, [vs_hw, vms1])))
    res.eq(f'{tag}:KickOffMemScriptCmdq(ms1) register image', riu_image(oe_m.mmio_writes),
           riu_image(ve_m.mmio_writes))
    # Add 1 cmd to flip parity and kick again
    call_slot(oe_m, oms1, OFF_WRITE_SEQ, [0x120088, 99, 0x1357])
    call_slot(ve_m, vms1, OFF_WRITE_SEQ, [0x120088, 99, 0x1357])
    oe_m.clear_trace(); ve_m.clear_trace()
    res.eq(f'{tag}:KickOffMemScriptCmdq(ms1 flipped parity) ret',
           s32(oe_m.call(kfn_o, [os_hw, oms1])),
           s32(ve_m.call(kfn_v, [vs_hw, vms1])))
    res.eq(f'{tag}:KickOffMemScriptCmdq(ms1 flipped parity) register image',
           riu_image(oe_m.mmio_writes), riu_image(ve_m.mmio_writes))

    # AbortMemScriptCmdq + 32-slot limit + DestoryMemoryScriptCmdq
    res.eq(f'{tag}:AbortMemScriptCmdq ret',
           s32(call_slot(oe_m, oms1, OFF_SCRIPT_ABORT)),
           s32(call_slot(ve_m, vms1, OFF_SCRIPT_ABORT)))
    res.eq(f'{tag}:AbortMemScriptCmdq used_size == 0',
           s32(call_slot(oe_m, oms1, OFF_GET_USED_SIZE)),
           s32(call_slot(ve_m, vms1, OFF_GET_USED_SIZE)))

    def rename(i):          # each script its own DMEM name, as above
        for e, req in ((oe_m, sreq_o), (ve_m, sreq_v)):
            e.ko.write(req, b'script%d\0' % i)

    o_list = [oms1, oms2]; v_list = [vms1, vms2]
    for i in range(30):
        rename(i)
        o_list.append(oe_m.call('MHAL_CMDQ_CreateMemoryScriptCmdq', [sreq_o]))
        v_list.append(ve_m.call('MHAL_CMDQ_CreateMemoryScriptCmdq', [sreq_v]))
    rename(30)
    res.eq(f'{tag}:MemScript 32 contexts all non-NULL',
           [bool(x) for x in o_list], [bool(x) for x in v_list])
    res.eq(f'{tag}:MemScript 33rd context returns NULL',
           bool(oe_m.call('MHAL_CMDQ_CreateMemoryScriptCmdq', [sreq_o])),
           bool(ve_m.call('MHAL_CMDQ_CreateMemoryScriptCmdq', [sreq_v])))
    res.eq(f'{tag}:DestoryMemoryScriptCmdq(slot 15) ret',
           s32(oe_m.call('MHAL_CMDQ_DestoryMemoryScriptCmdq', [o_list[15]])),
           s32(ve_m.call('MHAL_CMDQ_DestoryMemoryScriptCmdq', [v_list[15]])))
    rename(31)
    o_list[15] = oe_m.call('MHAL_CMDQ_CreateMemoryScriptCmdq', [sreq_o])
    v_list[15] = ve_m.call('MHAL_CMDQ_CreateMemoryScriptCmdq', [sreq_v])
    res.eq(f'{tag}:MemScript re-create after destroy ok', bool(o_list[15]), bool(v_list[15]))
    for om_h, vm_h in zip(o_list, v_list):
        oe_m.call('MHAL_CMDQ_DestoryMemoryScriptCmdq', [om_h])
        ve_m.call('MHAL_CMDQ_DestoryMemoryScriptCmdq', [vm_h])

    # --- Group F: /proc/cmdq/* (all 7 files: create, show, write, teardown) ---
    ve_p, oe_p = pair()
    _, vp_p, _ = init_pool(ve_p, size=0x2000)
    _, op_p, _ = init_pool(oe_p, size=0x2000)
    vs_p = get_service(ve_p, 0, size=0x400)
    os_p = get_service(oe_p, 0, size=0x400)

    writable = {'dbglvl', 'dumpcmd', 'irqevt', 'stat', 'dumpall'}
    stock_modes = [(n, m) for n, m, *_ in ve_p.cq['proc_files']]
    res.eq(f'{tag}:/proc/cmdq vendor mode for all files',
           [m for _, m in stock_modes], [0o444] * len(stock_modes))
    res.eq(f'{tag}:decided /proc/cmdq owner-write modes',
           sorted((n, m) for n, m, *_ in oe_p.cq['proc_files']),
           sorted((n, m | (0o200 if n in writable else 0)) for n, m in stock_modes))

    # Queue mixed opcodes (WRITE, WAIT, POLLEQ, POLLNEQ, odd-pad NULL) and kick
    for e, s in ((oe_p, os_p), (ve_p, vs_p)):
        call_slot(e, s, OFF_WRITE_REG, [0x120004, 0xABCD])
        call_slot(e, s, OFF_POLL_BITS, [0x120006, 0x0001, 0x0003, 1])
        call_slot(e, s, OFF_POLL_BITS, [0x120008, 0x0002, 0x000F, 0])
        call_slot(e, s, OFF_ADD_WAIT, [25])
        call_slot(e, s, OFF_KICK_OFF)
        e.riu_wr16(0x1120, 0x0A, 0x0001)
        e.riu_wr16(0x1120, 0x0B, 0x0050)
        e.riu_wr16(0x1120, 0x0C, 0x0004)
        e.riu_wr16(0x1120, 0x0D, 0x0008)

    for fname in ('dbglvl', 'engdump', 'finalcmd', 'dumpcmd', 'irqevt', 'stat', 'dumpall'):
        stock = normalize_proc_text(read_proc_file(ve_p, fname), vp_p)
        if fname == 'dbglvl':
            res.check(f'{tag}:/proc/cmdq/dbglvl vendor spelling', stock.startswith('0:disbale '))
            stock = stock.replace('0:disbale ', '0:disable ', 1)
        res.eq(f'{tag}:/proc/cmdq/{fname} show output',
               normalize_proc_text(read_proc_file(oe_p, fname), op_p),
               stock)

    # Write tests (normal, NUL inside, over-length > 11, invalid, empty)
    for fname, payloads in (
        ('dbglvl', (b'3\n', b'1\x00extra\n', b'1' * 40, b'zzz\n', b'', b'3\n')),
        ('dumpcmd', (b'0\n', b'0\x00tail\n', b'1' * 40, b'zzz\n')),
        ('irqevt', (b'0\n', b'5\n', b'f\n', b'1\x00tail\n', b'zzz\n')),
        ('dumpall', (b'0\n', b'100\n', b'0\x00tail\n', b'zzz\n')),
        ('stat', (b'0\n', b'0\x00tail\n', b'zzz\n')),
    ):
        for pl in payloads:
            oe_p.clear_trace(); ve_p.clear_trace()
            label = f'{tag}:/proc/cmdq/{fname} write({pl!r})'
            stock = write_proc_file(ve_p, fname, pl)
            actual = write_proc_file(oe_p, fname, pl)
            old_len = len(pl[:11].split(b'\0', 1)[0])
            if old_len != len(pl):
                res.eq(f'{label} vendor consumes prefix', stock, old_len)
                res.eq(f'{label} decided consumes full write', actual, len(pl))
            else:
                res.eq(f'{label} ret', actual, stock)
            if fname == 'irqevt':
                res.eq(f'{tag}:/proc/cmdq/irqevt write({pl[:10]!r}) RIU writes',
                       oe_p.mmio_writes, ve_p.mmio_writes)
    # Verify dbglvl and stat show output after writes!
    res.eq(f'{tag}:/proc/cmdq/dbglvl show after writes',
           read_proc_file(oe_p, 'dbglvl'),
           read_proc_file(ve_p, 'dbglvl').replace('0:disbale ', '0:disable ', 1))
    res.eq(f'{tag}:/proc/cmdq/stat show after reset write',
           normalize_proc_text(read_proc_file(oe_p, 'stat'), op_p),
           normalize_proc_text(read_proc_file(ve_p, 'stat'), vp_p))

    long_level = b' ' * 16 + b'7\n'
    res.eq(f'{tag}:long dbglvl command vendor prefix',
           write_proc_file(ve_p, 'dbglvl', long_level), 11)
    res.eq(f'{tag}:decided long dbglvl command consumes all bytes',
           write_proc_file(oe_p, 'dbglvl', long_level), len(long_level))
    res.check(f'{tag}:long dbglvl command leaves vendor level',
              'dbglvl = 0x00000003' in read_proc_file(ve_p, 'dbglvl'))
    res.check(f'{tag}:decided long dbglvl command sets level',
              'dbglvl = 0x00000007' in read_proc_file(oe_p, 'dbglvl'))

    # a /proc file that cannot be made: stock takes back the later ones down to engdump and leaves dbglvl and the
    # directory; ours takes back every file it made and the directory
    removed = {}
    for side, env in zip(('vendor', 'ours'), pair()):
        env.cq['proc_fail'].add('irqevt')
        init_pool(env)
        get_service(env, 0, size=0x400)
        removed[side] = ([n for n, *_ in env.cq['proc_files']], [n for n, _ in env.cq['proc_removed']])
    res.eq(f'{tag}:decided /proc/cmdq file refused vendor', removed['vendor'][1],
           ['irqevt', 'dumpcmd', 'finalcmd', 'engdump'])
    res.eq(f'{tag}:decided /proc/cmdq file refused ours', sorted(removed['ours'][1]),
           sorted(removed['ours'][0] + ['cmdq']))

    # Proc teardown on last ReleaseSysCmdqService + recreate on re-acquire
    oe_p.cq['proc_removed'].clear(); ve_p.cq['proc_removed'].clear()
    oe_p.call('MHAL_CMDQ_ReleaseSysCmdqService', [0])
    ve_p.call('MHAL_CMDQ_ReleaseSysCmdqService', [0])
    for side, env in (('vendor', ve_p), ('ours', oe_p)):
        created = [n for n, *_ in env.cq['proc_files']]
        res.eq(f'{tag}:/proc/cmdq teardown on last ReleaseSys {side}',
               [n for n, _ in env.cq['proc_removed']], created + ['cmdq'])
        env.cq['proc_removed'].clear()
    res.eq(f'{tag}:DeinitMmap after last release',
           s32(oe_p.call('MHAL_CMDQ_DeinitCmdqMmapInfo')),
           s32(ve_p.call('MHAL_CMDQ_DeinitCmdqMmapInfo')))
    res.eq(f'{tag}:proc teardown after last release stays idempotent',
           oe_p.cq['proc_removed'], ve_p.cq['proc_removed'])
    res.eq(f'{tag}:vendor does not remove proc entries twice',
           ve_p.cq['proc_removed'], [])
    init_pool(oe_p)
    init_pool(ve_p)
    oe_p.cq['proc_files'].clear(); ve_p.cq['proc_files'].clear()
    get_service(oe_p, 0, size=0x200); get_service(ve_p, 0, size=0x200)
    res.eq(f'{tag}:/proc/cmdq recreated on re-acquire',
           sorted(n for n, _, _, _, _, _ in oe_p.cq['proc_files']),
           sorted(n for n, _, _, _, _, _ in ve_p.cq['proc_files']))

    # Compare the indexed form against each mask's observed broadcast.
    get_service(ve_p, 1, size=0x200); get_service(oe_p, 1, size=0x200)
    irq_regs = [{riu_va(bank, reg) for reg in (0x46, 0x47)} for bank in CMDQ_BANKS[:2]]
    broadcasts = {}
    for mask in (b'5', b'1', b'8'):
        payload = mask + b'\n'
        oe_p.clear_trace(); ve_p.clear_trace()
        res.eq(f'{tag}:irqevt legacy broadcast {mask!r} ret',
               write_proc_file(oe_p, 'irqevt', payload),
               write_proc_file(ve_p, 'irqevt', payload))
        broadcasts[mask] = ve_p.mmio_writes[:]
        res.eq(f'{tag}:irqevt legacy broadcast {mask!r} writes',
               oe_p.mmio_writes, broadcasts[mask])
        res.eq(f'{tag}:irqevt vendor broadcast {mask!r} reaches both engines',
               {a for a, _, _ in broadcasts[mask]},
               irq_regs[0] | irq_regs[1])

    for engine_id, addresses in ((1, irq_regs[1]), (8, set())):
        token = str(engine_id).encode()
        indexed = token + b' 5\n'
        oe_p.clear_trace(); ve_p.clear_trace()
        res.eq(f'{tag}:irqevt indexed {engine_id} ret',
               write_proc_file(oe_p, 'irqevt', indexed),
               write_proc_file(ve_p, 'irqevt', indexed))
        res.eq(f'{tag}:irqevt indexed {engine_id} vendor uses first token as broadcast mask',
               ve_p.mmio_writes, broadcasts[token])
        res.eq(f'{tag}:decided irqevt indexed {engine_id} selects the engine',
               oe_p.mmio_writes, [w for w in broadcasts[b'5'] if w[0] in addresses])

    # the write changes only the four error kinds' bits of the mask the engine has
    for e in (oe_p, ve_p):
        for bank in CMDQ_BANKS[:2]:
            e.riu_wr16(bank, 0x47, 0x00F0)
        e.clear_trace()
        write_proc_file(e, 'irqevt', b'5\n')
    res.eq(f'{tag}:irqevt keeps the mask bits outside the error kinds', oe_p.mmio_writes, ve_p.mmio_writes)

    # engdump: the forbidden-tag header per engine, the read pointer read always, the buffer's MIU in capitals
    def engdump_parts(e):
        txt = read_proc_file(e, 'engdump')
        return (txt.count('-- CMDQ forbidden tag'), re.findall(r's,e,w,r: .*', txt),
                re.findall(r'^ +0x\S+ +0x +?\S+ +(0x\S+) -', txt, re.M))
    res.eq(f'{tag}:engdump per engine', engdump_parts(oe_p), engdump_parts(ve_p))

    # stat as stock: the history's write index, «overwritten» once the kicks shown hold more than the ring, NULL by
    # opcode 0, INVALID for an unknown opcode; one selector for dumpcmd, dumpall and irqevt's label
    ve_h, oe_h = pair()
    hist = {}
    for side, e in (('vendor', ve_h), ('ours', oe_h)):
        _, pool, _ = init_pool(e, size=0x400)
        s = get_service(e, 0, size=0x80)
        for k in range(11):
            call_slot(e, s, OFF_WRITE_REG, [0x120004, k])
            call_slot(e, s, OFF_KICK_OFF)
            e.riu_wr16(0x1120, 0x0A, e.riu_rd16(0x1120, 0x08))
            e.riu_wr16(0x1120, 0x0B, e.riu_rd16(0x1120, 0x09))
        e.ko.write(pool + 0x08, struct.pack('<II', 0x12345678, 0x00ABCDEF))
        e.ko.write(pool + 0x18, struct.pack('<II', 0x0000FFFF, 0x05000000))
        hist[side] = (e, pool)
    stat_txt = {side: normalize_proc_text(read_proc_file(e, 'stat'), p) for side, (e, p) in hist.items()}

    # kick 7 wrote the ring's last two slots: stock walks its ring to the end pointer, two slots short, and shows the
    # two slots before them; ours shows the slots written
    def kick7(txt):
        i = txt.index('    [7]:')
        return txt[i:txt.index('    [', i + 1)]
    res.eq(f'{tag}:stat after 11 kicks on a 16-slot ring, kick 7 aside',
           stat_txt['ours'].replace(kick7(stat_txt['ours']), ''),
           stat_txt['vendor'].replace(kick7(stat_txt['vendor']), ''))
    res.check(f'{tag}:decided stat shows a kick that ends at the ring end in its own slots',
              'Command[+0x0060]' in kick7(stat_txt['vendor']) and 'Command[+0x0070]' in kick7(stat_txt['ours']))
    res.check(f'{tag}:stat after 11 kicks shows index, overwritten, NULL and INVALID',
              '(curr-max):(1-10)' in stat_txt['ours'] and 'overwritten' in stat_txt['ours']
              and 'INVALID' in stat_txt['ours'])
    for side, (e, _) in hist.items():
        write_proc_file(e, 'dumpall', b'1\n')
    res.eq(f'{tag}:irqevt label names the dump selector',
           read_proc_file(oe_h, 'irqevt'), read_proc_file(ve_h, 'irqevt'))
    sel_logs = {}
    for side, (e, _) in hist.items():
        e.logs.clear()
        read_proc_file(e, 'dumpcmd')
        quiet = not e.logs
        write_proc_file(e, 'dumpcmd', b'0\n')
        read_proc_file(e, 'dumpall')
        sel_logs[side] = (quiet, bool(e.logs))
    res.eq(f'{tag}:dumpall and dumpcmd share one selector', sel_logs['ours'], sel_logs['vendor'])
    for side, (e, _) in hist.items():
        write_proc_file(e, 'dumpcmd', b'3\n')
    res.check(f'{tag}:decided stat command lines name their engine, vendor the dump selector',
              '\t[CMDQ_3]' in read_proc_file(ve_h, 'stat') and '\t[CMDQ_0]' in read_proc_file(oe_h, 'stat'))

    # dbglvl's bits add lines to actions: 1 the setup and each queued command, 2 the wrap, 4 events
    def dbg_actions(path, level):
        e = make_cmdq_env(path)
        init_pool(e, size=0x400)
        get_service(e, 2, size=0x80)
        write_proc_file(e, 'dbglvl', b'%d\n' % level)
        said = []

        def act(fn):
            e.logs.clear()
            fn()
            said.append(len(e.logs))
        s = None

        def service():
            nonlocal s
            s = get_service(e, 0, size=0x80)
        act(service)
        act(lambda: call_slot(e, s, OFF_WRITE_REG, [0x120004, 1]))
        act(lambda: call_slot(e, s, OFF_KICK_OFF))
        for r in (0x0A, 0x0B):
            e.riu_wr16(0x1120, r, e.riu_rd16(0x1120, r - 2))
        act(lambda: call_slot(e, s, OFF_WRITE_REG, [0x120004, 2]))
        act(lambda: [call_slot(e, s, OFF_WRITE_REG, [0x120004, k]) for k in range(13)])
        act(lambda: call_slot(e, s, OFF_CMD_DELAY, [1000]))
        e.riu_wr16(0x1120, 0x44, 0x0100)
        act(lambda: fire_shared_irq(e, 0x31))
        d = get_service(e, 1, size=0x80, force_riu=1)
        act(lambda: call_slot(e, d, OFF_KICK_OFF))
        return said
    quiet = {path: dbg_actions(path, 0) for path in (ours_ko, vendor_ko)}
    for level in (1, 2, 4):
        res.eq(f'{tag}:dbglvl {level}: the actions it adds lines to',
               *([n > q for n, q in zip(dbg_actions(path, level), quiet[path])] for path in (ours_ko, vendor_ko)))

    # 100 written: dumpcmd and dumpall show 1 MiB of commands from engine 0's buffer on
    wide = {}
    for side, path in (('vendor', vendor_ko), ('ours', ours_ko)):
        e = make_cmdq_env(path)
        _, pool, _ = init_pool(e, size=0x100400)
        get_service(e, 0, size=0x400)
        e.ko.write(pool + 0x1000, bytes(range(256)))
        e.logs.clear()
        write_proc_file(e, 'dumpall', b'100\n')
        printed = bool(e.logs)
        txt = read_proc_file(e, 'dumpcmd').replace(f'{pool:08x}', '<POOL_VA>')
        wide[side] = (printed, txt.count('\n'), txt[:200], txt.split('\n')[510:520], read_proc_file(e, 'dumpall') == read_proc_file(e, 'dumpcmd'))
    res.eq(f'{tag}:dumpall 100: the 1 MiB view', wide['ours'], wide['vendor'])

    # --- Group G: decided error handling ---
    def guard_env(path):
        env = make_cmdq_env(path, map_early_phys=True)
        return env

    def check_guard(label, action, vendor_result, ours_result):
        for side, path, expected in (('vendor', vendor_ko, vendor_result),
                                     ('ours', ours_ko, ours_result)):
            env = guard_env(path)
            res.eq(f'{tag}:decided {label} {side}',
                   cmdq_outcome(lambda: action(env)), expected)

    def early_zero(env):
        info = env.ko.alloc(struct.pack('<BBBBIIIII', 0, 0, 0, 0,
                                        0x05000000, 0x25000000, 0, 16, 0))
        return s32(env.call('MHAL_CMDQ_DirectModeEarlyRun', [0, info]))

    def negative_service(env):
        init_pool(env)
        return get_service(env, -1)

    def direct_index(env, index):
        return env.call('MHAL_CMDQ_GetSysCmdqServiceBufferDirectMode', [index, 0])

    def create_script(env):
        desc = b's\0'.ljust(32, b'\0') + struct.pack('<HH', 0x100, 16)
        return env.call('MHAL_CMDQ_CreateMemoryScriptCmdq', [env.ko.alloc(desc)])

    def script_delay(env):
        init_pool(env)
        hw = get_service(env, 0)
        script = create_script(env)
        return s32(env.call(env.ko.u32(hw + OFF_CMD_DELAY), [script, 1000]))

    def stat_invalid(env):
        init_pool(env)
        get_service(env, 0)
        return write_proc_file(env, 'stat', b'bad\n')

    fault = 'unmapped memory access'
    check_guard('InitCmdqMmapInfo(NULL)',
                lambda env: s32(env.call('MHAL_CMDQ_InitCmdqMmapInfo', [0])), fault, -1)
    check_guard('HostControlSlave(NULL)',
                lambda env: s32(env.call('MHAL_CMDQ_HostControlSlave', [0, 0, 0, 0, 0])),
                fault, -1)
    check_guard('DirectModeEarlyRun(size=0)', early_zero, fault, -1)
    check_guard('GetSysCmdqService(-1)', negative_service, fault, 0)
    ve_s, oe_s = guard_env(vendor_ko), guard_env(ours_ko)
    init_pool(ve_s)
    init_pool(oe_s)
    first, second = (direct_index(ve_s, i) for i in (0, 1))
    res.check(f'{tag}:decided DirectMode(-1) vendor pointer before first slot',
              0 < direct_index(ve_s, -1) < first < second)
    res.eq(f'{tag}:decided DirectMode(-1) ours', direct_index(oe_s, -1), 0)
    check_guard('CmdDelay on MemScript', script_delay, 0, -1)
    check_guard('/proc/cmdq/stat out-of-range hex', stat_invalid, fault, 4)

    for side, path in (('vendor', vendor_ko), ('ours', ours_ko)):
        env = guard_env(path)
        init_pool(env, size=0x200)
        res.eq(f'{tag}:GetSys OOM returns NULL {side}', get_service(env, 0, size=0x400), 0)
        retry = cmdq_outcome(lambda: get_service(env, 0, size=0x100))
        if side == 'vendor':
            res.eq(f'{tag}:decided GetSys OOM retry vendor', retry, fault)
        else:
            res.check(f'{tag}:decided GetSys OOM retry ours', isinstance(retry, int) and retry != 0)

    def script_stat(env):
        init_pool(env, size=0x200)
        hw = get_service(env, 0, size=0x100)
        script = create_script(env)
        call_slot(env, hw, OFF_WRITE_REG, [0x120004, 0x1234])
        call_slot(env, hw, OFF_KICK_OFF)
        before = read_proc_file(env, 'stat')
        res.check(f'{tag}:stat shows the ring command before the script', '0x1234' in before)
        call_slot(env, script, OFF_WRITE_SEQ, [0x120004, 2, 0x5678])
        kicks.append(s32(env.call(env.ko.u32(script + OFF_KICK_SCRIPT), [hw, script])))
        return read_proc_file(env, 'stat')

    # the engine read its ring, so the script's pad finds the read pointer off the script: the kick is refused
    kicks = []
    res.eq(f'{tag}:decided stat after KickOffMemScriptCmdq vendor',
           cmdq_outcome(lambda: script_stat(guard_env(vendor_ko))), fault)
    stat = script_stat(guard_env(ours_ko))
    res.check(f'{tag}:decided stat after KickOffMemScriptCmdq ours',
              '[CMDQ_0]' in stat and '0x1234' not in stat)
    res.eq(f'{tag}:KickOffMemScriptCmdq of an odd script after a ring kick', kicks[1], kicks[0])


def main():
    ap = argparse.ArgumentParser(description='Compare microcam-mhal CMDQ block against vendor mhal.ko')
    ap.add_argument('--vendor', default=DEF_VENDOR, help='vendor mhal.ko path')
    ap.add_argument('--ours', default=DEF_OURS, help='our full mhal.ko')
    ap.add_argument('-v', '--verbose', action='store_true')
    args = ap.parse_args()

    res = Runner(verbose=args.verbose)
    run_cmdq_suite(res, args.vendor, args.ours, tag='full-cmdq')

    print(f'\nSUMMARY: {res.passed} passed, {res.failed} failed')
    sys.exit(1 if res.failed else 0)


if __name__ == '__main__':
    main()

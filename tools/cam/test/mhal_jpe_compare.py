#!/usr/bin/env python3
"""Compare microcam-mhal's JPE block against vendor mhal.ko under Unicorn.

Feeds identical calls, inputs, and initial RIU/DT/CMDQ/clock/OTP states to both
compiled ARM Thumb-2 modules via mhal_emu.py (koload.py) and compares:
  - all 16 exported MHAL_JPE_* symbols plus jpe_probe / jpe_remove;
  - /dev/jpe chrdev fops, sysfs jpe_clock & jpe_rc, CCF clocks, and OTP2 0x101F
    throughput caps;
  - GetDevConfig (all 7 valid IDs, bad size/ver/NULL, module params);
  - CreateInstance / DestroyInstance (16-slot limit), QueryBufSize;
  - SetParam / GetParam across all 0x8002xxxx and 0x8003xxxx IDs and edge cases;
  - EncodeOneFrame & BarrierOneFrame (direct & CMDQ, NV12/NV21/YUYV/YVYU, crops,
    wide pitch > 4080, MIU1, restart intervals, one-shot COM user data with 0xFF
    stuffing, header omit, APP15 mod-16 alignment, Q-tables + TBC transpose,
    input modes 0..4, 2-slot EncQ, g_parallel_chn_inq mutex behavior);
  - GetEngStatus (all IRQ bits, CamOsInInterrupt, 2-job CMDQ reg7f, reg44/45 start and write pointer by reg3b bit 13),
    EncodeAddOutBuff (window chaining + errors), EncodeCancel (direct/IMI/CMDQ),
    CheckInstanceStatus (idle/busy/stalled/done/dropped), EncodeFrameDone (totals,
    drop flag, flush callback, VcodecDumpBuffer, clock power-off), IsrProc;
  - CBR rate control (ours on its own, decided) and its sysfs jpe_rc; a CBR frame's done results;
  - /proc/jpe/{dev_info, ctx_info, dump_dbg};
  - frame ends across two CMDQ channels (ctx_info counts, status, clocks), a missed job number, a done asked too
    early, a frame with no size, IMI overflow with a finished job waiting, a stall at the first macroblock,
    AddOutBuff with no job, user data across a cancel, CMDQ with no room, the input and output dumps;

Where ours answers otherwise on purpose a check marked «decided» holds both sides: what the
vendor's block does and what ours does, the latter built from a vendor run wherever the decision leaves it the same.

usage: mhal_jpe_compare.py [--vendor KO] [--ours KO] [-v]
  needs: uv run --with-requirements tools/cam/test/requirements.txt (the pinned unicorn, pyelftools).
  Exits 0 when all checks pass, 1 on any mismatch."""
import argparse
import os
import re
import struct
import sys

from unicorn import UC_HOOK_CODE, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE
from unicorn.arm_const import (
    UC_ARM_REG_LR, UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_SP,
)

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
from mhal_emu import (  # noqa: E402
    MhalEmu, riu_va, s32, fmt_c,
)
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

SYSROOT = hostconf.get('MICROCAM_SYSROOT')
DEF_VENDOR = os.path.join(SYSROOT, 'miservice/modules/4.9.227/mhal.ko')
DEF_OURS = os.path.join(REPO, 'kmods/microcam-mhal/mhal.ko')
JPE_PARENT_RATES = (480000000, 432000000, 384000000, 320000000, 288000000, 216000000)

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
            if len(g_s) > 400:
                g_s = g_s[:400] + '...'
            if len(w_s) > 400:
                w_s = w_s[:400] + '...'
            print(f'FAIL {name}:\n  ours  = {g_s}\n  stock = {w_s}')


def _parse_sscanf(s, fmt):
    """Minimal sscanf matching JPE's sysfs/proc formats."""
    s = s.strip()
    if fmt in ('%d_%u_%d_%d_%d_%d_%d', '%d_%u_%d_%d_%d'):   # jpe_rc: the vendor's, ours
        parts = s.split('_')
        out = []
        for p in parts[:fmt.count('%')]:
            try:
                out.append(int(p, 10))
            except ValueError:
                break
        return out
    if fmt == '%li %li':
        parts = s.split()
        out = []
        for p in parts[:2]:
            try:
                out.append(int(p, 0))
            except ValueError:
                break
        return out
    if '%s' in fmt or '%15s' in fmt:
        parts = s.split()
        if len(parts) >= 5:
            try:
                return [parts[0], int(parts[1], 10), int(parts[2], 10), int(parts[3], 10), parts[4]]
            except ValueError:
                return []
        return []
    return []


def make_jpe_env(ko_path, *, parent_rates=JPE_PARENT_RATES,
                 extra_clks=0, in_irq=0, dt_override=None, otp_regs=None,
                 mono_ns=1_000_000_000, fire_num=2, parallel_inq=1,
                 set_params=True, fail=None):
    st = {
        'in_irq': in_irq,
        'mono_ns': mono_ns,
        'flushes': [],
        'flush_cb_lrs': [],
        'procs': {},
        'proc_dirs': [],
        'seq_buf': bytearray(),
        'symlinks': [],
        'parent_hws': {},
        'clk_hws': {},
        'tbc_mem': [0] * 256,
        'tbc_wdata': 0,
        'tbc_slow': 1,        # the read of reg 49 that first shows a port operation done (1: the first)
        'tbc_reads': 0,
        'tbc_wrong': 0,       # read-backs still to come out wrong
        'cmdq_ops': [],
        'cmdq_lrs': [],
        'cmdq_avail_seq': [],
        'pdev_res': {},
        'wp_pair': None,      # optional (start_w, end_w): regs 44/45 read start_w while 3b bit 13 is up, end_w after
        'wp_start_shown': False,
        'dump_calls': [],
        'mtx_ops': [],
        'lock_kinds': [],
        'cdev_fops': None,
    }
    env_ref = [None]

    def h_in_irq(m, a):
        return st['in_irq']

    def h_mono_time(m, a):
        sec = st['mono_ns'] // 1_000_000_000
        nsec = st['mono_ns'] % 1_000_000_000
        m.write(a[0], struct.pack('<II', sec & 0xFFFFFFFF, nsec & 0xFFFFFFFF))
        return 0

    def h_mem_flush(m, a):
        st['flushes'].append((a[0], a[1]))
        return 0

    def h_div_u64_rem(m, a):
        num = a[0] | (a[1] << 32)
        den = a[2] | (a[3] << 32)
        rem_p = m.stack_arg(0)
        q, r = (divmod(num, den) if den else (0, 0))
        if rem_p:
            m.write(rem_p, struct.pack('<Q', r))
        return (q & 0xFFFFFFFF, (q >> 32) & 0xFFFFFFFF)

    def h_div_u64(m, a):
        num = a[0] | (a[1] << 32)
        den = a[2] | (a[3] << 32)
        q = (num // den) if den else 0
        return (q & 0xFFFFFFFF, (q >> 32) & 0xFFFFFFFF)

    def h_div_s64(m, a):
        num = a[0] | (a[1] << 32)
        den = a[2] | (a[3] << 32)
        if num & (1 << 63):
            num -= (1 << 64)
        if den & (1 << 63):
            den -= (1 << 64)
        q = int(num / den) if den else 0
        qu = q & 0xFFFFFFFFFFFFFFFF
        return (qu & 0xFFFFFFFF, (qu >> 32) & 0xFFFFFFFF)

    def h_camos_div_s64(m, a):
        num = a[0] | (a[1] << 32)
        den = a[2] | (a[3] << 32)
        if num & (1 << 63):
            num -= (1 << 64)
        if den & (1 << 63):
            den -= (1 << 64)
        rem_p = m.stack_arg(0)
        if den == 0:
            q, r = 0, 0
        else:
            q = int(num / den)
            r = num - q * den
        if rem_p:
            m.write(rem_p, struct.pack('<q', r))
        qu = q & 0xFFFFFFFFFFFFFFFF
        return (qu & 0xFFFFFFFF, (qu >> 32) & 0xFFFFFFFF)

    def h_copy_from_user(m, a):
        dst, src, n = a[0], a[1], a[2]
        if n:
            m.write(dst, m.read(src, n))
        return 0

    def h_platform_get_resource(m, a):
        pdev, rtype, idx = a[0], a[1], a[2]
        key = (pdev, rtype, idx)
        if key in st['pdev_res']:
            return st['pdev_res'][key]
        compat = env_ref[0]._pdevs.get(pdev)
        if compat and rtype == 0x200:
            regs = env_ref[0].dt[compat].get('reg', [])
            if idx < len(regs):
                start, length = regs[idx]
                rp = m.alloc(struct.pack('<QQII', start, start + length - 1, 0, 0x200))
                st['pdev_res'][key] = rp
                return rp
        return 0

    def h_sysfs_create_link(m, a):
        name = m.cstr(a[2]).decode('latin1') if a[2] else ''
        st['symlinks'].append((a[0], a[1], name))
        return 0

    def h_sysfs_remove_link(m, a):
        name = m.cstr(a[1]).decode('latin1') if a[1] else ''
        st['symlinks'] = [x for x in st['symlinks'] if (x[0], x[2]) != (a[0], name)]
        return 0

    def h_proc_mkdir(m, a):
        name = m.cstr(a[0]).decode('latin1') if a[0] else ''
        p = m.alloc(name.encode('latin1') + b'\0' + bytes(16))
        st['proc_dirs'].append((name, a[1], p))
        return p

    def h_proc_create_data(m, a):
        name = m.cstr(a[0]).decode('latin1') if a[0] else ''
        mode, parent, fops = a[1], a[2], a[3]
        data_p = m.stack_arg(0)
        p = m.alloc(name.encode('latin1') + b'\0' + bytes(16))
        st['procs'][name] = {'mode': mode, 'parent': parent, 'fops': fops, 'data': data_p, 'entry': p}
        return p

    def h_remove_proc_entry(m, a):
        name = m.cstr(a[0]).decode('latin1') if a[0] else ''
        st['procs'].pop(name, None)
        return 0

    def h_single_open(m, a):
        m.write(a[0], struct.pack('<II', a[1], a[2]))
        return 0

    def h_seq_printf(m, a):
        txt = fmt_c(m, a[1], a[2:])
        st['seq_buf'].extend(txt.encode('latin1'))
        return 0

    def h_seq_puts(m, a):
        if a[1]:
            st['seq_buf'].extend(m.cstr(a[1]))
        return 0

    def h_sscanf(m, a):
        s = m.cstr(a[0]).decode('latin1') if a[0] else ''
        fmt = m.cstr(a[1]).decode('latin1') if a[1] else ''
        vals = _parse_sscanf(s, fmt)
        arg_ptrs = [a[2], a[3]] + [m.stack_arg(i) for i in range(6)]
        for i, v in enumerate(vals):
            p = arg_ptrs[i]
            if not p:
                continue
            if isinstance(v, str):
                m.write(p, v.encode('latin1') + b'\0')
            else:
                m.write(p, struct.pack('<i', v))
        return len(vals)

    def h_clk_get_hw(m, a):
        clk_p = a[0]
        if not clk_p:
            return 0
        if clk_p not in st['clk_hws']:
            hw = m.alloc(struct.pack('<IIII', 0, clk_p, 0, 0))
            st['clk_hws'][clk_p] = hw
        return st['clk_hws'][clk_p]

    def h_clk_get_parent_by_index(m, a):
        idx = a[1]
        if idx >= len(parent_rates):
            return 0
        if idx not in st['parent_hws']:
            rate = parent_rates[idx]
            clk_p = env_ref[0]._alloc_clk(f'jpe_p{idx}_{rate}')
            env_ref[0]._clks[clk_p]['rate'] = rate
            hw_p = m.alloc(struct.pack('<IIII', 0, clk_p, 0, 0))
            st['parent_hws'][idx] = hw_p
        return st['parent_hws'][idx]

    def h_clk_hw_get_rate(m, a):
        if not a[0]:
            return 0
        clk_p = m.u32(a[0] + 4)
        return env_ref[0]._clks.get(clk_p, {}).get('rate', 0)

    def h_usleep_range(m, a):
        return env_ref[0]._usleep(m, [a[0]])

    def h_mutex_lock(m, a):
        st['mtx_ops'].append(('lock', a[0]))
        st['lock_kinds'].append('mutex')
        return env_ref[0]._mutex_lock(m, a)

    def h_mutex_unlock(m, a):
        st['mtx_ops'].append(('unlock', a[0]))
        return env_ref[0]._mutex_unlock(m, a)

    def h_cdev_init(m, a):
        st['cdev_fops'] = a[1]
        return env_ref[0]._cdev_init(m, a)

    def h_mem_map(m, a):
        return m.alloc(bytes(max(a[1], 16)))

    def h_camfs_open(m, a):
        if a[0]:
            m.write(a[0], struct.pack('<I', m.alloc(bytes(16))))
        return 0

    def h_flush_cb(m, a):
        st['flush_cb_lrs'].append(m.u.reg_read(UC_ARM_REG_LR) & ~1)
        st['flushes'].append(('cb', a[0], a[1]))
        return 0

    dt = {
        'sstar,cedric-jpe': {
            'status': 'ok',
            'reg': [(0x1F2C4000, 0x200)],
            'interrupts': [0x3D],
            'clocks': ['CKG_jpe'] + [f'CKG_jpe_aux{i}' for i in range(1, extra_clks + 1)],
        }
    }
    if dt_override is not None:
        dt = dt_override

    extra_handlers = {
        'CamOsInInterrupt': h_in_irq,
        'CamOsGetMonotonicTime': h_mono_time,
        'CamOsMemFlush': h_mem_flush,
        'mhal_mem_flush': h_mem_flush,
        'CamOsMathDivU64': h_div_u64_rem,
        'CamOsMathDivS64': h_camos_div_s64,
        'div64_u64': h_div_u64,
        'div64_u64_rem': h_div_u64_rem,
        'div64_s64': h_div_s64,
        'arm_copy_from_user': h_copy_from_user,
        'CamOsCopyFromUpperLayer': h_copy_from_user,
        'platform_get_resource': h_platform_get_resource,
        'CamPlatformGetResource': h_platform_get_resource,
        'sysfs_create_link': h_sysfs_create_link,
        'CamSysfsCreateLink': h_sysfs_create_link,
        'sysfs_remove_link': h_sysfs_remove_link,
        'proc_mkdir': h_proc_mkdir,
        'proc_create_data': h_proc_create_data,
        'remove_proc_entry': h_remove_proc_entry,
        'single_open': h_single_open,
        'seq_printf': h_seq_printf,
        'seq_puts': h_seq_puts,
        'sscanf': h_sscanf,
        '__clk_get_hw': h_clk_get_hw,
        '__CamClkGetHw': h_clk_get_hw,
        'clk_hw_get_parent_by_index': h_clk_get_parent_by_index,
        'CamClkGetParentByIndex': h_clk_get_parent_by_index,
        'clk_hw_get_rate': h_clk_hw_get_rate,
        'CamClkHwGetRate': h_clk_hw_get_rate,
        'usleep_range': h_usleep_range,
        'mutex_lock': h_mutex_lock,
        '_raw_spin_lock_irqsave': lambda m, a: st['lock_kinds'].append('spin_irqsave') or 0,
        'CamOsSpinLockIrqSave': lambda m, a: st['lock_kinds'].append('spin_irqsave') or 0,
        '_raw_spin_lock': lambda m, a: st['lock_kinds'].append('spin') or 0,
        'CamOsSpinLock': lambda m, a: st['lock_kinds'].append('spin') or 0,
        'mutex_unlock': h_mutex_unlock,
        'CamOsMutexLock': h_mutex_lock,
        'CamOsMutexUnlock': h_mutex_unlock,
        'cdev_init': h_cdev_init,
        'CamOsMemMap': h_mem_map,
        'CamOsMemUnmap': lambda m, a: 0,
        'CamFsOpen': h_camfs_open,
        'CamFsWrite': lambda m, a: a[2],
        'CamFsClose': lambda m, a: 0,
        '__jpe_flush_cb': h_flush_cb,
    }
    # a probe step made to fail: its kernel calls answer as a refusal
    if fail:
        for sym in PROBE_FAILS[fail][0]:
            extra_handlers[sym] = (lambda v: lambda m, a: v)(PROBE_FAILS[fail][1] & 0xFFFFFFFF)

    env = MhalEmu(ko_path, extra_handlers=extra_handlers, dt=dt)
    env_ref[0] = env
    env.jpe = st

    if set_params:
        for pn, val, fmt_p in (
            ('mhal_jpe.g_perctx_fire_num', fire_num, '<i'),
            ('mhal_jpe.g_parallel_chn_inq', parallel_inq, '<H'),
        ):
            for sym_cand in (
                'mhal_param_jpe_perctx_fire_num' if 'fire' in pn else 'mhal_param_jpe_parallel_chn_inq',
                'g_perctx_fire_num' if 'fire' in pn else 'g_parallel_chn_inq',
            ):
                if sym_cand in env.ko.syms:
                    env.ko.write(env.ko.syms[sym_cand], struct.pack(fmt_p, val))

    if otp_regs:
        for reg, val in otp_regs.items():
            env.riu_wr16(0x101F, reg, val)

    # Hardware TBC (regs 48/49/4a/4b) + output window start / write pointer (regs 44/45 by 3b bit 13) hooks on bank 0x1620
    va_48 = riu_va(0x1620, 0x48)
    va_49 = riu_va(0x1620, 0x49)
    va_4a = riu_va(0x1620, 0x4a)
    va_4b = riu_va(0x1620, 0x4b)
    va_3b = riu_va(0x1620, 0x3b)
    va_44 = riu_va(0x1620, 0x44)
    va_45 = riu_va(0x1620, 0x45)

    def tbc_out(uc, idx):
        v = st['tbc_mem'][idx]
        if st['tbc_wrong']:
            st['tbc_wrong'] -= 1
            v ^= 0xFF
        uc.mem_write(va_4b, struct.pack('<H', v))

    def tbc_started(uc, r49):
        st['tbc_reads'] = 0
        uc.mem_write(va_49, struct.pack('<H', r49 | (4 if st['tbc_slow'] <= 1 else 0)))

    def on_jpe_wr(uc, access, addr, size, val, ud):
        if addr == va_4a:
            st['tbc_wdata'] = val & 0xFFFF
        elif addr == va_49:
            st['tbc_cmd'] = val & 0xFFFF
            idx = (val >> 8) & 0xFF
            if val & 1:
                st['tbc_mem'][idx] = st['tbc_wdata']
                uc.mem_write(va_4b, struct.pack('<H', st['tbc_wdata']))
                tbc_started(uc, val & 0xFFFF)
            elif (val & 2) == 0:
                tbc_out(uc, idx)
                tbc_started(uc, val & 0xFFFF)
        elif addr == va_48 and (val & 0x1000):
            r49 = st.get('tbc_cmd', 0)
            idx = (r49 >> 8) & 0xFF
            if r49 & 1:
                st['tbc_mem'][idx] = st['tbc_wdata']
            else:
                tbc_out(uc, idx)
            tbc_started(uc, r49)
        elif addr == va_3b:
            st['wp_start_shown'] = bool(val & 0x2000)

    def on_jpe_rd(uc, access, addr, size, val, ud):
        if st['wp_pair'] is not None:
            start_w, end_w = st['wp_pair']
            w = start_w if st['wp_start_shown'] else end_w
            if addr == va_44:
                uc.mem_write(va_44, struct.pack('<H', w & 0xFFFF))
            elif addr == va_45:
                uc.mem_write(va_45, struct.pack('<H', (w >> 16) & 0x3FFF))

    def on_tbc_rd(uc, access, addr, size, val, ud):
        st['tbc_reads'] += 1
        if st['tbc_reads'] == st['tbc_slow']:
            uc.mem_write(va_49, struct.pack('<H', st.get('tbc_cmd', 0) | 4))

    env.u.hook_add(UC_HOOK_MEM_READ, on_tbc_rd, begin=va_49, end=va_49 + 1)
    env.u.hook_add(UC_HOOK_MEM_WRITE, on_jpe_wr, begin=riu_va(0x1620, 0x3b), end=va_4b + 3)
    env.u.hook_add(UC_HOOK_MEM_READ, on_jpe_rd, begin=va_44, end=va_45 + 3)
    return env


def setup_cmdq_table(env):
    """Allocate a 0x98-byte CMDQ interface vtable recording every slot call and LR."""
    st = env.jpe

    def mk(name):
        def fn(m, a):
            st['cmdq_lrs'].append(m.u.reg_read(UC_ARM_REG_LR) & ~1)
            if name == 'check_avail':
                st['cmdq_ops'].append((name, a[1]))
                if st['cmdq_avail_seq']:
                    return st['cmdq_avail_seq'].pop(0)
                return 1000
            if name == 'write_mask':
                st['cmdq_ops'].append((name, a[1], a[2] & 0xFFFF, a[3] & 0xFFFF))
                return 0
            if name == 'write_reg':
                st['cmdq_ops'].append((name, a[1], a[2] & 0xFFFF))
                return 0
            if name == 'write_multi':
                buf_p, cnt = a[1], a[2]
                items = []
                for i in range(cnt):
                    ad, vl = struct.unpack('<II', m.read(buf_p + i * 8, 8))
                    items.append((ad, vl & 0xFFFF))
                st['cmdq_ops'].append((name, cnt, items))
                return 0
            if name == 'poll_bits':
                eq = m.stack_arg(0) & 0xFF
                st['cmdq_ops'].append((name, a[1], a[2] & 0xFFFF, a[3] & 0xFFFF, eq))
                return 0
            if name == 'wait_evt':
                st['cmdq_ops'].append((name, a[1]))
                return 0
            st['cmdq_ops'].append((name, a[1], a[2], a[3]))
            return 0
        return fn

    slots = {
        0x0C: 'check_avail',
        0x18: 'write_mask',
        0x24: 'write_reg',
        0x28: 'write_multi',
        0x2C: 'poll_bits',
        0x30: 'wait_evt',
    }
    tbl = env.ko.alloc(bytes(0x98))
    for off, nm in slots.items():
        sname = f'__jpe_cmdq_{nm}'
        env.ko.h[sname] = mk(nm)
        stub = env.ko.add_stub(sname)
        env.ko.write(tbl + off, struct.pack('<I', stub))
    return tbl


def bank_writes(env):
    base = riu_va(0x1620, 0)
    out = []
    for va, sz, val in env.mmio_writes:
        if base <= va < base + 0x200:
            out.append(((va - base) // 4, val & 0xFFFF))
        else:
            out.append((va, val & 0xFFFF))
    return out


# The registers the engine acts on as they are written: control (reset, start), TBC window and port, IRQ clear, mask
# and IP control, output-window port. Every other register is a setting the engine takes at the start.
JPE_EVENT_REGS = {0x00, 0x03, 0x1D, 0x22, 0x23, 0x26, 0x2C, 0x3B, 0x3C, 0x3D, 0x3E, 0x48, 0x49, 0x4A, 0x4B}


def cmdq_stream(env):
    """The queue's calls as one stream: a write as (reg, val) — bank 0x1620 by register, a multi-write unfolded —
    a poll as ('poll', reg, val, mask, eq), a room check as ('avail', commands asked for)."""
    base = (riu_va(0x1620, 0) & 0xFFFFFF) >> 1

    def reg(addr):
        return (addr - base) // 2 if 0 <= addr - base < 0x100 else addr
    out = []
    for op in env.jpe['cmdq_ops']:
        if op[0] == 'write_reg':
            out.append((reg(op[1]), op[2]))
        elif op[0] == 'write_multi':
            out += [(reg(a), v) for a, v in op[2]]
        elif op[0] == 'poll_bits':
            out.append(('poll', reg(op[1]), *op[2:]))
        elif op[0] == 'check_avail':
            out.append(('avail', op[1]))
        else:
            out.append(op)
    return out


def stock_without_repeats(stream):
    """Stock's fire without the writes ours leaves out: after the reset release, a
    value written again to reg 00, 18, 1d or 5f; reg 3b = 0 written over at once by 3b = 0x400."""
    out, last, released = [], {}, False

    def drop():
        # a room check before it asked for this write too
        for j, o in enumerate(out):
            if o[0] == 'avail':
                out[j] = ('avail', o[1] - 1)
    for i, op in enumerate(stream):
        if isinstance(op[0], int) and op[0] < 0x80:
            r, v = op
            if r == 0x3B and v == 0 and i + 1 < len(stream) and stream[i + 1] == (0x3B, 0x400):
                drop()
                continue
            if released and r in (0x00, 0x18, 0x1D, 0x5F) and last.get(r) == v:
                drop()
                continue
            released |= (r == 0x00 and bool(v & 2))
            last[r] = v
        out.append(op)
    return out


def engine_view(stream):
    """What the engine can tell of a write stream: the writes and polls of JPE_EVENT_REGS in their order, and before
    each write of reg 00 the settings written so far. Bit 2 of reg 49 (TBC done) is read-only. A room check: the
    commands asked for less those that follow, or none followed."""
    out, settings = [], {}
    for i, op in enumerate(stream):
        if op[0] == 'avail':
            after = sum(1 for o in stream[i + 1:] if o[0] != 'avail')
            out.append(('avail', op[1] - after if after else 'nothing written'))
            continue
        if isinstance(op[0], int) and op[0] < 0x80:
            r, v = op
            if r not in JPE_EVENT_REGS:
                settings[r] = v
                continue
            if r == 0x00:
                out.append(('settings', tuple(sorted(settings.items()))))
            out.append((r, v & ~4 if r == 0x49 else v))
        else:
            out.append(op)
    return out


def fire_seen(env, stock, queue=False):
    """A fire as the engine sees it (engine_view); stock's without the writes ours leaves out."""
    s = cmdq_stream(env) if queue else bank_writes(env)
    return engine_view(stock_without_repeats(s) if stock else s)


def queue_calls(env, fn, stock):
    """The queue calls of a fire as the engine sees them; of anything else, their names."""
    if fn == 'MHAL_JPE_EncodeOneFrame':
        return fire_seen(env, stock, True)
    return [op[0] if isinstance(op, tuple) else op for op in env.jpe['cmdq_ops']]


PROBE_FAILS = {
    'resource': (('platform_get_resource', 'CamPlatformGetResource'), 0),
    'chrdev': (('alloc_chrdev_region',), -16),
    'cdev': (('cdev_add',), -12),
    'class dev': (('device_create', 'CamDeviceCreate'), 0),
    'link': (('sysfs_create_link', 'CamSysfsCreateLink'), -17),
    'set rate': (('clk_set_rate', 'CamClkSetRate'), -22),
    'enable': (('clk_enable', 'CamClkEnable'), -5),
}


def probe_dev(env, *, compat='sstar,cedric-jpe'):
    pdev = env.make_dt_pdev(compat)
    r = s32(env.call('jpe_probe', [pdev]))
    dev_out = env.ko.alloc(bytes(4))
    env.call('MHAL_JPE_CreateDevice', [0, dev_out])
    dev = env.ko.u32(dev_out)
    # Balance the extra CreateDevice ref so refcnt stays at 1 from jpe_probe
    env.call('MHAL_JPE_DestroyDevice', [dev])
    return r, pdev, dev


def outcome(env, fn, args):
    """The call's return value, or 'fault' where it reads or writes unmapped memory."""
    try:
        return s32(env.call(fn, args))
    except RuntimeError as exc:
        if '_UNMAPPED' not in str(exc):
            raise
        return 'fault'


def setup_channel(env, dev, *, w=320, h=240, fmt=0, rc_type=0xB, qf_or_br=80,
                  fps_n=30, fps_d=1, max_qf=90, min_qf=1,
                  albuf_phys=0x22000000, albuf_sz=0x1000, custom_q=None):
    inst_p = env.ko.alloc(bytes(4))
    r_ci = s32(env.call('MHAL_JPE_CreateInstance', [dev, inst_p]))
    inst = env.ko.u32(inst_p)
    env.call('MHAL_JPE_SetParam', [inst, 0x80020001, env.ko.alloc(struct.pack('<IIIII', 0x14, 1, w, h, fmt))])

    rc = bytearray(0xB0)
    struct.pack_into('<IIII', rc, 0, 0xB0, 2, rc_type, qf_or_br)
    if custom_q is not None:
        rc[0x10:0x50] = custom_q[0]
        rc[0x50:0x90] = custom_q[1]
    else:
        gp = env.ko.alloc(struct.pack('<II', 0xB0, 2) + bytes(0xA8))
        env.call('MHAL_JPE_GetParam', [inst, 0x80020003, gp])
        rc[0x10:0x90] = env.ko.read(gp + 0x10, 0x80)
    struct.pack_into('<IIII', rc, 0x90, fps_n, fps_d, max_qf, min_qf)
    env.call('MHAL_JPE_SetParam', [inst, 0x80020003, env.ko.alloc(bytes(rc))])

    albuf_va = env.ko.alloc(bytes(max(albuf_sz, 0x1000)))
    qb = env.ko.alloc(struct.pack('<II', 0x20, 1) + bytes(0x18))
    env.call('MHAL_JPE_QueryBufSize', [inst, qb])
    so = bytearray(0xD8)
    struct.pack_into('<II', so, 0, 0xD8, 1)
    struct.pack_into('<I', so, 8, albuf_va)
    struct.pack_into('<Q', so, 0x10, albuf_phys)
    struct.pack_into('<I', so, 0x18, albuf_sz)
    env.call('MHAL_JPE_SetParam', [inst, 0x80030004, env.ko.alloc(bytes(so))])
    return r_ci, inst, albuf_va


def build_io(env, *, cmdq=0, mode=0, ring_h=0, fidx=1, ring_start=0,
             y_phys=0x23000000, y_sz=320 * 240, pitch=320,
             c_phys=0x23012C00, c_sz=320 * 120, v_phys=0,
             out_phys=0x24000000, out_va=None, out_va_align_mod16=None,
             out_sz=0x4000, flush_cb=0, imi_mode=0):
    if out_va is None:
        raw = env.ko.alloc(bytes(max(out_sz, 0x4000) + 32))
        if out_va_align_mod16 is not None:
            delta = (out_va_align_mod16 - (raw & 15)) & 15
            out_va = raw + delta
        else:
            # Force identical mod-16 alignment on both vendor and ours!
            out_va = (raw + 15) & ~15
    io = bytearray(0xD0)
    struct.pack_into('<II', io, 0, 0xD0, 6)
    struct.pack_into('<I', io, 0x10, cmdq)
    struct.pack_into('<I', io, 0x18, mode)
    struct.pack_into('<H', io, 0x1C, ring_h)
    struct.pack_into('<H', io, 0x1E, fidx)
    struct.pack_into('<H', io, 0x24, ring_start)
    struct.pack_into('<Q', io, 0x28, y_phys)
    struct.pack_into('<I', io, 0x38, y_sz)
    struct.pack_into('<I', io, 0x3C, pitch)
    struct.pack_into('<Q', io, 0x40, c_phys)
    struct.pack_into('<I', io, 0x50, c_sz)
    struct.pack_into('<Q', io, 0x58, v_phys)
    struct.pack_into('<Q', io, 0x68, out_phys)
    struct.pack_into('<I', io, 0x70, out_va)
    struct.pack_into('<I', io, 0x78, out_sz)
    struct.pack_into('<I', io, 0x94, flush_cb)
    struct.pack_into('<I', io, 0xC8, imi_mode)
    return env.ko.alloc(bytes(io)), out_va


def get_sysfs_attrs(env):
    out = []
    for dp, ap in env.dev_files:
        name = env.ko.cstr(env.ko.u32(ap)).decode('latin1')
        mode = env.rd16(ap + 4)
        show_p = env.ko.u32(ap + 8)
        store_p = env.ko.u32(ap + 12)
        out.append((name, mode, dp, ap, show_p, store_p))
    return out


def sysfs_show(env, attr_name):
    for name, _, dp, ap, show_p, _ in get_sysfs_attrs(env):
        if name == attr_name:
            buf = env.ko.alloc(bytes(4096))
            n = s32(env.call(show_p, [dp, ap, buf]))
            return n, env.ko.read(buf, max(n, 0)).decode('latin1')
    return None, None


def sysfs_store(env, attr_name, data_bytes):
    for name, _, dp, ap, _, store_p in get_sysfs_attrs(env):
        if name == attr_name:
            p = env.ko.alloc(data_bytes + b'\0')
            return s32(env.call(store_p, [dp, ap, p, len(data_bytes)]))
    return None


def read_proc(env, pname):
    info = env.jpe['procs'][pname]
    open_fn = env.ko.u32(info['fops'] + env.layout['PROC_OPEN'])
    fbuf = env.ko.alloc(bytes(64))
    env.call(open_fn, [0, fbuf])
    show_fn, _ = struct.unpack('<II', env.ko.read(fbuf, 8))
    env.jpe['seq_buf'].clear()
    env.call(show_fn, [env.ko.alloc(bytes(64)), 0])
    return env.jpe['seq_buf'].decode('latin1')


def write_proc(env, pname, data_bytes):
    info = env.jpe['procs'][pname]
    wr_fn = env.ko.u32(info['fops'] + env.layout['PROC_WRITE'])
    return s32(env.call(wr_fn, [0, env.ko.alloc(data_bytes + b'\0'), len(data_bytes), 0]))


def run_jpe_suite(res, vendor_ko, ours_ko, *, tag='full-jpe'):
    def pair(**kw):
        ve = make_jpe_env(vendor_ko, **kw)
        oe = make_jpe_env(ours_ko, **kw)
        return ve, oe

    # 2. Platform probe / remove, /dev/jpe fops, sysfs jpe_clock, clocks, CreateDevice/DestroyDevice, IsrProc
    ve, oe = pair(extra_clks=2)
    vr_p, vpdev, vdev = probe_dev(ve)
    or_p, opdev, odev = probe_dev(oe)
    res.eq(f'{tag}:jpe_probe ret & devices & sysfs names',
           (or_p, [(n, m) for n, m, *_ in get_sysfs_attrs(oe)],
            sorted(oe.jpe['procs'].keys()), oe.clk_ops),
           (vr_p, [(n, m) for n, m, *_ in get_sysfs_attrs(ve)],
            sorted(ve.jpe['procs'].keys()), ve.clk_ops))

    v_modes = {n: e['mode'] for n, e in ve.jpe['procs'].items()}
    res.decided(f'{tag}:/proc/jpe modes', 'the owner writes ctx_info and dump_dbg',
                v_modes, {n: e['mode'] for n, e in oe.jpe['procs'].items()},
                {n: 0o444 for n in v_modes}, dict(v_modes, ctx_info=0o644, dump_dbg=0o644))
    # /dev/jpe stub fops
    for fname, off, args in (('open', 'FOPS_OPEN', [0, 0]), ('ioctl', 'FOPS_IOCTL', [0, 0, 0]),
                             ('release', 'FOPS_RELEASE', [0, 0])):
        o_fn = oe.ko.u32(oe.jpe['cdev_fops'] + oe.layout[off])
        v_fn = ve.ko.u32(ve.jpe['cdev_fops'] + ve.layout[off])
        res.eq(f'{tag}:/dev/jpe {fname}', s32(oe.call(o_fn, args)), s32(ve.call(v_fn, args)))

    # sysfs jpe_clock show & store (including intermediate rate rounding & next power-on)
    res.eq(f'{tag}:sysfs jpe_clock initial show',
           sysfs_show(oe, 'jpe_clock'), sysfs_show(ve, 'jpe_clock'))
    for req in (b'384000000\n', b'300000000\n', b'100000000\n', b'999000000\n'):
        ve.clk_ops.clear(); oe.clk_ops.clear()
        o_st = sysfs_store(oe, 'jpe_clock', req)
        v_st = sysfs_store(ve, 'jpe_clock', req)
        res.eq(f'{tag}:sysfs jpe_clock store({req.strip().decode()})',
               (o_st, oe.clk_ops, sysfs_show(oe, 'jpe_clock')),
               (v_st, ve.clk_ops, sysfs_show(ve, 'jpe_clock')))

    # A rate set through jpe_clock and the next device: the vendor's comes back at the boot rate, ours keeps the set one
    got = []
    for e_ in pair(extra_clks=2):
        _, pd_, _ = probe_dev(e_)
        sysfs_store(e_, 'jpe_clock', b'384000000\n')
        e_.call('jpe_remove', [pd_])
        probe_dev(e_)
        got.append(sysfs_show(e_, 'jpe_clock'))
    v_ref = make_jpe_env(vendor_ko, extra_clks=2)
    probe_dev(v_ref)
    v_boot = sysfs_show(v_ref, 'jpe_clock')
    sysfs_store(v_ref, 'jpe_clock', b'384000000\n')
    res.decided(f'{tag}:jpe_clock store(384000000), remove, probe: show', 'the set rate kept',
                got[0], got[1], v_boot, sysfs_show(v_ref, 'jpe_clock'))

    # The clocks where the kernel refuses or the tree has no CKG_jpe: a refused rate keeps the clock's own, a
    # refused enable unprepares, no CKG_jpe takes no clock; a frame then powers what was taken
    def clk_run(e_):
        _, _, d_ = probe_dev(e_)
        boot = (list(e_.clk_ops), sysfs_show(e_, 'jpe_clock'))
        e_.clk_ops.clear()
        _, i_, _ = setup_channel(e_, d_)
        return boot, outcome(e_, 'MHAL_JPE_EncodeOneFrame', [i_, build_io(e_)[0]]), list(e_.clk_ops)
    no_ckg = {'sstar,cedric-jpe': {'status': 'ok', 'reg': [(0x1F2C4000, 0x200)], 'interrupts': [0x3D],
                                   'clocks': ['CKG_other', 'CKG_jpe_aux1']}}
    for lbl, kw in (('set_rate refused', dict(extra_clks=2, fail='set rate')),
                    ('enable refused', dict(extra_clks=2, fail='enable')),
                    ('no CKG_jpe', dict(dt_override=no_ckg))):
        ve_c, oe_c = pair(**kw)
        res.eq(f'{tag}:clocks, {lbl}', clk_run(oe_c), clk_run(ve_c))

    # jpe_clock: a store below 1 asks for the slowest parent, one that is not a number changes nothing, both under
    # the device's lock; the show lists every parent above 1 Hz
    ve_s, oe_s = pair(extra_clks=2, parent_rates=JPE_PARENT_RATES + (1, 108000000))
    probe_dev(ve_s); probe_dev(oe_s)
    res.eq(f'{tag}:sysfs jpe_clock show, 8 parents', sysfs_show(oe_s, 'jpe_clock'), sysfs_show(ve_s, 'jpe_clock'))
    for req in (b'0\n', b'-5\n', b'abc\n', b'300000000x\n', b'216000000\n'):
        got = []
        for e_ in (oe_s, ve_s):
            e_.clk_ops.clear(); e_.jpe['mtx_ops'].clear()
            r_ = sysfs_store(e_, 'jpe_clock', req)
            got.append((r_, list(e_.clk_ops), sysfs_show(e_, 'jpe_clock'), [op for op, _ in e_.jpe['mtx_ops']]))
        res.eq(f'{tag}:sysfs jpe_clock store({req.strip().decode()}) & show, locks', got[0], got[1])

    # jpe_rc without a device shows nothing
    got = []
    for e_ in pair():
        _, pd_, _ = probe_dev(e_)
        show_p = next(sp for n, _, _, _, sp, _ in get_sysfs_attrs(e_) if n == 'jpe_rc')
        e_.call('jpe_remove', [pd_])
        got.append(s32(e_.call(show_p, [0, 0, e_.ko.alloc(bytes(4096))])))
    res.eq(f'{tag}:sysfs jpe_rc show without a device', got[1], got[0])

    # Unavailable DT node -> -ENODEV
    dt_off = {'sstar,cedric-jpe': {'status': 'disabled', 'reg': [(0x1F2C4000, 0x200)], 'interrupts': [0x3D]}}
    ve2, oe2 = pair(dt_override=dt_off)
    res.eq(f'{tag}:jpe_probe disabled DT',
           s32(oe2.call('jpe_probe', [oe2.make_dt_pdev('sstar,cedric-jpe')])),
           s32(ve2.call('jpe_probe', [ve2.make_dt_pdev('sstar,cedric-jpe')])))

    # NULL pointers on the public entries: where the vendor faults ours refuses with 6, elsewhere it answers as the
    # vendor's (a SetParam id that takes no payload accepts NULL)
    null_cases = [('CreateDevice', 'NULL', None)]
    for fn in ('SetParam', 'GetParam'):
        for pid in (0x80020001, 0x80020002, 0x80020003, 0x80020004, 0x80020005, 0x80020006, 0x80030004,
                    0x80030005, 0x80030006, 0x8003000C, 0x8003000D, 0x80030010, 0x12345678):
            null_cases += [(fn, 'NULL inst', pid), (fn, 'NULL param', pid)]
    for fn, which, pid in null_cases:
        got = []
        for e_ in pair():
            _, _, d_ = probe_dev(e_)
            _, inst_, _ = setup_channel(e_, d_)
            if fn == 'CreateDevice':
                a_ = [0, 0]
            elif which == 'NULL inst':
                a_ = [0, pid, e_.ko.alloc(struct.pack('<IIIII', 0x14, 1, 320, 240, 0) + bytes(0xEC))]
            else:
                a_ = [inst_, pid, 0]
            got.append(outcome(e_, 'MHAL_JPE_' + fn, a_))
        name = f'{tag}:{fn}({which}' + (f', {pid:#x})' if pid else ')')
        if got[0] == 'fault':
            res.decided(name, 'NULL does not stop the kernel', got[0], got[1], 'fault', 6)
        else:
            res.eq(name, got[1], got[0])

    # DestroyDevice(NULL), IsrProc, CreateDevice refcounting, jpe_remove
    res.eq(f'{tag}:DestroyDevice(NULL) & IsrProc',
           (s32(oe.call('MHAL_JPE_DestroyDevice', [0])),
            s32(oe.call('MHAL_JPE_IsrProc', [odev]))),
           (s32(ve.call('MHAL_JPE_DestroyDevice', [0])),
            s32(ve.call('MHAL_JPE_IsrProc', [vdev]))))
    od2, vd2 = oe.ko.alloc(bytes(4)), ve.ko.alloc(bytes(4))
    res.eq(f'{tag}:CreateDevice(id=1) returns same global device',
           (s32(oe.call('MHAL_JPE_CreateDevice', [1, od2])), oe.ko.u32(od2) == odev),
           (s32(ve.call('MHAL_JPE_CreateDevice', [1, vd2])), ve.ko.u32(vd2) == vdev))
    res.eq(f'{tag}:DestroyDevice ref 2->1 keeps proc',
           (s32(oe.call('MHAL_JPE_DestroyDevice', [odev])), sorted(oe.jpe['procs'].keys())),
           (s32(ve.call('MHAL_JPE_DestroyDevice', [vdev])), sorted(ve.jpe['procs'].keys())))
    def kernel_objs(e_):
        return (sorted(d['name'] for d in e_.devices.values()), sorted(n for _, n in e_.chr_regions.values()),
                sorted(n for *_, n in e_.jpe['symlinks']))
    v_probed = kernel_objs(ve)
    res.eq(f'{tag}:jpe_remove tears down sysfs and proc',
           (s32(oe.call('jpe_remove', [opdev])), sorted(oe.jpe['procs'].keys()), len(oe.cdevs)),
           (s32(ve.call('jpe_remove', [vpdev])), sorted(ve.jpe['procs'].keys()), len(ve.cdevs)))
    # The vendor's remove leaves the class device, the chrdev region and the link as the probe made them; ours
    # leaves what was there before the probe (a fresh vendor environment).
    res.decided(f'{tag}:jpe_remove kernel objects', 'remove undoes the probe',
                kernel_objs(ve), kernel_objs(oe), v_probed, kernel_objs(make_jpe_env(vendor_ko)))

    # A probe step that fails. Ours undoes the steps before it and fails with the step's error (-EINVAL for the
    # device, -ENODEV for the bank and the class device): what is left is what a fresh environment has. The
    # vendor's undoing faults here (its DestroyDevice call), so its run gives only the fault. A failed sysfs link
    # leaves out the two attributes and the probe goes on, on both.
    def probe_left(e_):
        pdev = e_.make_dt_pdev('sstar,cedric-jpe')
        # dev.parent: the link's place
        e_.ko.write(pdev + e_.layout['PDEV_DEV'] + e_.layout['DEV_PARENT'], struct.pack('<I', e_.ko.alloc(bytes(256))))
        r = outcome(e_, 'jpe_probe', [pdev])
        return (r, kernel_objs(e_), len(e_.cdevs), sorted(e_.jpe['procs'].keys()),
                [n for n, *_ in get_sysfs_attrs(e_)], s32(e_.ko.u32(e_.ko.syms.get('ven_mem_allc_release_cnt', e_.ko.syms.get('codec_mem_count')))))
    fresh = (kernel_objs(make_jpe_env(vendor_ko)), 0, [], [], 0)
    for f, err in (('resource', -19), ('chrdev', -16), ('cdev', -12), ('class dev', -19)):
        vl, ol = probe_left(make_jpe_env(vendor_ko, fail=f)), probe_left(make_jpe_env(ours_ko, fail=f))
        res.decided(f'{tag}:jpe_probe, {f} fails', 'a failed probe undoes itself and fails',
                    vl[0], ol, 'fault', (err,) + fresh)
    res.eq(f'{tag}:jpe_probe, the sysfs link fails',
           probe_left(make_jpe_env(ours_ko, fail='link')), probe_left(make_jpe_env(vendor_ko, fail='link')))

    # 3. OTP2 cap table (all 9 combinations of 101F.2e / 101F.2f / 101F.2c / 101F.26)
    otp_cases = [
        ('s0', {0x2e: 0, 0x26: 4, 0x2c: 4}),
        ('s1_c0', {0x2e: 1, 0x26: 0}),
        ('s1_c1', {0x2e: 1, 0x26: 4}),
        ('s2_c1', {0x2e: 2, 0x26: 4}),
        ('s3_t0_c1', {0x2e: 3, 0x2f: 0, 0x2c: 4}),
        ('s3_t1_c0', {0x2e: 3, 0x2f: 1, 0x2c: 0}),
        ('s3_t1_c1', {0x2e: 3, 0x2f: 1, 0x2c: 4}),
        ('s3_t2_c1', {0x2e: 3, 0x2f: 2, 0x2c: 4}),
        ('s3_t3_c1', {0x2e: 3, 0x2f: 3, 0x2c: 4}),
    ]
    for oname, oregs in otp_cases:
        ve, oe = pair(otp_regs=oregs)
        _, _, vdev = probe_dev(ve)
        _, _, odev = probe_dev(oe)
        vi_p, oi_p = ve.ko.alloc(bytes(4)), oe.ko.alloc(bytes(4))
        ve.call('MHAL_JPE_CreateInstance', [vdev, vi_p])
        oe.call('MHAL_JPE_CreateInstance', [odev, oi_p])
        vi, oi = ve.ko.u32(vi_p), oe.ko.u32(oi_p)
        # Set 30 fps first, then try 4K (248M px/s > 167M) vs 1080p (62M px/s)
        rc30 = bytearray(0xB0)
        struct.pack_into('<IIII', rc30, 0, 0xB0, 2, 0xB, 80)
        struct.pack_into('<IIII', rc30, 0x90, 30, 1, 90, 1)
        ve.call('MHAL_JPE_SetParam', [vi, 0x80020003, ve.ko.alloc(bytes(rc30))])
        oe.call('MHAL_JPE_SetParam', [oi, 0x80020003, oe.ko.alloc(bytes(rc30))])
        r4k_v = s32(ve.call('MHAL_JPE_SetParam', [vi, 0x80020001, ve.ko.alloc(struct.pack('<5I', 0x14, 1, 3840, 2160, 0))]))
        r4k_o = s32(oe.call('MHAL_JPE_SetParam', [oi, 0x80020001, oe.ko.alloc(struct.pack('<5I', 0x14, 1, 3840, 2160, 0))]))
        r1080_v = s32(ve.call('MHAL_JPE_SetParam', [vi, 0x80020001, ve.ko.alloc(struct.pack('<5I', 0x14, 1, 1920, 1080, 0))]))
        r1080_o = s32(oe.call('MHAL_JPE_SetParam', [oi, 0x80020001, oe.ko.alloc(struct.pack('<5I', 0x14, 1, 1920, 1080, 0))]))
        res.eq(f'{tag}:OTP({oname})', (r4k_o, r1080_o), (r4k_v, r1080_v))

    # QueryBufSize's 0xd8 record; SetParam: a new size stored with an unknown format and over the OTP limit, a
    # restart interval shorter than the new MCU row or as long as the crop dropped with its interrupt flag, the
    # busy check before the header
    ve, oe = pair(otp_regs={0x2e: 1, 0x26: 4})
    seqs = []
    for e in (ve, oe):
        _, _, d = probe_dev(e)
        _, i_, _ = setup_channel(e, d)

        def sp(pid, payload):
            return s32(e.call('MHAL_JPE_SetParam', [i_, pid, e.ko.alloc(payload)]))

        def gp(pid, sz, ver):
            b = e.ko.alloc(struct.pack('<II', sz, ver) + bytes(sz - 8))
            return s32(e.call('MHAL_JPE_GetParam', [i_, pid, b])), e.ko.read(b, sz)

        def params():
            """the reads; the crop's +8 and the restart's +0xa masked: ours read back their own (decided above)"""
            (rc, crop), (rr, rst) = gp(0x80020002, 0x1C, 1), gp(0x80020004, 0x0C, 2)
            return [gp(0x80020001, 0x14, 1), (rc, crop[:8] + crop[0xC:]), (rr, rst[:0xA] + rst[0xB:])]
        qb = e.ko.alloc(struct.pack('<II', 0xD8, 1) + bytes([0xA5] * 0xD0))
        out = [(s32(e.call('MHAL_JPE_QueryBufSize', [i_, qb])), e.ko.read(qb, 0xD8))]
        out.append(sp(0x80020004, struct.pack('<IIHBB', 0x0C, 2, 1, 1, 0)))
        out.append(sp(0x80020001, struct.pack('<5I', 0x14, 1, 640, 480, 9)))
        out += params()
        out.append(sp(0x80020004, struct.pack('<IIHBB', 0x0C, 2, 1, 1, 0)))
        out.append(sp(0x80020002, struct.pack('<7I', 0x1C, 1, 1, 0, 0, 128, 64)))
        out += params()
        out.append(sp(0x80020001, struct.pack('<5I', 0x14, 1, 3840, 2160, 2)))
        out += params()
        out.append(sp(0x80020001, struct.pack('<5I', 0x14, 1, 320, 240, 0)))
        e.call('MHAL_JPE_EncodeOneFrame', [i_, build_io(e)[0]])
        bad = struct.pack('<II', 0x99, 9) + bytes(0xB0)
        out += [sp(pid, bad) for pid in (0x80020003, 0x80020004, 0x80020005, 0x80020006, 0x8003000C)]
        seqs.append(out)
    for k, (o_, v_) in enumerate(zip(seqs[1], seqs[0])):
        res.eq(f'{tag}:QueryBufSize 0xd8 record, SetParam size/restart/busy order, step {k}', o_, v_)

    # 4. GetDevConfig (all valid IDs, bad size/ver/NULL, non-default params)
    for fnum, par in ((2, 1), (1, 0)):
        ve, oe = pair(fire_num=fnum, parallel_inq=par)
        _, _, vdev = probe_dev(ve)
        _, _, odev = probe_dev(oe)
        for cid, sz, ver in (
            (0x80030001, 0x0C, 1), (0x80030002, 0x0C, 1), (0x80030003, 0x64, 2),
            (0x8003000E, 0x18, 1), (0x80030013, 0x0C, 1), (0x8003001A, 0x18, 2),
            (0x80030024, 0x0C, 1), (0x80030099, 0x0C, 1),
            (0x80030001, 0x08, 1), (0x80030001, 0x0C, 2),
        ):
            init = struct.pack('<II', sz, ver) + bytes([0x5A] * max(sz - 8, 4))
            op, vp = oe.ko.alloc(init), ve.ko.alloc(init)
            or_ = s32(oe.call('MHAL_JPE_GetDevConfig', [odev, cid, op]))
            vr = s32(ve.call('MHAL_JPE_GetDevConfig', [vdev, cid, vp]))
            name = f'{tag}:GetDevConfig({cid:#x},sz={sz},v={ver},fn={fnum},p={par})'
            o_rd, v_rd = oe.ko.read(op, len(init)), ve.ko.read(vp, len(init))
            if vr == 0 and cid in (0x80030003, 0x8003000E, 0x8003001A):
                # The vendor's answer clears the request's header; ours keeps it.
                res.decided(name, 'the request header kept', (vr, v_rd), (or_, o_rd),
                            (vr, bytes(8) + v_rd[8:]), (vr, init[:8] + v_rd[8:]))
                continue
            res.eq(name, (or_, o_rd), (vr, v_rd))
        res.eq(f'{tag}:GetDevConfig(NULL,fn={fnum})',
               s32(oe.call('MHAL_JPE_GetDevConfig', [odev, 0x80030001, 0])),
               s32(ve.call('MHAL_JPE_GetDevConfig', [vdev, 0x80030001, 0])))

    # 5. CreateInstance 16-slot limit, DestroyInstance, QueryBufSize
    ve, oe = pair()
    _, _, vdev = probe_dev(ve)
    _, _, odev = probe_dev(oe)
    o_insts, v_insts, o_rcs, v_rcs = [], [], [], []
    for k in range(18):
        op, vp = oe.ko.alloc(bytes(4)), ve.ko.alloc(bytes(4))
        o_rcs.append(s32(oe.call('MHAL_JPE_CreateInstance', [odev, op])))
        v_rcs.append(s32(ve.call('MHAL_JPE_CreateInstance', [vdev, vp])))
        if oe.ko.u32(op):
            o_insts.append(oe.ko.u32(op))
        if ve.ko.u32(vp):
            v_insts.append(ve.ko.u32(vp))
    res.eq(f'{tag}:CreateInstance 18x return codes', o_rcs, v_rcs)
    res.eq(f'{tag}:DestroyInstance middle + recreate',
           (s32(oe.call('MHAL_JPE_DestroyInstance', [o_insts[5]])),
            s32(oe.call('MHAL_JPE_CreateInstance', [odev, oe.ko.alloc(bytes(4))]))),
           (s32(ve.call('MHAL_JPE_DestroyInstance', [v_insts[5]])),
            s32(ve.call('MHAL_JPE_CreateInstance', [vdev, ve.ko.alloc(bytes(4))]))))

    oq, vq = oe.ko.alloc(struct.pack('<II', 0x20, 1) + bytes([0xAA] * 0x18)), ve.ko.alloc(struct.pack('<II', 0x20, 1) + bytes([0xAA] * 0x18))
    res.eq(f'{tag}:QueryBufSize',
           (s32(oe.call('MHAL_JPE_QueryBufSize', [o_insts[0], oq])), oe.ko.read(oq, 0x20)),
           (s32(ve.call('MHAL_JPE_QueryBufSize', [v_insts[0], vq])), ve.ko.read(vq, 0x20)))
    # A request too short for the answer at +0x18: the vendor writes it past the request, ours refuses (3)
    short = struct.pack('<II', 0x18, 1) + bytes([0xAA] * 0x18)
    oq, vq = oe.ko.alloc(short), ve.ko.alloc(short)
    v_q = (s32(ve.call('MHAL_JPE_QueryBufSize', [v_insts[1], vq])), ve.ko.read(vq, 0x20))
    res.decided(f'{tag}:QueryBufSize(size 0x18)', 'the size checked before the answer', v_q,
                (s32(oe.call('MHAL_JPE_QueryBufSize', [o_insts[1], oq])), oe.ko.read(oq, 0x20)),
                (0, short[:0x18] + ve.ko.read(vq + 0x18, 4) + short[0x1C:]), (3, short))
    res.check(f'{tag}:QueryBufSize(size 0x18) vendor answer at +0x18', v_q[1][0x18:0x1C] != short[0x18:0x1C],
              repr(v_q[1][0x18:0x1C]))

    # 6. SetParam / GetParam across all IDs and edge cases
    ve, oe = pair()
    _, _, vdev = probe_dev(ve)
    _, _, odev = probe_dev(oe)
    _, oi, _ = setup_channel(oe, odev, w=640, h=480, fmt=0)
    _, vi, _ = setup_channel(ve, vdev, w=640, h=480, fmt=0)

    # Fresh channel defaults before SetParam
    oi0_p, vi0_p = oe.ko.alloc(bytes(4)), ve.ko.alloc(bytes(4))
    oe.call('MHAL_JPE_CreateInstance', [odev, oi0_p])
    ve.call('MHAL_JPE_CreateInstance', [vdev, vi0_p])
    oi0, vi0 = oe.ko.u32(oi0_p), ve.ko.u32(vi0_p)
    for pid, sz, ver in ((0x80020001, 0x14, 1), (0x80020002, 0x1C, 1), (0x80020003, 0xB0, 2),
                         (0x80020004, 0x0C, 2), (0x80020005, 0x0C, 1), (0x8003000C, 0x14, 1)):
        init = struct.pack('<II', sz, ver) + bytes(sz - 8)
        op, vp = oe.ko.alloc(init), ve.ko.alloc(init)
        res.eq(f'{tag}:default GetParam({pid:#x})',
               (s32(oe.call('MHAL_JPE_GetParam', [oi0, pid, op])), oe.ko.read(op, sz)),
               (s32(ve.call('MHAL_JPE_GetParam', [vi0, pid, vp])), ve.ko.read(vp, sz)))

    # SetParam validation & round-trip table
    sp_cases = [
        ('res_ok_nv21', 0x80020001, struct.pack('<5I', 0x14, 1, 640, 480, 1)),
        ('res_bad_w', 0x80020001, struct.pack('<5I', 0x14, 1, 642, 480, 0)),
        ('res_bad_h', 0x80020001, struct.pack('<5I', 0x14, 1, 640, 481, 0)),
        ('res_bad_fmt', 0x80020001, struct.pack('<5I', 0x14, 1, 640, 480, 9)),
        ('res_too_wide', 0x80020001, struct.pack('<5I', 0x14, 1, 8200, 480, 0)),
        ('res_ok_nv12', 0x80020001, struct.pack('<5I', 0x14, 1, 640, 480, 0)),
        ('crop_ok', 0x80020002, struct.pack('<7I', 0x1C, 1, 1, 256, 16, 328, 242)),
        ('crop_bad_x', 0x80020002, struct.pack('<7I', 0x1C, 1, 1, 16, 16, 320, 240)),
        ('crop_oob', 0x80020002, struct.pack('<7I', 0x1C, 1, 1, 512, 0, 320, 240)),
        ('crop_en0_ok', 0x80020002, struct.pack('<7I', 0x1C, 1, 0, 0, 0, 320, 240)),
        ('crop_full', 0x80020002, struct.pack('<7I', 0x1C, 1, 1, 0, 0, 640, 480)),
        ('rst_ok', 0x80020004, struct.pack('<IIHBB', 0x0C, 2, 2, 1, 0)),
        ('rst_ovf', 0x80020004, struct.pack('<IIHBB', 0x0C, 2, 100, 1, 0)),
        ('rst_ok2', 0x80020004, struct.pack('<IIHBB', 0x0C, 2, 3, 0, 0)),
        ('hdr_omit_1', 0x80020005, struct.pack('<IIB3x', 0x0C, 1, 1)),
        ('hdr_omit_0', 0x80020005, struct.pack('<IIB3x', 0x0C, 1, 0)),
        ('fc_unalign', 0x8003000C, struct.pack('<IIb3xII', 0x14, 1, 4, 123, 0)),
        ('fc_align', 0x8003000C, struct.pack('<IIb3xII', 0x14, 1, -2, 256, 0)),
        ('partial_notify', 0x80030006, struct.pack('<II', 8, 1)),
        ('noop_0x80030010', 0x80030010, struct.pack('<II', 8, 1)),
        ('unsup_0x80030000', 0x80030000, struct.pack('<II', 8, 1)),
        ('unsup_0x80030026', 0x80030026, struct.pack('<II', 8, 1)),
    ]
    for sname, pid, payload in sp_cases:
        or_ = s32(oe.call('MHAL_JPE_SetParam', [oi, pid, oe.ko.alloc(payload)]))
        vr = s32(ve.call('MHAL_JPE_SetParam', [vi, pid, ve.ko.alloc(payload)]))
        gp_hdr = payload[:8] + bytes([0xAA] * (len(payload) - 8))
        ogp, vgp = oe.ko.alloc(gp_hdr), ve.ko.alloc(gp_hdr)
        ogr = s32(oe.call('MHAL_JPE_GetParam', [oi, pid, ogp]))
        vgr = s32(ve.call('MHAL_JPE_GetParam', [vi, pid, vgp]))
        o_rd, v_rd = oe.ko.read(ogp, len(payload)), ve.ko.read(vgp, len(payload))
        if pid == 0x80020002:
            # The vendor's read leaves +8 (enable) as the caller had it; ours says if the crop in effect is smaller
            # than the 640x480 picture.
            cw, ch_ = struct.unpack_from('<II', v_rd, 0x14)
            res.decided(f'{tag}:Set/GetParam({sname})', 'crop.enable filled',
                        (vr, vgr, v_rd), (or_, ogr, o_rd),
                        (vr, vgr, v_rd[:8] + bytes([0xAA] * 4) + v_rd[0xC:]),
                        (vr, vgr, v_rd[:8] + struct.pack('<I', int((cw, ch_) != (640, 480))) + v_rd[0xC:]))
            continue
        if pid == 0x80020004:
            # The vendor's +0xa is the low byte of the active width (640 here); ours, the IRQ flag that was set.
            res.decided(f'{tag}:Set/GetParam({sname})', 'the stored IRQ flag read back',
                        (vr, vgr, v_rd), (or_, ogr, o_rd),
                        (vr, vgr, v_rd[:0xA] + bytes([640 & 0xFF]) + v_rd[0xB:]),
                        (vr, vgr, v_rd[:0xA] + payload[0xA:0xB] + v_rd[0xB:]))
            continue
        res.eq(f'{tag}:Set/GetParam({sname})', (or_, ogr, o_rd), (vr, vgr, v_rd))

    # UserData valid / invalid / GetParam unsupported
    for uname, data, lval in (('len0', b'x', 0), ('len1025', bytes(1025), 1025), ('ok', b'AB\xffCD', 5)):
        op = oe.ko.alloc(struct.pack('<4I', 0x10, 1, oe.ko.alloc(data), lval))
        vp = ve.ko.alloc(struct.pack('<4I', 0x10, 1, ve.ko.alloc(data), lval))
        res.eq(f'{tag}:UserData({uname})',
               s32(oe.call('MHAL_JPE_SetParam', [oi, 0x80020006, op])),
               s32(ve.call('MHAL_JPE_SetParam', [vi, 0x80020006, vp])))
    res.eq(f'{tag}:UserData GetParam',
           s32(oe.call('MHAL_JPE_GetParam', [oi, 0x80020006, oe.ko.alloc(struct.pack('<4I', 0x10, 1, 0, 0))])),
           s32(ve.call('MHAL_JPE_GetParam', [vi, 0x80020006, ve.ko.alloc(struct.pack('<4I', 0x10, 1, 0, 0))])))

    # StreamOff 4ms sleep
    ve.sleeps.clear(); oe.sleeps.clear()
    res.eq(f'{tag}:StreamOff ret & sleep',
           (s32(oe.call('MHAL_JPE_SetParam', [oi, 0x80030005, oe.ko.alloc(struct.pack('<II', 8, 1))])), oe.sleeps),
           (s32(ve.call('MHAL_JPE_SetParam', [vi, 0x80030005, ve.ko.alloc(struct.pack('<II', 8, 1))])), ve.sleeps))

    # 7. EncodeOneFrame & BarrierOneFrame (direct + CMDQ, formats, crops, pitch > 4080, MIU1, headers, modes)
    for fill in (0x0000, 0xFFFF):
        ve, oe = pair()
        for r in range(0x80):
            ve.riu_wr16(0x1620, r, fill)
            oe.riu_wr16(0x1620, r, fill)
        _, _, vdev = probe_dev(ve)
        _, _, odev = probe_dev(oe)
        _, vi, _ = setup_channel(ve, vdev, w=320, h=240, fmt=0, rc_type=0xB, qf_or_br=80)
        _, oi, _ = setup_channel(oe, odev, w=320, h=240, fmt=0, rc_type=0xB, qf_or_br=80)
        ve.clear_trace(); oe.clear_trace()
        ve.jpe['flushes'].clear(); oe.jpe['flushes'].clear()
        vio, vout = build_io(ve)
        oio, oout = build_io(oe)
        vr = s32(ve.call('MHAL_JPE_EncodeOneFrame', [vi, vio]))
        or_ = s32(oe.call('MHAL_JPE_EncodeOneFrame', [oi, oio]))
        vh_len = ve.jpe['flushes'][0][1] if ve.jpe['flushes'] else 0
        oh_len = oe.jpe['flushes'][0][1] if oe.jpe['flushes'] else 0
        res.eq(f'{tag}:EncodeOneFrame direct fill={fill:#x} ret & hdr & what the engine sees',
               (or_, oh_len, oe.ko.read(oout, oh_len), fire_seen(oe, False)),
               (vr, vh_len, ve.ko.read(vout, vh_len), fire_seen(ve, True)))

    # CMDQ mode + BarrierOneFrame + CMDQ check_avail=0 error 13
    ve, oe = pair()
    _, _, vdev = probe_dev(ve)
    _, _, odev = probe_dev(oe)
    _, vi, _ = setup_channel(ve, vdev, w=320, h=240, fmt=0)
    _, oi, _ = setup_channel(oe, odev, w=320, h=240, fmt=0)
    vq = setup_cmdq_table(ve)
    oq = setup_cmdq_table(oe)
    ve.jpe['cmdq_ops'].clear(); oe.jpe['cmdq_ops'].clear()
    vio, _ = build_io(ve, cmdq=vq)
    oio, _ = build_io(oe, cmdq=oq)
    res.eq(f'{tag}:EncodeOneFrame CMDQ ret & what the engine sees',
           (s32(oe.call('MHAL_JPE_EncodeOneFrame', [oi, oio])), fire_seen(oe, False, True)),
           (s32(ve.call('MHAL_JPE_EncodeOneFrame', [vi, vio])), fire_seen(ve, True, True)))
    ve.jpe['cmdq_ops'].clear(); oe.jpe['cmdq_ops'].clear()
    res.eq(f'{tag}:BarrierOneFrame CMDQ ret & exact cmdq_ops',
           (s32(oe.call('MHAL_JPE_BarrierOneFrame', [oi])), oe.jpe['cmdq_ops']),
           (s32(ve.call('MHAL_JPE_BarrierOneFrame', [vi])), ve.jpe['cmdq_ops']))
    # CMDQ full (check_avail=0)
    ve.jpe['cmdq_avail_seq'] = [0] * 105
    oe.jpe['cmdq_avail_seq'] = [0] * 105
    res.eq(f'{tag}:BarrierOneFrame CMDQ full -> 13',
           s32(oe.call('MHAL_JPE_BarrierOneFrame', [oi])),
           s32(ve.call('MHAL_JPE_BarrierOneFrame', [vi])))

    # All 4 formats, crops, odd aligned, wide pitch > 4080, MIU1, restart (>32768 too)
    enc_matrix = [
        ('NV12_320x240', 320, 240, 0, None, 320, 0x22000000, 0x23000000, 0x23012C00, 0x24000000, 0, 0),
        ('NV21_320x240', 320, 240, 1, None, 320, 0x22000000, 0x23000000, 0x23012C00, 0x24000000, 0, 0),
        ('YUYV_320x240', 320, 240, 2, None, 640, 0x22000000, 0x23000000, 0, 0x24000000, 0, 0),
        ('YVYU_320x240', 320, 240, 3, None, 640, 0x22000000, 0x23000000, 0, 0x24000000, 0, 0),
        ('NV12_crop_328x242', 640, 480, 0, (1, 256, 16, 328, 242), 640, 0x22000000, 0x23000000, 0x2304B000, 0x24000000, 0, 0),
        ('YUYV_crop_328x242', 640, 480, 2, (1, 256, 16, 328, 242), 1280, 0x22000000, 0x23000000, 0, 0x24000000, 0, 0),
        ('wide_pitch_4608', 4608, 64, 0, None, 4608, 0x22000000, 0x23000000, 0x23100000, 0x24000000, 0, 0),
        ('MIU1_NV12', 320, 240, 0, None, 320, 0x90000000, 0x91000000, 0x91020000, 0x92000000, 0, 0),
        ('restart_small', 320, 240, 0, None, 320, 0x22000000, 0x23000000, 0x23012C00, 0x24000000, 3, 1),
        ('restart_big_bit15', 4096, 2160, 0, None, 4096, 0x22000000, 0x23000000, 0x23A00000, 0x24000000, 129, 1),
    ]
    for ename, w, h, fmt, crop, pitch, abp, yp, cp, op_, rst_r, rst_i in enc_matrix:
        ve, oe = pair()
        _, _, vdev = probe_dev(ve)
        _, _, odev = probe_dev(oe)
        _, vi, _ = setup_channel(ve, vdev, w=w, h=h, fmt=fmt, albuf_phys=abp)
        _, oi, _ = setup_channel(oe, odev, w=w, h=h, fmt=fmt, albuf_phys=abp)
        if crop:
            ve.call('MHAL_JPE_SetParam', [vi, 0x80020002, ve.ko.alloc(struct.pack('<7I', 0x1C, 1, *crop))])
            oe.call('MHAL_JPE_SetParam', [oi, 0x80020002, oe.ko.alloc(struct.pack('<7I', 0x1C, 1, *crop))])
        if rst_r:
            ve.call('MHAL_JPE_SetParam', [vi, 0x80020004, ve.ko.alloc(struct.pack('<IIHBB', 0x0C, 2, rst_r, rst_i, 0))])
            oe.call('MHAL_JPE_SetParam', [oi, 0x80020004, oe.ko.alloc(struct.pack('<IIHBB', 0x0C, 2, rst_r, rst_i, 0))])
        ve.clear_trace(); oe.clear_trace()
        ve.jpe['flushes'].clear(); oe.jpe['flushes'].clear()
        vio, vout = build_io(ve, y_phys=yp, c_phys=cp, out_phys=op_, pitch=pitch, y_sz=pitch * h, c_sz=(w * h // 2 if fmt < 2 else 0))
        oio, oout = build_io(oe, y_phys=yp, c_phys=cp, out_phys=op_, pitch=pitch, y_sz=pitch * h, c_sz=(w * h // 2 if fmt < 2 else 0))
        vr = s32(ve.call('MHAL_JPE_EncodeOneFrame', [vi, vio]))
        or_ = s32(oe.call('MHAL_JPE_EncodeOneFrame', [oi, oio]))
        vh = ve.jpe['flushes'][0][1] if ve.jpe['flushes'] else 0
        oh = oe.jpe['flushes'][0][1] if oe.jpe['flushes'] else 0
        res.eq(f'{tag}:Encode({ename})',
               (or_, oh, oe.ko.read(oout, oh), fire_seen(oe, False)),
               (vr, vh, ve.ko.read(vout, vh), fire_seen(ve, True)))

    # The TBC port, direct: done on the 9th read, on the 10th (the port counts as dead), never; read-backs wrong once
    # (the entry written again), and wrong ten times (let pass)
    for slow, wrong in ((9, 0), (10, 0), (1000, 0), (1, 1), (1, 10)):
        got = []
        for e_ in pair():
            _, _, d_ = probe_dev(e_)
            _, i_, _ = setup_channel(e_, d_)
            e_.jpe['tbc_slow'], e_.jpe['tbc_wrong'] = slow, wrong
            e_.clear_trace()
            r_ = s32(e_.call('MHAL_JPE_EncodeOneFrame', [i_, build_io(e_)[0]]))
            seen_ = (r_, fire_seen(e_, not got), e_.jpe['tbc_mem'][:128])
            # what the channel says next, and its next frame with the port working
            cp_ = e_.ko.alloc(bytes(4))
            e_.call('MHAL_JPE_CheckInstanceStatus', [i_, cp_])
            e_.jpe['tbc_slow'] = 1
            got.append((seen_, (e_.ko.u32(cp_), s32(e_.call('MHAL_JPE_EncodeOneFrame', [i_, build_io(e_)[0]])))))
        res.eq(f'{tag}:TBC port, done on read {slow}, {wrong} wrong read-backs', got[1][0], got[0][0])
        if slow < 10:
            res.eq(f'{tag}:TBC port, done on read {slow}, {wrong} wrong read-backs: status, next frame', got[1][1], got[0][1])
        else:
            # stock answers 3 yet keeps the frame, reported finished; ours gives it back as the queue's refusal does
            res.decided(f'{tag}:TBC port dead ({slow}): status, next frame', 'a refused frame is given back',
                        got[0][1], got[1][1], (2, 0), (0, 0))

    # Input modes 1..4 (ring1 rejected, ring2 CMDQ, IMI valid/small/imi_mode=0, EMI rejected, non-frame no CMDQ)
    for mname, mode, use_q, imi_m, ys, cs, rh, rs in [
        ('mode1_ring1_rej', 1, True, 0, 320 * 240, 320 * 120, 64, 16),
        ('mode2_ring2_ok', 2, True, 0, 320 * 240, 320 * 120, 64, 16),
        ('mode3_imi_ok', 3, True, 1, 320 * 32, 320 * 16, 0, 0),
        ('mode3_imi_small', 3, True, 1, 320 * 16, 320 * 16, 0, 0),
        ('mode3_imi_flag0', 3, True, 0, 320 * 32, 320 * 16, 0, 0),
        ('mode4_emi_rej', 4, True, 0, 320 * 240, 320 * 120, 0, 0),
        ('mode2_nocmdq_rej', 2, False, 0, 320 * 240, 320 * 120, 64, 16),
    ]:
        ve, oe = pair()
        _, _, vdev = probe_dev(ve)
        _, _, odev = probe_dev(oe)
        _, vi, _ = setup_channel(ve, vdev, w=320, h=240, fmt=0)
        _, oi, _ = setup_channel(oe, odev, w=320, h=240, fmt=0)
        vq = setup_cmdq_table(ve) if use_q else 0
        oq = setup_cmdq_table(oe) if use_q else 0
        ve.jpe['cmdq_ops'].clear(); oe.jpe['cmdq_ops'].clear()
        vio, _ = build_io(ve, cmdq=vq, mode=mode, imi_mode=imi_m, y_sz=ys, c_sz=cs, ring_h=rh, ring_start=rs, fidx=5)
        oio, _ = build_io(oe, cmdq=oq, mode=mode, imi_mode=imi_m, y_sz=ys, c_sz=cs, ring_h=rh, ring_start=rs, fidx=5)
        res.eq(f'{tag}:InputMode({mname})',
               (s32(oe.call('MHAL_JPE_EncodeOneFrame', [oi, oio])), fire_seen(oe, False, True)),
               (s32(ve.call('MHAL_JPE_EncodeOneFrame', [vi, vio])), fire_seen(ve, True, True)))

    # APP15 alignment across mod-16 remainders (FIXQP & CBR) + Q-tables (QF 0/1/25/50/70/90/95 + dqf); the channel's own
    # tables at QF 0, and at QF 50 and 75 too: microcamd gives its tables with QF 50, and they are the scale's base
    custom_q = (bytes((i * 3 + 7) % 200 + 1 for i in range(64)),
                bytes((i * 5 + 11) % 200 + 1 for i in range(64)))
    for rc_t, qf, mod16, dqf, own in [
        (0xB, 0, 0, 0, True), (0xB, 1, 0, 0, False), (0xB, 25, 4, 0, False), (0xB, 50, 8, 0, False),
        (0xB, 70, 12, 0, False), (0xB, 90, 2, 0, False), (0xB, 95, 0, 0, False), (0xB, 80, 0, 5, False),
        (0xB, 50, 0, 0, True), (0xB, 75, 4, 0, True),
        (0xC, 2000000, 0, 0, False), (0xC, 2000000, 6, 0, False), (0xC, 2000000, 10, 0, False), (0xC, 2000000, 0, 0, True),
    ]:
        def header_run(e_, m16, stock, rc=rc_t, q=qf):
            _, _, d_ = probe_dev(e_)
            _, i_, _ = setup_channel(e_, d_, rc_type=rc, qf_or_br=q, custom_q=(custom_q if own else None))
            if dqf:
                e_.call('MHAL_JPE_SetParam', [i_, 0x8003000C, e_.ko.alloc(struct.pack('<IIb3xII', 0x14, 1, dqf, 0, 0))])
            e_.clear_trace()
            e_.jpe['flushes'].clear()
            io_, out_ = build_io(e_, out_va_align_mod16=m16)
            r_ = s32(e_.call('MHAL_JPE_EncodeOneFrame', [i_, io_]))
            h_ = e_.jpe['flushes'][0][1] if e_.jpe['flushes'] else 0
            return (r_, h_, e_.ko.read(out_, h_), fire_seen(e_, stock)), (out_ + h_) & 15
        name = f'{tag}:Header+TBC(rc={rc_t:#x},qf={qf},m16={mod16},dqf={dqf}{",own tables" if own and qf else ""})'
        (v_run, v_end), (o_run, _) = (header_run(e_, mod16, e_ is pe[0]) for pe in [pair()] for e_ in pe)
        if rc_t == 0xC:
            # Ours opens a CBR stream at its lowest quality (setup_channel's 1), the vendor at its bpp estimate: ours
            # is the vendor's header of a fixed-quality channel at that quality (on a 16-byte bus address, below),
            # its APP15 holding the quality as a CBR frame's does.
            w_ = header_run(make_jpe_env(vendor_ko), 0, True, 0xB, 1)[0]
            a_ = w_[2].find(b'\xff\xef') + 4
            res.decided(name, 'CBR opens at the lowest quality', (v_run[0], v_end if mod16 else 0), o_run,
                        (0, 0), (w_[0], w_[1], w_[2][:a_] + b'\x01' + w_[2][a_ + 1:], w_[3]))
        elif mod16 == 0:
            res.eq(name, o_run, v_run)
        else:
            # The vendor's pad ends the header on a 16-byte CPU address; ours on a 16-byte bus address (out_phys is
            # 16-aligned): the vendor's header for a CPU address with the same low bits.
            res.decided(name, 'the pad aligned on the DMA address', (v_run[0], v_end), o_run,
                        (0, 0), header_run(make_jpe_env(vendor_ko), 0, True)[0])

    # One-shot COM user data with 0xFF stuffing + Header omit across 2 frames + flush callback
    ve, oe = pair()
    _, _, vdev = probe_dev(ve)
    _, _, odev = probe_dev(oe)
    _, vi, valbuf = setup_channel(ve, vdev)
    _, oi, oalbuf = setup_channel(oe, odev)
    ud_bytes = b'Hello\xffWorld\xff!'
    ve.call('MHAL_JPE_SetParam', [vi, 0x80020006, ve.ko.alloc(struct.pack('<4I', 0x10, 1, ve.ko.alloc(ud_bytes), len(ud_bytes)))])
    oe.call('MHAL_JPE_SetParam', [oi, 0x80020006, oe.ko.alloc(struct.pack('<4I', 0x10, 1, oe.ko.alloc(ud_bytes), len(ud_bytes)))])
    ve.call('MHAL_JPE_SetParam', [vi, 0x80020005, ve.ko.alloc(struct.pack('<IIB3x', 0x0C, 1, 1))])
    oe.call('MHAL_JPE_SetParam', [oi, 0x80020005, oe.ko.alloc(struct.pack('<IIB3x', 0x0C, 1, 1))])
    v_fcb = ve.ko.add_stub('__jpe_flush_cb')
    o_fcb = oe.ko.add_stub('__jpe_flush_cb')
    ve.call('MHAL_JPE_SetParam', [vi, 0x8003000D, ve.ko.alloc(struct.pack('<3I', 0x0C, 1, v_fcb))])
    oe.call('MHAL_JPE_SetParam', [oi, 0x8003000D, oe.ko.alloc(struct.pack('<3I', 0x0C, 1, o_fcb))])
    for fidx_ in range(3):
        ve.jpe['flushes'].clear(); oe.jpe['flushes'].clear()
        vio, vout = build_io(ve)
        oio, oout = build_io(oe)
        vr = s32(ve.call('MHAL_JPE_EncodeOneFrame', [vi, vio]))
        or_ = s32(oe.call('MHAL_JPE_EncodeOneFrame', [oi, oio]))
        vh = next((sz for tag_, a_, sz in ve.jpe['flushes'] if a_ == vout), 0)
        oh = next((sz for tag_, a_, sz in oe.jpe['flushes'] if a_ == oout), 0)
        res.eq(f'{tag}:UserData+HdrOmit frame {fidx_}',
               (or_, oh, oe.ko.read(oout, oh), [sz for _, _, sz in oe.jpe['flushes']]),
               (vr, vh, ve.ko.read(vout, vh), [sz for _, _, sz in ve.jpe['flushes']]))
        # Complete frame so COM is cleared after frame 0 and frame 2 omits header!
        for e_, d_, i_, ab_, h_ in ((ve, vdev, vi, valbuf, vh), (oe, odev, oi, oalbuf, oh)):
            sw = (0x24000000 + h_) >> 2
            e_.ko.write(ab_, struct.pack('<4I', 0, 0, sw, sw + 0x40))
            e_.riu_wr16(0x1620, 0x1E, 1)
            e_.call('MHAL_JPE_GetEngStatus', [d_, e_.ko.alloc(bytes(0x30))])
            e_.call('MHAL_JPE_EncodeFrameDone', [i_, e_.ko.alloc(struct.pack('<II', 0x58, 1) + bytes([0xA5] * 0x50))])

    # A long COM: no limit of its own, the header as long as it comes out (up to 2688 bytes for 1024 bytes of FF)
    for ud in (b'a' * 512, b'\xff' * 1024):
        got = []
        for e_ in pair():
            _, _, d_ = probe_dev(e_)
            _, i_, _ = setup_channel(e_, d_)
            e_.call('MHAL_JPE_SetParam', [i_, 0x80020006, e_.ko.alloc(struct.pack('<4I', 0x10, 1, e_.ko.alloc(ud), len(ud)))])
            e_.jpe['flushes'].clear()
            io_p, out_va = build_io(e_)
            r_ = s32(e_.call('MHAL_JPE_EncodeOneFrame', [i_, io_p]))
            hl = next((f[-1] for f in e_.jpe['flushes'] if out_va in f[:-1]), 0)
            got.append((r_, hl, e_.ko.read(out_va, hl)))
        res.eq(f'{tag}:COM of {len(ud)} bytes {ud[:1]!r}: header', got[1], got[0])

    # 2-slot EncQ limit + g_parallel_chn_inq=1 vs 0 mutex release + EncodeOneFrame errors
    for par in (1, 0):
        ve, oe = pair(parallel_inq=par)
        _, _, vdev = probe_dev(ve)
        _, _, odev = probe_dev(oe)
        _, vi, _ = setup_channel(ve, vdev)
        _, oi, _ = setup_channel(oe, odev)
        vq, oq = setup_cmdq_table(ve), setup_cmdq_table(oe)
        ve.jpe['mtx_ops'].clear(); oe.jpe['mtx_ops'].clear()
        r1v = s32(ve.call('MHAL_JPE_EncodeOneFrame', [vi, build_io(ve, cmdq=vq)[0]]))
        r1o = s32(oe.call('MHAL_JPE_EncodeOneFrame', [oi, build_io(oe, cmdq=oq)[0]]))
        # Net mutex balance (locks - unlocks): 0 when parallel=1 released hw_lock, 1 when parallel=0 holds hw_lock!
        v_bal = sum(1 if op == 'lock' else -1 for op, _ in ve.jpe['mtx_ops'])
        o_bal = sum(1 if op == 'lock' else -1 for op, _ in oe.jpe['mtx_ops'])
        r2v = s32(ve.call('MHAL_JPE_EncodeOneFrame', [vi, build_io(ve, cmdq=vq)[0]]))
        r2o = s32(oe.call('MHAL_JPE_EncodeOneFrame', [oi, build_io(oe, cmdq=oq)[0]]))
        r3v = s32(ve.call('MHAL_JPE_EncodeOneFrame', [vi, build_io(ve, cmdq=vq)[0]]))
        r3o = s32(oe.call('MHAL_JPE_EncodeOneFrame', [oi, build_io(oe, cmdq=oq)[0]]))
        res.eq(f'{tag}:EncQ 3-fires & mutex balance(parallel={par})',
               (r1o, o_bal, r2o, r3o), (r1v, v_bal, r2v, r3v))

    # EncodeOneFrame with a record whose header alone is wrong: the header is not read
    ve, oe = pair()
    seqs = []
    for e in (ve, oe):
        _, _, d = probe_dev(e)
        _, i_, _ = setup_channel(e, d)
        io_ = build_io(e)[0]
        e.ko.write(io_, struct.pack('<II', 0xC0, 5))
        e.clear_trace()
        seqs.append((s32(e.call('MHAL_JPE_EncodeOneFrame', [i_, io_])), len(bank_writes(e)) > 0))
    res.eq(f'{tag}:EncodeOneFrame record header not read', seqs[1], seqs[0])

    # EncodeOneFrame error codes + no-QueryBufSize + crop+IMI + busy SetParam
    ve, oe = pair()
    _, _, vdev = probe_dev(ve)
    _, _, odev = probe_dev(oe)
    _, vi, _ = setup_channel(ve, vdev)
    _, oi, _ = setup_channel(oe, odev)
    for err_lbl, m_args_fn in [
        ('null_inst', lambda e, i: [0, build_io(e)[0]]),
        ('null_io', lambda e, i: [i, 0]),
        ('bad_sz', lambda e, i: [i, e.ko.alloc(struct.pack('<II', 0xC0, 6) + bytes(0xC8))]),
        ('bad_ver', lambda e, i: [i, e.ko.alloc(struct.pack('<II', 0xD0, 5) + bytes(0xC8))]),
        ('out_phys_unalign', lambda e, i: [i, build_io(e, out_phys=0x24000004)[0]]),
        ('out_sz_unalign', lambda e, i: [i, build_io(e, out_sz=0x4004)[0]]),
        ('out_sz_small', lambda e, i: [i, build_io(e, out_sz=0x100)[0]]),
        ('miu_mismatch', lambda e, i: [i, build_io(e, y_phys=0x90000000, c_phys=0x90100000, out_phys=0x90200000)[0]]),
    ]:
        res.eq(f'{tag}:EncodeOneFrame err({err_lbl})',
               s32(oe.call('MHAL_JPE_EncodeOneFrame', m_args_fn(oe, oi))),
               s32(ve.call('MHAL_JPE_EncodeOneFrame', m_args_fn(ve, vi))))

    # StreamOn buffers. The vendor's takes any (a phys not 16-aligned faults the frame, one smaller than QueryBufSize
    # asked is written past, none asked for or size 0 refuses the frame with 3); ours refuses an unusable one at
    # StreamOn with 3, leaving the channel without a buffer: its frame then gets the vendor's no-buffer answer.
    def stream_on_case(e_, query, phys, size):
        _, _, d_ = probe_dev(e_)
        ip_ = e_.ko.alloc(bytes(4))
        e_.call('MHAL_JPE_CreateInstance', [d_, ip_])
        i_ = e_.ko.u32(ip_)
        e_.call('MHAL_JPE_SetParam', [i_, 0x80020001, e_.ko.alloc(struct.pack('<5I', 0x14, 1, 320, 240, 0))])
        if query:
            e_.call('MHAL_JPE_QueryBufSize', [i_, e_.ko.alloc(struct.pack('<II', 0x20, 1) + bytes(0x18))])
        so_ = bytearray(0xD8); struct.pack_into('<II', so_, 0, 0xD8, 1)
        struct.pack_into('<I', so_, 8, e_.ko.alloc(bytes(0x1000))); struct.pack_into('<Q', so_, 0x10, phys)
        struct.pack_into('<I', so_, 0x18, size)
        r_so = s32(e_.call('MHAL_JPE_SetParam', [i_, 0x80030004, e_.ko.alloc(bytes(so_))]))
        e_.mmio_writes.clear()
        r_enc = outcome(e_, 'MHAL_JPE_EncodeOneFrame', [i_, build_io(e_)[0]])
        return r_so, r_enc, [(r, v) for r, v in bank_writes(e_) if r in (0x52, 0x53)]
    v_nobuf = stream_on_case(make_jpe_env(vendor_ko), True, 0x22000000, 0)
    res.check(f'{tag}:StreamOn size 0, the vendor refuses the frame', v_nobuf[:2] == (0, 3), repr(v_nobuf))
    for so_lbl, query, phys, size, v_want in (('without QueryBufSize', False, 0x22000000, 0x1000, (0, 3)),
                                              ('size 0', True, 0x22000000, 0, (0, 3)),
                                              ('size 0x200', True, 0x22000000, 0x200, (0, 0)),
                                              ('phys 0x22000008', True, 0x22000008, 0x1000, (0, 'fault')),
                                              ('phys 0x22000010', True, 0x22000010, 0x1000, None),
                                              ('phys 0x22000100', True, 0x22000100, 0x1000, None)):
        v_, o_ = (stream_on_case(e_, query, phys, size) for e_ in pair())
        name = f'{tag}:StreamOn {so_lbl}, then EncodeOneFrame'
        if v_want is None:
            res.eq(name, o_, v_)
        else:
            res.decided(name, 'the buffer refused at StreamOn', v_[:2], o_,
                        v_want, (3,) + v_nobuf[1:])

    # Crop + IMI rejected, and busy-channel SetParam returns 0 without mutating RC/restart/hdr_omit
    ve_b, oe_b = pair()
    _, _, vd_b = probe_dev(ve_b); _, _, od_b = probe_dev(oe_b)
    _, vi_b, _ = setup_channel(ve_b, vd_b, w=640, h=480, fmt=0)
    _, oi_b, _ = setup_channel(oe_b, od_b, w=640, h=480, fmt=0)
    vq_b, oq_b = setup_cmdq_table(ve_b), setup_cmdq_table(oe_b)
    ve_b.call('MHAL_JPE_SetParam', [vi_b, 0x80020002, ve_b.ko.alloc(struct.pack('<7I', 0x1C, 1, 1, 256, 16, 320, 240))])
    oe_b.call('MHAL_JPE_SetParam', [oi_b, 0x80020002, oe_b.ko.alloc(struct.pack('<7I', 0x1C, 1, 1, 256, 16, 320, 240))])
    res.eq(f'{tag}:EncodeOneFrame crop+IMI rejected',
           s32(oe_b.call('MHAL_JPE_EncodeOneFrame', [oi_b, build_io(oe_b, cmdq=oq_b, mode=3, imi_mode=1, y_sz=640*32, c_sz=640*16)[0]])),
           s32(ve_b.call('MHAL_JPE_EncodeOneFrame', [vi_b, build_io(ve_b, cmdq=vq_b, mode=3, imi_mode=1, y_sz=640*32, c_sz=640*16)[0]])))
    ve_b.call('MHAL_JPE_EncodeOneFrame', [vi_b, build_io(ve_b, pitch=640, y_sz=640*480, c_sz=640*240)[0]])
    oe_b.call('MHAL_JPE_EncodeOneFrame', [oi_b, build_io(oe_b, pitch=640, y_sz=640*480, c_sz=640*240)[0]])
    o_bset = [
        s32(oe_b.call('MHAL_JPE_SetParam', [oi_b, 0x80020003, oe_b.ko.alloc(struct.pack('<4I', 0xB0, 2, 0xB, 42) + bytes(0xA0))])),
        s32(oe_b.call('MHAL_JPE_SetParam', [oi_b, 0x80020004, oe_b.ko.alloc(struct.pack('<IIHBB', 0x0C, 2, 2, 1, 0))])),
        s32(oe_b.call('MHAL_JPE_SetParam', [oi_b, 0x80020005, oe_b.ko.alloc(struct.pack('<IIB3x', 0x0C, 1, 1))])),
        s32(oe_b.call('MHAL_JPE_SetParam', [oi_b, 0x80020006, oe_b.ko.alloc(struct.pack('<4I', 0x10, 1, oe_b.ko.alloc(b'xy'), 2))])),
        s32(oe_b.call('MHAL_JPE_SetParam', [oi_b, 0x8003000C, oe_b.ko.alloc(struct.pack('<IIb3xII', 0x14, 1, 5, 0, 0))])),
    ]
    v_bset = [
        s32(ve_b.call('MHAL_JPE_SetParam', [vi_b, 0x80020003, ve_b.ko.alloc(struct.pack('<4I', 0xB0, 2, 0xB, 42) + bytes(0xA0))])),
        s32(ve_b.call('MHAL_JPE_SetParam', [vi_b, 0x80020004, ve_b.ko.alloc(struct.pack('<IIHBB', 0x0C, 2, 2, 1, 0))])),
        s32(ve_b.call('MHAL_JPE_SetParam', [vi_b, 0x80020005, ve_b.ko.alloc(struct.pack('<IIB3x', 0x0C, 1, 1))])),
        s32(ve_b.call('MHAL_JPE_SetParam', [vi_b, 0x80020006, ve_b.ko.alloc(struct.pack('<4I', 0x10, 1, ve_b.ko.alloc(b'xy'), 2))])),
        s32(ve_b.call('MHAL_JPE_SetParam', [vi_b, 0x8003000C, ve_b.ko.alloc(struct.pack('<IIb3xII', 0x14, 1, 5, 0, 0))])),
    ]
    res.eq(f'{tag}:SetParam while busy (RC/Rst/Hdr/UD/FC)', o_bset, v_bset)

    # 8. ISR / GetEngStatus / EncodeAddOutBuff / EncodeCancel / CheckInstanceStatus / EncodeFrameDone
    # CamOsInInterrupt() answers 0 inside an interrupt (preempt_count): outside one GetEngStatus refuses with 9
    ve, oe = pair(in_irq=1)
    _, _, vdev = probe_dev(ve)
    _, _, odev = probe_dev(oe)
    res.eq(f'{tag}:GetEngStatus outside an interrupt (CamOsInInterrupt != 0) -> 9',
           s32(oe.call('MHAL_JPE_GetEngStatus', [odev, oe.ko.alloc(bytes(0x30))])),
           s32(ve.call('MHAL_JPE_GetEngStatus', [vdev, ve.ko.alloc(bytes(0x30))])))

    # OutBuf0 full (reg1e=2) with 2-read reg44/45 + EncodeAddOutBuff + FrameDone accumulated total
    ve, oe = pair()
    _, _, vdev = probe_dev(ve)
    _, _, odev = probe_dev(oe)
    _, vi, valbuf = setup_channel(ve, vdev)
    _, oi, oalbuf = setup_channel(oe, odev)
    ve.call('MHAL_JPE_EncodeOneFrame', [vi, build_io(ve, out_phys=0x24000000, out_sz=0x4000)[0]])
    oe.call('MHAL_JPE_EncodeOneFrame', [oi, build_io(oe, out_phys=0x24000000, out_sz=0x4000)[0]])
    for e_ in (ve, oe):
        e_.jpe['wp_pair'] = (0x090000A0, 0x090001A0)
        e_.riu_wr16(0x1620, 0x42, 0x0002)
        e_.riu_wr16(0x1620, 0x1E, 0x0002)
    vst, ost = ve.ko.alloc(bytes(0x20)), oe.ko.alloc(bytes(0x20))
    vr = s32(ve.call('MHAL_JPE_GetEngStatus', [vdev, vst]))
    or_ = s32(oe.call('MHAL_JPE_GetEngStatus', [odev, ost]))
    vw = struct.unpack('<8I', ve.ko.read(vst, 32))
    ow = struct.unpack('<8I', oe.ko.read(ost, 32))
    res.eq(f'{tag}:GetEngStatus OutBuf0 full 2-read 44/45',
           (or_, ow[:7], ow[7] == oi), (vr, vw[:7], vw[7] == vi))

    # Misaligned AddOutBuff -> 17, then valid AddOutBuff + finish
    res.eq(f'{tag}:AddOutBuff unaligned size',
           s32(oe.call('MHAL_JPE_EncodeAddOutBuff', [odev, oe.ko.alloc(struct.pack('<QII', 0x25000000, 0x2004, oe.ko.alloc(bytes(0x2004))))])),
           s32(ve.call('MHAL_JPE_EncodeAddOutBuff', [vdev, ve.ko.alloc(struct.pack('<QII', 0x25000000, 0x2004, ve.ko.alloc(bytes(0x2004))))])))
    res.eq(f'{tag}:AddOutBuff unaligned phys',
           s32(oe.call('MHAL_JPE_EncodeAddOutBuff', [odev, oe.ko.alloc(struct.pack('<QII', 0x25000004, 0x2000, oe.ko.alloc(bytes(0x2000))))])),
           s32(ve.call('MHAL_JPE_EncodeAddOutBuff', [vdev, ve.ko.alloc(struct.pack('<QII', 0x25000004, 0x2000, ve.ko.alloc(bytes(0x2000))))])))
    ve.clear_trace(); oe.clear_trace()
    r_ab_v = s32(ve.call('MHAL_JPE_EncodeAddOutBuff', [vdev, ve.ko.alloc(struct.pack('<QII', 0x25000000, 0x2000, ve.ko.alloc(bytes(0x2000))))]))
    r_ab_o = s32(oe.call('MHAL_JPE_EncodeAddOutBuff', [odev, oe.ko.alloc(struct.pack('<QII', 0x25000000, 0x2000, oe.ko.alloc(bytes(0x2000))))]))
    res.eq(f'{tag}:AddOutBuff valid & bank writes', (r_ab_o, bank_writes(oe)), (r_ab_v, bank_writes(ve)))

    for e_, d_, ab_ in ((ve, vdev, valbuf), (oe, odev, oalbuf)):
        e_.ko.write(ab_, struct.pack('<4I', 0, 0, 0x25000000 >> 2, 0x25000500 >> 2))
        e_.riu_wr16(0x1620, 0x1E, 0x0001)
        e_.call('MHAL_JPE_GetEngStatus', [d_, e_.ko.alloc(bytes(0x20))])
    vres, ores = ve.ko.alloc(struct.pack('<II', 0x58, 1) + bytes([0xA5] * 0x50)), oe.ko.alloc(struct.pack('<II', 0x58, 1) + bytes([0xA5] * 0x50))
    ve.clk_ops.clear(); oe.clk_ops.clear()
    r_dv = s32(ve.call('MHAL_JPE_EncodeFrameDone', [vi, vres]))
    r_do = s32(oe.call('MHAL_JPE_EncodeFrameDone', [oi, ores]))
    res.eq(f'{tag}:EncodeFrameDone multi-chunk total & hdr & clk_off',
           (r_do, oe.ko.read(ores, 0x58), oe.clk_ops),
           (r_dv, ve.ko.read(vres, 0x58), ve.clk_ops))

    # 2-job CMDQ ISR + CheckInstanceStatus + FrameDone
    ve, oe = pair()
    _, _, vdev = probe_dev(ve)
    _, _, odev = probe_dev(oe)
    _, vi, valbuf = setup_channel(ve, vdev)
    _, oi, oalbuf = setup_channel(oe, odev)
    vq, oq = setup_cmdq_table(ve), setup_cmdq_table(oe)
    for e_, i_, q_ in ((ve, vi, vq), (oe, oi, oq)):
        e_.call('MHAL_JPE_EncodeOneFrame', [i_, build_io(e_, cmdq=q_, out_phys=0x24000000)[0]])
        e_.call('MHAL_JPE_EncodeOneFrame', [i_, build_io(e_, cmdq=q_, out_phys=0x25000000)[0]])
        e_.riu_wr16(0x1620, 0x7F, 0x0102)
        e_.riu_wr16(0x1620, 0x1E, 0x0001)
    for e_, ab_ in ((ve, valbuf), (oe, oalbuf)):
        e_.ko.write(ab_ + 0x000, struct.pack('<4I', 0, 0, 0x24000280 >> 2, 0x24000380 >> 2))
        e_.ko.write(ab_ + 0x100, struct.pack('<4I', 0, 0, 0x25000280 >> 2, 0x25000480 >> 2))
    v_seq, o_seq = [], []
    for e_, d_, i_, out_l in ((ve, vdev, vi, v_seq), (oe, odev, oi, o_seq)):
        st_ = e_.ko.alloc(bytes(0x20))
        r_s1 = s32(e_.call('MHAL_JPE_GetEngStatus', [d_, st_]))
        cp_ = e_.ko.alloc(bytes(4))
        e_.call('MHAL_JPE_CheckInstanceStatus', [i_, cp_])
        rs1 = e_.ko.alloc(struct.pack('<II', 0x58, 1) + bytes([0xA5] * 0x50))
        r_d1 = s32(e_.call('MHAL_JPE_EncodeFrameDone', [i_, rs1]))
        e_.riu_wr16(0x1620, 0x7F, 0x0002)
        e_.riu_wr16(0x1620, 0x1E, 0x0001)
        r_s2 = s32(e_.call('MHAL_JPE_GetEngStatus', [d_, st_]))
        rs2 = e_.ko.alloc(struct.pack('<II', 0x58, 1) + bytes([0xA5] * 0x50))
        r_d2 = s32(e_.call('MHAL_JPE_EncodeFrameDone', [i_, rs2]))
        out_l.extend([r_s1, e_.ko.u32(cp_), r_d1, e_.ko.read(rs1, 0x58),
                      r_s2, e_.ko.read(st_, 0x1c), r_d2, e_.ko.read(rs2, 0x58)])
    res.eq(f'{tag}:CMDQ 2-job ISR/Check/Done', o_seq, v_seq)

    # Restart chunk (0x200), OutBuf1 full (0x008), IMI overflow (0x100), Error IRQ (0x004), Empty (0x000)
    for iname, r1e in (('rst_200', 0x200), ('outbuf1_008', 0x008), ('imi_ovf_100', 0x100), ('err_004', 0x004), ('empty_000', 0x000)):
        ve, oe = pair()
        _, _, vdev = probe_dev(ve)
        _, _, odev = probe_dev(oe)
        _, vi, _ = setup_channel(ve, vdev)
        _, oi, _ = setup_channel(oe, odev)
        if r1e != 0:
            ve.call('MHAL_JPE_EncodeOneFrame', [vi, build_io(ve)[0]])
            oe.call('MHAL_JPE_EncodeOneFrame', [oi, build_io(oe)[0]])
        for e_ in (ve, oe):
            e_.jpe['wp_pair'] = (0x090000A0, 0x09000120)
            e_.riu_wr16(0x1620, 0x42, 1)
            e_.riu_wr16(0x1620, 0x1E, r1e)
        vst, ost = ve.ko.alloc(bytes(0x20)), oe.ko.alloc(bytes(0x20))
        vr = s32(ve.call('MHAL_JPE_GetEngStatus', [vdev, vst]))
        or_ = s32(oe.call('MHAL_JPE_GetEngStatus', [odev, ost]))
        vw = struct.unpack('<8I', ve.ko.read(vst, 32))
        ow = struct.unpack('<8I', oe.ko.read(ost, 32))
        res.eq(f'{tag}:GetEngStatus({iname})',
               (or_, ow[:7], ow[7] == oi),
               (vr, vw[:7], vw[7] == vi))

    # CheckInstanceStatus (idle=0, moving=1, stalled=3, done=2) + Cancel (direct, IMI, CMDQ)
    ve, oe = pair()
    _, _, vdev = probe_dev(ve)
    _, _, odev = probe_dev(oe)
    _, vi, _ = setup_channel(ve, vdev)
    _, oi, _ = setup_channel(oe, odev)
    v_chk, o_chk = [], []
    for e_, d_, i_, lst in ((ve, vdev, vi, v_chk), (oe, odev, oi, o_chk)):
        cp = e_.ko.alloc(bytes(4))
        e_.call('MHAL_JPE_CheckInstanceStatus', [i_, cp]); lst.append(e_.ko.u32(cp))  # idle=0
        e_.call('MHAL_JPE_EncodeOneFrame', [i_, build_io(e_)[0]])
        e_.riu_wr16(0x1620, 0x35, 1); e_.riu_wr16(0x1620, 0x36, 2)
        e_.call('MHAL_JPE_CheckInstanceStatus', [i_, cp]); lst.append(e_.ko.u32(cp))  # moving=1
        e_.call('MHAL_JPE_CheckInstanceStatus', [i_, cp]); lst.append(e_.ko.u32(cp))  # stalled=3
        e_.riu_wr16(0x1620, 0x36, 5)
        e_.call('MHAL_JPE_CheckInstanceStatus', [i_, cp]); lst.append(e_.ko.u32(cp))  # moving=1
        e_.clear_trace()
        e_.call('MHAL_JPE_EncodeCancel', [i_])
        lst.append(bank_writes(e_))
        e_.call('MHAL_JPE_CheckInstanceStatus', [i_, cp]); lst.append(e_.ko.u32(cp))  # dropped=4
        rs = e_.ko.alloc(struct.pack('<II', 0x58, 1) + bytes([0xA5] * 0x50))
        r_d = s32(e_.call('MHAL_JPE_EncodeFrameDone', [i_, rs]))
        lst.extend([r_d, e_.ko.read(rs, 0x58)])
        # Empty FrameDone -> 3
        lst.append(s32(e_.call('MHAL_JPE_EncodeFrameDone', [i_, rs])))
    res.eq(f'{tag}:CheckStatus+DirectCancel+DropDone+EmptyDone', o_chk, v_chk)

    # EncodeCancel with the engine's busy byte set and no job listed: nothing written, the answer 5
    ve, oe = pair()
    seqs = []
    for e in (ve, oe):
        _, _, d = probe_dev(e)
        _, i_, _ = setup_channel(e, d)
        e.riu_wr16(0x1620, 0x7F, 0x0102)
        e.clear_trace()
        seqs.append((s32(e.call('MHAL_JPE_EncodeCancel', [i_])), bank_writes(e)))
    res.eq(f'{tag}:EncodeCancel busy with no job', seqs[1], seqs[0])

    # Direct IMI cancel (reg5f bit 14 set -> reg00 |= 0xf0 + reg7f coding flag off) + AddOutBuff wrong state
    ve, oe = pair()
    _, _, vdev = probe_dev(ve)
    _, _, odev = probe_dev(oe)
    _, vi, _ = setup_channel(ve, vdev)
    _, oi, _ = setup_channel(oe, odev)
    ve.call('MHAL_JPE_EncodeOneFrame', [vi, build_io(ve)[0]])
    oe.call('MHAL_JPE_EncodeOneFrame', [oi, build_io(oe)[0]])
    res.eq(f'{tag}:AddOutBuff in wrong state (not full)',
           s32(oe.call('MHAL_JPE_EncodeAddOutBuff', [odev, oe.ko.alloc(struct.pack('<QII', 0x25000000, 0x2000, oe.ko.alloc(bytes(0x2000))))])),
           s32(ve.call('MHAL_JPE_EncodeAddOutBuff', [vdev, ve.ko.alloc(struct.pack('<QII', 0x25000000, 0x2000, ve.ko.alloc(bytes(0x2000))))])))
    ve.riu_wr16(0x1620, 0x5F, 0x4104); oe.riu_wr16(0x1620, 0x5F, 0x4104)
    ve.clear_trace(); oe.clear_trace()
    res.eq(f'{tag}:Direct IMI Cancel(5f[14]=1)',
           (s32(oe.call('MHAL_JPE_EncodeCancel', [oi])), bank_writes(oe)),
           (s32(ve.call('MHAL_JPE_EncodeCancel', [vi])), bank_writes(ve)))

    # CMDQ Cancel (reg7f=0x0101)
    ve, oe = pair()
    _, _, vdev = probe_dev(ve)
    _, _, odev = probe_dev(oe)
    _, vi, _ = setup_channel(ve, vdev)
    _, oi, _ = setup_channel(oe, odev)
    vq, oq = setup_cmdq_table(ve), setup_cmdq_table(oe)
    ve.call('MHAL_JPE_EncodeOneFrame', [vi, build_io(ve, cmdq=vq)[0]])
    oe.call('MHAL_JPE_EncodeOneFrame', [oi, build_io(oe, cmdq=oq)[0]])
    ve.riu_wr16(0x1620, 0x7F, 0x0101); oe.riu_wr16(0x1620, 0x7F, 0x0101)
    ve.clear_trace(); oe.clear_trace()
    res.eq(f'{tag}:CMDQ Cancel(7f=0x101)',
           (s32(oe.call('MHAL_JPE_EncodeCancel', [oi])), bank_writes(oe)),
           (s32(ve.call('MHAL_JPE_EncodeCancel', [vi])), bank_writes(ve)))

    # 9. CBR rate control. Ours holds every frame to its share of the bitrate from the size of the last frame out
    # (decided: the USB channel it serves carries the share and holds a frame or two more); the vendor's model, its
    # buffer and their jpe_rc fields are not followed, so ours is checked on its own, the encoder fed sizes that answer
    # the quality it picks as a scene does: bytes = c × (scale / 100)^-g. A vendor run still checks what a CBR frame
    # reports besides its quality.
    def scale(qf):
        return 5000 // qf if qf < 50 else 200 - 2 * qf

    def scene(c, g=0.5):
        return lambda qf: int(c * (scale(qf) / 100) ** -g)

    def cbr_frame(e_, d_, i_, ab_, w, h, size_of):
        """One CBR frame: its quality (the header's APP15), done with size_of(quality) bytes; (quality, bytes,
        GetEngStatus and FrameDone results)."""
        e_.jpe['flushes'].clear()
        io_p, out_va = build_io(e_, y_sz=w * h, pitch=w, c_sz=w * h // 2, out_sz=0x200000)
        e_.call('MHAL_JPE_EncodeOneFrame', [i_, io_p])
        hl = e_.jpe['flushes'][0][1]
        hb = e_.ko.read(out_va, hl)
        qf_ = struct.unpack_from('<I', hb, hb.find(b'\xff\xef') + 4)[0]
        n_ = size_of(qf_) & ~3
        sw = (0x24000000 + hl) >> 2
        e_.ko.write(ab_, struct.pack('<4I', 0, 0, sw, sw + n_ // 4))
        e_.riu_wr16(0x1620, 0x1E, 1)
        st_ = e_.ko.alloc(bytes(0x20))
        e_.call('MHAL_JPE_GetEngStatus', [d_, st_])
        rs_ = e_.ko.alloc(struct.pack('<II', 0x58, 1) + bytes([0xA5] * 0x50))
        e_.call('MHAL_JPE_EncodeFrameDone', [i_, rs_])
        return qf_, n_, (e_.ko.read(st_, 0x1c), e_.ko.read(rs_, 0x58))

    def rc_rows(e_):
        return re.findall(r'\b\d+_\d+_\d+_\d+_\d+\b', sysfs_show(e_, 'jpe_rc')[1])

    def cbr_run(w, h, br, fn, fd, maxq, minq, sizes, writes=None):
        """Ours through len(sizes) frames, sizes[i] the scene of frame i, writes[i] a jpe_rc store before it:
        [(quality, bytes)], the frame's share in bytes, jpe_rc's rows before the first frame and after the last."""
        e_ = make_jpe_env(ours_ko)
        _, _, d_ = probe_dev(e_)
        _, i_, ab_ = setup_channel(e_, d_, w=w, h=h, fmt=0, rc_type=0xC, qf_or_br=br, fps_n=fn, fps_d=fd,
                                   max_qf=maxq, min_qf=minq)
        before = rc_rows(e_)
        out = []
        for k, size_of in enumerate(sizes):
            if writes and k in writes:
                sysfs_store(e_, 'jpe_rc', writes[k])
            out.append(cbr_frame(e_, d_, i_, ab_, w, h, size_of)[:2])
        return out, br * fd // fn // 8, before, rc_rows(e_)

    def within(frames, share, lo, hi=1.0):
        return all(lo * share <= n <= hi * share for _, n in frames)

    # a stream opens at the lowest quality, the next frame is at its share and the stream stays there (1080p at 120
    # frames a second, its rate halved as microcamd gives it)
    fr, share, before, after = cbr_run(1920, 1080, 78643200, 120, 2, 90, 6, [scene(2.2 * 163840)] * 30)
    res.check(f'{tag}:CBR start: the lowest quality first, then at the share', fr[0][0] == 6 and within(fr[1:], share, 0.9),
              f'{fr[:6]} share {share}')
    res.eq(f'{tag}:CBR start: jpe_rc rows before the first frame and after', (before, after),
           (['0_0_0_0_0'], ['0_78643200_0_6_90']))
    # a scene 2.5 × larger at frame 10 and back at 20, the sizes as steep as the model and as the camera's measured ones around it: the frame
    # that meets the change cannot know it; the two after it are within 1.25 × the share (the channel's whole frame
    # time when the share is its 80 %), the ones after them within the share
    for g in (0.45, 0.5, 0.56):
        fr, share, _, _ = cbr_run(1920, 1080, 78643200, 120, 2, 90, 6,
                                  [scene(163840, g)] * 10 + [scene(2.5 * 163840, g)] * 10 + [scene(163840, g)] * 10)
        res.check(f'{tag}:CBR scene ×2.5 and back (g {g}): one frame over, then at the share',
                  fr[10][1] > share and fr[20][1] < share and within(fr[1:3] + fr[11:13] + fr[21:23], share, 0, 1.25)
                  and within(fr[3:10] + fr[13:20] + fr[23:], share, 0.7),
                  f'{[q for q, _ in fr]} {[n * 100 // share for _, n in fr]}% of {share}')
    # a scene that fills less than the share at the highest quality stays there; then a detailed one is brought to it
    fr, share, _, _ = cbr_run(1280, 720, 40000000, 30, 1, 90, 6, [scene(5e4)] * 10 + [scene(3e5)] * 6)
    res.check(f'{tag}:CBR the highest quality while the scene allows, then the share',
              all(q == 90 for q, _ in fr[1:11]) and fr[10][1] > share and within(fr[11:], share, 0.7),
              f'{fr} share {share}')
    # frames of a few bytes, then large ones: the lowest quality is the floor
    fr, share, _, _ = cbr_run(640, 480, 2000000, 30, 1, 90, 1, [lambda q: 200] * 5 + [scene(4e5)] * 4)
    res.check(f'{tag}:CBR the lowest quality the floor', fr[6][0] == 1 and fr[6][1] > share, f'{fr} share {share}')
    # jpe_rc: chan_bps_iqf_min_max. An initial quality opens the stream there; a changed setting opens the model again,
    # the same again keeps it; a write of fewer fields, an initial quality out of 1..99 keep the ones set
    sc = [scene(2.2 * 163840)] * 8
    fr, _, _, after = cbr_run(1920, 1080, 78643200, 120, 2, 90, 6, sc, {0: b'0_78643200_40_6_90\n'})
    res.eq(f'{tag}:CBR jpe_rc initial quality', (fr[0][0], fr[2][0], after), (40, 10, ['0_78643200_40_6_90']))
    fr, _, _, after = cbr_run(1920, 1080, 78643200, 120, 2, 90, 6, sc, {4: b'0_78643200_0_6_80\n'})
    res.eq(f'{tag}:CBR jpe_rc changed setting opens the model again', (fr[3][0], fr[4][0], fr[5][0], after),
           (10, 6, 10, ['0_78643200_0_6_80']))
    fr, _, _, after = cbr_run(1920, 1080, 78643200, 120, 2, 90, 6, sc, {4: b'0_78643200_0_6_90\n'})
    res.eq(f'{tag}:CBR jpe_rc same setting keeps the model', (fr[4][0], after), (10, ['0_78643200_0_6_90']))
    fr, _, _, after = cbr_run(1920, 1080, 78643200, 120, 2, 90, 6, sc[:3],
                              {0: b'0_78643200_30_6_90\n', 1: b'0_78643200_150\n', 2: b'0_39321600\n'})
    res.eq(f'{tag}:CBR jpe_rc fewer fields, initial quality out of range', (fr[0][0], fr[2][0], after),
           (30, 30, ['0_39321600_30_6_90']))
    # the vendor's run: a CBR frame's engine status and done results besides its quality
    for clbl, w, h, br, fn, fd, maxq, minq, fszs in (
            ('1080p_10M_30', 1920, 1080, 10000000, 30, 1, 90, 1, [30000, 45000, 60000, 20000]),
            ('4k_50M_30', 3840, 2160, 50000000, 30, 1, 90, 10, [150000, 250000, 100000])):
        ve, oe = pair()
        sides = []
        for e_ in (ve, oe):
            _, _, d_ = probe_dev(e_)
            _, i_, ab_ = setup_channel(e_, d_, w=w, h=h, fmt=0, rc_type=0xC, qf_or_br=br, fps_n=fn, fps_d=fd,
                                       max_qf=maxq, min_qf=minq)
            sides.append([cbr_frame(e_, d_, i_, ab_, w, h, lambda q, n=n: n)[2] for n in fszs])
        res.eq(f'{tag}:CBR({clbl}) GetEngStatus & FrameDone results', sides[1], sides[0])

    # 10. /proc/jpe/{dev_info, ctx_info, dump_dbg} + VcodecDumpBuffer
    ve, oe = pair()
    _, _, vdev = probe_dev(ve)
    _, _, odev = probe_dev(oe)
    _, vi, valbuf = setup_channel(ve, vdev, w=640, h=480, fmt=2, rc_type=0xB, qf_or_br=75, fps_n=25, fps_d=1)
    _, oi, oalbuf = setup_channel(oe, odev, w=640, h=480, fmt=2, rc_type=0xB, qf_or_br=75, fps_n=25, fps_d=1)
    # Hook VcodecDumpBuffer on both modules
    v_dumps, o_dumps = [], []
    for e_, dlog in ((ve, v_dumps), (oe, o_dumps)):
        vdb_va = e_.ko.syms['VcodecDumpBuffer'] & ~1
        def _mk_vdb(env_, dl_):
            def _cb(uc, addr, sz, ud):
                r0 = uc.reg_read(UC_ARM_REG_R0)
                r1 = uc.reg_read(UC_ARM_REG_R1)
                r2 = uc.reg_read(UC_ARM_REG_R2)
                r3 = uc.reg_read(UC_ARM_REG_R3)
                dl_.append((env_.ko.cstr(r0).decode('latin1') if r0 else None, r1, r2 | (r3 << 32)))
            return _cb
        e_.u.hook_add(UC_HOOK_CODE, _mk_vdb(e_, dlog), begin=vdb_va, end=vdb_va + 1)

    write_proc(ve, 'dump_dbg', b'jpein 0 0 1 /tmp\n')
    write_proc(ve, 'dump_dbg', b'jpeout 0 0 1 /tmp\n')
    write_proc(oe, 'dump_dbg', b'jpein 0 0 1 /tmp\n')
    write_proc(oe, 'dump_dbg', b'jpeout 0 0 1 /tmp\n')

    for e_, d_, i_, ab_ in ((ve, vdev, vi, valbuf), (oe, odev, oi, oalbuf)):
        e_.jpe['mono_ns'] = 2_000_000_000
        e_.call('MHAL_JPE_EncodeOneFrame', [i_, build_io(e_, pitch=1280, y_sz=1280 * 480, c_sz=0)[0]])
        e_.jpe['mono_ns'] += 2_000_000
        e_.riu_wr16(0x1620, 0x1E, 1)
        e_.call('MHAL_JPE_GetEngStatus', [d_, e_.ko.alloc(bytes(0x20))])
        e_.jpe['mono_ns'] += 1_000_000
        e_.ko.write(ab_, struct.pack('<4I', 0, 0, 0x24000280 >> 2, 0x24001280 >> 2))
        e_.call('MHAL_JPE_EncodeFrameDone', [i_, e_.ko.alloc(struct.pack('<II', 0x58, 1) + bytes([0xA5] * 0x50))])

    res.eq(f'{tag}:dump_dbg VcodecDumpBuffer calls', o_dumps, v_dumps)
    # Compare semantic fields extracted from /proc/jpe/dev_info and /proc/jpe/ctx_info.
    def parse_dev_fields(txt):
        bank = re.search(r'0x([0-9a-fA-F]+)', txt).group(1).lower()
        mem_cnt = re.search(r'(?:mem_cnt:|allocs=)(-?\d+)', txt).group(1)
        row = re.search(r'\b0\s+0\s+(\d+)\s+(\d+)\s+(\d+)\s+\w+\s+(\d+)\b', txt)
        qf = re.search(r'(?:QFactor.*?:\s*|qf=)(\d+)', txt).group(1)
        return (bank, mem_cnt, row.groups(), qf)

    def parse_ctx_fields(txt):
        # the input mode: the vendor's as its bit 1 << mode, ours as the API's code
        m_mod = re.search(r'InputMod\s*:\s*(0x[0-9a-fA-F]+)|mode=(\d+)', txt)
        m_mod = int(m_mod.group(1), 16).bit_length() - 1 if m_mod.group(1) else int(m_mod.group(2))
        m_wh = re.search(r'(?:Resolution\s*:\s*|size=)(\d+)\s*x\s*(\d+)\s*[\[(](?:YUV)?(420|422)[\])]', txt).groups()
        m_fps = re.search(r'(?:FPS\s*:\s*|fps=)(\d+)', txt).group(1)
        m_frm = re.search(r'(?:Frame Count\s*:\s*|frames=)(\d+)', txt).group(1)
        m_qf = re.search(r'(?:QFactor.*?:\s*|qf=)(\d+)', txt).group(1)
        m_bits = re.search(r'(?:OutbufSize\(Bit\)\s*:\s*|last_bits=)(\d+)', txt).group(1)
        # the vendor's two always equal counts of each, ours one
        m_fire = re.search(r'(?:Fire\[|fire=)(\d+)', txt).group(1)
        m_done = re.search(r'(?:Done\[|done=)(\d+)', txt).group(1)
        m_kbps = re.search(r'(?:Real kbps\s*:\s*|kbps\([^)]*\):\s*)(\d+)\s+(\d+)\s+(\d+)\s+(\d+)\s+(\d+)', txt).groups()
        m_rfps = re.search(r'(?:Real FPS\s*:\s*|fps\([^)]*\):\s*)(\d+\.\d+)\s+(\d+\.\d+)', txt).groups()
        return (m_mod, m_wh, m_fps, m_frm, m_qf, m_bits, m_fire, m_done, m_kbps, m_rfps)

    res.eq(f'{tag}:/proc/jpe/dev_info fields',
           parse_dev_fields(read_proc(oe, 'dev_info')),
           parse_dev_fields(read_proc(ve, 'dev_info')))
    o_all, v_all = read_proc(oe, 'ctx_info'), read_proc(ve, 'ctx_info')
    res.eq(f'{tag}:/proc/jpe/ctx_info (all) fields',
           parse_ctx_fields(o_all), parse_ctx_fields(v_all))
    write_proc(ve, 'ctx_info', b'0 0\n')
    write_proc(oe, 'ctx_info', b'0 0\n')
    o_filt, v_filt = read_proc(oe, 'ctx_info'), read_proc(ve, 'ctx_info')
    res.eq(f'{tag}:/proc/jpe/ctx_info (filtered 0 0) fields',
           (len(o_filt) < len(o_all), parse_ctx_fields(o_filt)),
           (len(v_filt) < len(v_all), parse_ctx_fields(v_filt)))
    # with a crop the frame's size is shown
    for e_, i_ in ((ve, vi), (oe, oi)):
        e_.call('MHAL_JPE_SetParam', [i_, 0x80020002, e_.ko.alloc(struct.pack('<7I', 0x1C, 1, 1, 0, 0, 320, 240))])
    res.eq(f'{tag}:/proc/jpe/ctx_info with a crop: fields',
           parse_ctx_fields(read_proc(oe, 'ctx_info')), parse_ctx_fields(read_proc(ve, 'ctx_info')))
    # a selection with no channel says so; a write is taken up to 11 bytes, and answered with what was taken
    def selected(e_, data):
        r_ = write_proc(e_, 'ctx_info', data)
        t_ = read_proc(e_, 'ctx_info')
        return (r_, 'Invalid Instance' in t_ or 'no such channel' in t_,
                'Show All' in t_ or '(all channels)' in t_, bool(re.search(r'Dev0-Ctx0|dev 0 chan 0', t_)))
    for data in (b'0 5\n', b'1 0\n', b'0 0' + b' ' * 20 + b'7\n', b'-1 -1\n', b'0 0\n'):
        res.eq(f'{tag}:/proc/jpe/ctx_info write {data!r}', selected(oe, data), selected(ve, data))

    # 11. Frame-end cases the checks above leave out: every expected value from the vendor's run
    def ctx_counts(txt):
        """per channel: the engine state, the device's and the channel's (encoding, done) jobs, the device's interrupts"""
        # the engine state: the vendor's internal number, ours the GetEngStatus code
        v_state = {'0': '0', '2': '0', '4': '1', '5': '4', '6': '3', '10': '5'}
        st = [v_state[a] if a else b
              for a, b in re.findall(r'Dev/Ctx/Ios\s*:\s*NULL ~ NULL ~ (\d+)|state=(\d+)', txt)]
        dq = re.findall(r'(?:Dev EncCnt/DoneCnt\s*:\s*|dev=)(\d+)(?: ~ |/)(\d+)', txt)
        cq = re.findall(r'(?:Ctx EncCnt/DoneCnt\s*:\s*|chan=)(\d+)(?: ~ |/)(\d+)', txt)
        irq = re.findall(r'(?:Isr\[|irq: total=)(\d+)\]?\s*(?:IsrDone\[|ok=)(\d+)\]?\s*(?:IsrRingFull\[|ring_ovf=)(\d+)'
                         r'\]?\s*(?:IsrBufFull\[|buf_full=)(\d+)', txt)
        return st, dq, cq, irq

    def own_counts(c):
        """the vendor's ctx_info counts of one read of all channels as ours shows them: the device's pair once,
        each channel's own pair"""
        st, dq, cq, irq = c
        n = [tuple(int(v) for v in x) for x in cq]
        own = [n[0]] + [tuple(b - a for a, b in zip(n[i - 1], n[i])) for i in range(1, len(n))]
        return st, dq[:1], [tuple(str(v) for v in x) for x in own], irq

    def running_totals(c, n_chans):
        """the reverse, the vendor's form: per channel the device's pair times the channels shown, and the
        channels' pairs summed"""
        st, dq, cq, irq = c
        d = tuple(int(v) for v in dq[0])
        tot, sums = (0, 0), []
        for x in cq:
            tot = tuple(a + int(b) for a, b in zip(tot, x))
            sums.append(tuple(str(v) for v in tot))
        return st, [tuple(str(v * (i + 1)) for v in d) for i in range(n_chans)], sums, irq

    def mtx_held(e):
        """mutexes left held (net lock count per mutex), as a sorted list of counts"""
        bal = {}
        for op, a in e.jpe['mtx_ops']:
            bal[a] = bal.get(a, 0) + (1 if op == 'lock' else -1)
        return sorted(v for v in bal.values() if v)

    def done_res(e, i):
        rs = e.ko.alloc(struct.pack('<II', 0x58, 1) + bytes([0xA5] * 0x50))
        r = s32(e.call('MHAL_JPE_EncodeFrameDone', [i, rs]))
        return r, e.ko.read(rs, 0x58)

    def eng_status(e, d):
        st = e.ko.alloc(bytes([0xA5] * 0x20))
        r = s32(e.call('MHAL_JPE_GetEngStatus', [d, st]))
        w = struct.unpack('<8I', e.ko.read(st, 32))
        return r, w

    def owner_of(w, chans):
        return chans.index(w[7]) if w[7] in chans else w[7]

    # two CMDQ channels, three jobs; ctx_info and the status at each step of their ends
    ve, oe = pair(parallel_inq=1)
    seqs = []
    for e in (ve, oe):
        _, _, d = probe_dev(e)
        _, a, aba = setup_channel(e, d)
        _, b, abb = setup_channel(e, d)
        q = setup_cmdq_table(e)
        out = []
        for i_ in (a, a, b):
            e.call('MHAL_JPE_EncodeOneFrame', [i_, build_io(e, cmdq=q)[0]])
        out.append(ctx_counts(read_proc(e, 'ctx_info')))
        e.ko.write(aba, struct.pack('<4I', 0, 0, 0x24000280 >> 2, 0x24000380 >> 2))
        e.riu_wr16(0x1620, 0x7F, 0x0102); e.riu_wr16(0x1620, 0x1E, 0x0001)
        r, w = eng_status(e, d)
        out.append((r, w[:7], owner_of(w, [a, b])))
        out.append(ctx_counts(read_proc(e, 'ctx_info')))
        cp = e.ko.alloc(bytes(4)); e.call('MHAL_JPE_CheckInstanceStatus', [a, cp]); out.append(e.ko.u32(cp))
        out.append(ctx_counts(read_proc(e, 'ctx_info')))
        e.clk_ops.clear()
        out.append((done_res(e, a), list(e.clk_ops)))
        out.append(ctx_counts(read_proc(e, 'ctx_info')))
        # the next job of a finishes; b's is still encoding
        e.ko.write(aba + 0x100, struct.pack('<4I', 0, 0, 0x25000280 >> 2, 0x25000380 >> 2))
        e.riu_wr16(0x1620, 0x7F, 0x0103); e.riu_wr16(0x1620, 0x1E, 0x0001)
        r, w = eng_status(e, d)
        out.append((r, w[:7], owner_of(w, [a, b])))
        e.clk_ops.clear()
        out.append((done_res(e, a), list(e.clk_ops)))
        out.append(ctx_counts(read_proc(e, 'ctx_info')))
        seqs.append(out)
    for k, step in enumerate(('fired', 'status a', 'ctx after status', 'check a', 'ctx after check', 'done a',
                              'ctx after done', 'status a2', 'done a2', 'ctx at the end')):
        if step == 'fired' or step.startswith('ctx'):
            # ctx_info of both channels in one read: the vendor's second channel shows the totals up to it (the
            # device's pair twice, the channels' summed); ours each channel its own and the device's pair once
            v_own = own_counts(seqs[0][k])
            res.decided(f'{tag}:two CMDQ channels: {step}', "each channel's own counts",
                        seqs[0][k], seqs[1][k], running_totals(v_own, 2), v_own)
        else:
            res.eq(f'{tag}:two CMDQ channels: {step}', seqs[1][k], seqs[0][k])

    # a frame-done interrupt whose job number matches no job
    ve, oe = pair()
    seqs = []
    for e in (ve, oe):
        _, _, d = probe_dev(e)
        _, i_, ab = setup_channel(e, d)
        e.call('MHAL_JPE_EncodeOneFrame', [i_, build_io(e)[0]])
        e.riu_wr16(0x1620, 0x7F, 0x0109); e.riu_wr16(0x1620, 0x1E, 0x0001)
        r, w = eng_status(e, d)
        seqs.append([(r, w[:7], owner_of(w, [i_])), done_res(e, i_), ctx_counts(read_proc(e, 'ctx_info'))])
    res.eq(f'{tag}:frame done for a job number nobody has', seqs[1], seqs[0])

    # a direct frame asked for before it ended, then a second channel fires
    ve, oe = pair()
    seqs = []
    for e in (ve, oe):
        _, _, d = probe_dev(e)
        _, a, _ = setup_channel(e, d)
        _, b, _ = setup_channel(e, d)
        e.call('MHAL_JPE_EncodeOneFrame', [a, build_io(e)[0]])
        e.jpe['mtx_ops'].clear()
        out = [done_res(e, a), mtx_held(e)]
        e.jpe['mtx_ops'].clear()
        out += [s32(e.call('MHAL_JPE_EncodeOneFrame', [b, build_io(e)[0]])), mtx_held(e)]
        seqs.append(out)
    res.eq(f'{tag}:FrameDone before the direct frame ended: result, mutexes, next fire', seqs[1], seqs[0])

    # a frame the engine wrote no size for (the dump area untouched), between two good ones
    ve, oe = pair()
    seqs = []
    for e in (ve, oe):
        _, _, d = probe_dev(e)
        _, i_, ab = setup_channel(e, d)
        out = []
        for k, write in enumerate((True, False, True)):
            e.call('MHAL_JPE_EncodeOneFrame', [i_, build_io(e)[0]])
            if write:
                e.ko.write(ab, struct.pack('<4I', 0, 0, 0x24000280 >> 2, 0x24000300 >> 2 + k))
            e.riu_wr16(0x1620, 0x1E, 0x0001)
            out += [eng_status(e, d)[0], done_res(e, i_)]
        out.append(ctx_counts(read_proc(e, 'ctx_info')))
        seqs.append(out)
    res.eq(f'{tag}:a frame with no size in the dump area', seqs[1], seqs[0])

    # IMI overflow while a finished job waits to be collected
    ve, oe = pair()
    seqs = []
    for e in (ve, oe):
        _, _, d = probe_dev(e)
        _, i_, ab = setup_channel(e, d)
        q = setup_cmdq_table(e)
        e.call('MHAL_JPE_EncodeOneFrame', [i_, build_io(e, cmdq=q)[0]])
        e.call('MHAL_JPE_EncodeOneFrame', [i_, build_io(e, cmdq=q)[0]])
        e.ko.write(ab, struct.pack('<4I', 0, 0, 0x24000280 >> 2, 0x24000380 >> 2))
        e.riu_wr16(0x1620, 0x7F, 0x0102); e.riu_wr16(0x1620, 0x1E, 0x0001)
        r, w = eng_status(e, d)
        out = [(r, w[:7], owner_of(w, [i_]))]
        cp = e.ko.alloc(bytes(4)); e.call('MHAL_JPE_CheckInstanceStatus', [i_, cp]); out.append(e.ko.u32(cp))
        e.riu_wr16(0x1620, 0x7F, 0x0102); e.riu_wr16(0x1620, 0x1E, 0x0100)
        r, w = eng_status(e, d)
        out += [(r, w[:7]), done_res(e, i_), done_res(e, i_)]
        seqs.append(out)
    res.eq(f'{tag}:IMI overflow with a finished job not yet collected', seqs[1], seqs[0])

    # a direct job that has not moved off the first macroblock
    ve, oe = pair()
    seqs = []
    for e in (ve, oe):
        _, _, d = probe_dev(e)
        _, i_, _ = setup_channel(e, d)
        e.call('MHAL_JPE_EncodeOneFrame', [i_, build_io(e)[0]])
        e.riu_wr16(0x1620, 0x35, 0); e.riu_wr16(0x1620, 0x36, 0)
        out = []
        for _ in range(3):
            cp = e.ko.alloc(bytes(4)); e.call('MHAL_JPE_CheckInstanceStatus', [i_, cp]); out.append(e.ko.u32(cp))
        seqs.append(out)
    res.eq(f'{tag}:CheckInstanceStatus at the first macroblock', seqs[1], seqs[0])

    # the frame's end flushes the result area with the cache function the frame was fired with, not a later one
    ve, oe = pair()
    seqs = []
    for e in (ve, oe):
        _, _, d = probe_dev(e)
        _, i_, ab = setup_channel(e, d)
        fcb = e.ko.add_stub('__jpe_flush_cb')
        e.call('MHAL_JPE_SetParam', [i_, 0x8003000D, e.ko.alloc(struct.pack('<3I', 0x0C, 1, fcb))])
        e.call('MHAL_JPE_EncodeOneFrame', [i_, build_io(e)[0]])
        e.call('MHAL_JPE_SetParam', [i_, 0x8003000D, e.ko.alloc(struct.pack('<3I', 0x0C, 1, 0))])
        e.ko.write(ab, struct.pack('<4I', 0, 0, 0x24000280 >> 2, 0x24000380 >> 2))
        e.riu_wr16(0x1620, 0x1E, 1)
        eng_status(e, d)
        e.jpe['flushes'].clear()
        r = done_res(e, i_)[0]
        seqs.append((r, [(f[0] == 'cb', f[-1]) for f in e.jpe['flushes']]))
    res.eq(f'{tag}:FrameDone flush with the fire\'s cache function', seqs[1], seqs[0])

    # a stall look: the column's bits above 8 ignored, the picture's last MCU row never stalled
    # (4:2:0 rows of 16 pixel lines, 4:2:2 of 8), the last look forgotten once the frame is out
    for fmt, rows in ((0, 15), (2, 30)):
        ve, oe = pair()
        seqs = []
        for e in (ve, oe):
            _, _, d = probe_dev(e)
            _, i_, _ = setup_channel(e, d, h=240, fmt=fmt)
            cp = e.ko.alloc(bytes(4))

            def look(col, row):
                e.riu_wr16(0x1620, 0x35, col); e.riu_wr16(0x1620, 0x36, row)
                e.call('MHAL_JPE_CheckInstanceStatus', [i_, cp])
                return e.ko.u32(cp)
            e.call('MHAL_JPE_EncodeOneFrame', [i_, build_io(e)[0]])
            out = [look(0x201, 2), look(0x001, 2), look(3, rows), look(3, rows), look(4, 5)]
            e.call('MHAL_JPE_EncodeCancel', [i_])
            out.append(look(4, 5))
            rs = e.ko.alloc(struct.pack('<II', 0x58, 1) + bytes(0x50))
            out.append(s32(e.call('MHAL_JPE_EncodeFrameDone', [i_, rs])))
            e.call('MHAL_JPE_EncodeOneFrame', [i_, build_io(e)[0]])
            out.append(look(4, 5))
            seqs.append(out)
        res.eq(f'{tag}:CheckInstanceStatus MCU position (fmt {fmt})', seqs[1], seqs[0])

    # AddOutBuff after an out-buffer interrupt when the engine no longer runs a job
    ve, oe = pair()
    seqs = []
    for e in (ve, oe):
        _, _, d = probe_dev(e)
        _, i_, _ = setup_channel(e, d)
        e.call('MHAL_JPE_EncodeOneFrame', [i_, build_io(e)[0]])
        e.jpe['wp_pair'] = (0x090000A0, 0x090001A0)
        e.riu_wr16(0x1620, 0x42, 0x0002); e.riu_wr16(0x1620, 0x1E, 0x0002)
        eng_status(e, d)
        e.riu_wr16(0x1620, 0x7F, 0x0001)
        e.clear_trace()
        r = s32(e.call('MHAL_JPE_EncodeAddOutBuff', [d, e.ko.alloc(struct.pack('<QII', 0x25000000, 0x2000, e.ko.alloc(bytes(0x2000))))]))
        seqs.append((r, bank_writes(e)))
    res.eq(f'{tag}:AddOutBuff with no job running', seqs[1], seqs[0])

    # As stock. Reg 7f when the bank is set: bits 8:0 cleared
    seqs = []
    for e in pair():
        e.riu_wr16(0x1620, 0x7F, 0x03AB)
        probe_dev(e)
        seqs.append(e.riu_rd16(0x1620, 0x7F))
    res.eq(f'{tag}:reg 7f when the bank is set', seqs[1], seqs[0])

    def fired(e):
        _, _, d = probe_dev(e)
        _, i_, _ = setup_channel(e, d)
        e.call('MHAL_JPE_EncodeOneFrame', [i_, build_io(e)[0]])
        return d, i_

    def chan_status(e, i_):
        cp = e.ko.alloc(bytes(4))
        e.call('MHAL_JPE_CheckInstanceStatus', [i_, cp])
        return e.ko.u32(cp)

    # job 1 against the engine's number: 32 and 33 ahead (finished), 34 (taken for a wrapped count), a high byte
    # other than bit 8 (running)
    for r7f in (32, 33, 34, 0x0201):
        seqs = []
        for e in pair():
            d, i_ = fired(e)
            e.riu_wr16(0x1620, 0x7F, r7f)
            seqs.append(chan_status(e, i_))
        res.eq(f'{tag}:job 1 with reg 7f = {r7f:#x}', seqs[1], seqs[0])

    # a window-full interrupt for a job already on the done list; then a window of size 0 for a running job;
    # status bits 15:11 alone; the frame-done latch with reg 3b bits 12:11 up
    seqs = []
    for e in pair():
        d, i_ = fired(e)
        out = []
        e.riu_wr16(0x1620, 0x7F, 0x0001)
        chan_status(e, i_)
        e.jpe['wp_pair'] = (0x090000A0, 0x090001A0)
        e.riu_wr16(0x1620, 0x42, 0x0002); e.riu_wr16(0x1620, 0x1E, 0x0002)
        r, w = eng_status(e, d)
        out.append((r, w[:7]))
        seqs.append(out)
    res.eq(f'{tag}:window full for a finished job', seqs[1], seqs[0])
    seqs = []
    for e in pair():
        d, i_ = fired(e)
        e.jpe['wp_pair'] = (0x090000A0, 0x090001A0)
        e.riu_wr16(0x1620, 0x42, 0x0002); e.riu_wr16(0x1620, 0x1E, 0x0002)
        eng_status(e, d)
        e.clear_trace()
        r = s32(e.call('MHAL_JPE_EncodeAddOutBuff', [d, e.ko.alloc(struct.pack('<QII', 0x25000000, 0, e.ko.alloc(bytes(16))))]))
        out = [(r, bank_writes(e))]
        e.riu_wr16(0x1620, 0x1E, 0xF800)
        r, w = eng_status(e, d)
        out.append((r, w[:7]))
        e.riu_wr16(0x1620, 0x3B, 0x1C00); e.riu_wr16(0x1620, 0x1E, 0x0001)
        e.clear_trace()
        r, w = eng_status(e, d)
        out.append((r, w[:7], bank_writes(e)))
        seqs.append(out)
    res.eq(f'{tag}:window of size 0, status bits 15:11, latch with 3b bits 12:11', seqs[1], seqs[0])

    # user data set, the frame cancelled: the next frame's header
    ve, oe = pair()
    seqs = []
    for e in (ve, oe):
        _, _, d = probe_dev(e)
        _, i_, ab = setup_channel(e, d)
        e.call('MHAL_JPE_SetParam', [i_, 0x80020006, e.ko.alloc(struct.pack('<4I', 0x10, 1, e.ko.alloc(b'note'), 4))])
        e.call('MHAL_JPE_EncodeOneFrame', [i_, build_io(e)[0]])
        e.call('MHAL_JPE_EncodeCancel', [i_])
        out = [done_res(e, i_)]
        e.jpe['flushes'].clear()
        io_, ov = build_io(e)
        e.call('MHAL_JPE_EncodeOneFrame', [i_, io_])
        hl = e.jpe['flushes'][0][1] if e.jpe['flushes'] else 0
        out.append(e.ko.read(ov, hl))
        seqs.append(out)
    res.eq(f'{tag}:user data after a cancelled frame: the next header', seqs[1], seqs[0])

    # CMDQ with no room: EncodeOneFrame and BarrierOneFrame, the calls each makes on the queue
    ve, oe = pair()
    seqs = []
    for e in (ve, oe):
        _, _, d = probe_dev(e)
        _, i_, _ = setup_channel(e, d)
        q = setup_cmdq_table(e)
        e.jpe['cmdq_avail_seq'] = [0] * 2000
        out = []
        for fn, args in (('MHAL_JPE_EncodeOneFrame', [i_, build_io(e, cmdq=q)[0]]), ('MHAL_JPE_BarrierOneFrame', [i_])):
            e.jpe['cmdq_ops'].clear()
            out.append((s32(e.call(fn, args)), queue_calls(e, fn, e is ve)))
        seqs.append(out)
    res.eq(f'{tag}:CMDQ with no room: fire and barrier', seqs[1], seqs[0])

    # the input dump of a 4:2:0 frame
    ve, oe = pair()
    seqs = []
    for e in (ve, oe):
        calls = []
        vdb = e.ko.syms['VcodecDumpBuffer'] & ~1
        e.u.hook_add(UC_HOOK_CODE, lambda uc, addr, sz, ud, e=e, calls=calls: calls.append(
            (e.ko.cstr(uc.reg_read(UC_ARM_REG_R0)).decode('latin1'), uc.reg_read(UC_ARM_REG_R1),
             uc.reg_read(UC_ARM_REG_R2) | (uc.reg_read(UC_ARM_REG_R3) << 32))), begin=vdb, end=vdb + 1)
        _, _, d = probe_dev(e)
        _, i_, ab = setup_channel(e, d)
        write_proc(e, 'dump_dbg', b'jpein 0 0 1 /tmp\n')
        e.call('MHAL_JPE_EncodeOneFrame', [i_, build_io(e)[0]])
        e.ko.write(ab, struct.pack('<4I', 0, 0, 0x24000280 >> 2, 0x24000380 >> 2))
        e.riu_wr16(0x1620, 0x1E, 0x0001)
        eng_status(e, d)
        done_res(e, i_)
        seqs.append(calls)
    res.eq(f'{tag}:jpein dump of a 4:2:0 frame', seqs[1], seqs[0])

    # the input dump over result requests, with and without a job ready: every call with its two stack words
    def dump_run(script):
        runs, logs = [], []
        for e in pair():
            calls, log = [], []
            vdb = e.ko.syms['VcodecDumpBuffer'] & ~1
            e.u.hook_add(UC_HOOK_CODE, lambda uc, addr, sz, ud, e=e, calls=calls: calls.append(
                (e.ko.cstr(uc.reg_read(UC_ARM_REG_R0)).decode('latin1'), uc.reg_read(UC_ARM_REG_R1),
                 uc.reg_read(UC_ARM_REG_R2) | (uc.reg_read(UC_ARM_REG_R3) << 32),
                 e.ko.u32(uc.reg_read(UC_ARM_REG_SP)), e.ko.u32(uc.reg_read(UC_ARM_REG_SP) + 4))),
                begin=vdb, end=vdb + 1)
            _, _, d = probe_dev(e)
            _, i_, ab = setup_channel(e, d)
            q = setup_cmdq_table(e)
            out = []

            def ask(n=1, count=None, kind=b'jpein', null=False, dir_=b'/tmp'):
                if count is not None:
                    write_proc(e, 'dump_dbg', b'%s 0 0 %d %s\n' % (kind, count, dir_))
                    log.append(('dbg', kind, count, dir_.decode()))
                for _ in range(n):
                    calls.clear()
                    r = s32(e.call('MHAL_JPE_EncodeFrameDone', [i_, 0])) if null else done_res(e, i_)[0]
                    out.append((r, list(calls)))
                    log.append(('ask', len(out) - 1, null))

            def fire(frame, **kw):
                y = 0x23000000 + frame * 0x100000
                io_ = build_io(e, y_phys=y, y_sz=0x1000 * (frame + 1), c_sz=0x800, c_phys=y + 0x10000, **kw)[0]
                out.append(s32(e.call('MHAL_JPE_EncodeOneFrame', [i_, io_])))
                log.append(('fire', len(out) - 1, y, 0x1000 * (frame + 1) + 0x800))

            def end(job=None, start=0x24000280, wp=0x24000380, idx=0):
                e.ko.write(ab, struct.pack('<4I', 0, idx << 24, start >> 2, wp >> 2))
                if job is not None:
                    e.riu_wr16(0x1620, 0x7F, 0x0100 | job)
                e.riu_wr16(0x1620, 0x1E, 0x0001)
                eng_status(e, d)

            def grow(phys, size):
                """the running job's window full, then a window added"""
                e.jpe['wp_pair'] = (0x090000A0, 0x090001A0)
                e.riu_wr16(0x1620, 0x42, 0x0002)
                e.riu_wr16(0x1620, 0x1E, 0x0002)
                eng_status(e, d)
                out.append(s32(e.call('MHAL_JPE_EncodeAddOutBuff',
                                      [d, e.ko.alloc(struct.pack('<QII', phys, size, e.ko.alloc(bytes(size))))])))

            script(e, q, ask, fire, end, grow)
            runs.append(out)
            logs.append(log)
        return runs[1], runs[0], logs[0]

    def jpein_model(v_out, log, own):
        """The input dump over a run, from the vendor's answers: the vendor's way (every request while the count
        lasts, the latest accepted frame, 0 at 0 before one) or, own=True, ours (a request that finished a job, that
        job's frame; jobs finish in the order they were accepted). Both number the files down from the count."""
        want, count, dir_, latest, jobs = list(v_out), 0, '', (0, 0), []
        for ev in log:
            if ev[0] == 'dbg':
                if ev[1] == b'jpein':
                    count, dir_ = ev[2], ev[3]
            elif ev[0] == 'fire':
                if v_out[ev[1]] == 0:
                    jobs.append((ev[2], ev[3]))
                    if count:
                        latest = (ev[2], ev[3])
            else:
                r, frame = v_out[ev[1]][0], None
                if own:
                    if not ev[2] and r == 0:
                        frame = jobs.pop(0)
                else:
                    frame = latest
                    if not ev[2] and r == 0:
                        jobs.pop(0)
                calls = []
                if frame is not None and count:
                    calls = [(f'{dir_}/dev00_chn00_{count}.yuv', frame[1], frame[0], 0, frame[1])]
                    count -= 1
                want[ev[1]] = (r, calls)
        return want

    def nothing_fired(e, q, ask, fire, end, grow):
        ask(count=2, n=3)

    def two_queued(e, q, ask, fire, end, grow):
        ask(count=5, n=0, dir_=b'/tmp')
        fire(0, cmdq=q)
        fire(1, cmdq=q)
        ask()
        end(2)
        ask(n=5)

    def remembered(e, q, ask, fire, end, grow):
        ask(count=1, n=0, dir_=b'/tmp')
        fire(0)
        end()
        ask()
        fire(1)
        end()
        ask()
        ask(count=2, n=3)

    def asked_again(e, q, ask, fire, end, grow):
        ask(count=3, n=0, dir_=b'/tmp')
        fire(0)
        ask(count=3, n=0, dir_=b'/var')
        ask()
        end()
        ask(n=3)

    def asked_late(e, q, ask, fire, end, grow):
        fire(0)
        ask(count=2)
        end()
        ask(n=2)

    def refused(e, q, ask, fire, end, grow):
        ask(count=5, n=0, dir_=b'/tmp')
        fire(1, out_sz=0x1001)
        ask()
        fire(2, out_sz=0x10)
        ask()
        e.jpe['cmdq_avail_seq'] = [0] * 100 + [5000]
        fire(3, cmdq=q)
        ask(n=2)

    def queue_full(e, q, ask, fire, end, grow):
        ask(count=5, n=0, dir_=b'/tmp')
        fire(0, cmdq=q)
        fire(1, cmdq=q)
        fire(2, cmdq=q)
        ask()

    def count_zero(e, q, ask, fire, end, grow):
        ask(count=3, n=0, dir_=b'/tmp')
        fire(0)
        end()
        ask()
        ask(count=0, n=2)

    def count_negative(e, q, ask, fire, end, grow):
        fire(0)
        end()
        ask(count=-1, n=3)

    def null_result(e, q, ask, fire, end, grow):
        ask(count=3, n=0, dir_=b'/tmp')
        fire(0)
        end()
        ask(null=True)
        ask()

    def out_one_frame(e, q, ask, fire, end, grow):
        write_proc(e, 'dump_dbg', b'jpeout 0 0 3 /tmp\n')
        fire(0)
        end()
        ask(n=3)

    def out_nothing_fired(e, q, ask, fire, end, grow):
        ask(count=2, n=3, kind=b'jpeout')

    def out_two_queued(e, q, ask, fire, end, grow):
        write_proc(e, 'dump_dbg', b'jpeout 0 0 4 /tmp\n')
        fire(0, cmdq=q)
        fire(1, cmdq=q)
        end(2)
        ask(n=3)

    def out_count_zero(e, q, ask, fire, end, grow):
        write_proc(e, 'dump_dbg', b'jpeout 0 0 3 /tmp\n')
        fire(0)
        end()
        ask(count=0, n=2, kind=b'jpeout')

    for script in (nothing_fired, two_queued, remembered, asked_again, asked_late, refused, queue_full,
                   count_zero, count_negative, null_result):
        ours_, vendor_, log_ = dump_run(script)
        res.decided(f'{tag}:jpein dump, {script.__name__.replace("_", " ")}',
                    "a finished job's own frame", vendor_, ours_,
                    jpein_model(vendor_, log_, False), jpein_model(vendor_, log_, True))
    def out_added_windows(e, q, ask, fire, end, grow):
        write_proc(e, 'dump_dbg', b'jpeout 0 0 3 /tmp\n')
        fire(0, out_sz=0x400)
        grow(0x25000000, 0x2000)
        grow(0x26000000, 0x2000)
        end(start=0x25000000, wp=0x25003000)
        ask(n=2)

    def out_added_to_empty(e, q, ask, fire, end, grow):
        write_proc(e, 'dump_dbg', b'jpeout 0 0 3 /tmp\n')
        fire(0)
        ask()
        grow(0x25000000, 0x2000)
        end(start=0x25000000, wp=0x25000500)
        ask()

    def out_count_negative(e, q, ask, fire, end, grow):
        write_proc(e, 'dump_dbg', b'jpeout 0 0 -1 /tmp\n')
        fire(0)
        end()
        ask(n=2)
        fire(1)
        end()
        ask()

    def out_null_result(e, q, ask, fire, end, grow):
        write_proc(e, 'dump_dbg', b'jpeout 0 0 3 /tmp\n')
        fire(0, cmdq=q)
        fire(1, cmdq=q)
        ask(null=True)
        end(2)
        ask(n=2)

    def out_window_filled_exactly(e, q, ask, fire, end, grow):
        """the frame ends at the second window's last byte: the third window is not written"""
        write_proc(e, 'dump_dbg', b'jpeout 0 0 3 /tmp\n')
        e.jpe['flushes'].clear()
        fire(0, out_sz=0x400)
        hl = e.jpe['flushes'][0][1]
        grow(0x25000000, 0x2000)
        grow(0x26000000, 0x2000)
        # header + two pieces of 0x403 + the rest + byte index 1 + 1 = 0x400 + 0x2000
        end(start=0x26000000, wp=0x26000000 + 0x2400 - 0x808 - hl, idx=1)
        ask()

    for script in (out_one_frame, out_nothing_fired, out_two_queued, out_count_zero, out_added_windows,
                   out_added_to_empty, out_count_negative, out_null_result, out_window_filled_exactly):
        ours_, vendor_, _ = dump_run(script)
        res.eq(f'{tag}:jpeout dump, {script.__name__[4:].replace("_", " ")}', ours_, vendor_)

    # CMDQ room found by poll k (k = 101: by none), for a fire and for a barrier
    for k in (0, 99, 100, 101):
        ve, oe = pair()
        seqs = []
        for e in (ve, oe):
            _, _, d = probe_dev(e)
            _, i_, _ = setup_channel(e, d)
            q = setup_cmdq_table(e)
            out = []
            for fn, args in (('MHAL_JPE_EncodeOneFrame', [i_, build_io(e, cmdq=q)[0]]), ('MHAL_JPE_BarrierOneFrame', [i_])):
                e.jpe['cmdq_avail_seq'] = [0] * k + [5000]
                e.jpe['cmdq_ops'].clear()
                out.append((s32(e.call(fn, args)), queue_calls(e, fn, e is ve)))
            seqs.append(out)
        res.eq(f'{tag}:CMDQ room at poll {k}: fire and barrier', seqs[1], seqs[0])

    # two starts the CMDQ refuses, then a third. The vendor's keeps the job, its slot and (with g_parallel_chn_inq = 0)
    # the engine lock of each, so the third answers 3; ours gives them back: after the refusals the channel is as one
    # that never fired, the vendor's such channel (its result request releasing no lock)
    def refused_starts(e, inq, refuse):
        _, _, d = probe_dev(e)
        _, i_, _ = setup_channel(e, d)
        q = setup_cmdq_table(e)
        e.jpe['mtx_ops'].clear()
        out = []
        for _ in range(2 if refuse else 0):
            e.jpe['cmdq_avail_seq'] = [0] * 100 + [5000]
            out.append(s32(e.call('MHAL_JPE_EncodeOneFrame', [i_, build_io(e, cmdq=q)[0]])))
        out.append(mtx_held(e))
        cp = e.ko.alloc(bytes(4)); e.call('MHAL_JPE_CheckInstanceStatus', [i_, cp]); out.append(e.ko.u32(cp))
        out += [done_res(e, i_)[0], mtx_held(e), ctx_counts(read_proc(e, 'ctx_info'))]
        if inq:
            out.append(s32(e.call('MHAL_JPE_EncodeOneFrame', [i_, build_io(e, cmdq=q)[0]])))
        return out
    for inq in (1, 0):
        v_, o_ = (refused_starts(e, inq, True) for e in pair(parallel_inq=inq))
        fresh = refused_starts(make_jpe_env(vendor_ko, parallel_inq=inq), inq, False)
        fresh = [[v for v in x if v > 0] if isinstance(x, list) else x for x in fresh]
        res.decided(f'{tag}:two CMDQ-refused starts (g_parallel_chn_inq={inq}): what stays taken',
                    'a refused start gives back what it took', v_, o_,
                    [13, 13, [] if inq else [2], 1, 3, [] if inq else [1]] + v_[6:7] + ([3] if inq else []),
                    v_[:2] + fresh)

    # DestroyInstance while the channel's frame is in flight. The vendor's writes nothing and keeps the engine lock
    # (the next fire takes it a second time); ours does what the vendor's does for EncodeCancel, EncodeFrameDone and
    # DestroyInstance in turn, the return being DestroyInstance's.
    def destroy_busy(e, cmdq, seq):
        _, _, d = probe_dev(e)
        _, a, _ = setup_channel(e, d)
        _, b, _ = setup_channel(e, d)
        q = setup_cmdq_table(e) if cmdq else 0
        e.jpe['mtx_ops'].clear()
        out = [s32(e.call('MHAL_JPE_EncodeOneFrame', [a, build_io(e, cmdq=q)[0]]))]
        e.mmio_writes.clear(); e.clk_ops.clear(); e.jpe['cmdq_ops'].clear()
        rets = [done_res(e, a)[0] if fn == 'EncodeFrameDone' else s32(e.call('MHAL_JPE_' + fn, [a])) for fn in seq]
        out += [rets[-1], bank_writes(e), list(e.clk_ops), list(e.jpe['cmdq_ops']), mtx_held(e)]
        out += [s32(e.call('MHAL_JPE_EncodeOneFrame', [b, build_io(e, cmdq=q)[0]])), mtx_held(e)]
        return out
    for cmdq in (0, 1):
        v_, o_ = (destroy_busy(e, cmdq, ['DestroyInstance']) for e in pair())
        v_want = destroy_busy(make_jpe_env(vendor_ko), cmdq, ['EncodeCancel', 'EncodeFrameDone', 'DestroyInstance'])
        res.decided(f'{tag}:DestroyInstance with a frame in flight (cmdq={cmdq})',
                    'the engine stopped before the channel goes',
                    (v_[2], v_[5], v_[7]), o_, ([], [1], [2]) if not cmdq else ([], [], []), v_want)

    # result requests on a channel holding no engine lock: never fired, and asked twice after a direct frame
    ve, oe = pair()
    seqs = []
    for e in (ve, oe):
        _, _, d = probe_dev(e)
        _, a, _ = setup_channel(e, d)
        _, b, ab = setup_channel(e, d)
        e.jpe['mtx_ops'].clear()
        out = [done_res(e, a)[0], mtx_held(e)]
        e.call('MHAL_JPE_EncodeOneFrame', [b, build_io(e)[0]])
        e.ko.write(ab, struct.pack('<4I', 0, 0, 0x24000280 >> 2, 0x24000380 >> 2))
        e.riu_wr16(0x1620, 0x1E, 0x0001)
        eng_status(e, d)
        out += [done_res(e, b)[0], mtx_held(e), done_res(e, b)[0], mtx_held(e)]
        seqs.append(out)
    # The vendor's request releases the engine lock it does not hold (a negative count); ours releases none
    res.decided(f'{tag}:FrameDone with no engine lock held: result, mutexes',
                'only a lock the channel holds released',
                [any(v < 0 for v in x) for x in seqs[0] if isinstance(x, list)], seqs[1], [True] * 3,
                [[v for v in x if v > 0] if isinstance(x, list) else x for x in seqs[0]])

    # mi_venc calls GetEngStatus and AddOutBuff from the engine's interrupt: the kinds of lock each takes
    ve, oe = pair()
    seqs = []
    for e in (ve, oe):
        _, _, d = probe_dev(e)
        _, i_, _ = setup_channel(e, d)
        e.call('MHAL_JPE_EncodeOneFrame', [i_, build_io(e)[0]])
        e.jpe['wp_pair'] = (0x090000A0, 0x090001A0)
        e.riu_wr16(0x1620, 0x42, 0x0002)
        out = []
        for bit in (0x0002, 0x0001):
            e.jpe['lock_kinds'].clear()
            e.riu_wr16(0x1620, 0x1E, bit)
            r = eng_status(e, d)[0]
            kinds = sorted(set(e.jpe['lock_kinds']))
            e.jpe['lock_kinds'].clear()
            if bit == 0x0002:
                r2 = s32(e.call('MHAL_JPE_EncodeAddOutBuff',
                                [d, e.ko.alloc(struct.pack('<QII', 0x25000000, 0x2000, e.ko.alloc(bytes(0x2000))))]))
                out.append((r, kinds, r2, sorted(set(e.jpe['lock_kinds']))))
            else:
                out.append((r, kinds))
        seqs.append(out)
    res.eq(f'{tag}:lock kinds in the interrupt: GetEngStatus, AddOutBuff', seqs[1], seqs[0])

def main():
    ap = argparse.ArgumentParser(description='Compare microcam-mhal JPE block against vendor mhal.ko')
    ap.add_argument('--vendor', default=DEF_VENDOR, help='vendor mhal.ko path')
    ap.add_argument('--ours', default=DEF_OURS, help='our full mhal.ko')
    ap.add_argument('-v', '--verbose', action='store_true')
    args = ap.parse_args()

    res = Runner(verbose=args.verbose)
    run_jpe_suite(res, args.vendor, args.ours)

    print(f'\nSUMMARY: {res.passed} passed, {res.failed} failed')
    sys.exit(1 if res.failed else 0)


if __name__ == '__main__':
    main()

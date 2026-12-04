#!/usr/bin/env python3
"""Compare microcam-mhal's LDC block against vendor mhal.ko under Unicorn.

Feeds identical calls, inputs, and initial RIU/DT/CMDQ/clock states to both
compiled ARM Thumb-2 modules via mhal_emu.py (koload.py) and compares all 15
exported LDC symbols:
  - DRV_LDC_Init_KernelModule / DRV_LDC_DeInit_KernelModule (refcounting,
    chrdev/cdev/device lifecycle, error paths, 8 sysfs attributes);
  - DRV_LDC_GetFileSize (seek sequence, normal/zero/negative/>INT_MAX cases);
  - MHAL_LDC_CreateDevice / MHAL_LDC_DestroyDevice (DT resource & IRQ lookup,
    HAL_LDC_InitModule / UnInitModule exact register sequences on 0x0000 and
    0xFFFF banks, CCF clock setup across all 5 module params and missing DT);
  - MHAL_LDC_CreateInstance / MHAL_LDC_DestroyInstance (2-slot limit, IDs,
    NULL checks);
  - MHAL_LDC_GetDevConfig (cfg IDs 0..9, size/ver validation, 12F1.53 routing);
  - MHAL_LDC_SetFrmAttr / SetBlkAttr / SetWDmaAttr / SetBlkFence (direct and
    CMDQ modes, all input/output formats, op_modes, mirror/flip, mask_en param,
    multi-view counters, boundary addresses, 159-entry CMDQ cap);
  - MHAL_LDC_Trigger / MHAL_LDC_ReTrigger / MHAL_LDC_IsrProc (direct & CMDQ
    trigger, space-poll retries/reset/timeout, retrigger fence match/mismatch
    and 640-slot counter, ISR done/error bits & multi-view frame completion);
  - all 8 sysfs attributes under /sys/class/mstar/ldc/ (clk, work_clk_div,
    idle_clk_div, inst_table_info, inst_statistic, retrig_statistic, dump_sram,
    dump_dbg_bus) byte-for-byte show outputs, store parsing, RIU/file effects;

Where ours answers otherwise on purpose a check marked «decided» holds both sides: what the
vendor's block does and what ours does, the latter built from a vendor run wherever the decision leaves it the same.

usage: mhal_ldc_compare.py [--vendor KO] [--ours KO] [-v]
  needs: uv run --with-requirements tools/cam/test/requirements.txt (the pinned unicorn, pyelftools).
  Exits 0 when all checks pass, 1 on any mismatch."""
import argparse
import os
import struct
import sys

from elftools.elf.elffile import ELFFile
from unicorn.arm_const import UC_ARM_REG_LR

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
from mhal_emu import (  # noqa: E402
    MhalEmu, RIU_VA, clock_level, clock_levels, clock_sources, s32,
    elf_section_bounds,
)
import klayout  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

SYSROOT = hostconf.get('MICROCAM_SYSROOT')
DEF_VENDOR = os.path.join(SYSROOT, 'miservice/modules/4.9.227/mhal.ko')
DEF_OURS = os.path.join(REPO, 'kmods/microcam-mhal/mhal.ko')

LDC_BANKS = (0x12F0, 0x12F1, 0x1012, 0x1038)
LDC_PARENT_RATES = tuple(clock_sources('ldcfeye').values())    # mpll_86m is 86.4 MHz: the table's 86 MHz finds none
REFUSED_ATTR = 'idle_clk_div'  # with fail_attr, the attribute file refused
LDC_CMDQ_CAP = 128             # ours: the commands a job's list holds
LDC_ROOM_TRIES, LDC_ROOM_WAIT_US = 500, 4000  # ours: how often and how far apart room in the queue is asked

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
            if len(g_s) > 320:
                g_s = g_s[:320] + '...'
            if len(w_s) > 320:
                w_s = w_s[:320] + '...'
            print(f'FAIL {name}:\n  ours  = {g_s}\n  stock = {w_s}')


def make_ldc_env(ko_path, *, dt=None,
                 clk_idx=-1, clk_rate=0, mask_tbl_en=0,
                 idle_clk_div=0, work_clk_div=0,
                 parent_rates=LDC_PARENT_RATES, set_params=True,
                 fail_chrdev=False, fail_cdev=False, fail_dev=False, fail_attr=False,
                 fail_sram_open=False):
    st = {
        'parent_hws': {},
        'clk_hws': {},
        'cmdq_ops': [],       # [('write_reg', addr, val), ...]
        'cmdq_lrs': [],       # [lr_even, ...]
        'cmdq_avail_seq': [], # optional list of ints; empty -> always 1
        'cmdq_status': 0,
        'cmdq_status_seq': [],
        'fs_opens': [],       # [(path, flags, mode)]
        'fs_writes': {},      # fp -> bytearray
        'fs_closes': [],      # [fp]
        'fs_write_calls': [], # [fp] of every write, also one on a handle no open returned
        'llseek_ops': [],     # [(fp, off_s64, whence)]
        'llseek_script': {},  # fp -> {'cur': int, 'end': int, 'seq': [ret, ...]}
        'fail': {n for n, on in (('chrdev', fail_chrdev), ('cdev', fail_cdev), ('dev', fail_dev),
                                 ('attr', fail_attr)) if on},
    }
    env_ref = [None]

    def h_atomic_dec_and_test(m, a):
        v = (m.u32(a[0]) - 1) & 0xFFFFFFFF
        m.write(a[0], struct.pack('<I', v))
        return 1 if v == 0 else 0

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
            name = f'ldc_p{idx}_{rate}#{idx}'     # the source's position after '#' (mhal_emu)
            clk_p = env_ref[0]._alloc_clk(name)
            env_ref[0]._clks[clk_p]['rate'] = rate
            hw_p = m.alloc(struct.pack('<IIII', 0, clk_p, 0, 0))
            st['parent_hws'][idx] = hw_p
        return st['parent_hws'][idx]

    def h_usleep_range(m, a):
        return env_ref[0]._usleep(m, [a[0]])

    def h_alloc_chrdev_region(m, a):
        if 'chrdev' in st['fail']:
            return (-12) & 0xFFFFFFFF
        return env_ref[0]._alloc_chrdev_region(m, a)

    def h_cdev_add(m, a):
        if 'cdev' in st['fail']:
            return (-12) & 0xFFFFFFFF
        return env_ref[0]._cdev_add(m, a)

    def h_device_create(m, a):
        if 'dev' in st['fail']:
            return (-12) & 0xFFFFFFFF
        return env_ref[0]._device_create(m, a)

    def h_device_create_file(m, a):
        if 'attr' in st['fail'] and m.cstr(m.u32(a[1])).decode('latin1') == REFUSED_ATTR:
            return (-12) & 0xFFFFFFFF
        return env_ref[0]._device_create_file(m, a)

    def h_filp_open(m, a):
        path = m.cstr(a[0]).decode('latin1') if a[0] else ''
        flags, mode = a[1], a[2]
        st['fs_opens'].append((path, flags, mode))
        if fail_sram_open:
            return (-2) & 0xFFFFFFFF
        fp = m.alloc(bytes(32))
        st['fs_writes'][fp] = bytearray()
        return fp

    def h_vfs_write(m, a):
        fp, buf_p, cnt, pos_p = a[0], a[1], a[2], a[3]
        st['fs_write_calls'].append(fp)
        data = m.read(buf_p, cnt) if cnt else b''
        if fp in st['fs_writes']:
            st['fs_writes'][fp].extend(data)
        if pos_p:
            cur = struct.unpack('<q', m.read(pos_p, 8))[0]
            m.write(pos_p, struct.pack('<q', cur + cnt))
        return cnt

    def h_filp_close(m, a):
        st['fs_closes'].append(a[0])
        return 0

    def h_camfs_open(m, a):
        fd_out, path_p, flags, mode = a[0], a[1], a[2], a[3]
        path = m.cstr(path_p).decode('latin1') if path_p else ''
        st['fs_opens'].append((path, flags, mode))
        if fail_sram_open:
            if fd_out:
                m.write(fd_out, struct.pack('<I', 0))
            return 1
        fp = m.alloc(bytes(32))
        st['fs_writes'][fp] = bytearray()
        if fd_out:
            m.write(fd_out, struct.pack('<I', fp))
        return 0

    def h_camfs_write(m, a):
        fp, buf_p, cnt = a[0], a[1], a[2]
        st['fs_write_calls'].append(fp)
        data = m.read(buf_p, cnt) if cnt else b''
        if fp in st['fs_writes']:
            st['fs_writes'][fp].extend(data)
        return cnt

    def h_camfs_close(m, a):
        st['fs_closes'].append(a[0])
        return 0

    def h_vfs_llseek(m, a):
        fp = a[0]
        # ARM EABI: r0=fp, r1=pad, (r2,r3)=loff_t offset, stack[0]=whence
        off = a[2] | (a[3] << 32)
        if off & (1 << 63):
            off -= (1 << 64)
        whence = m.stack_arg(0)
        st['llseek_ops'].append((fp, off, whence))
        sc = st['llseek_script'].get(fp)
        if sc and sc.get('seq'):
            ret = sc['seq'].pop(0)
        elif sc is not None:
            if whence == 1:    # SEEK_CUR
                ret = sc['cur'] + off
                sc['cur'] = ret
            elif whence == 2:  # SEEK_END
                ret = sc['end'] + off
                sc['cur'] = ret
            else:              # SEEK_SET
                ret = off
                sc['cur'] = ret
        else:
            ret = 0
        u64 = ret & 0xFFFFFFFFFFFFFFFF
        return (u64 & 0xFFFFFFFF, (u64 >> 32) & 0xFFFFFFFF)

    def h_cmdq_check_avail(m, a):
        st['cmdq_lrs'].append(m.u.reg_read(UC_ARM_REG_LR) & ~1)
        st['cmdq_ops'].append(('check_avail', a[1]))
        if st['cmdq_avail_seq']:
            return st['cmdq_avail_seq'].pop(0)
        return 1

    def queue_write(addr, val):
        """The value a queued write finds when the queue runs: the earlier queued one's, else the device's."""
        key = (addr >> 8, (addr & 0xFF) >> 1)
        old = st['queue_regs'].get(key)
        if old is None:
            old = env_ref[0].riu_rd16(*key)
        st['queue_regs'][key] = val
        return old

    def h_cmdq_write_reg(m, a):
        st['cmdq_lrs'].append(m.u.reg_read(UC_ARM_REG_LR) & ~1)
        st['cmdq_ops'].append(('write_reg', a[1], a[2] & 0xFFFF, queue_write(a[1], a[2] & 0xFFFF)))
        return 0

    def h_cmdq_write_multi(m, a):
        st['cmdq_lrs'].append(m.u.reg_read(UC_ARM_REG_LR) & ~1)
        buf_p, cnt = a[1], a[2]
        pairs = []
        for i in range(cnt):
            addr, val = struct.unpack('<II', m.read(buf_p + i * 8, 8))
            pairs.append((addr, val & 0xFFFF, queue_write(addr, val & 0xFFFF)))
        st['cmdq_ops'].append(('write_multi', pairs))
        return 0

    def h_cmdq_poll_bits(m, a):
        st['cmdq_lrs'].append(m.u.reg_read(UC_ARM_REG_LR) & ~1)
        poll_eq = m.stack_arg(0) & 0xFF
        st['cmdq_ops'].append(('poll_bits', a[1], a[2] & 0xFFFF, a[3] & 0xFFFF, poll_eq))
        return 0

    def h_cmdq_wait_evt(m, a):
        st['cmdq_lrs'].append(m.u.reg_read(UC_ARM_REG_LR) & ~1)
        st['cmdq_ops'].append(('wait_evt', a[1]))
        return 0

    def h_cmdq_reset_engine(m, a):
        st['cmdq_lrs'].append(m.u.reg_read(UC_ARM_REG_LR) & ~1)
        st['cmdq_ops'].append(('reset_engine',))
        return 0

    def h_cmdq_read_status(m, a):
        st['cmdq_lrs'].append(m.u.reg_read(UC_ARM_REG_LR) & ~1)
        val = st['cmdq_status_seq'].pop(0) if st['cmdq_status_seq'] else st['cmdq_status']
        if a[1]:
            m.write(a[1], struct.pack('<I', val & 0xFFFFFFFF))
        st['cmdq_ops'].append(('read_status', val))
        return 0

    extra_handlers = {
        'CamOsAtomicDecAndTest': h_atomic_dec_and_test,
        'strsep': h_strsep,
        '__clk_get_hw': h_clk_get_hw,
        '__CamClkGetHw': h_clk_get_hw,
        'clk_hw_get_parent_by_index': h_clk_get_parent_by_index,
        'CamClkGetParentByIndex': h_clk_get_parent_by_index,
        'usleep_range': h_usleep_range,
        'alloc_chrdev_region': h_alloc_chrdev_region,
        'cdev_add': h_cdev_add,
        'device_create': h_device_create,
        'CamDeviceCreate': h_device_create,
        'device_create_file': h_device_create_file,
        'CamDeviceCreateFile': h_device_create_file,
        'filp_open': h_filp_open,
        'vfs_write': h_vfs_write,
        'filp_close': h_filp_close,
        'CamFsOpen': h_camfs_open,
        'CamFsWrite': h_camfs_write,
        'CamFsClose': h_camfs_close,
        'vfs_llseek': h_vfs_llseek,
        '__ldc_cmdq_avail': h_cmdq_check_avail,
        '__ldc_cmdq_wreg': h_cmdq_write_reg,
        '__ldc_cmdq_wmulti': h_cmdq_write_multi,
        '__ldc_cmdq_poll': h_cmdq_poll_bits,
        '__ldc_cmdq_wait': h_cmdq_wait_evt,
        '__ldc_cmdq_reset': h_cmdq_reset_engine,
        '__ldc_cmdq_status': h_cmdq_read_status,
    }


    env = MhalEmu(ko_path, extra_handlers=extra_handlers, dt=dt)
    env_ref[0] = env
    env.ldc = st
    st['wr_old'] = []   # the value each direct write found, beside env.mmio_writes
    st['queue_regs'] = {}  # (bank, reg) -> the value the queued writes leave, the device's until a direct write

    def on_write(e, addr, size, val):
        st['wr_old'].append(e.rd16(addr & ~1) if size == 2 else None)
        if addr >= RIU_VA:
            st['queue_regs'].pop(((addr - RIU_VA) >> 9, ((addr - RIU_VA) & 0x1FF) >> 2), None)
    env._write_range_cbs.append((0, 1 << 32, on_write))

    if set_params:
        # Write params through real __param kp->arg VAs so both modules receive the
        # requested module parameters cleanly.
        plocs = read_elf_param_locs(ko_path)
        for pname, val in (
            ('drv_ldc_module.m_s32PreSetLdcClkIdx', clk_idx),
            ('drv_ldc_module.m_u32PreSetLdcClkRate', clk_rate),
            ('drv_ldc_module.m_u32LdcMaskTblEn', mask_tbl_en),
            ('drv_ldc_sysfs.m_u32LdcIdleClockDiv', idle_clk_div),
            ('drv_ldc_sysfs.m_u32LdcWorkClockDiv', work_clk_div),
        ):
            if pname in plocs:
                env.ko.write(plocs[pname][2], struct.pack('<i', val))

    # Build a mock 0x98-byte CMDQ interface table
    q = env.ko.alloc(bytes(0x98))
    env.ko.write(q + 0x0C, struct.pack('<I', env.ko.add_stub('__ldc_cmdq_avail')))
    env.ko.write(q + 0x24, struct.pack('<I', env.ko.add_stub('__ldc_cmdq_wreg')))
    env.ko.write(q + 0x28, struct.pack('<I', env.ko.add_stub('__ldc_cmdq_wmulti')))
    env.ko.write(q + 0x2C, struct.pack('<I', env.ko.add_stub('__ldc_cmdq_poll')))
    env.ko.write(q + 0x30, struct.pack('<I', env.ko.add_stub('__ldc_cmdq_wait')))
    env.ko.write(q + 0x38, struct.pack('<I', env.ko.add_stub('__ldc_cmdq_reset')))
    env.ko.write(q + 0x3C, struct.pack('<I', env.ko.add_stub('__ldc_cmdq_status')))
    env.cmdq = q
    return env


def fill_ldc_banks(env, val16):
    for bank in LDC_BANKS:
        for reg in range(0x80):
            env.riu_wr16(bank, reg, val16)


# ---- Writes by what the device sees ----

# Writes whose order the device reads: the engine reset 12F1.00 (every write, five in a row are a hold), the start
# 12F1.01, the MIU client mask 1012.33 and the clock gate 1038.53. Every other setting matters by the value it holds
# when the next of these comes. The two interrupt groups keep their own order (mask, clear, enable); the labels the
# interrupt and the retrigger read (the job id 12F1.53, the frame fence 12F1.54, the block fences 12F0.36, .38)
# matter by the value they hold at the next wait.
ORDERED = {(0x12F1, 0x00), (0x12F1, 0x01), (0x1012, 0x33), (0x1038, 0x53)}
IRQ_GROUP = {(0x12F1, 0x30): 'cpu', (0x12F1, 0x34): 'cpu', (0x12F1, 0x35): 'cpu',
             (0x12F1, 0x36): 'cmdq', (0x12F1, 0x3A): 'cmdq', (0x12F1, 0x3B): 'cmdq'}
LABELS = {(0x12F1, 0x53), (0x12F1, 0x54), (0x12F0, 0x36), (0x12F0, 0x38)}


def effect(log):
    """What the device sees of [('w', bank, reg, value, found) | ('wait', ...)]: per stretch between waits, the ordered
    writes in sequence with the settings between them as {(bank, reg): value}, each interrupt group's writes in
    sequence, the labels' last values. A setting or label written with the value it holds is not seen."""
    out, seq, run, irq, labels = [], [], {}, {}, {}

    def close_run():
        if run:
            seq.append(('set', tuple(sorted(run.items()))))
            run.clear()

    def close():
        close_run()
        out.extend(seq)
        out.extend(('irq', g, tuple(w)) for g, w in sorted(irq.items()))
        if labels:
            out.append(('labels', tuple(sorted(labels.items()))))
        seq.clear(); irq.clear(); labels.clear()

    for w in log:
        if w[0] == 'wait':
            close()
            out.append(w)
            continue
        key = (w[1], w[2])
        if key in ORDERED:
            close_run()
            seq.append(w[:4])
        elif key in IRQ_GROUP:
            irq.setdefault(IRQ_GROUP[key], []).append((w[2], w[3]))
        elif w[3] == w[4] and key not in run and key not in labels:
            continue
        elif key in LABELS:
            labels[key] = w[3]
        else:
            run[key] = w[3]
    close()
    return out


# Each interrupt group taken down: mask (all bits), clear, disable.
UNINIT_ORDER = {0x36: 0, 0x3B: 1, 0x3A: 2, 0x30: 0, 0x35: 1, 0x34: 2}


def masked_first(eff):
    """The stock's take-down writes with each interrupt group masked before it is cleared."""
    return [('irq', w[1], tuple(sorted(w[2], key=lambda rv: UNINIT_ORDER.get(rv[0], 3)))) if w[0] == 'irq' else w
            for w in eff]


def gated_in_place(ops):
    """The stock's clock operations without the switch to the first parent before the clock is gated, and without the
    stop of a clock the LDC never started (the stock's takes a count below zero)."""
    return [op for i, op in enumerate(ops)
            if not (op[0] == 'set_parent' and i + 1 < len(ops) and ops[i + 1][0] == 'disable')
            and not (op[0] in ('disable', 'unprepare') and op[2] < 0)]


FRAME_HEAD = ((0x12F1 << 8) | (0x00 << 1), (0x12F1 << 8) | (0x54 << 1))


def job_only(ops):
    """The stock's queued commands without the engine reset and frame fence it queues at once when a frame is set:
    what is left of a frame never triggered when they go with its job."""
    return [op for op in ops if not (op[0] == 'write_reg' and op[1] in FRAME_HEAD)]


def head_in_job(ops):
    """The stock's queued commands with what it queues before the job's list (the frame's engine reset and fence)
    moved to the list's start, where ours has them."""
    first = next((i for i, op in enumerate(ops) if op[0] == 'write_multi'), None)
    if first is None:
        return ops
    ahead = [op[1:] for op in ops[:first] if op[0] == 'write_reg']
    return ([op for op in ops[:first] if op[0] != 'write_reg'] + [('write_multi', ahead + list(ops[first][1]))]
            + ops[first + 1:])


def raw_writes(env):
    """The direct writes in order, for the paths that read the device between them (debug bus, SRAM)."""
    return list(env.mmio_writes and [(a - RIU_VA, sz, v) for a, sz, v in env.mmio_writes])


# 7.3: the clock generator is the clock framework's: ours sets the LDC clock through it, so the sysfs clock file is
# compared by the clock's level (mhal_emu.clock_levels), the generator's writes left out
CLOCKS_BY_FRAMEWORK = False


def snap_writes(env):
    """The direct writes as the device sees them."""
    log = []
    found = env.ldc['wr_old'][len(env.ldc['wr_old']) - len(env.mmio_writes):]
    for (a, sz, v), old in zip(env.mmio_writes, found):
        off = a - RIU_VA
        assert sz == 2 and off & 3 == 0, (hex(off), sz)
        log.append(('w', off >> 9, (off & 0x1FF) >> 2, v, old))
    return effect(log)


def queued(ops):
    """The queued commands as the device sees them when the queue runs; the host's calls (room, status) are not."""
    log = []
    for op in ops:
        if op[0] == 'write_multi':
            log += [('w', a >> 8, (a & 0xFF) >> 1, v, old) for a, v, old in op[1]]
        elif op[0] == 'write_reg':
            log.append(('w', op[1] >> 8, (op[1] & 0xFF) >> 1, op[2], op[3]))
        elif op[0] in ('poll_bits', 'wait_evt', 'reset_engine'):
            log.append(('wait',) + op)
    return effect(log)


def snap_touched_regs(ve, oe):
    addrs = sorted(ve.touched_mmio | oe.touched_mmio)
    return (
        {a - RIU_VA: oe.rd16(a) for a in addrs},
        {a - RIU_VA: ve.rd16(a) for a in addrs},
    )


def pack_dev_cfg(size=0x0C, ver=1, val=0):
    return struct.pack('<IHHI', size, ver, 0, val)


def pack_frame(*, fmt=0, op_mode=2, kind=0, y_pa=0x21000000, u_pa=0x21100000,
               v_pa=0x21200000, stride=1920, stride_c=1920, block_count=4,
               fence=10, first_block=1):
    return struct.pack(
        '<IIIIQQQIIIIIB3x',
        fmt, op_mode, kind, 0,
        y_pa, u_pa, v_pa,
        stride, stride_c, 0, block_count,
        fence, first_block,
    )


def pack_block(*, in_x=16, in_y=32, in_w=256, in_h=128,
               out_x=8, out_y=12, out_w=240, out_h=120,
               scl_x=0, scl_y=0, scl_w=240, scl_h=120,
               scale_x=1, scale_y=1, dx=3, dy=5, crop_en=1,
               cfg_pa=0x22000080, delta_pa=0x22000120, mask_pa=0x22001620):
    return struct.pack(
        '<12h5B3xQQQ',
        in_x, in_y, in_w, in_h,
        out_x, out_y, out_w, out_h,
        scl_x, scl_y, scl_w, scl_h,
        scale_x, scale_y, dx, dy, crop_en,
        cfg_pa, delta_pa, mask_pa,
    )


def pack_wdma(*, fmt=0, kind=0, y_pa=0x23000000, u_pa=0x23100000, v_pa=0x23200000,
              stride_y=1920, stride_c=1920, h_mirror=0, v_flip=0,
              width=1920, height=1080):
    return struct.pack(
        '<IIQQQIIIBB2xII',
        fmt, kind, y_pa, u_pa, v_pa,
        stride_y, stride_c, 0,
        h_mirror, v_flip, width, height,
    )


def get_sysfs_attrs(env):
    """Return [(name, mode, attr_ptr, show_ptr, store_ptr), ...] for registered device_files."""
    out = []
    for dev_p, attr_p in env.dev_files:
        name_p = env.ko.u32(attr_p + 0)
        mode = struct.unpack('<H', env.ko.read(attr_p + 4, 2))[0]
        show_p = env.ko.u32(attr_p + 8)
        store_p = env.ko.u32(attr_p + 12)
        name = env.ko.cstr(name_p).decode('latin1') if name_p else ''
        out.append((name, mode, attr_p, show_p, store_p))
    return out


def sysfs_show(env, attr_name):
    for name, mode, attr_p, show_p, _ in get_sysfs_attrs(env):
        if name == attr_name:
            buf = env.ko.alloc(bytes(4096))
            ret = s32(env.call(show_p, [0, attr_p, buf]))
            txt = env.ko.read(buf, max(ret, 0)).decode('latin1')
            return ret, txt
    raise KeyError(f'sysfs attr {attr_name!r} not found')


def sysfs_store(env, attr_name, payload):
    for name, mode, attr_p, _, store_p in get_sysfs_attrs(env):
        if name == attr_name:
            buf = env.ko.alloc(payload + b'\0')
            ret = s32(env.call(store_p, [0, attr_p, buf, len(payload)]))
            return ret
    raise KeyError(f'sysfs attr {attr_name!r} not found')


def create_dev(env, dev_id=0):
    out_p = env.ko.alloc(bytes(4))
    rc = s32(env.call('MHAL_LDC_CreateDevice', [dev_id, out_p]))
    return rc, env.ko.u32(out_p)


def create_inst(env, dev_h):
    out_p = env.ko.alloc(bytes(4))
    rc = s32(env.call('MHAL_LDC_CreateInstance', [dev_h, out_p]))
    return rc, env.ko.u32(out_p)


def get_dev_cfg(env, dev_h, cfg_id, size=0x0C, ver=1):
    p = env.ko.alloc(pack_dev_cfg(size=size, ver=ver, val=0xDEADBEEF))
    rc = s32(env.call('MHAL_LDC_GetDevConfig', [dev_h, cfg_id, p]))
    val = env.ko.u32(p + 8)
    return rc, val


def vendor_codes(vendor_ko):
    """(success, failure, bad parameter) as the vendor answers them: a good GetDevConfig, one of a wrong size, one
    of an id past the table."""
    e = make_ldc_env(vendor_ko)
    _, dev = create_dev(e, 0)
    return get_dev_cfg(e, dev, 0)[0], get_dev_cfg(e, dev, 0, size=8)[0], get_dev_cfg(e, dev, 8)[0]


def sysfs_state(env):
    """The instance statistics of slot 0."""
    sysfs_store(env, 'inst_statistic', b'0\n')
    return sysfs_show(env, 'inst_statistic')


def run_ldc_suite(res, vendor_ko, ours_ko, *, tag='ldc'):
    """Compare all 15 exported LDC functions and 8 sysfs attributes vs vendor_ko."""
    ok, e_fail, e_param = vendor_codes(vendor_ko)
    why_addr = 'a missing address is an error'
    why_mask = 'an interrupt group is masked before it is cleared'
    why_gate = 'the clock is gated without a switch to its first parent, and only if the LDC started it'
    why_head = 'a frame\'s engine reset and fence are queued with its job'
    def pair(**kw):
        ve = make_ldc_env(vendor_ko, **kw)
        oe = make_ldc_env(ours_ko, **kw)
        return ve, oe

    # 1. DRV_LDC_Init_KernelModule / DeInit_KernelModule lifecycle & error paths
    init, deinit = 'DRV_LDC_Init_KernelModule', 'DRV_LDC_DeInit_KernelModule'

    def registered(e):
        """What stands registered: chrdev regions, cdevs, devices, attribute files (a set: their order is not seen)."""
        return (len(e.chr_regions), len(e.cdevs), len(e.devices), sorted((n, m) for n, m, _, _, _ in get_sysfs_attrs(e)))

    def count_takedowns(e):
        """The names of the takedown calls the module makes from here on."""
        calls = []
        for name in ('device_destroy', 'CamDeviceDestroy', 'unregister_chrdev_region'):
            real = e.ko.h.get(name)
            if real:
                e.ko.h[name] = lambda m, a, name=name.replace('CamDeviceDestroy', 'device_destroy'), real=real: (
                    calls.append(name), real(m, a))[1]
        return calls

    def step(e, calls, fn):
        calls.clear()
        return s32(e.call(fn)), registered(e), list(calls)

    nothing = registered(make_ldc_env(vendor_ko))
    ve, oe = pair()
    v_calls, o_calls = count_takedowns(ve), count_takedowns(oe)
    first_o, first_v = step(oe, o_calls, init), step(ve, v_calls, init)
    res.eq(f'{tag}:kmod init1', first_o, first_v)
    # The stock functions are void: its 31 at a further init is a register the printk left, its answer at a close
    # that is not the last a register nobody wrote; ours answer 0 to both.
    why_void = 'the stock functions return nothing'
    v_busy = step(ve, v_calls, init)
    o_busy = step(oe, o_calls, init)
    res.decided(f'{tag}:kmod init2_ref', why_void, v_busy, o_busy, v_busy, (0,) + v_busy[1:])
    v_ref, o_ref = step(ve, v_calls, deinit), step(oe, o_calls, deinit)
    res.decided(f'{tag}:kmod deinit1_ref', why_void, v_ref, o_ref, v_ref, (0,) + v_ref[1:])
    why = 'the last close leaves nothing and a further one does nothing'
    v_last, o_last = step(ve, v_calls, deinit), step(oe, o_calls, deinit)
    left = (0, 1, 0, first_v[1][3])  # the vendor keeps its cdev and attribute files
    res.decided(f'{tag}:kmod deinit2_last', why, v_last, o_last,
                (v_last[0], left, v_last[2]), (v_last[0], nothing, v_last[2]))
    v_zero, o_zero = step(ve, v_calls, deinit), step(oe, o_calls, deinit)
    res.decided(f'{tag}:kmod deinit3_zero', why, v_zero, o_zero,
                (v_last[0], left, v_last[2]), (v_zero[0], nothing, []))
    v_again, o_again = step(ve, v_calls, init), step(oe, o_calls, init)
    res.decided(f'{tag}:kmod init after the last close', why, (v_again[0], v_again[1][2]), o_again,
                (first_v[0], 0), first_v)
    ve, oe = pair()
    v_calls, o_calls = count_takedowns(ve), count_takedowns(oe)
    v_none, o_none = step(ve, v_calls, deinit), step(oe, o_calls, deinit)
    res.decided(f'{tag}:kmod deinit before any init', why, v_none, o_none,
                (v_last[0], nothing, v_last[2]), (v_last[0], nothing, []))

    why = 'a failed registration is taken back and answered'
    enomem = -12  # what the failed registration call returns
    for fail, stock_left in (
        ('chrdev', (0, 1, 1, first_v[1][3])),
        ('cdev', (1, 0, 1, first_v[1][3])),
        ('dev', (1, 1, 0, first_v[1][3])),
        ('attr', (1, 1, 1, [f for f in first_v[1][3] if f[0] != REFUSED_ATTR])),
    ):
        ve, oe = pair(**{f'fail_{fail}': True})
        v_calls, o_calls = count_takedowns(ve), count_takedowns(oe)
        v_one, o_one = step(ve, v_calls, init), step(oe, o_calls, init)
        res.decided(f'{tag}:kmod fail_{fail} init', why, v_one[:2], o_one[:2],
                    (first_v[0], stock_left), (enomem, nothing))
        # no user is left counted: the next call registers again, the vendor's answers «busy»
        v_two, o_two = step(ve, v_calls, init), step(oe, o_calls, init)
        res.decided(f'{tag}:kmod fail_{fail} init again', why, v_two[:2], o_two[:2],
                    (v_busy[0], stock_left), (enomem, nothing))
        oe.ldc['fail'].clear()
        res.eq(f'{tag}:kmod fail_{fail} gone, init registers', step(oe, o_calls, init), first_v)

        # through CreateDevice the answer is the vendor's, and the destroy that follows takes nothing down
        ve, oe = pair(**{f'fail_{fail}': True})
        o_rc, o_dev = create_dev(oe, 0)
        v_rc, v_dev = create_dev(ve, 0)
        res.eq(f'{tag}:CreateDevice with fail_{fail}', o_rc, v_rc)
        o_calls = count_takedowns(oe)
        res.eq(f'{tag}:DestroyDevice with fail_{fail}',
               s32(oe.call('MHAL_LDC_DestroyDevice', [o_dev])), s32(ve.call('MHAL_LDC_DestroyDevice', [v_dev])))
        res.eq(f'{tag}:DestroyDevice with fail_{fail} takes nothing down', (registered(oe), o_calls), (nothing, []))

    # 2. DRV_LDC_GetFileSize across normal, zero, negative, and >INT_MAX positions
    ve, oe = pair()
    for cname, script in (
        ('mid_file', {'cur': 128, 'end': 4096}),
        ('at_start', {'cur': 0, 'end': 512}),
        ('at_eof', {'cur': 1000, 'end': 1000}),
        ('cur_past_end', {'cur': 500, 'end': 200}),
        ('cur_over_intmax', {'cur': 0x80000000, 'end': 0x80001000}),
        ('end_over_intmax', {'cur': 0, 'end': 0x80000000}),
        ('cur_intmax', {'cur': 0x7FFFFFFF, 'end': 0x7FFFFFFF}),
        ('seek_err_neg', {'seq': [-22, 100, -22]}),
    ):
        vfp, ofp = ve.ko.alloc(bytes(16)), oe.ko.alloc(bytes(16))
        ve.ldc['llseek_script'][vfp] = dict(script) if 'seq' not in script else {'seq': list(script['seq'])}
        oe.ldc['llseek_script'][ofp] = dict(script) if 'seq' not in script else {'seq': list(script['seq'])}
        ve.ldc['llseek_ops'].clear(); oe.ldc['llseek_ops'].clear()
        or_ = s32(oe.call('DRV_LDC_GetFileSize', [ofp]))
        vr = s32(ve.call('DRV_LDC_GetFileSize', [vfp]))
        o_seq = [(off, w) for _, off, w in oe.ldc['llseek_ops']]
        v_seq = [(off, w) for _, off, w in ve.ldc['llseek_ops']]
        res.eq(f'{tag}:GetFileSize({cname})', (or_, o_seq), (vr, v_seq))

    # 3. CreateDevice / DestroyDevice exact HAL_LDC_InitModule & UnInitModule on 0x0000 and 0xFFFF
    for fill in (0x0000, 0xFFFF):
        ve, oe = pair()
        fill_ldc_banks(ve, fill); fill_ldc_banks(oe, fill)
        ve.clear_trace(); oe.clear_trace()
        ve.touched_mmio.clear(); oe.touched_mmio.clear()
        o_rc, o_dev = create_dev(oe, 0)
        v_rc, v_dev = create_dev(ve, 0)
        res.eq(f'{tag}:CreateDevice fill={fill:#x} ret', o_rc, v_rc)
        res.eq(f'{tag}:CreateDevice fill={fill:#x} exact RIU writes',
               snap_writes(oe), snap_writes(ve))
        o_regs, v_regs = snap_touched_regs(ve, oe)
        res.eq(f'{tag}:CreateDevice fill={fill:#x} final regs', o_regs, v_regs)
        res.eq(f'{tag}:CreateDevice fill={fill:#x} clk_ops', oe.clk_ops, ve.clk_ops)

        ve.clear_trace(); oe.clear_trace()
        ve.touched_mmio.clear(); oe.touched_mmio.clear()
        o_drc = s32(oe.call('MHAL_LDC_DestroyDevice', [o_dev]))
        v_drc = s32(ve.call('MHAL_LDC_DestroyDevice', [v_dev]))
        res.eq(f'{tag}:DestroyDevice fill={fill:#x} ret', o_drc, v_drc)
        v_eff = snap_writes(ve)
        res.decided(f'{tag}:DestroyDevice fill={fill:#x} exact RIU writes', why_mask, v_eff, snap_writes(oe),
                    v_eff, masked_first(v_eff))
        o_regs, v_regs = snap_touched_regs(ve, oe)
        res.eq(f'{tag}:DestroyDevice fill={fill:#x} final regs', o_regs, v_regs)
        res.decided(f'{tag}:DestroyDevice fill={fill:#x} clk_ops', why_gate, ve.clk_ops, oe.clk_ops,
                    ve.clk_ops, gated_in_place(ve.clk_ops))

    # CreateDevice error cases: NULL out, dev_id=1 missing DT, dev_id=1 present DT, DestroyDevice(NULL)
    ve, oe = pair()
    res.eq(f'{tag}:CreateDevice(NULL)',
           s32(oe.call('MHAL_LDC_CreateDevice', [0, 0])),
           s32(ve.call('MHAL_LDC_CreateDevice', [0, 0])))
    res.eq(f'{tag}:CreateDevice(id=1 no DT)', create_dev(oe, 1)[0], create_dev(ve, 1)[0])
    res.eq(f'{tag}:DestroyDevice(NULL)',
           s32(oe.call('MHAL_LDC_DestroyDevice', [0])),
           s32(ve.call('MHAL_LDC_DestroyDevice', [0])))

    dt_id1 = {'sstar,ldc1': {'status': 'ok', 'reg': [(0x1F25E000, 0x100)], 'interrupts': [0x4D]}}
    ve, oe = pair(dt=dt_id1)
    o_rc, o_dev = create_dev(oe, 1)
    v_rc, v_dev = create_dev(ve, 1)
    res.eq(f'{tag}:CreateDevice(id=1 with DT)', (o_rc, get_dev_cfg(oe, o_dev, 0)),
           (v_rc, get_dev_cfg(ve, v_dev, 0)))

    # 4. Clock initialization across module parameters and DT variations
    def clk_run(e):
        """Device up, what it did to the clock and what `clk` shows; then device down."""
        e.clear_trace()
        rc, dev = create_dev(e, 0)
        up = (rc, list(e.clk_ops), sysfs_show(e, 'clk'))
        e.clear_trace()
        e.call('MHAL_LDC_DestroyDevice', [dev])
        return up, list(e.clk_ops)

    def clk_run_ours(e):
        """clk_run of a vendor run, its take-down as ours does it."""
        up, down = clk_run(e)
        return up, gated_in_place(down)

    clk_cases = (
        ('default_432m', {}),
        ('preset_rate_384m', {'clk_rate': 384000000}),
        ('preset_rate_86m', {'clk_rate': 86000000}),
        ('preset_rate_bad', {'clk_rate': 123456789}),
        ('rate_beats_idx', {'clk_rate': 288000000, 'clk_idx': 2}),
        ('dt_no_clocks', {'dt': {'sstar,ldc': {'clocks': []}}}),
    )
    for cname, kw in clk_cases:
        ve, oe = pair(**kw)
        o_up, o_down = clk_run(oe)
        v_up, v_down = clk_run(ve)
        res.eq(f'{tag}:clk_init({cname})', o_up, v_up)
        res.decided(f'{tag}:clk_teardown({cname})', why_gate, v_down, o_down, v_down, gated_in_place(v_down))

    # A preset index names a clock parent: ours is the vendor's run with that parent's rate preset.
    # The vendor hands the index on as a rate in Hz (0 as «unset»).
    why = 'the preset index names the clock parent'
    for idx, rate in enumerate(LDC_PARENT_RATES):
        ve, oe = pair(clk_idx=idx)
        stock_by_idx = clk_run(ve)
        want_stock = clk_run(make_ldc_env(vendor_ko, clk_rate=idx) if idx else make_ldc_env(vendor_ko))
        res.decided(f'{tag}:clk_init(idx={idx})', why, stock_by_idx, clk_run(oe),
                    want_stock, clk_run_ours(make_ldc_env(vendor_ko, clk_rate=rate)))
    # Past the table, or below -1, there is no parent: no clock is touched, as the vendor's by-index setter answers, and `clk`
    # reads as before any clock was set.
    refused_up, refused_down = clk_run(make_ldc_env(vendor_ko, clk_rate=123456789))
    unset = make_ldc_env(vendor_ko)
    unset.call('DRV_LDC_Init_KernelModule')
    unset_show = sysfs_show(unset, 'clk')
    for idx in (len(LDC_PARENT_RATES), 100, 320000000, -2):
        probe = make_ldc_env(vendor_ko)
        create_dev(probe, 0)
        probe.clear_trace()
        by_idx = (s32(probe.call('DRV_LDC_DevClkSetByIndex', [idx & 0xFFFFFFFF, 0])) != 0, probe.clk_ops)
        res.eq(f'{tag}:vendor DevClkSetByIndex({idx}) refuses', by_idx, (True, []))
        ve, oe = pair(clk_idx=idx)
        stock = clk_run(ve)
        stock_as_hz = clk_run(make_ldc_env(vendor_ko, clk_rate=idx))
        res.decided(f'{tag}:clk_init(idx={idx})', why, stock, clk_run(oe),
                    stock_as_hz, ((refused_up[0], refused_up[1], unset_show), gated_in_place(refused_down)))

    # 5. CreateInstance / DestroyInstance / GetDevConfig
    ve, oe = pair()
    _, o_dev = create_dev(oe, 0)
    _, v_dev = create_dev(ve, 0)
    res.eq(f'{tag}:CreateInstance(NULL)',
           (s32(oe.call('MHAL_LDC_CreateInstance', [0, oe.ko.alloc(bytes(4))])),
            s32(oe.call('MHAL_LDC_CreateInstance', [o_dev, 0]))),
           (s32(ve.call('MHAL_LDC_CreateInstance', [0, ve.ko.alloc(bytes(4))])),
            s32(ve.call('MHAL_LDC_CreateInstance', [v_dev, 0]))))
    res.eq(f'{tag}:DestroyInstance(NULL)',
           s32(oe.call('MHAL_LDC_DestroyInstance', [0])),
           s32(ve.call('MHAL_LDC_DestroyInstance', [0])))

    o_r0, o_i0 = create_inst(oe, o_dev)
    v_r0, v_i0 = create_inst(ve, v_dev)
    o_r1, o_i1 = create_inst(oe, o_dev)
    v_r1, v_i1 = create_inst(ve, v_dev)
    o_r2, o_i2 = create_inst(oe, o_dev)
    v_r2, v_i2 = create_inst(ve, v_dev)
    res.eq(f'{tag}:CreateInstance 0/1/overflow',
           (o_r0, o_r1, o_r2, o_i2 == 0),
           (v_r0, v_r1, v_r2, v_i2 == 0))

    # GetDevConfig validation and all IDs 0..9
    res.eq(f'{tag}:GetDevConfig NULLs',
           (s32(oe.call('MHAL_LDC_GetDevConfig', [0, 0, oe.ko.alloc(pack_dev_cfg())])),
            s32(oe.call('MHAL_LDC_GetDevConfig', [o_dev, 0, 0]))),
           (s32(ve.call('MHAL_LDC_GetDevConfig', [0, 0, ve.ko.alloc(pack_dev_cfg())])),
            s32(ve.call('MHAL_LDC_GetDevConfig', [v_dev, 0, 0]))))
    res.eq(f'{tag}:GetDevConfig bad size/ver',
           (get_dev_cfg(oe, o_dev, 0, size=8, ver=1)[0],
            get_dev_cfg(oe, o_dev, 0, size=0x0C, ver=2)[0]),
           (get_dev_cfg(ve, v_dev, 0, size=8, ver=1)[0],
            get_dev_cfg(ve, v_dev, 0, size=0x0C, ver=2)[0]))
    for cid in range(10):
        res.eq(f'{tag}:GetDevConfig(id={cid})',
               get_dev_cfg(oe, o_dev, cid), get_dev_cfg(ve, v_dev, cid))

    # Destroy inst 0 while inst 1 is open, then recreate (which slot and id the new instance takes)
    res.eq(f'{tag}:DestroyInstance(0)',
           s32(oe.call('MHAL_LDC_DestroyInstance', [o_i0])),
           s32(ve.call('MHAL_LDC_DestroyInstance', [v_i0])))
    for e, i1 in ((oe, o_i1), (ve, v_i1)):
        e.call('MHAL_LDC_SetBlkFence', [i1, 111])
    o_r3, o_i3 = create_inst(oe, o_dev)
    v_r3, v_i3 = create_inst(ve, v_dev)
    res.eq(f'{tag}:CreateInstance after destroy(0)', o_r3, v_r3)

    def ids_written(e, inst):
        """The instance id the CMDQ trigger of this instance hands the engine."""
        e.ldc['cmdq_ops'].clear()
        e.call('MHAL_LDC_Trigger', [inst, e.cmdq])
        reg = (0x12F1 << 8) | (0x53 << 1)
        pairs = [w for op in e.ldc['cmdq_ops'] if op[0] == 'write_multi' for w in op[1]]
        pairs += [op[1:] for op in e.ldc['cmdq_ops'] if op[0] == 'write_reg']
        return [w[1] for w in pairs if w[0] == reg]

    def stat_of(e, slot):
        """(Index, BlkFence) `inst_statistic` shows for a slot, 'fault' where the show reads unmapped memory."""
        sysfs_store(e, 'inst_statistic', b'%d\n' % slot)
        try:
            lines = sysfs_show(e, 'inst_statistic')[1].splitlines()
        except RuntimeError as exc:
            if '_UNMAPPED' not in str(exc):
                raise
            return 'fault'
        return tuple(l.split()[-1] for l in lines if l.startswith(('Index', 'BlkFence'))) or 'empty'

    # The vendor's own two instances before any destroy: what ids and statistics a pair of live slots shows.
    fresh = make_ldc_env(vendor_ko)
    _, f_dev = create_dev(fresh, 0)
    _, f_i0 = create_inst(fresh, f_dev)
    _, f_i1 = create_inst(fresh, f_dev)
    fresh.call('MHAL_LDC_SetBlkFence', [f_i1, 111])
    pair_stats = (stat_of(fresh, 0), stat_of(fresh, 1))
    why = 'a new instance takes a free slot'
    res.decided(f'{tag}:id of the instance created after destroy(0)', why,
                ids_written(ve, v_i3), ids_written(oe, o_i3), ids_written(fresh, f_i1), ids_written(fresh, f_i0))
    res.decided(f'{tag}:slots after destroy(0) and create', why,
                (stat_of(ve, 0), stat_of(ve, 1)), (stat_of(oe, 0), stat_of(oe, 1)),
                ('fault', (pair_stats[1][0], pair_stats[0][1])), pair_stats)
    o_r4, o_i4 = create_inst(oe, o_dev)
    v_r4, v_i4 = create_inst(ve, v_dev)
    res.eq(f'{tag}:third open instance after destroy(0)', (o_r4, o_i4 == 0), (v_r4, v_i4 == 0))

    # A slot with no instance and a number past the table: the vendor's API and sysfs read through it, ours refuse.
    ve, oe = pair()
    devs = []
    for e in (ve, oe):
        _, dev = create_dev(e, 0)
        _, i0 = create_inst(e, dev)
        create_inst(e, dev)
        e.call('MHAL_LDC_DestroyInstance', [i0])
        devs.append(dev)
    v_dev, o_dev = devs

    def or_fault(fn):
        try:
            return fn()
        except RuntimeError as exc:
            if '_UNMAPPED' not in str(exc):
                raise
            return 'fault'

    # The code the vendor itself answers where it does look: an interrupt for a slot with no instance.
    ve.riu_wr16(0x12F1, 0x53, 0)
    no_inst = s32(ve.call('MHAL_LDC_IsrProc', [v_dev]))
    why = 'no instance is read through'
    for cur in (0, 2, 99, 0xFFFF):
        for cid in range(2, 8):
            ve.riu_wr16(0x12F1, 0x53, cur)
            oe.riu_wr16(0x12F1, 0x53, cur)
            res.decided(f'{tag}:GetDevConfig(id={cid}, engine inst={cur})', why,
                        or_fault(lambda: get_dev_cfg(ve, v_dev, cid)), or_fault(lambda: get_dev_cfg(oe, o_dev, cid)),
                        'fault', (no_inst, 0xDEADBEEF))
    for sel in (b'0\n', b'2\n', b'99\n', b'-1\n'):
        for attr in ('inst_table_info', 'inst_statistic'):
            res.eq(f'{tag}:sysfs {attr} store({sel!r}) no instance',
                   sysfs_store(oe, attr, sel), sysfs_store(ve, attr, sel))
            res.decided(f'{tag}:sysfs {attr} show, selected {sel!r}', why,
                        or_fault(lambda: sysfs_show(ve, attr)), or_fault(lambda: sysfs_show(oe, attr)), 'fault',
                        (0, ''))

    # 6. SetFrmAttr (direct + CMDQ, 0x0000/0xFFFF, op_mode 0..7, fmt 0..2, boundary addrs, multi-view)
    for mode_name, use_cmdq in (('direct', False), ('cmdq', True)):
        for fill in (0x0000, 0xFFFF):
            ve, oe = pair()
            fill_ldc_banks(ve, fill); fill_ldc_banks(oe, fill)
            _, o_dev = create_dev(oe, 0); _, o_i = create_inst(oe, o_dev)
            _, v_dev = create_dev(ve, 0); _, v_i = create_inst(ve, v_dev)
            oq = oe.cmdq if use_cmdq else 0
            vq = ve.cmdq if use_cmdq else 0
            for opm in range(8):
                for fmt in (0, 1, 2):
                    raw = pack_frame(fmt=fmt, op_mode=opm, stride=1920 + opm * 16,
                                     block_count=3, fence=100 + opm, first_block=1)
                    op, vp = oe.ko.alloc(raw), ve.ko.alloc(raw)
                    ve.clear_trace(); oe.clear_trace()
                    ve.ldc['cmdq_ops'].clear(); oe.ldc['cmdq_ops'].clear()
                    or_ = s32(oe.call('MHAL_LDC_SetFrmAttr', [o_i, op, oq]))
                    vr = s32(ve.call('MHAL_LDC_SetFrmAttr', [v_i, vp, vq]))
                    name = f'{tag}:SetFrmAttr({mode_name},fill={fill:#x},op={opm},f={fmt})'
                    triggered = not use_cmdq or (opm in (0, 4, 5) and fmt in (0, 1))
                    if use_cmdq and triggered:
                        oe.call('MHAL_LDC_Trigger', [o_i, oq])
                        ve.call('MHAL_LDC_Trigger', [v_i, vq])
                    o_got = (or_, snap_writes(oe), queued(oe.ldc['cmdq_ops']))
                    v_got = (vr, snap_writes(ve), queued(ve.ldc['cmdq_ops']))
                    if triggered:
                        res.eq(name, o_got, v_got)
                    else:
                        res.decided(name, why_head, v_got, o_got, v_got,
                                    (vr, v_got[1], queued(job_only(ve.ldc['cmdq_ops']))))

        # Address boundary cases (0x1F shifts to 0; 0x20 shifts to 1) & NULL checks
        ve, oe = pair()
        _, o_dev = create_dev(oe, 0); _, o_i = create_inst(oe, o_dev)
        _, v_dev = create_dev(ve, 0); _, v_i = create_inst(ve, v_dev)
        oq = oe.cmdq if use_cmdq else 0
        vq = ve.cmdq if use_cmdq else 0
        res.eq(f'{tag}:SetFrmAttr NULLs({mode_name})',
               (s32(oe.call('MHAL_LDC_SetFrmAttr', [0, oe.ko.alloc(pack_frame()), oq])),
                s32(oe.call('MHAL_LDC_SetFrmAttr', [o_i, 0, oq]))),
               (s32(ve.call('MHAL_LDC_SetFrmAttr', [0, ve.ko.alloc(pack_frame()), vq])),
                s32(ve.call('MHAL_LDC_SetFrmAttr', [v_i, 0, vq]))))
        for aname, bad, kw in (
            ('y_1f', True, {'y_pa': 0x1F}),
            ('u_1f', True, {'u_pa': 0x1F}),
            ('v_1f_nv12', False, {'fmt': 0, 'v_pa': 0x1F}),
            ('v_1f_i420', True, {'fmt': 1, 'v_pa': 0x1F}),
            ('min_20', False, {'fmt': 1, 'y_pa': 0x20, 'u_pa': 0x20, 'v_pa': 0x20}),
        ):
            raw = pack_frame(**kw)
            op, vp = oe.ko.alloc(raw), ve.ko.alloc(raw)
            ve.clear_trace(); oe.clear_trace()
            ve.ldc['cmdq_ops'].clear(); oe.ldc['cmdq_ops'].clear()
            or_ = s32(oe.call('MHAL_LDC_SetFrmAttr', [o_i, op, oq]))
            vr = s32(ve.call('MHAL_LDC_SetFrmAttr', [v_i, vp, vq]))
            name = f'{tag}:SetFrmAttr addr({mode_name},{aname})'
            o_got = (or_, snap_writes(oe), queued(oe.ldc['cmdq_ops']))
            v_got = (vr, snap_writes(ve), queued(ve.ldc['cmdq_ops']))
            # nothing is written for a refused frame; a frame set well but not triggered queues nothing yet
            v_job = queued(job_only(ve.ldc['cmdq_ops']))
            if bad:
                res.decided(name, f'{why_addr}; checked before any write', v_got, o_got,
                            (ok,) + v_got[1:], (e_param, [], v_job))
            elif use_cmdq:
                res.decided(name, why_head, v_got, o_got, v_got, (vr, v_got[1], v_job))
            else:
                res.eq(name, o_got, v_got)

    # Multi-view first_block / CurViewBlkCnt / TotalBlkCnt / FrmInCnt accounting across 3 frames.  The vendor adds
    # up the first frame's views only; ours the current frame's, which is the count the vendor reaches when that frame
    # is its first.
    why = 'the blocks counted are the current frame\'s'
    steps = (
        (1, 3, 1),   # frame 1 view 0: frm_in=1, total=3
        (0, 3, 1),   # frame 1 view 0 block 1
        (1, 2, 1),   # frame 1 view 1 (same fence): frm_in=1, total=5
        (1, 4, 2),   # frame 2 view 0 (new fence): frm_in=2
        (1, 1, 2),   # frame 2 view 1 (same fence): cur=1
        (1, 6, 3),   # frame 3
        (0, 6, 3),   # frame 3 block 1
    )

    def set_frame(e, ih, fb, bcnt, fence):
        e.call('MHAL_LDC_SetFrmAttr', [ih, e.ko.alloc(pack_frame(first_block=fb, block_count=bcnt, fence=fence)), 0])

    def total_of(text):
        return [l for l in text.splitlines() if l.startswith('TotalBlkCnt')]

    ve, oe = pair()
    _, o_dev = create_dev(oe, 0); _, o_i = create_inst(oe, o_dev)
    _, v_dev = create_dev(ve, 0); _, v_i = create_inst(ve, v_dev)
    first_fence = steps[0][2]
    for step, (fb, bcnt, fence) in enumerate(steps):
        set_frame(oe, o_i, fb, bcnt, fence)
        set_frame(ve, v_i, fb, bcnt, fence)
        o_stat, v_stat = sysfs_show(oe, 'inst_statistic'), sysfs_show(ve, 'inst_statistic')
        if fence == first_fence:
            res.eq(f'{tag}:SetFrmAttr multi-view stat step={step}', o_stat, v_stat)
            first_total = total_of(v_stat[1])
            continue
        alone = make_ldc_env(vendor_ko)
        _, a_dev = create_dev(alone, 0); _, a_i = create_inst(alone, a_dev)
        for s_fb, s_bcnt, s_fence in steps[:step + 1]:
            if s_fence == fence:
                set_frame(alone, a_i, s_fb, s_bcnt, s_fence)
        a_text = sysfs_show(alone, 'inst_statistic')[1]
        want = v_stat[1].replace(total_of(v_stat[1])[0], total_of(a_text)[0])
        res.decided(f'{tag}:SetFrmAttr multi-view stat step={step}', why,
                    total_of(v_stat[1]), o_stat, first_total, (len(want), want))

    # Frame done by interrupts: a second frame with fewer blocks than the first, and one with more
    for label, second in (('fewer', 2), ('more', 7)):
        ve, oe = pair()
        _, o_dev = create_dev(oe, 0); _, o_i = create_inst(oe, o_dev)
        _, v_dev = create_dev(ve, 0); _, v_i = create_inst(ve, v_dev)

        def frame_irqs(e, dev, ih, fence, count):
            """A frame of `count` blocks, then its interrupts: the frames done after each."""
            set_frame(e, ih, 1, count, fence)
            seen = []
            for _ in range(count):
                e.riu_wr16(0x12F1, 0x53, 0)
                e.riu_wr16(0x12F1, 0x33, 0x0100)
                e.call('MHAL_LDC_IsrProc', [dev])
                seen.append((get_dev_cfg(e, dev, 3)[1], get_dev_cfg(e, dev, 4)[1]))
            return seen

        res.eq(f'{tag}:IsrProc first frame ({label} follows)',
               frame_irqs(oe, o_dev, o_i, 1, 4), frame_irqs(ve, v_dev, v_i, 1, 4))
        v_seen = frame_irqs(ve, v_dev, v_i, 2, second)
        o_seen = frame_irqs(oe, o_dev, o_i, 2, second)
        # the vendor's own run of the same two frames where the first had as many blocks as the second
        same = make_ldc_env(vendor_ko)
        _, s_dev = create_dev(same, 0); _, s_i = create_inst(same, s_dev)
        frame_irqs(same, s_dev, s_i, 1, second)
        same_seen = frame_irqs(same, s_dev, s_i, 2, second)
        res.decided(f'{tag}:IsrProc second frame with {label} blocks', why,
                    v_seen != same_seen, o_seen, True, same_seen)

    # 7. SetBlkAttr (direct + CMDQ, 0x0000/0xFFFF, mask_tbl_en 0/1, crop 0/1, missing addrs, 159 cap)
    # Each row from a fresh pair: a refused row leaves the stock's device written and ours not.
    for mask_en in (0, 1):
        for fill in (0x0000, 0xFFFF):
            for crop_en, dx, dy, cfg, dlt, msk in (
                (1, 3, 5, 0x22000080, 0x22000120, 0x22001620),
                (0, 0, 7, 0x22000020, 0x22000040, 0x22000060),
                (1, 7, 0, 0x1F, 0x22000120, 0x22001620),   # cfg >> 5 == 0
                (0, 2, 2, 0x22000080, 0x1F, 0x22001620),   # delta >> 5 == 0
                (1, 4, 1, 0x22000080, 0x22000120, 0x1F),   # mask >> 5 == 0
            ):
                ve, oe = pair(mask_tbl_en=mask_en)
                fill_ldc_banks(ve, fill); fill_ldc_banks(oe, fill)
                _, o_dev = create_dev(oe, 0); _, o_i = create_inst(oe, o_dev)
                _, v_dev = create_dev(ve, 0); _, v_i = create_inst(ve, v_dev)
                raw = pack_block(crop_en=crop_en, dx=dx, dy=dy,
                                 cfg_pa=cfg, delta_pa=dlt, mask_pa=msk)
                op, vp = oe.ko.alloc(raw), ve.ko.alloc(raw)
                ve.clear_trace(); oe.clear_trace()
                or_ = s32(oe.call('MHAL_LDC_SetBlkAttr', [o_i, op, 0]))
                vr = s32(ve.call('MHAL_LDC_SetBlkAttr', [v_i, vp, 0]))
                name = f'{tag}:SetBlkAttr(m={mask_en},fill={fill:#x},c={crop_en},dx={dx},cfg={cfg:#x})'
                o_got, v_got = (or_, snap_writes(oe)), (vr, snap_writes(ve))
                if cfg >> 5 == 0 or dlt >> 5 == 0 or (mask_en and msk >> 5 == 0):
                    res.decided(name, f'{why_addr}; all addresses checked before any write', v_got,
                                o_got, (ok, v_got[1]), (e_param, []))
                else:
                    res.eq(name, o_got, v_got)

    # SetBlkAttr NULLs + CMDQ 159-entry cap
    ve, oe = pair(mask_tbl_en=1)
    _, o_dev = create_dev(oe, 0); _, o_i = create_inst(oe, o_dev)
    _, v_dev = create_dev(ve, 0); _, v_i = create_inst(ve, v_dev)
    res.eq(f'{tag}:SetBlkAttr NULLs',
           (s32(oe.call('MHAL_LDC_SetBlkAttr', [0, oe.ko.alloc(pack_block()), 0])),
            s32(oe.call('MHAL_LDC_SetBlkAttr', [o_i, 0, 0]))),
           (s32(ve.call('MHAL_LDC_SetBlkAttr', [0, ve.ko.alloc(pack_block()), 0])),
            s32(ve.call('MHAL_LDC_SetBlkAttr', [v_i, 0, 0]))))
    # Fill CMDQ list past 159 entries via 5 repeated SetBlkAttr calls and flush via Trigger
    raw_b = pack_block()
    ob, vb = oe.ko.alloc(raw_b), ve.ko.alloc(raw_b)
    ve.ldc['cmdq_ops'].clear(); oe.ldc['cmdq_ops'].clear()
    for _ in range(5):
        oe.call('MHAL_LDC_SetBlkAttr', [o_i, ob, oe.cmdq])
        ve.call('MHAL_LDC_SetBlkAttr', [v_i, vb, ve.cmdq])
    oe.call('MHAL_LDC_Trigger', [o_i, oe.cmdq])
    ve.call('MHAL_LDC_Trigger', [v_i, ve.cmdq])
    # The stock queues the first 159 commands of a job that outgrows its list; ours does not send it.
    why = 'a job that outgrows its command list is not sent'
    v_stat = sysfs_show(ve, 'inst_statistic')
    res.decided(f'{tag}:CMDQ 159-entry cap', why, ve.ldc['cmdq_ops'], oe.ldc['cmdq_ops'], ve.ldc['cmdq_ops'], [])
    res.decided(f'{tag}:CMDQ 159-entry stat', why, v_stat, sysfs_show(oe, 'inst_statistic'), v_stat,
                (v_stat[0], v_stat[1].replace('CmdLen        [159]', f'CmdLen        [{LDC_CMDQ_CAP}]')))

    # 8. SetWDmaAttr (all formats 0..7, mirror/flip combos, 0x0000/0xFFFF, y_pa 0x7/0x8, NULL)
    for fill in (0x0000, 0xFFFF):
        ve, oe = pair()
        fill_ldc_banks(ve, fill); fill_ldc_banks(oe, fill)
        _, o_dev = create_dev(oe, 0); _, o_i = create_inst(oe, o_dev)
        _, v_dev = create_dev(ve, 0); _, v_i = create_inst(ve, v_dev)
        for fmt in range(8):
            for hm, vf in ((0, 0), (1, 0), (0, 1), (1, 1)):
                raw = pack_wdma(fmt=fmt, h_mirror=hm, v_flip=vf,
                                stride_y=1920, stride_c=960, width=1920, height=1080)
                op, vp = oe.ko.alloc(raw), ve.ko.alloc(raw)
                ve.clear_trace(); oe.clear_trace()
                or_ = s32(oe.call('MHAL_LDC_SetWDmaAttr', [o_i, op, 0]))
                vr = s32(ve.call('MHAL_LDC_SetWDmaAttr', [v_i, vp, 0]))
                res.eq(f'{tag}:SetWDmaAttr(fill={fill:#x},f={fmt},hm={hm},vf={vf})',
                       (or_, snap_writes(oe)), (vr, snap_writes(ve)))

    ve, oe = pair()
    _, o_dev = create_dev(oe, 0); _, o_i = create_inst(oe, o_dev)
    _, v_dev = create_dev(ve, 0); _, v_i = create_inst(ve, v_dev)
    res.eq(f'{tag}:SetWDmaAttr NULLs',
           (s32(oe.call('MHAL_LDC_SetWDmaAttr', [0, oe.ko.alloc(pack_wdma()), 0])),
            s32(oe.call('MHAL_LDC_SetWDmaAttr', [o_i, 0, 0]))),
           (s32(ve.call('MHAL_LDC_SetWDmaAttr', [0, ve.ko.alloc(pack_wdma()), 0])),
            s32(ve.call('MHAL_LDC_SetWDmaAttr', [v_i, 0, 0]))))
    for aname, ypa in (('y_0x7', 0x7), ('y_0x8', 0x8)):
        raw = pack_wdma(y_pa=ypa)
        ve.clear_trace(); oe.clear_trace()
        or_ = s32(oe.call('MHAL_LDC_SetWDmaAttr', [o_i, oe.ko.alloc(raw), 0]))
        vr = s32(ve.call('MHAL_LDC_SetWDmaAttr', [v_i, ve.ko.alloc(raw), 0]))
        name = f'{tag}:SetWDmaAttr({aname})'
        o_got, v_got = (or_, snap_writes(oe)), (vr, snap_writes(ve))
        if ypa >> 3 == 0:
            res.decided(name, why_addr, v_got, o_got, (ok, v_got[1]), (e_param, v_got[1]))
        else:
            res.eq(name, o_got, v_got)

    # 9. SetBlkFence + full pipeline Trigger (direct & CMDQ, poll retries, reset_engine, timeout)
    for fill in (0x0000, 0xFFFF):
        ve, oe = pair(mask_tbl_en=1)
        fill_ldc_banks(ve, fill); fill_ldc_banks(oe, fill)
        _, o_dev = create_dev(oe, 0); _, o_i = create_inst(oe, o_dev)
        _, v_dev = create_dev(ve, 0); _, v_i = create_inst(ve, v_dev)
        # Direct full block trigger
        for e, ih in ((oe, o_i), (ve, v_i)):
            e.clear_trace()
            e.call('MHAL_LDC_SetFrmAttr', [ih, e.ko.alloc(pack_frame()), 0])
            e.call('MHAL_LDC_SetBlkAttr', [ih, e.ko.alloc(pack_block()), 0])
            e.call('MHAL_LDC_SetWDmaAttr', [ih, e.ko.alloc(pack_wdma(fmt=5, h_mirror=1)), 0])
            e.call('MHAL_LDC_SetBlkFence', [ih, 42])
            e.call('MHAL_LDC_Trigger', [ih, 0])
        res.eq(f'{tag}:full direct pipeline fill={fill:#x}',
               snap_writes(oe), snap_writes(ve))

        # CMDQ full block trigger
        for e, ih in ((oe, o_i), (ve, v_i)):
            e.clear_trace(); e.ldc['cmdq_ops'].clear()
            e.call('MHAL_LDC_SetFrmAttr', [ih, e.ko.alloc(pack_frame(fence=77)), e.cmdq])
            e.call('MHAL_LDC_SetBlkAttr', [ih, e.ko.alloc(pack_block()), e.cmdq])
            e.call('MHAL_LDC_SetWDmaAttr', [ih, e.ko.alloc(pack_wdma(fmt=2, v_flip=1)), e.cmdq])
            e.call('MHAL_LDC_SetBlkFence', [ih, 0x123])
            e.call('MHAL_LDC_Trigger', [ih, e.cmdq])
        res.eq(f'{tag}:full CMDQ pipeline fill={fill:#x}',
               (snap_writes(oe), queued(oe.ldc['cmdq_ops'])),
               (snap_writes(ve), queued(ve.ldc['cmdq_ops'])))

    # SetBlkFence(NULL), Trigger(NULL)
    ve, oe = pair()
    res.eq(f'{tag}:SetBlkFence/Trigger NULL',
           (s32(oe.call('MHAL_LDC_SetBlkFence', [0, 5])),
            s32(oe.call('MHAL_LDC_Trigger', [0, 0]))),
           (s32(ve.call('MHAL_LDC_SetBlkFence', [0, 5])),
            s32(ve.call('MHAL_LDC_Trigger', [0, 0]))))

    # CMDQ Trigger retry + error status 0x1700 -> reset_engine + timeout.  The stock asks for room 1000 times 2 ms
    # apart and then queues into the full queue; ours 500 times 4 ms apart, then refuses the job and keeps it.
    why_room = 'room is asked every 4 ms for 2 s'
    host_calls = ('check_avail', 'read_status', 'reset_engine')
    for cname, avail_seq, st_seq in (
        ('retry_ok_with_reset', [0, 0, 1], [0x0000, 0x0400]),
        ('retry_err_bits', [0, 0, 0, 1], [0x0100, 0x0200, 0x1000]),
        ('timeout', [0] * 1005, [0x0000]),
    ):
        ve, oe = pair()
        _, o_dev = create_dev(oe, 0); _, o_i = create_inst(oe, o_dev)
        _, v_dev = create_dev(ve, 0); _, v_i = create_inst(ve, v_dev)
        for e, ih in ((oe, o_i), (ve, v_i)):
            e.ldc['cmdq_ops'].clear()
            e.call('MHAL_LDC_SetFrmAttr', [ih, e.ko.alloc(pack_frame()), e.cmdq])
            e.call('MHAL_LDC_SetBlkFence', [ih, 9])
            e.clear_trace()
            e.ldc['cmdq_avail_seq'] = list(avail_seq)
            e.ldc['cmdq_status_seq'] = list(st_seq)
            e.ldc['cmdq_status'] = 0
        or_ = s32(oe.call('MHAL_LDC_Trigger', [o_i, oe.cmdq]))
        vr = s32(ve.call('MHAL_LDC_Trigger', [v_i, ve.cmdq]))

        def got(e, rc):
            ops = e.ldc['cmdq_ops']
            return rc, list(e.sleeps), [op for op in ops if op[0] in host_calls], queued(ops)

        v_got, o_got = got(ve, vr), got(oe, or_)
        if cname != 'timeout':
            res.decided(f'{tag}:CMDQ Trigger({cname})', f'{why_room}; {why_head}', v_got, o_got, v_got,
                        (vr, [('us', LDC_ROOM_WAIT_US)] * len(v_got[1]), v_got[2],
                         queued(head_in_job(ve.ldc['cmdq_ops']))))
            continue
        submits = bool(v_got[3])
        res.check(f'{tag}:vendor submits into a full queue', submits and vr == ok, f'rc={vr}')
        # ours: the same calls up to its last ask, no sleep after it, nothing queued
        polls, asks = [], 0
        for op in v_got[2]:
            if asks == LDC_ROOM_TRIES:
                break
            polls.append(op)
            asks += op[0] == 'check_avail'
        res.decided(f'{tag}:CMDQ Trigger({cname})', f'a full queue is an error; {why_room}',
                    v_got, o_got, v_got, (e_fail, [('us', LDC_ROOM_WAIT_US)] * (LDC_ROOM_TRIES - 1), polls, []))
        # the job is whole for a later trigger: what the vendor sends when the queue has room at once
        ve, oe = pair()
        sent = []
        for e in (ve, oe):
            _, dev = create_dev(e, 0)
            _, ih = create_inst(e, dev)
            e.ldc['cmdq_ops'].clear()
            e.call('MHAL_LDC_SetFrmAttr', [ih, e.ko.alloc(pack_frame()), e.cmdq])
            e.call('MHAL_LDC_SetBlkFence', [ih, 9])
            if e is oe:
                e.ldc['cmdq_avail_seq'] = [0] * LDC_ROOM_TRIES
                e.call('MHAL_LDC_Trigger', [ih, e.cmdq])
            e.clear_trace()
            rc = s32(e.call('MHAL_LDC_Trigger', [ih, e.cmdq]))
            sent.append((rc, snap_writes(e), queued(e.ldc['cmdq_ops']), sysfs_state(e)))
        # ours counts in the job's list the commands the stock queues apart from it
        ops = ve.ldc['cmdq_ops']
        apart = sum(op[0] == 'write_reg' for op in ops[:[op[0] for op in ops].index('poll_bits')])
        listed = int(sent[0][3][1].split('CmdLen')[1].split('[')[1].split(']')[0])
        stat = sent[0][3][1].replace(f'CmdLen        [{listed}]', f'CmdLen        [{listed + apart}]')
        res.decided(f'{tag}:CMDQ Trigger again after the full queue', why_head, sent[0], sent[1], sent[0],
                    sent[0][:3] + ((sent[0][3][0], stat),))

    # A job with a part that lacked an address is not triggered, in either mode, whatever other part is set after
    # it; the same part set well, or the next whole job, goes out as the vendor's.
    why = 'an incomplete job is not sent'
    parts = {
        'frame': ('MHAL_LDC_SetFrmAttr', pack_frame(), pack_frame(y_pa=0)),
        'block': ('MHAL_LDC_SetBlkAttr', pack_block(), pack_block(cfg_pa=0)),
        'wdma': ('MHAL_LDC_SetWDmaAttr', pack_wdma(), pack_wdma(y_pa=0)),
    }
    for mode_name, use_cmdq in (('direct', False), ('cmdq', True)):
        for part, (fn, good, broken) in parts.items():
            ve, oe = pair()
            insts = []
            for e in (ve, oe):
                _, dev = create_dev(e, 0)
                insts.append(create_inst(e, dev)[1])

            def both(fn, raw, keep=False):
                """The call on each side: its answer and what the device sees of it (with keep, of the calls since
                the last one without)."""
                out = []
                for e, ih in zip((ve, oe), insts):
                    args = [ih, e.ko.alloc(raw)] if raw is not None else [ih]
                    if not keep:
                        e.clear_trace()
                        e.ldc['cmdq_ops'].clear()
                    rc = s32(e.call(fn, args + [e.cmdq if use_cmdq else 0]))
                    out.append((rc, snap_writes(e), queued(e.ldc['cmdq_ops'])))
                return out

            def job():
                """A whole job, its parts set, then triggered: what the device sees of it all."""
                for n, (set_fn, set_good, _) in enumerate(parts.values()):
                    both(set_fn, set_good, keep=n > 0)
                return both('MHAL_LDC_Trigger', None, keep=True)

            v_good, o_good = job()
            res.eq(f'{tag}:{mode_name} whole job before a broken {part}', o_good, v_good)
            both(fn, broken)
            v_got, o_got = both('MHAL_LDC_Trigger', None)
            sends = (v_got[0], bool(v_got[1] or v_got[2]))
            res.decided(f'{tag}:{mode_name} Trigger after a broken {part}', why,
                        sends, o_got, (v_good[0], True), (e_fail, [], []))
            for other, (set_fn, set_good, _) in parts.items():
                if other != part:
                    both(set_fn, set_good)
            v_got, o_got = both('MHAL_LDC_Trigger', None)
            res.decided(f'{tag}:{mode_name} Trigger, broken {part}, the other parts set again', why,
                        v_got[0], o_got, v_good[0], (e_fail, [], []))
            if not use_cmdq:
                both(fn, good)
                v_got, o_got = both('MHAL_LDC_Trigger', None)
                res.eq(f'{tag}:{mode_name} Trigger once the {part} is set well', o_got, v_got)
            v_got, o_got = job()
            res.eq(f'{tag}:{mode_name} next whole job after a broken {part}', o_got, v_got)

    # 10. ReTrigger (match on 0x0000/0xFFFF, mismatch, bf0 boundary 0x27F/0x280, NULL, retrig_statistic)
    for fill in (0x0000, 0xFFFF):
        ve, oe = pair()
        fill_ldc_banks(ve, fill); fill_ldc_banks(oe, fill)
        _, o_dev = create_dev(oe, 0); _, o_i = create_inst(oe, o_dev)
        _, v_dev = create_dev(ve, 0); _, v_i = create_inst(ve, v_dev)
        res.eq(f'{tag}:ReTrigger(NULL) fill={fill:#x}',
               s32(oe.call('MHAL_LDC_ReTrigger', [0])),
               s32(ve.call('MHAL_LDC_ReTrigger', [0])))
        for bf0, bf1 in ((5, 5), (5, 5), (5, 6), (0x27F, 0x27F), (0x280, 0x280), (0, 0)):
            for e in (oe, ve):
                e.riu_wr16(0x12F1, 0x54, 11)
                e.riu_wr16(0x12F0, 0x36, bf0)
                e.riu_wr16(0x12F0, 0x38, bf1)
                e.clear_trace()
            or_ = s32(oe.call('MHAL_LDC_ReTrigger', [o_i]))
            vr = s32(ve.call('MHAL_LDC_ReTrigger', [v_i]))
            res.eq(f'{tag}:ReTrigger(fill={fill:#x},bf={bf0:#x}/{bf1:#x})',
                   (or_, snap_writes(oe)), (vr, snap_writes(ve)))
        res.eq(f'{tag}:sysfs retrig_statistic fill={fill:#x}',
               sysfs_show(oe, 'retrig_statistic'), sysfs_show(ve, 'retrig_statistic'))

    # 11. IsrProc (NULL, unregistered id, done 0x0100, all err bits in 0x1868, 0x0000, 0x0108, multi-view wrap)
    ve, oe = pair()
    _, o_dev = create_dev(oe, 0)
    _, v_dev = create_dev(ve, 0)
    res.eq(f'{tag}:IsrProc(NULL)',
           s32(oe.call('MHAL_LDC_IsrProc', [0])),
           s32(ve.call('MHAL_LDC_IsrProc', [0])))
    # Unregistered slot 0 before CreateInstance
    for e in (oe, ve):
        e.riu_wr16(0x12F1, 0x53, 0)
        e.riu_wr16(0x12F1, 0x33, 0x0100)
        e.clear_trace()
    res.eq(f'{tag}:IsrProc unregistered inst',
           (s32(oe.call('MHAL_LDC_IsrProc', [o_dev])), snap_writes(oe)),
           (s32(ve.call('MHAL_LDC_IsrProc', [v_dev])), snap_writes(ve)))

    _, o_i0 = create_inst(oe, o_dev); _, o_i1 = create_inst(oe, o_dev)
    _, v_i0 = create_inst(ve, v_dev); _, v_i1 = create_inst(ve, v_dev)
    # Frame 1 has two views: 2 + 1 = 3 total blocks on inst 1
    for e, ih in ((oe, o_i1), (ve, v_i1)):
        e.call('MHAL_LDC_SetFrmAttr', [ih, e.ko.alloc(pack_frame(first_block=1, block_count=2, fence=1)), 0])
        e.call('MHAL_LDC_SetFrmAttr', [ih, e.ko.alloc(pack_frame(first_block=1, block_count=1, fence=1)), 0])
        e.riu_wr16(0x12F1, 0x53, 1)

    for step, sts in enumerate((0x0100, 0x0008, 0x0020, 0x0040, 0x0800, 0x1000, 0x0000, 0x0108, 0x0100)):
        for e in (oe, ve):
            e.riu_wr16(0x12F1, 0x33, sts)
            e.clear_trace()
        or_ = s32(oe.call('MHAL_LDC_IsrProc', [o_dev]))
        vr = s32(ve.call('MHAL_LDC_IsrProc', [v_dev]))
        o_cfgs = [get_dev_cfg(oe, o_dev, cid) for cid in range(2, 8)]
        v_cfgs = [get_dev_cfg(ve, v_dev, cid) for cid in range(2, 8)]
        res.eq(f'{tag}:IsrProc step={step} sts={sts:#x}',
               (or_, snap_writes(oe), o_cfgs),
               (vr, snap_writes(ve), v_cfgs))

    # 12. All 8 sysfs attributes: show & store (clk, work_clk_div, idle_clk_div,
    #     inst_table_info, inst_statistic, retrig_statistic, dump_sram, dump_dbg_bus)
    ve, oe = pair(mask_tbl_en=1)
    fill_ldc_banks(ve, 0x5A5A); fill_ldc_banks(oe, 0x5A5A)
    _, o_dev = create_dev(oe, 0); _, o_i0 = create_inst(oe, o_dev); _, o_i1 = create_inst(oe, o_dev)
    _, v_dev = create_dev(ve, 0); _, v_i0 = create_inst(ve, v_dev); _, v_i1 = create_inst(ve, v_dev)
    for e, i0, i1 in ((oe, o_i0, o_i1), (ve, v_i0, v_i1)):
        e.call('MHAL_LDC_SetFrmAttr', [i0, e.ko.alloc(pack_frame(fmt=1, op_mode=3, block_count=2, fence=5)), 0])
        e.call('MHAL_LDC_SetBlkAttr', [i0, e.ko.alloc(pack_block()), 0])
        e.call('MHAL_LDC_SetWDmaAttr', [i0, e.ko.alloc(pack_wdma(fmt=6, h_mirror=1, v_flip=1)), 0])
        e.call('MHAL_LDC_SetBlkFence', [i0, 17])
        e.call('MHAL_LDC_SetFrmAttr', [i1, e.ko.alloc(pack_frame(fmt=0, op_mode=4, block_count=5, fence=9)), 0])
        e.call('MHAL_LDC_SetWDmaAttr', [i1, e.ko.alloc(pack_wdma(fmt=2, h_mirror=0, v_flip=1)), 0])

    # clk store across all 7 valid rates, bad rate, 0 gate-off, leading space, multi-token, each from an open and a
    # closed gate (1038.53 bit 0).  The vendor's rate leaves a closed gate closed; ours writes what the vendor writes
    # over an open one.
    why = 'a rate opens the gate'
    ref = make_ldc_env(vendor_ko)
    create_dev(ref, 0)

    def clk_store(e, start, payload):
        if start is not None:
            e.riu_wr16(0x1038, 0x53, start)
        e.clear_trace()
        return sysfs_store(e, 'clk', payload), snap_writes(e)

    def clk_store_73(payload):
        """7.3: the store on both from an open gate: its answer, the writes but the generator's, the clock's level.
        Ours' generator register is the clock driver's: the test sets only the stock's, and no closed-gate case."""
        marks = (ve.clock_mark(), oe.clock_mark())
        got = [clk_store(ve, 0x5A5A, payload), clk_store(oe, None, payload)]
        got = [(rc, [w for w in writes if w[1] != 0x1038]) for rc, writes in got]
        want, have = clock_levels(ve, oe, marks)
        res.eq(f'{tag}:sysfs clk store({payload!r}) gate open', (got[1], sysfs_show(oe, 'clk'), have),
               (got[0], sysfs_show(ve, 'clk'), want))

    payloads = (b'480000000\n', b'432000000\n', b'384000000\n', b'320000000\n', b'288000000\n', b'216000000\n',
                b'86000000\n', b'123456\n', b'0\n', b' 384000000\n', b'320000000 extra\n', b'+288000000\n',
                b'2160000000', b'384000000x\n', b'0\n')
    for payload in payloads if CLOCKS_BY_FRAMEWORK else ():
        clk_store_73(payload)
    for payload in () if CLOCKS_BY_FRAMEWORK else payloads:
        res.eq(f'{tag}:sysfs clk store({payload!r}) gate open',
               (clk_store(oe, 0x5A5A, payload), sysfs_show(oe, 'clk')),
               (clk_store(ve, 0x5A5A, payload), sysfs_show(ve, 'clk')))
        v_rc, v_writes = clk_store(ve, 0x5A5B, payload)
        o_got = clk_store(oe, 0x5A5B, payload)
        _, open_writes = clk_store(ref, 0x5A5A, payload)
        res.decided(f'{tag}:sysfs clk store({payload!r}) gate closed', why,
                    v_writes, o_got, [w[:3] + (w[3] | 1,) if w[0] == 'w' else w for w in open_writes], (v_rc, open_writes))
        res.eq(f'{tag}:sysfs clk show after {payload!r}', sysfs_show(oe, 'clk'), sysfs_show(ve, 'clk'))

    # the sequence a user types: off, then a rate; on 7.3 the clock's level
    gates = []
    for e in (() if CLOCKS_BY_FRAMEWORK else (ve, oe)):
        e.riu_wr16(0x1038, 0x53, 0x0000)
        sysfs_store(e, 'clk', b'0\n')
        closed = e.riu_rd16(0x1038, 0x53)
        sysfs_store(e, 'clk', b'384000000\n')
        gates.append((closed, e.riu_rd16(0x1038, 0x53)))
    if CLOCKS_BY_FRAMEWORK:
        ve.riu_wr16(0x1038, 0x53, 0x0000)
        for payload in (b'0\n', b'384000000\n'):
            sysfs_store(ve, 'clk', payload)
            sysfs_store(oe, 'clk', payload)
            gates.append((clock_level('ldcfeye', ve.riu_rd16(0x1038, 0x53)), oe.clock_level('ldcfeye')))
        (closed_v, closed_o), (rate_v, rate_o) = gates
        clk_store(ref, 0x5A5A, b'384000000\n')
        rate_only = clock_level('ldcfeye', ref.riu_rd16(0x1038, 0x53))
        res.decided(f'{tag}:sysfs clk 0 then a rate', why, (closed_v, rate_v), (closed_o, rate_o),
                    (closed_v, closed_v), (closed_v, rate_only))
    else:
        clk_store(ref, 0x0000, b'384000000\n')
        rate_only = ref.riu_rd16(0x1038, 0x53)
        res.decided(f'{tag}:sysfs clk 0 then a rate', why, gates[0], gates[1],
                    (gates[0][0], rate_only | 1), (gates[0][0], rate_only))

    # work_clk_div & idle_clk_div stores (in range, past four bits, negative, trailing CR/LF).  The vendor shifts
    # the whole number into 12F0.00; ours writes what the vendor writes for its low four bits.
    why = 'a divider is four bits'
    ref = make_ldc_env(vendor_ko)
    fill_ldc_banks(ref, 0x5A5A)
    create_dev(ref, 0)

    def div_store(e, attr, payload):
        e.riu_wr16(0x12F0, 0x00, 0x8005)
        e.clear_trace()
        return sysfs_store(e, attr, payload), snap_writes(e)

    for attr in ('work_clk_div', 'idle_clk_div'):
        for payload in (b'0\n', b'3\r\n', b'15\n', b'16\n', b'255\n', b'-5\n', b' 7\n', b'abc\n',
                        b'+6\n', b'12', b'9 4\n', b'4\n\n', b'8z\n', b'0x3\n'):
            v_got = div_store(ve, attr, payload)
            o_got = div_store(oe, attr, payload)
            res.eq(f'{tag}:sysfs {attr} show after {payload!r}', sysfs_show(oe, attr), sysfs_show(ve, attr))
            number = int(sysfs_show(ve, attr)[1].split('[')[1].split(']')[0])
            low = div_store(ref, attr, b'%d\n' % (number & 0xF))
            res.decided(f'{tag}:sysfs {attr} store({payload!r})', why,
                        v_got[1] == low[1], o_got, 0 <= number <= 15, (v_got[0], low[1]))

    # A stored divider against a later write from the register shadow (the debug-bus read): the vendor's puts the
    # dividers of the bring-up back, ours keeps what was stored.
    why = 'the debug-bus read keeps the stored dividers'

    def dbg_after(env_kw, stores):
        e = make_ldc_env(env_kw[0], **env_kw[1])
        create_dev(e, 0)
        written = []
        for attr, payload in stores:
            e.clear_trace()
            sysfs_store(e, attr, payload)
            written += raw_writes(e)
        e.clear_trace()
        sysfs_show(e, 'dump_dbg_bus')
        return written, raw_writes(e), e.riu_rd16(0x12F0, 0x00)

    for stores, mask in (
        ((('work_clk_div', b'3\n'),), 0x00F0),
        ((('idle_clk_div', b'5\n'),), 0x0F00),
        ((('work_clk_div', b'2\n'), ('idle_clk_div', b'9\n')), 0x0FF0),
    ):
        v_stored, v_dbg, v_reg = dbg_after((vendor_ko, {}), stores)
        _, plain_dbg, plain_reg = dbg_after((vendor_ko, {}), ())
        o_stored, o_dbg, o_reg = dbg_after((ours_ko, {}), stores)
        res.eq(f'{tag}:divider writes {stores}', o_stored, v_stored)
        kept = v_stored[-1][2] & mask
        want_dbg = [(a, sz, (v & ~mask) | kept) for a, sz, v in v_dbg]
        res.decided(f'{tag}:dump_dbg_bus after {stores}', why,
                    (v_dbg, v_reg), (o_dbg, o_reg),
                    (plain_dbg, plain_reg), (want_dbg, (v_reg & ~mask) | kept))

    # inst_table_info & inst_statistic selection switching between inst 0 and inst 1
    for sel_attr, sel_val in (('inst_table_info', b'0\n'), ('inst_table_info', b'1\n'),
                              ('inst_statistic', b'0\n'), ('inst_statistic', b'1\n'),
                              ('inst_table_info', b'+1\n'), ('inst_statistic', b'10'),
                              ('inst_table_info', b'0\n')):
        res.eq(f'{tag}:sysfs {sel_attr} store({sel_val!r})',
               sysfs_store(oe, sel_attr, sel_val),
               sysfs_store(ve, sel_attr, sel_val))
        res.eq(f'{tag}:sysfs inst_table_info after {sel_attr}={sel_val!r}',
               sysfs_show(oe, 'inst_table_info'), sysfs_show(ve, 'inst_table_info'))
        res.eq(f'{tag}:sysfs inst_statistic after {sel_attr}={sel_val!r}',
               sysfs_show(oe, 'inst_statistic'), sysfs_show(ve, 'inst_statistic'))

    # No-op stores
    for attr in ('retrig_statistic', 'dump_sram', 'dump_dbg_bus'):
        res.eq(f'{tag}:sysfs {attr} noop store',
               sysfs_store(oe, attr, b'123\n'),
               sysfs_store(ve, attr, b'123\n'))

    # dump_dbg_bus with dynamic MMIO read callback verifying interleaved 12F0.00 mux writes, on a pair no divider
    # was stored on
    ve, oe = pair(mask_tbl_en=1)
    fill_ldc_banks(ve, 0x5A5A); fill_ldc_banks(oe, 0x5A5A)
    create_dev(oe, 0)
    create_dev(ve, 0)
    for e in (oe, ve):
        def _dbg_cb(env_i, va, sz):
            mux = (env_i.riu_rd16(0x12F0, 0x00) >> 12) & 7
            if va == RIU_VA + (0x12F0 << 9) + (0x54 << 2):
                env_i.wr16(va, 0xA000 | mux)
            else:
                env_i.wr16(va, 0xB000 | (mux << 4))
        e.on_mmio_read(RIU_VA + (0x12F0 << 9) + (0x54 << 2), _dbg_cb)
        e.on_mmio_read(RIU_VA + (0x12F0 << 9) + (0x55 << 2), _dbg_cb)
        e.clear_trace()
    res.eq(f'{tag}:sysfs dump_dbg_bus',
           (sysfs_show(oe, 'dump_dbg_bus'), raw_writes(oe)),
           (sysfs_show(ve, 'dump_dbg_bus'), raw_writes(ve)))

    # dump_sram: verify exact 1344 strobes and exact bytes written to /mnt/sram_dump
    for e in (oe, ve):
        e.riu_wr16(0x12F0, 0x36, 7)
        e.riu_wr16(0x12F0, 0x38, 8)
        def _sram_cb(env_i, va, sz):
            sel = env_i.riu_rd16(0x12F1, 0x41) & 0xF
            addr = env_i.riu_rd16(0x12F1, 0x42)
            if va == RIU_VA + (0x12F1 << 9) + (0x4B << 2):
                env_i.wr16(va, (sel << 12) | (addr & 0xFFF))
            else:
                env_i.wr16(va, ((sel ^ 3) << 12) | ((addr + 1) & 0xFFF))
        e.on_mmio_read(RIU_VA + (0x12F1 << 9) + (0x4B << 2), _sram_cb)
        e.on_mmio_read(RIU_VA + (0x12F1 << 9) + (0x4C << 2), _sram_cb)
        e.clear_trace()
        e.ldc['fs_opens'].clear()
        e.ldc['fs_writes'].clear()
        e.ldc['fs_closes'].clear()
    o_sr = sysfs_show(oe, 'dump_sram')
    v_sr = sysfs_show(ve, 'dump_sram')
    o_bytes = b''.join(bytes(v) for v in oe.ldc['fs_writes'].values())
    v_bytes = b''.join(bytes(v) for v in ve.ldc['fs_writes'].values())
    res.eq(f'{tag}:sysfs dump_sram ret + open path + write len',
           (o_sr, [p for p, _, _ in oe.ldc['fs_opens']], len(o_bytes), len(oe.ldc['fs_closes'])),
           (v_sr, [p for p, _, _ in ve.ldc['fs_opens']], len(v_bytes), len(ve.ldc['fs_closes'])))
    res.eq(f'{tag}:sysfs dump_sram RIU writes', raw_writes(oe), raw_writes(ve))
    res.eq(f'{tag}:sysfs dump_sram file bytes', o_bytes, v_bytes)

    # dump_sram with no file to write: the vendor goes through the whole dump on the handle it did not get and answers
    # as on success; ours answers the open's error and touches nothing.
    def dump_run(e):
        create_dev(e, 0)
        e.clear_trace()
        ret = sysfs_show(e, 'dump_sram')
        return (ret, [p for p, _, _ in e.ldc['fs_opens']], len(e.ldc['fs_write_calls']),
                len(e.ldc['fs_closes']), raw_writes(e))

    stock_ok = dump_run(make_ldc_env(vendor_ko))
    ve, oe = pair(fail_sram_open=True)
    res.decided(f'{tag}:sysfs dump_sram, open fails', 'a failed open is the answer',
                dump_run(ve), dump_run(oe), stock_ok, ((-2, ''), stock_ok[1], 0, 0, []))


    # 13. Behaviour the stock has and ours follows
    def failing(e, names, rc):
        """The kernel calls `names` from here on answer rc; what they record is kept."""
        for name in names:
            real = e.ko.h.get(name)
            if real:
                e.ko.h[name] = lambda m, a, real=real: (real(m, a), rc & 0xFFFFFFFF)[1]

    # A clock that does not start: called as the stock calls; ours gives it back at once and shows it off, the stock
    # shows it on and gates it at the take-down (an unbalanced disable).
    why = 'a clock that did not start is given back, not gated'
    for fail in ('prepare', 'enable'):
        ve, oe = pair()
        for e in (ve, oe):
            failing(e, (f'clk_{fail}', f'CamClk{fail.capitalize()}'), -5)
        (v_rc, v_ops, v_show), v_down = clk_run(ve)
        put = [op for op in v_down if op[0] == 'put']
        res.decided(f'{tag}:clk_{fail} refused at CreateDevice', why, ((v_rc, v_ops, v_show), v_down), clk_run(oe),
                    ((v_rc, v_ops, v_show), v_down),
                    ((v_rc, v_ops + put, (v_show[0], v_show[1].replace('Enable [1]', 'Enable [0]'))), []))

    ve, oe = pair()
    outs = []
    for e in (oe, ve):
        out_p = e.ko.alloc(struct.pack('<I', 0xDEAD))
        outs.append((s32(e.call('MHAL_LDC_CreateDevice', [1, out_p])), e.ko.u32(out_p)))
    res.eq(f'{tag}:CreateDevice refused clears the handle', outs[0], outs[1])

    ve, oe = pair()
    outs = []
    for e in (oe, ve):
        _, dev = create_dev(e, 0)
        create_inst(e, dev)
        create_inst(e, dev)
        out_p = e.ko.alloc(struct.pack('<I', 0xDEAD))
        full = (s32(e.call('MHAL_LDC_CreateInstance', [dev, out_p])), e.ko.u32(out_p))
        e2 = make_ldc_env(vendor_ko if e is ve else ours_ko)
        _, dev2 = create_dev(e2, 0)
        failing(e2, ('__kmalloc', 'kmem_cache_alloc', 'CamOsMemAlloc', 'CamOsMemCalloc', 'CamOsMemAllocAtomic'), 0)
        out2 = e2.ko.alloc(struct.pack('<I', 0xDEAD))
        oom = (s32(e2.call('MHAL_LDC_CreateInstance', [dev2, out2])), e2.ko.u32(out2))
        outs.append((full, oom))
    res.eq(f'{tag}:CreateInstance refused (no slot, no memory) leaves the handle', outs[0], outs[1])

    res.eq(f'{tag}:GetDevConfig id past the table before a wrong size',
           get_dev_cfg(oe, create_dev(oe, 0)[1], 8, size=8)[0], get_dev_cfg(ve, create_dev(ve, 0)[1], 8, size=8)[0])

    ve, oe = pair()
    for name, fp, script in (('error pointer', 0xFFFFF000, None),
                             ('cur below INT_MIN', None, {'seq': [-0x80000001, 100, 0]}),
                             ('end below INT_MIN', None, {'seq': [0, -0x80000001, 0]})):
        got = []
        for e in (oe, ve):
            f = fp or e.ko.alloc(bytes(16))
            if script:
                e.ldc['llseek_script'][f] = {'seq': list(script['seq'])}
            e.ldc['llseek_ops'].clear()
            got.append((s32(e.call('DRV_LDC_GetFileSize', [f])), [(o, w) for _, o, w in e.ldc['llseek_ops']]))
        res.eq(f'{tag}:GetFileSize({name})', got[0], got[1])

    # a later view's fence counts past the frame's earlier views; an interrupt with no blocks set ends no frame;
    # an output format past the table is kept as 0
    ve, oe = pair()
    shown = []
    for e in (oe, ve):
        _, dev = create_dev(e, 0)
        _, ih = create_inst(e, dev)
        e.riu_wr16(0x12F1, 0x53, 0)
        e.riu_wr16(0x12F1, 0x33, 0x0100)
        e.call('MHAL_LDC_IsrProc', [dev])
        no_blocks = sysfs_state(e)
        fences = []
        for fb, bcnt, fence in ((1, 3, 1), (1, 2, 1)):  # a later frame's count is ours to decide
            set_frame(e, ih, fb, bcnt, fence)
            e.call('MHAL_LDC_SetBlkFence', [ih, 2])
            fences.append(sysfs_state(e))
        e.call('MHAL_LDC_SetWDmaAttr', [ih, e.ko.alloc(pack_wdma(fmt=7)), 0])
        sysfs_store(e, 'inst_table_info', b'0\n')
        shown.append((no_blocks, fences, sysfs_show(e, 'inst_table_info')))
    res.eq(f'{tag}:IsrProc with no blocks, SetBlkFence across views, WDMA format 7', shown[0], shown[1])

    # the last close forgets the clock asked for at load
    params = []
    for ko in (ours_ko, vendor_ko):
        e = make_ldc_env(ko, clk_idx=3, clk_rate=384000000)
        e.call('DRV_LDC_Init_KernelModule')
        e.call('DRV_LDC_DeInit_KernelModule')
        locs = read_elf_param_locs(ko)
        params.append([struct.unpack('<i', e.ko.read(locs[n][2], 4))[0]
                       for n in ('drv_ldc_module.m_s32PreSetLdcClkIdx', 'drv_ldc_module.m_u32PreSetLdcClkRate')])
    res.eq(f'{tag}:last DeInit_KernelModule resets the preset clock', params[0], params[1])


def read_elf_param_locs(ko_path):
    """Return {param_name: (sec_name, sec_off, runtime_va)} from __param + .rel__param."""
    bounds = elf_section_bounds(ko_path)
    out = {}
    with open(ko_path, 'rb') as fp:
        elf = ELFFile(fp)
        psec = elf.get_section_by_name('__param')
        prel = elf.get_section_by_name('.rel__param')
        if not psec or not prel:
            return out
        syms = list(elf.get_section_by_name('.symtab').iter_symbols())
        by_off = {r['r_offset']: r for r in prel.iter_relocations()}
        pdata = psec.data()
        for off in range(0, len(pdata), 20):
            nadd, _, _, _, _, _, aadd = struct.unpack_from('<IIIHbBI', pdata, off)
            nsy = syms[by_off[off]['r_info_sym']]
            nsec = elf.get_section(nsy['st_shndx']).data()
            ns = nsy['st_value'] + nadd
            pname = nsec[ns:nsec.index(0, ns)].decode('latin1')
            ar = by_off[off + 16]
            asy = syms[ar['r_info_sym']]
            asec = elf.get_section(asy['st_shndx']).name
            aoff = asy['st_value'] + aadd
            out[pname] = (asec, aoff, bounds[asec][0] + aoff)
    return out


def main():
    ap = argparse.ArgumentParser(description='Compare microcam-mhal LDC block against vendor mhal.ko')
    ap.add_argument('--vendor', default=DEF_VENDOR, help='vendor mhal.ko path')
    ap.add_argument('--ours', default=DEF_OURS, help='our full mhal.ko')
    ap.add_argument('-v', '--verbose', action='store_true')
    args = ap.parse_args()
    global CLOCKS_BY_FRAMEWORK
    CLOCKS_BY_FRAMEWORK = klayout.release(args.ours) != '4.9.227'

    res = Runner(verbose=args.verbose)
    run_ldc_suite(res, args.vendor, args.ours, tag='full-ldc')

    print(f'\nSUMMARY: {res.passed} passed, {res.failed} failed')
    sys.exit(1 if res.failed else 0)


if __name__ == '__main__':
    main()

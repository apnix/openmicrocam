#!/usr/bin/env python3
"""Compare microcam-mhal's AUDIO ("bach") block against vendor mhal.ko under Unicorn.

Feeds identical calls, inputs, DT properties, padmux states, and initial RIU register
fills (banks 0x1034, 0x1502, 0x1503, 0x1504, 0x103C) to both compiled ARM Thumb-2
modules via mhal_emu.py (koload.py) and compares all 34 exported MHAL_AUDIO_* symbols:
  - Init / DeInit (DT parsing, padmux driver translation, clocks, default register tables,
    amp GPIO init, /proc/audio/{ai,ao} lifecycle, idempotency, missing DT);
  - all 9 AI devices (0..8) and all 6 AO devices (0..5): ConfigPcm, Open, Start, Pause,
    Resume, Stop, PrepareToRestart, Close, error transitions, MIU0/MIU1 addressing,
    ATOP/DMIC/I2S concurrent interactions and mutual exclusion;
  - I2S / TDM (ConfigI2sIn / ConfigI2sOut) across master/slave/TDM modes, widths, formats,
    rates, MCLKs, 4/6-wire, shared RX/TX padmux, TDM DT knobs, keep-i2s-clk, MCK refcount;
  - digital & analog gains (SetGainIn, SetGainOut + fading, SetSrcGain, SetAdcGain across
    all 22 steps, SetDmicGain at 8/16 vs 32/48 kHz), DmaSineGenIn/Out (by-value struct),
    AmpEnable (GPIO & padmux), DmaRdSwap;
  - DMA ring runtime: GetPcmIn/OutCurrDataLen, GetPcmOutStartPts, ReadDataIn & WriteDataOut
    (I16, N16 multi-slot de-interleave/interleave, refusal of 32-bit PCM, wrap-around, sub-16B remainders,
    non-frame-aligned sizes, non-blocking -2, blocking 5000 ms timeout -1 & woken wake-up,
    MIU pipe flushes);
  - deferred shared IRQ (SPI 0x4A) across all 4 engines (WR1, WR2, RD1, RD2): spurious,
    threshold -> boundary switch + semaphore wake, threshold re-arm across boundary,
    boundary -> DMA stop + PTS clear + XRUN, IsPcmIn/OutXrun recovery, IRQ while PAUSED;
  - /proc/audio/{ai,ao} byte-for-byte show output across states and write handler parsing.

usage: mhal_audio_compare.py [--vendor KO] [--ours KO] [-v]
  needs: uv run --with-requirements tools/cam/test/requirements.txt (the pinned unicorn, pyelftools).
  Exits 0 when all checks pass, 1 on any mismatch."""
import argparse
import os
import re
import struct
import sys

from elftools.elf.elffile import ELFFile
from unicorn.arm_const import UC_ARM_REG_LR

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
from mhal_emu import (  # noqa: E402
    MhalEmu, RIU_VA, riu_va, s32,
)
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402
import klayout  # noqa: E402

SYSROOT = hostconf.get('MICROCAM_SYSROOT')
DEF_VENDOR = os.path.join(SYSROOT, 'miservice/modules/4.9.227/mhal.ko')
DEF_OURS = os.path.join(REPO, 'kmods/microcam-mhal/mhal.ko')

AUDIO_BANKS = (0x1034, 0x1502, 0x1503, 0x1504, 0x103C)

PUSE_DMIC_CLK = 0x00090002
PUSE_I2S_BCK = 0x000A0001
PUSE_AMP_PWR = 0x000F0000
PUSE_MCK = 0x000F0001
PUSE_I2S_RX_BCK = 0x00110001
PUSE_I2S_TX_BCK = 0x00110004

# Engine register helpers (bank 0x1502): (ctrl0_off, side_base_off, level_off, trig_bit, bound_bit)
ENG_INFO = {
    'WR1': (0x80, 0x90, 0x9E, 0x0001, 0x0004),
    'WR2': (0xA0, 0xB0, 0xBE, 0x0001, 0x0004),
    'RD1': (0x80, 0x80, 0x8E, 0x0004, 0x0010),
    'RD2': (0xA0, 0xA0, 0xAE, 0x0004, 0x0010),
}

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
            s = str(s32(next_u32()))
        elif spec == 'u':
            s = str(next_u32())
        elif spec in ('x', 'X'):
            s = f'{next_u32():{spec}}'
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

    def eq(self, name, got, want):
        if got == want:
            self.passed += 1
            if self.verbose:
                print(f'PASS {name}')
        else:
            self.failed += 1
            g_s, w_s = repr(got), repr(want)
            if len(g_s) > 360:
                g_s = g_s[:360] + '...'
            if len(w_s) > 360:
                w_s = w_s[:360] + '...'
            print(f'FAIL {name}:\n  ours  = {g_s}\n  stock = {w_s}')


def make_audio_env(ko_path, *, dt=None, padmux_active=0, padmux_modes=None,
                   padmux_pads=None, mono_sec=100, mono_nsec=250_000_000):
    st = {
        'proc_dirs': [],      # [(name, parent, ptr)]
        'proc_files': [],     # [(name, mode, parent, fops, data, ptr)]
        'proc_fail': set(),   # names proc_create_data refuses
        'proc_removed': [],   # [(name, parent)]
        'proc_rm_lrs': [],    # caller LR of remove_proc_entry
        'seq_buf': [],
        'single_open_show': {},
        'irqs': {},           # irq -> [{'handler', 'flags', 'name', 'dev_id'}, ...]
        'irq_ops': [],        # [('req', irq, flags, name), ('free', irq, name)]
        'irq_free_lrs': [],   # caller LR of free_irq
        'gpio_reqs': [],      # [(gpio, label)]
        'gpio_dirs': [],      # [(off, val)]
        'gpio_dir_lrs': [],   # caller LR of camdriver_gpio_direction_output
        'gpio_padvals': [],   # [(pad, mode)]
        'gpio_padval_lrs': [],  # caller LR of MDrv_GPIO_PadVal_Set
        'padmux_lrs': [],     # caller LR of mdrv_padmux_*
        'miu_flushes': 0,
        'sems': {},           # sem_addr -> count
        'sem_ops': [],        # [('up',), ('wait', ms)]
        'on_wait': None,      # fn(env, sem_addr, ms) -> bool (True = woken, False = timeout)
        'mono_sec': mono_sec,
        'mono_nsec': mono_nsec,
    }
    pm_modes = dict(padmux_modes or {})
    pm_pads = dict(padmux_pads or {})
    env_ref = [None]

    def h_proc_mkdir(m, a):
        name = m.cstr(a[0]).decode('latin1') if a[0] else ''
        ptr = m.alloc(name.encode('latin1') + b'\0' + bytes(32))
        st['proc_dirs'].append((name, a[1], ptr))
        return ptr

    def h_proc_create_data(m, a):
        name = m.cstr(a[0]).decode('latin1') if a[0] else ''
        mode, parent, fops = a[1], a[2], a[3]
        data = m.stack_arg(0)
        if name in st['proc_fail']:
            return 0
        ptr = m.alloc(name.encode('latin1') + b'\0' + bytes(32))
        st['proc_files'].append((name, mode, parent, fops, data, ptr))
        return ptr

    def h_remove_proc_entry(m, a):
        name = m.cstr(a[0]).decode('latin1') if a[0] else ''
        st['proc_removed'].append((name, a[1]))
        st['proc_rm_lrs'].append(m.u.reg_read(UC_ARM_REG_LR) & ~1)
        return 0

    def h_seq_printf(m, a):
        st['seq_buf'].append(c_sprintf(m, a[1], a[2:]))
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
        s = m.cstr(a[0]).decode('latin1').strip()
        fmt = m.cstr(a[1]).decode('latin1')
        out_p = a[2]
        if fmt in ('%li', '%ld', '%d', '%i'):
            base = 0 if fmt in ('%li', '%i') else 10
            m_num = re.match(r'^([+-]?(?:0[xX][0-9a-fA-F]+|0[0-7]*|[1-9][0-9]*))', s) if base == 0 \
                else re.match(r'^([+-]?[0-9]+)', s)
            if not m_num:
                return 0
            val = int(m_num.group(1), base)
            m.write(out_p, struct.pack('<I', val & 0xFFFFFFFF))
            return 1
        return 0

    def h_req_irq(m, a):
        irq, handler, _thr, flags = a[0], a[1], a[2], a[3]
        name_p = m.stack_arg(0)
        dev_id = m.stack_arg(1)
        name = m.cstr(name_p).decode('latin1') if name_p else ''
        st['irqs'].setdefault(irq, []).append({
            'handler': handler, 'flags': flags, 'name': name, 'dev_id': dev_id,
        })
        st['irq_ops'].append(('req', irq, flags, name))
        return 0

    def h_camos_irq_req(m, a):
        irq, handler, name_p, dev_id = a[0], a[1], a[2], a[3]
        name = m.cstr(name_p).decode('latin1') if name_p else ''
        st['irqs'].setdefault(irq, []).append({
            'handler': handler, 'flags': 0x80, 'name': name, 'dev_id': dev_id,
        })
        st['irq_ops'].append(('req', irq, 0x80, name))
        return 0

    def h_free_irq(m, a):
        irq, dev_id = a[0], a[1]
        st['irq_free_lrs'].append(m.u.reg_read(UC_ARM_REG_LR) & ~1)
        lst = st['irqs'].get(irq, [])
        for i, entry in enumerate(lst):
            if entry['dev_id'] == dev_id:
                st['irq_ops'].append(('free', irq, entry['name']))
                lst.pop(i)
                break
        return 0

    def h_tsem_init(m, a):
        st['sems'][a[0]] = a[1]
        return 0

    def h_tsem_deinit(m, a):
        st['sems'].pop(a[0], None)
        return 0

    def h_spin_lock_init(m, a):
        # Reset any semaphore whose embedded raw_spinlock sits at offset 0.
        st['sems'].pop(a[0], None)
        return 0

    def h_sem_up(m, a):
        st['sems'][a[0]] = st['sems'].get(a[0], 0) + 1
        st['sem_ops'].append(('up',))
        return 0

    def h_down_timeout(m, a):
        sem_p, jiffies = a[0], a[1]
        ms = jiffies * 10  # CONFIG_HZ = 100
        st['sem_ops'].append(('wait', ms))
        if st['sems'].get(sem_p, 0) > 0:
            st['sems'][sem_p] -= 1
            return 0
        if st['on_wait'] is not None:
            if st['on_wait'](env_ref[0], sem_p, ms):
                return 0
        return (-62) & 0xFFFFFFFF  # -ETIME

    def h_camos_tsem_timed_down(m, a):
        sem_p, ms = a[0], a[1]
        st['sem_ops'].append(('wait', ms))
        if st['sems'].get(sem_p, 0) > 0:
            st['sems'][sem_p] -= 1
            return 0
        if st['on_wait'] is not None:
            if st['on_wait'](env_ref[0], sem_p, ms):
                return 0
        return 2  # CAM_OS_TIMEOUT

    def h_mono_camos(m, a):
        if a[0]:
            m.write(a[0], struct.pack('<II', st['mono_sec'], st['mono_nsec']))
        return 0

    def h_ktime_get_ts64(m, a):
        # The adjusted monotonic clock runs 7 s apart from the raw one the PTS is taken from.
        if a[0]:
            m.write(a[0], struct.pack('<qi', st['mono_sec'] + 7, st['mono_nsec']))
        return 0

    def h_raw_mono64(m, a):
        if a[0]:
            m.write(a[0], struct.pack('<qi', st['mono_sec'], st['mono_nsec']))
        return 0

    def h_miu_flush(m, a):
        st['miu_flushes'] += 1
        return 0

    def h_gpio_req(m, a):
        label = m.cstr(a[1]).decode('latin1') if a[1] else ''
        st['gpio_reqs'].append((a[0], label))
        return 0

    def h_gpio_dir_out(m, a):
        st['gpio_dirs'].append((a[1], a[2]))
        st['gpio_dir_lrs'].append(m.u.reg_read(UC_ARM_REG_LR) & ~1)
        return 0

    def h_gpio_padval(m, a):
        st['gpio_padvals'].append((a[0] & 0xFF, a[1]))
        st['gpio_padval_lrs'].append(m.u.reg_read(UC_ARM_REG_LR) & ~1)
        return 0

    def h_const_udelay(m, a):
        # ARMv7 Linux 4.9.227 udelay(n) passes n * UDELAY_MULT (0x346DC = 214748 at HZ=100).
        us = max((a[0] + 107374) // 214748, 1)
        env_ref[0].now_us += us
        env_ref[0].sleeps.append(('us', us))
        if env_ref[0].on_sleep_cb:
            env_ref[0].on_sleep_cb(env_ref[0], 'us', us)
        return 0

    def h_padmux_active(m, a):
        st['padmux_lrs'].append(m.u.reg_read(UC_ARM_REG_LR) & ~1)
        return padmux_active

    def h_padmux_getmode(m, a):
        st['padmux_lrs'].append(m.u.reg_read(UC_ARM_REG_LR) & ~1)
        return pm_modes.get(a[0], 0)

    def h_padmux_getpad(m, a):
        st['padmux_lrs'].append(m.u.reg_read(UC_ARM_REG_LR) & ~1)
        return pm_pads.get(a[0], 0xFFFF)

    extra_handlers = {
        '__emu_const_udelay': h_const_udelay,
        'proc_mkdir': h_proc_mkdir,
        'proc_create_data': h_proc_create_data,
        'remove_proc_entry': h_remove_proc_entry,
        'seq_printf': h_seq_printf,
        'single_open': h_single_open,
        'seq_read': lambda m, a: 0,
        'seq_lseek': lambda m, a: 0,
        'single_release': lambda m, a: 0,
        'arm_copy_from_user': h_copy_from_user,
        'sscanf': h_sscanf,
        'request_threaded_irq': h_req_irq,
        'free_irq': h_free_irq,
        'CamOsIrqRequest': h_camos_irq_req,
        'CamOsIrqFree': h_free_irq,
        'CamOsTsemInit': h_tsem_init,
        'CamOsTsemDeinit': h_tsem_deinit,
        'CamOsTsemUp': h_sem_up,
        'CamOsTsemTimedDown': h_camos_tsem_timed_down,
        '__raw_spin_lock_init': h_spin_lock_init,
        'up': h_sem_up,
        'down_timeout': h_down_timeout,
        'CamOsGetMonotonicTime': h_mono_camos,
        'ktime_get_ts64': h_ktime_get_ts64,
        'getrawmonotonic64': h_raw_mono64,
        'CamOsMiuPipeFlush': h_miu_flush,
        'Chip_Flush_MIU_Pipe': h_miu_flush,
        'mdrv_padmux_active': h_padmux_active,
        'mdrv_padmux_getmode': h_padmux_getmode,
        'mdrv_padmux_getpad': h_padmux_getpad,
        'CamGpioRequest': h_gpio_req,
        'camdriver_gpio_direction_output': h_gpio_dir_out,
        'MDrv_GPIO_PadVal_Set': h_gpio_padval,
    }

    env = MhalEmu(ko_path, extra_handlers=extra_handlers, dt=dt)
    env.aud = st
    env_ref[0] = env
    return env


def fill_audio_banks(env, val16):
    for bank in AUDIO_BANKS:
        for reg in range(0x80):
            env.riu_wr16(bank, reg, val16)


# On 7.3 the pin controller sets the pads from the DT's pinctrl states, never mhal: the chip-top pad registers, the
# GPIO pads and the lines taken at their DT lookup are left out of the comparison there (on 4.9 they are compared).
PADS_BY_PINCTRL = False
CHIPTOP = (0x103C * 0x200, 0x103D * 0x200)


def ours_pads(addr):
    return PADS_BY_PINCTRL and CHIPTOP[0] <= addr - RIU_VA < CHIPTOP[1]


def snap_touched_regs(ve, oe):
    addrs = sorted(a for a in ve.touched_mmio | oe.touched_mmio if not ours_pads(a))
    return (
        {a - RIU_VA: oe.rd16(a) for a in addrs},
        {a - RIU_VA: ve.rd16(a) for a in addrs},
    )


def snap_writes(env):
    return [(a - RIU_VA, sz, v) for a, sz, v in env.mmio_writes if not ours_pads(a)]


def final_words(writes):
    """The value each written word ends with: for writes whose order the hardware does not see."""
    return sorted({a: v for a, _sz, v in writes}.items())


def rate_fields_joined(writes):
    """Stock sets a writer's two rate fields (0x1502:0x02, 0x1502:0xCA) in two writes, ours in one."""
    rate = {0x2a0404, 0x2a0594}
    return [w for i, w in enumerate(writes)
            if not (w[0] in rate and i + 1 < len(writes) and writes[i + 1][0] == w[0])]


def fire_shared_irq(env, irq):
    """Run every shared handler registered on irq and return [(name, ret_s32)]."""
    results = []
    for entry in list(env.aud['irqs'].get(irq, [])):
        r = s32(env.call(entry['handler'], [irq, entry['dev_id']]))
        results.append((entry['name'], r))
    return results


def read_proc_file(env, fname):
    for name, _mode, _parent, fops, _data, _ptr in env.aud['proc_files']:
        if name == fname:
            open_fn = env.ko.u32(fops + env.layout['PROC_OPEN'])
            fake_file = env.ko.alloc(bytes(128))
            env.call(open_fn, [0, fake_file])
            show_fn, show_priv = env.aud['single_open_show'][fake_file]
            env.aud['seq_buf'].clear()
            env.call(show_fn, [0x1000, show_priv])
            return ''.join(env.aud['seq_buf'])
    raise KeyError(f'proc file {fname} not found')


def proc_write_handler(env, fname):
    for name, mode, _, fops, _, _ in env.aud['proc_files']:
        if name == fname:
            return mode, env.ko.u32(fops + env.layout['PROC_WRITE'])
    raise KeyError(f'proc file {fname} not found')


def proc_with_configured_rates(stock, rates):
    def with_rate(row):
        dev = int(row[1])
        return f'{row[0][:-1]}{rates.get(dev, 0)}'
    return re.sub(r'Dev ID       = (\d+)\nEnable       = \d+\nSampleRate   = 0',
                  with_rate, stock)


def write_proc_file(env, fname, payload):
    for name, _mode, _parent, fops, _data, _ptr in env.aud['proc_files']:
        if name == fname:
            wr_fn = env.ko.u32(fops + env.layout['PROC_WRITE'])
            buf = env.ko.alloc(payload + b'\0')
            return s32(env.call(wr_fn, [0, buf, len(payload), 0]))
    raise KeyError(f'proc file {fname} not found')


def alloc_pcm_cfg(env, *, rate=16000, width=0, ch=2, interleaved=1,
                  dma_virt=None, dma_phys=0x21000000, buf_bytes=4096,
                  period_bytes=1024, start_threshold=1024):
    if dma_virt is None:
        dma_virt = env.ko.alloc(bytes(max(buf_bytes, 64)))
    raw = struct.pack(
        '<IIHBBIQIIII',
        rate, width, ch, interleaved, 0,
        dma_virt,
        dma_phys, buf_bytes, period_bytes, start_threshold, 0,
    )
    return env.ko.alloc(raw), dma_virt


def alloc_i2s_cfg(env, *, mode=0, width=0, fmt=0, rate=16000,
                  mclk=1, four_wire=1, ch=2):
    raw = struct.pack('<IIIIIIHH', mode, width, fmt, rate, mclk, four_wire, ch, 0)
    return env.ko.alloc(raw)


def pack_sinegen(enable, freq, gain):
    return (enable & 0xFF) | ((freq & 0xFF) << 8) | ((gain & 0xFF) << 16)


def set_dma_level_units(env, eng, units):
    """Populate the RIU level counter register (bank 0x1502) for eng."""
    _, _, lvl_off, _, _ = ENG_INFO[eng]
    env.riu_wr16(0x1502, lvl_off >> 1, units & 0xFFFF)


def set_dma_irq_flags(env, eng, trig=False, bound=False):
    """Set the DMA interrupt status bits (bank 0x1502:80 or A0) for eng."""
    ctrl0_off, _, _, tbit, bbit = ENG_INFO[eng]
    cur = env.riu_rd16(0x1502, ctrl0_off >> 1)
    cur &= ~(tbit | bbit)
    if trig:
        cur |= tbit
    if bound:
        cur |= bbit
    env.riu_wr16(0x1502, ctrl0_off >> 1, cur)


def stock_call_result(env, sym, args):
    try:
        return s32(env.call(sym, args))
    except RuntimeError as exc:
        fault = re.search(r'\((UC_ERR_[A-Z_]+)\)', str(exc))
        if fault is None:
            raise
        return fault[1]


def run_audio_suite(res, vendor_ko, ours_ko, *, tag='audio',
                    ksym_override=None, on_ours_env=None, called_syms=None):
    """Compare all 34 exported AUDIO functions between vendor_ko and ours_ko."""
    global PADS_BY_PINCTRL
    PADS_BY_PINCTRL = klayout.release(ours_ko) != '4.9.227'

    def ocall(env, sym, args=()):
        if called_syms is not None:
            called_syms.add(sym)
        target = ksym_override[sym] if ksym_override is not None else sym
        return env.call(target, args)

    def vcall(env, sym, args=()):
        return env.call(sym, args)

    def pair(**kw):
        ve = make_audio_env(vendor_ko, **kw)
        oe = make_audio_env(ours_ko, **kw)
        if on_ours_env is not None:
            on_ours_env(oe)
        return ve, oe

    def init_pair(fill=0x0000, **kw):
        ve, oe = pair(**kw)
        if fill is not None:
            fill_audio_banks(ve, fill)
            fill_audio_banks(oe, fill)
        vcall(ve, 'MHAL_AUDIO_Init', [0])
        ocall(oe, 'MHAL_AUDIO_Init', [0])
        ve.clear_trace()
        oe.clear_trace()
        ve.touched_mmio.clear()
        oe.touched_mmio.clear()
        return ve, oe

    def compare_capture_close(label, actual, stock, dev):
        adc1 = riu_va(0x1034, 0x16 >> 1) - RIU_VA
        o_rc, o_regs, o_sleeps = actual
        v_rc, v_regs, v_sleeps = stock
        off = 0x25 if dev == 3 else 0x1a5
        res.eq(f'{tag}:AUDIO 6 stock {label}: ADC1 still on',
               v_regs[adc1] & off, 0)
        expected = {**v_regs, adc1: v_regs[adc1] | off}
        res.eq(f'{tag}:AUDIO 6 decided {label}: last capture closes',
               (o_rc, o_regs, o_sleeps), (v_rc, expected, v_sleeps))

    # 1. MHAL_AUDIO_Init & MHAL_AUDIO_DeInit across fills, DT variants, padmux active
    for fill in (0x0000, 0xFFFF):
        ve, oe = pair()
        fill_audio_banks(ve, fill)
        fill_audio_banks(oe, fill)
        ve.clear_trace(); oe.clear_trace()
        ve.touched_mmio.clear(); oe.touched_mmio.clear()
        or_ = s32(ocall(oe, 'MHAL_AUDIO_Init', [0]))
        vr = s32(vcall(ve, 'MHAL_AUDIO_Init', [0]))
        res.eq(f'{tag}:Init fill={fill:#x} ret', or_, vr)
        o_regs, v_regs = snap_touched_regs(ve, oe)
        res.eq(f'{tag}:Init fill={fill:#x} final regs', o_regs, v_regs)
        res.eq(f'{tag}:Init fill={fill:#x} sleeps', oe.sleeps, ve.sleeps)
        res.eq(f'{tag}:AUDIO 5 Init keeps the enabled clock reference',
               [*oe.clk_ops, ('put', 'CLK_bach', 0)], ve.clk_ops)
        res.eq(f'{tag}:Init fill={fill:#x} proc files',
               [(n, m) for n, m, *_ in oe.aud['proc_files']],
               [(n, m) for n, m, *_ in ve.aud['proc_files']])
        # Repeat Init is a no-op
        ve.clear_trace(); oe.clear_trace()
        res.eq(f'{tag}:Init repeat fill={fill:#x}',
               (s32(ocall(oe, 'MHAL_AUDIO_Init', [0])), snap_writes(oe), oe.clk_ops),
               (s32(vcall(ve, 'MHAL_AUDIO_Init', [0])), snap_writes(ve), ve.clk_ops))
        # AUDIO 5: same proc removal, but the clock reference ends at DeInit.
        ve.clear_trace(); oe.clear_trace()
        res.eq(f'{tag}:DeInit idle fill={fill:#x}',
               (s32(ocall(oe, 'MHAL_AUDIO_DeInit')),
                [n for n, _ in oe.aud['proc_removed']], snap_writes(oe)),
               (s32(vcall(ve, 'MHAL_AUDIO_DeInit')),
                [n for n, _ in ve.aud['proc_removed']], snap_writes(ve)))
        res.eq(f'{tag}:AUDIO 5 stock idle DeInit leaves clock enabled', ve.clk_ops, [])
        res.eq(f'{tag}:AUDIO 5 decided idle DeInit releases clock', oe.clk_ops,
               [('disable', 'CLK_bach', 0), ('unprepare', 'CLK_bach', 0),
                ('put', 'CLK_bach', 0)])
        ve.clear_trace(); oe.clear_trace()
        res.eq(f'{tag}:DeInit repeat fill={fill:#x}',
               (s32(ocall(oe, 'MHAL_AUDIO_DeInit')), oe.clk_ops, snap_writes(oe)),
               (s32(vcall(ve, 'MHAL_AUDIO_DeInit')), ve.clk_ops, snap_writes(ve)))
        # Re-Init after DeInit runs full init again
        ve.clear_trace(); oe.clear_trace()
        res.eq(f'{tag}:Re-Init after DeInit fill={fill:#x}',
               (s32(ocall(oe, 'MHAL_AUDIO_Init', [0])), len(oe.mmio_writes) > 0),
               (s32(vcall(ve, 'MHAL_AUDIO_Init', [0])), len(ve.mmio_writes) > 0))

    # Init with missing DT node
    ve, oe = pair(dt={'sstar,audio': None})
    or_ = s32(ocall(oe, 'MHAL_AUDIO_Init', [0]))
    vr = s32(vcall(ve, 'MHAL_AUDIO_Init', [0]))
    o_regs, v_regs = snap_touched_regs(ve, oe)
    res.eq(f'{tag}:Init missing DT', (or_, o_regs, oe.clk_ops), (vr, v_regs, ve.clk_ops))

    # The /proc files' fops name no owner module, as stock's (no relocation against
    # __this_module there); a refused file takes back only what was made (a defect fixed),
    # where stock keeps the directory for DeInit.
    ve, oe = init_pair()
    res.eq(f'{tag}:proc fops owner',
           [oe.ko.u32(fops) for _n, _m, _p, fops, _d, _x in oe.aud['proc_files']],
           [ve.ko.u32(fops) for _n, _m, _p, fops, _d, _x in ve.aud['proc_files']])
    for fail, ours_removed, stock_removed in (('ai', ['audio'], []), ('ao', ['ai', 'audio'], ['ai'])):
        ve, oe = pair()
        ve.aud['proc_fail'].add(fail); oe.aud['proc_fail'].add(fail)
        res.eq(f'{tag}:proc {fail} refused: Init',
               s32(ocall(oe, 'MHAL_AUDIO_Init', [0])), s32(vcall(ve, 'MHAL_AUDIO_Init', [0])))
        res.eq(f'{tag}:proc {fail} refused: ours removes what it made',
               [n for n, _ in oe.aud['proc_removed']], ours_removed)
        res.eq(f'{tag}:proc {fail} refused: stock',
               [n for n, _ in ve.aud['proc_removed']], stock_removed)
        oe.aud['proc_removed'].clear()
        ocall(oe, 'MHAL_AUDIO_DeInit')
        res.eq(f'{tag}:proc {fail} refused: DeInit removes nothing more',
               [n for n, _ in oe.aud['proc_removed']], [])

    # Init with full DT properties + amp-gpio (padmux_active=0)
    full_dt = {
        'sstar,audio': {
            'status': 'ok', 'interrupts': [0x4A], 'clocks': ['CLK_bach'],
            'amp-gpio': [12, 1, 13, 0],
            'adc23-mode': [2],
            'dmic-bck-mode-8k': [5], 'dmic-bck-mode-16k': [10],
            'dmic-bck-mode-32k': [15], 'dmic-bck-mode-48k': [16],
            'i2s-rx-padmux': [3], 'i2s-tx-padmux': [1],
            'i2smck-padmux': [1], 'digmic-padmux': [2],
            'i2s-trx-shared-padmux': [0], 'keep-i2s-clk': [1],
            'i2s-rx-tdm-ws-pgm': [1], 'i2s-rx-tdm-ws-width': [5],
            'i2s-rx-tdm-ws-inv': [1], 'i2s-rx-tdm-ch-swap': [1, 1],
            'i2s-tx-tdm-ws-pgm': [1], 'i2s-tx-tdm-ws-width': [7],
            'i2s-tx-tdm-ws-inv': [1], 'i2s-tx-tdm-ch-swap': [0, 1],
            'i2s-tx-tdm-active-slot': [0x5A],
        }
    }
    ve, oe = pair(dt=full_dt)
    fill_audio_banks(ve, 0xFFFF); fill_audio_banks(oe, 0xFFFF)
    ve.clear_trace(); oe.clear_trace()
    ve.touched_mmio.clear(); oe.touched_mmio.clear()
    or_ = s32(ocall(oe, 'MHAL_AUDIO_Init', [0]))
    vr = s32(vcall(ve, 'MHAL_AUDIO_Init', [0]))
    o_regs, v_regs = snap_touched_regs(ve, oe)
    res.eq(f'{tag}:Init full DT',
           (or_, o_regs, oe.aud['gpio_dirs']) + (() if PADS_BY_PINCTRL else (oe.aud['gpio_reqs'], oe.aud['gpio_padvals'])),
           (vr, v_regs, ve.aud['gpio_dirs']) + (() if PADS_BY_PINCTRL else (ve.aud['gpio_reqs'], ve.aud['gpio_padvals'])))

    # Init with padmux_active=1 (all 5 uses translated: valid, boundary, and OOB)
    for label, pm_modes, pm_pads in (
        ('valid_low', {
            PUSE_DMIC_CLK: 151, PUSE_I2S_BCK: 170, PUSE_MCK: 162,
            PUSE_I2S_RX_BCK: 176, PUSE_I2S_TX_BCK: 185, PUSE_AMP_PWR: 0,
        }, {PUSE_AMP_PWR: 42}),
        ('valid_high', {
            PUSE_DMIC_CLK: 158, PUSE_I2S_BCK: 175, PUSE_MCK: 169,
            PUSE_I2S_RX_BCK: 184, PUSE_I2S_TX_BCK: 192, PUSE_AMP_PWR: 0,
        }, {PUSE_AMP_PWR: 0xFFFF}),
        ('oob_modes', {
            PUSE_DMIC_CLK: 99, PUSE_I2S_BCK: 200, PUSE_MCK: 161,
            PUSE_I2S_RX_BCK: 185, PUSE_I2S_TX_BCK: 193,
        }, {}),
    ):
        if PADS_BY_PINCTRL:     # 7.3 has no padmux table: the DT's pinctrl states and lines
            break
        ve, oe = pair(dt=full_dt, padmux_active=1,
                      padmux_modes=pm_modes, padmux_pads=pm_pads)
        fill_audio_banks(ve, 0xFFFF); fill_audio_banks(oe, 0xFFFF)
        ve.clear_trace(); oe.clear_trace()
        ve.touched_mmio.clear(); oe.touched_mmio.clear()
        or_ = s32(ocall(oe, 'MHAL_AUDIO_Init', [0]))
        vr = s32(vcall(ve, 'MHAL_AUDIO_Init', [0]))
        o_regs, v_regs = snap_touched_regs(ve, oe)
        res.eq(f'{tag}:Init padmux_{label}',
               (or_, o_regs, oe.aud['gpio_dirs'], oe.aud['gpio_padvals']),
               (vr, v_regs, ve.aud['gpio_dirs'], ve.aud['gpio_padvals']))

    # 2. MHAL_AUDIO_AmpEnable & MHAL_AUDIO_DmaRdSwap
    for pm_act in (0,) if PADS_BY_PINCTRL else (0, 1):
        ve, oe = init_pair(dt=full_dt, padmux_active=pm_act,
                           padmux_pads={PUSE_AMP_PWR: 55})
        for en in (0, 1):
            for ch in (-1, 0, 1, 2):
                ve.aud['gpio_dirs'].clear(); oe.aud['gpio_dirs'].clear()
                ve.aud['gpio_padvals'].clear(); oe.aud['gpio_padvals'].clear()
                or_ = s32(ocall(oe, 'MHAL_AUDIO_AmpEnable', [en, ch]))
                vr = s32(vcall(ve, 'MHAL_AUDIO_AmpEnable', [en, ch]))
                res.eq(f'{tag}:AmpEnable pm={pm_act} en={en} ch={ch}',
                       (or_, oe.aud['gpio_dirs'], oe.aud['gpio_padvals']),
                       (vr, ve.aud['gpio_dirs'], ve.aud['gpio_padvals']))

    ve, oe = init_pair(fill=0xFFFF)
    for sel in (0, 1, 2, 255):
        ve.clear_trace(); oe.clear_trace()
        or_ = s32(ocall(oe, 'MHAL_AUDIO_DmaRdSwap', [sel]))
        vr = s32(vcall(ve, 'MHAL_AUDIO_DmaRdSwap', [sel]))
        res.eq(f'{tag}:DmaRdSwap({sel})',
               (or_, snap_writes(oe)), (vr, snap_writes(ve)))

    # 3. MHAL_AUDIO_DmaSineGenIn & MHAL_AUDIO_DmaSineGenOut (by-value 3-byte struct)
    ve, oe = init_pair(fill=0xFFFF)
    for dev in (0, 4, 8, 9):
        for en, freq, gain in ((1, 5, 3), (0, 15, -1), (1, 25, 14)):
            ve.clear_trace(); oe.clear_trace()
            for e in (ve, oe):
                for reg in (0xea, 0xec):
                    e.riu_wr16(0x1502, reg >> 1, 0xffff)
                e.clear_trace()
            arg = pack_sinegen(en, freq, gain)
            or_ = s32(ocall(oe, 'MHAL_AUDIO_DmaSineGenIn', [dev, arg]))
            vr = s32(vcall(ve, 'MHAL_AUDIO_DmaSineGenIn', [dev, arg]))
            name = f'DmaSineGenIn dev={dev} ({en},{freq},{gain})'
            v_writes = snap_writes(ve)
            if dev < 9:
                res.eq(f'{tag}:AUDIO 7 stock direction bit {name}',
                       [val & 0x1000 for _, _, val in v_writes[2:]], [0, 0, 0])
                expected = [(addr, size, val | (0x1000 if idx >= 2 else 0))
                            for idx, (addr, size, val) in enumerate(v_writes)]
                # The generator's word is written once: its end value is compared.
                res.eq(f'{tag}:AUDIO 7 decided writer direction {name}',
                       (or_, final_words(snap_writes(oe))), (vr, final_words(expected)))
            else:
                res.eq(f'{tag}:{name}', (or_, snap_writes(oe)), (vr, v_writes))
    for dev in (0, 1, 5, 6):
        for en, freq, gain in ((1, 9, 7), (0, 0, 0), (1, 18, -2)):
            ve.clear_trace(); oe.clear_trace()
            for e in (ve, oe):
                for reg in (0xea, 0xec):
                    e.riu_wr16(0x1502, reg >> 1, 0xffff)
                e.clear_trace()
            arg = pack_sinegen(en, freq, gain)
            or_ = s32(ocall(oe, 'MHAL_AUDIO_DmaSineGenOut', [dev, arg]))
            vr = s32(vcall(ve, 'MHAL_AUDIO_DmaSineGenOut', [dev, arg]))
            res.eq(f'{tag}:DmaSineGenOut dev={dev} ({en},{freq},{gain})',
                   (or_, final_words(snap_writes(oe))), (vr, final_words(snap_writes(ve))))

    # 4. All 9 AI devices (0..8 + invalid 9): ConfigPcmIn + full lifecycle + proc
    ai_valid_ch = {
        0: (1, 2), 1: (1, 2, 4), 2: (2, 4, 8), 3: (1, 2),
        4: (1, 2), 5: (4,), 6: (1, 2, 4), 7: (2, 4, 8), 8: (8,),
    }
    for dev in range(10):
        chs = ai_valid_ch.get(dev, (2,))
        ve, oe = init_pair(fill=0x0000, dt=full_dt)
        for ch in chs:
            for rate in (8000, 16000, 32000, 48000):
                ve.clear_trace(); oe.clear_trace()
                ve.touched_mmio.clear(); oe.touched_mmio.clear()
                vc, _ = alloc_pcm_cfg(ve, rate=rate, ch=ch,
                                      dma_phys=0x82000000 if rate == 48000 else 0x21000000)
                oc, _ = alloc_pcm_cfg(oe, rate=rate, ch=ch,
                                      dma_phys=0x82000000 if rate == 48000 else 0x21000000)
                or_ = s32(ocall(oe, 'MHAL_AUDIO_ConfigPcmIn', [dev, oc]))
                vr = s32(vcall(ve, 'MHAL_AUDIO_ConfigPcmIn', [dev, vc]))
                o_regs, v_regs = snap_touched_regs(ve, oe)
                res.eq(f'{tag}:AI{dev} ConfigPcmIn ch={ch} r={rate}',
                       (or_, o_regs), (vr, v_regs))
        if dev >= 9:
            # Invalid dev lifecycle returns -1
            for fn in ('MHAL_AUDIO_OpenPcmIn', 'MHAL_AUDIO_StartPcmIn',
                       'MHAL_AUDIO_StopPcmIn', 'MHAL_AUDIO_PrepareToRestartPcmIn',
                       'MHAL_AUDIO_ClosePcmIn'):
                res.eq(f'{tag}:AI{dev} invalid {fn}',
                       s32(ocall(oe, fn, [dev])), s32(vcall(ve, fn, [dev])))
            continue
        # Lifecycle: Open -> Start -> Stop -> Start(fail) -> PrepareToRestart -> Start -> Stop -> Close
        for step_fn in (
            'MHAL_AUDIO_OpenPcmIn', 'MHAL_AUDIO_StartPcmIn',
            'MHAL_AUDIO_StopPcmIn', 'MHAL_AUDIO_StartPcmIn',
            'MHAL_AUDIO_PrepareToRestartPcmIn', 'MHAL_AUDIO_StartPcmIn',
            'MHAL_AUDIO_StopPcmIn', 'MHAL_AUDIO_ClosePcmIn',
        ):
            ve.clear_trace(); oe.clear_trace()
            ve.touched_mmio.clear(); oe.touched_mmio.clear()
            ve.aud['irq_ops'].clear(); oe.aud['irq_ops'].clear()
            or_ = s32(ocall(oe, step_fn, [dev]))
            vr = s32(vcall(ve, step_fn, [dev]))
            o_regs, v_regs = snap_touched_regs(ve, oe)
            if step_fn == 'MHAL_AUDIO_ClosePcmIn' and dev in (0, 3, 4, 5, 8):
                compare_capture_close(f'AI{dev}', (or_, o_regs, oe.sleeps),
                                      (vr, v_regs, ve.sleeps), dev)
                o_regs.pop(riu_va(0x1034, 0x16 >> 1) - RIU_VA)
                v_regs.pop(riu_va(0x1034, 0x16 >> 1) - RIU_VA)
            res.eq(f'{tag}:AI{dev} {step_fn}',
                   (or_, o_regs, oe.sleeps, oe.aud['irq_ops'],
                    read_proc_file(oe, 'ai')),
                   (vr, v_regs, ve.sleeps, ve.aud['irq_ops'],
                    proc_with_configured_rates(read_proc_file(ve, 'ai'), {dev: 48000})))

    # AI ConfigPcmIn error cases (bad rate, bad width, bad ch, bad phys/size, OOB dmic-bck-mode)
    for label, dev, kw in (
        ('bad_rate_11k', 0, {'rate': 11000, 'ch': 2}),
        ('bad_rate_96k', 0, {'rate': 96000, 'ch': 2}),
        ('bad_width_1', 0, {'width': 1, 'ch': 2}),
        ('bad_ch_3', 0, {'ch': 3}),
        ('bad_ch_4_on_ai0', 0, {'ch': 4}),
        ('bad_ch_2_on_ai5', 5, {'ch': 2}),
        ('bad_ch_4_on_ai8', 8, {'ch': 4}),
        ('unaligned_phys', 0, {'dma_phys': 0x21000004, 'ch': 2}),
        ('unaligned_size', 0, {'buf_bytes': 4100, 'ch': 2}),
        ('oversized_buf', 0, {'buf_bytes': 0x100000, 'ch': 2}),
        ('dmic_oob_bck', 1, {'rate': 16000, 'ch': 2}),
    ):
        ve, oe = init_pair(dt={'sstar,audio': {
            'dmic-bck-mode-8k': [9], 'dmic-bck-mode-16k': [9],
            'dmic-bck-mode-32k': [9], 'dmic-bck-mode-48k': [9],
        }})
        vc, _ = alloc_pcm_cfg(ve, **kw)
        oc, _ = alloc_pcm_cfg(oe, **kw)
        or_ = s32(ocall(oe, 'MHAL_AUDIO_ConfigPcmIn', [dev, oc]))
        vr = s32(vcall(ve, 'MHAL_AUDIO_ConfigPcmIn', [dev, vc]))
        o_regs, v_regs = snap_touched_regs(ve, oe)
        if label in ('bad_width_1', 'bad_ch_3'):
            res.eq(f'{tag}:ConfigPcmIn err_{label}', (or_, o_regs), (vr, v_regs))
        else:
            res.eq(f'{tag}:AUDIO 4 stock ConfigPcmIn {label}',
                   (vr, bool(snap_writes(ve))), (-1, True))
            res.eq(f'{tag}:AUDIO 4 decided ConfigPcmIn {label}',
                   (or_, snap_writes(oe)), (-1, []))

    # 5. All 6 AO devices (0..5 + invalid 6): ConfigPcmOut + full lifecycle + Pause/Resume + proc
    ao_rates = (8000, 11000, 12000, 16000, 22000, 24000, 32000, 44000, 48000)
    for dev in range(7):
        ve, oe = init_pair(fill=0x0000, dt=full_dt)
        if dev < 6:
            # Test all 9 rates on dev 0, subset on 1..5
            rates = ao_rates if dev == 0 else (8000, 22000, 48000)
            for ch in (1, 2):
                for rate in rates:
                    ve.clear_trace(); oe.clear_trace()
                    ve.touched_mmio.clear(); oe.touched_mmio.clear()
                    vc, _ = alloc_pcm_cfg(ve, rate=rate, ch=ch,
                                          dma_phys=0x82000000 if rate == 48000 else 0x22000000)
                    oc, _ = alloc_pcm_cfg(oe, rate=rate, ch=ch,
                                          dma_phys=0x82000000 if rate == 48000 else 0x22000000)
                    or_ = s32(ocall(oe, 'MHAL_AUDIO_ConfigPcmOut', [dev, oc]))
                    vr = s32(vcall(ve, 'MHAL_AUDIO_ConfigPcmOut', [dev, vc]))
                    o_regs, v_regs = snap_touched_regs(ve, oe)
                    res.eq(f'{tag}:AO{dev} ConfigPcmOut ch={ch} r={rate}',
                           (or_, o_regs), (vr, v_regs))
            for step_fn in (
                'MHAL_AUDIO_OpenPcmOut', 'MHAL_AUDIO_StartPcmOut',
                'MHAL_AUDIO_PausePcmOut', 'MHAL_AUDIO_ResumePcmOut',
                'MHAL_AUDIO_StopPcmOut', 'MHAL_AUDIO_StartPcmOut',
                'MHAL_AUDIO_PrepareToRestartPcmOut', 'MHAL_AUDIO_StartPcmOut',
                'MHAL_AUDIO_StopPcmOut', 'MHAL_AUDIO_ClosePcmOut',
            ):
                ve.clear_trace(); oe.clear_trace()
                ve.touched_mmio.clear(); oe.touched_mmio.clear()
                ve.aud['irq_ops'].clear(); oe.aud['irq_ops'].clear()
                ve.aud['gpio_dirs'].clear(); oe.aud['gpio_dirs'].clear()
                or_ = s32(ocall(oe, step_fn, [dev]))
                vr = s32(vcall(ve, step_fn, [dev]))
                o_regs, v_regs = snap_touched_regs(ve, oe)
                res.eq(f'{tag}:AO{dev} {step_fn}',
                       (or_, o_regs, oe.sleeps, oe.aud['irq_ops'],
                        oe.aud['gpio_dirs'], read_proc_file(oe, 'ao')),
                       (vr, v_regs, ve.sleeps, ve.aud['irq_ops'],
                        ve.aud['gpio_dirs'],
                        proc_with_configured_rates(read_proc_file(ve, 'ao'), {dev: rates[-1]})))
        else:
            vc, _ = alloc_pcm_cfg(ve); oc, _ = alloc_pcm_cfg(oe)
            res.eq(f'{tag}:AO6 invalid ConfigPcmOut',
                   s32(ocall(oe, 'MHAL_AUDIO_ConfigPcmOut', [dev, oc])),
                   s32(vcall(ve, 'MHAL_AUDIO_ConfigPcmOut', [dev, vc])))
            for fn in ('MHAL_AUDIO_OpenPcmOut', 'MHAL_AUDIO_StartPcmOut',
                       'MHAL_AUDIO_PausePcmOut', 'MHAL_AUDIO_ResumePcmOut',
                       'MHAL_AUDIO_StopPcmOut', 'MHAL_AUDIO_PrepareToRestartPcmOut',
                       'MHAL_AUDIO_ClosePcmOut'):
                res.eq(f'{tag}:AO6 invalid {fn}',
                       s32(ocall(oe, fn, [dev])), s32(vcall(ve, fn, [dev])))

    # AO ConfigPcmOut width=2 (returns 3), bad rate/ch/phys/size
    ve, oe = init_pair()
    for label, kw in (
        ('width_2_ret3', {'width': 2, 'ch': 2}),
        ('bad_rate_96k', {'rate': 96000, 'ch': 2}),
        ('bad_ch_4', {'ch': 4}),
        ('unaligned_phys', {'dma_phys': 0x22000008}),
        ('unaligned_size', {'buf_bytes': 4098}),
        ('oversized_buf', {'buf_bytes': 0x100000}),
    ):
        ve.clear_trace(); oe.clear_trace()
        ve.touched_mmio.clear(); oe.touched_mmio.clear()
        vc, _ = alloc_pcm_cfg(ve, **kw)
        oc, _ = alloc_pcm_cfg(oe, **kw)
        or_ = s32(ocall(oe, 'MHAL_AUDIO_ConfigPcmOut', [0, oc]))
        vr = s32(vcall(ve, 'MHAL_AUDIO_ConfigPcmOut', [0, vc]))
        if label in ('width_2_ret3', 'bad_ch_4'):
            o_regs, v_regs = snap_touched_regs(ve, oe)
            res.eq(f'{tag}:ConfigPcmOut {label}',
                   (or_, o_regs, read_proc_file(oe, 'ao')),
                   (vr, v_regs,
                    proc_with_configured_rates(read_proc_file(ve, 'ao'),
                                               {0: 16000} if label == 'bad_ch_4' else {})))
        else:
            stock_rc = 0 if label == 'bad_rate_96k' else -1
            res.eq(f'{tag}:AUDIO 4 stock ConfigPcmOut {label}',
                   (vr, bool(snap_writes(ve))), (stock_rc, True))
            res.eq(f'{tag}:AUDIO 4 decided ConfigPcmOut {label}',
                   (or_, snap_writes(oe)), (-1, []))

    # AUDIO 3: stock consumes 32-bit playback without filling the ring.
    for interleaved in (0, 1):
        ve, oe = init_pair()
        vc, vring = alloc_pcm_cfg(ve, width=1, interleaved=interleaved)
        oc, _ = alloc_pcm_cfg(oe, width=1, interleaved=interleaved)
        res.eq(f'{tag}:AUDIO 3 stock config/open/start interleaved={interleaved}', (
            s32(vcall(ve, 'MHAL_AUDIO_ConfigPcmOut', [0, vc])),
            s32(vcall(ve, 'MHAL_AUDIO_OpenPcmOut', [0])),
            s32(vcall(ve, 'MHAL_AUDIO_StartPcmOut', [0])),
        ), (0, 0, 0))
        before = ve.ko.read(vring, 32)
        src = ve.ko.alloc(bytes(range(1, 33)))
        set_dma_level_units(ve, 'RD1', 0)
        res.eq(f'{tag}:AUDIO 3 stock drops samples interleaved={interleaved}',
               (s32(vcall(ve, 'MHAL_AUDIO_WriteDataOut', [0, src, 32, 0])),
                ve.ko.read(vring, 32)), (32, before))
        res.eq(f'{tag}:AUDIO 3 decided refusal interleaved={interleaved}',
               (s32(ocall(oe, 'MHAL_AUDIO_ConfigPcmOut', [0, oc])), snap_writes(oe)),
               (-1, []))

    # 6. Concurrent ATOP / DMIC interactions & mutual exclusion
    # 6a. AI0 + AO0 shared PD_VI/PD_VREF
    ve, oe = init_pair(dt=full_dt)
    for e, fn in ((ve, vcall), (oe, ocall)):
        c0, _ = alloc_pcm_cfg(e); fn(e, 'MHAL_AUDIO_ConfigPcmIn', [0, c0])
        c1, _ = alloc_pcm_cfg(e); fn(e, 'MHAL_AUDIO_ConfigPcmOut', [0, c1])
    for step, fn, arg in (
        ('open_ai0', 'MHAL_AUDIO_OpenPcmIn', 0),
        ('open_ao0', 'MHAL_AUDIO_OpenPcmOut', 0),
        ('close_ai0', 'MHAL_AUDIO_ClosePcmIn', 0),
        ('close_ao0', 'MHAL_AUDIO_ClosePcmOut', 0),
    ):
        ve.clear_trace(); oe.clear_trace()
        ve.touched_mmio.clear(); oe.touched_mmio.clear()
        or_ = s32(ocall(oe, fn, [arg]))
        vr = s32(vcall(ve, fn, [arg]))
        o_regs, v_regs = snap_touched_regs(ve, oe)
        if step == 'close_ai0':
            compare_capture_close(step, (or_, o_regs, oe.sleeps),
                                  (vr, v_regs, ve.sleeps), 0)
        else:
            res.eq(f'{tag}:ATOP AI0+AO0 {step}', (or_, o_regs, oe.sleeps), (vr, v_regs, ve.sleeps))

    # 6b. AI0 + AI4 (both MICIN), AI4 + AI3 (MICIN vs LINEIN exclusion), AO2 + AO3 (both DAC), AI1 + AI6 (both DMIC)
    for label, seq in (
        ('mic_pair_ai0_ai4', [
            ('cfg_in', 0), ('cfg_in', 4),
            ('open_in', 0), ('open_in', 4),
            ('close_in', 0), ('close_in', 4),
        ]),
        ('mic_vs_linein_ai4_ai3', [
            ('cfg_in', 4), ('cfg_in', 3),
            ('open_in', 4), ('open_in', 3),
            ('close_in', 4),
        ]),
        ('same_dma_ai0_ai1', [
            ('cfg_in', 0), ('cfg_in', 1),
            ('open_in', 0), ('open_in', 1),
            ('close_in', 0),
        ]),
        ('dac_pair_ao2_ao3', [
            ('cfg_out', 2), ('cfg_out', 3),
            ('open_out', 2), ('open_out', 3),
            ('close_out', 2), ('close_out', 3),
        ]),
        ('dmic_pair_ai1_ai6', [
            ('cfg_in', 1), ('cfg_in', 6),
            ('open_in', 1), ('open_in', 6),
            ('close_in', 1), ('close_in', 6),
        ]),
    ):
        ve, oe = init_pair(dt=full_dt)
        fn_map = {
            'open_in': 'MHAL_AUDIO_OpenPcmIn', 'close_in': 'MHAL_AUDIO_ClosePcmIn',
            'open_out': 'MHAL_AUDIO_OpenPcmOut', 'close_out': 'MHAL_AUDIO_ClosePcmOut',
        }
        for op, dev in seq:
            ve.clear_trace(); oe.clear_trace()
            ve.touched_mmio.clear(); oe.touched_mmio.clear()
            if op == 'cfg_in':
                vc, _ = alloc_pcm_cfg(ve); oc, _ = alloc_pcm_cfg(oe)
                or_ = s32(ocall(oe, 'MHAL_AUDIO_ConfigPcmIn', [dev, oc]))
                vr = s32(vcall(ve, 'MHAL_AUDIO_ConfigPcmIn', [dev, vc]))
            elif op == 'cfg_out':
                vc, _ = alloc_pcm_cfg(ve); oc, _ = alloc_pcm_cfg(oe)
                or_ = s32(ocall(oe, 'MHAL_AUDIO_ConfigPcmOut', [dev, oc]))
                vr = s32(vcall(ve, 'MHAL_AUDIO_ConfigPcmOut', [dev, vc]))
            else:
                or_ = s32(ocall(oe, fn_map[op], [dev]))
                vr = s32(vcall(ve, fn_map[op], [dev]))
            rejected = ((label == 'mic_vs_linein_ai4_ai3' and dev == 3) or
                        (label == 'same_dma_ai0_ai1' and dev == 1))
            if op.startswith('close') and label in ('mic_pair_ai0_ai4', 'dac_pair_ao2_ao3'):
                mic = label == 'mic_pair_ai0_ai4'
                first = dev in (0, 2)
                power_bits = 0x01a5 if mic else 0x0652
                def powered_off(e):
                    return e.riu_rd16(0x1034, 0x06 >> 1) & power_bits
                res.eq(f'{tag}:AUDIO 6 stock {label} {dev}',
                       (vr, powered_off(ve), ve.sleeps),
                       (0, power_bits, [('ms', 150)] if first and not mic else []))
                res.eq(f'{tag}:AUDIO 6 decided {label} {dev}',
                       (or_, powered_off(oe), oe.sleeps),
                       (0, 0 if first else power_bits, [('ms', 150)] if not first and not mic else []))
                if mic:
                    res.eq(f'{tag}:AUDIO 6 shared MICIN ADC1 and preamp {dev}',
                           (ve.riu_rd16(0x1034, 0x16 >> 1) & power_bits,
                            oe.riu_rd16(0x1034, 0x16 >> 1) & power_bits),
                           (0, 0 if first else power_bits))
            elif op == 'close_in' and dev in (0, 3, 4) and label != 'dmic_pair_ai1_ai6':
                o_regs, v_regs = snap_touched_regs(ve, oe)
                compare_capture_close(label, (or_, o_regs, oe.sleeps),
                                      (vr, v_regs, ve.sleeps), dev)
            elif op == 'open_in' and rejected:
                res.eq(f'{tag}:AUDIO 4 stock {label}',
                       (vr, bool(snap_writes(ve))), (-1, True))
                res.eq(f'{tag}:AUDIO 4 decided {label}',
                       (or_, snap_writes(oe), oe.sleeps), (-1, [], []))
                if label == 'mic_vs_linein_ai4_ai3':
                    res.eq(f'{tag}:AUDIO 4 stock leaves LINEIN IRQ installed',
                           len(ve.aud['irqs'][0x4a]), 2)
                    res.eq(f'{tag}:AUDIO 4 MICIN still owns the only IRQ',
                           len(oe.aud['irqs'][0x4a]), 1)
            else:
                o_regs, v_regs = snap_touched_regs(ve, oe)
                res.eq(f'{tag}:{label} {op}({dev})',
                       (or_, o_regs, oe.sleeps), (vr, v_regs, ve.sleeps))
        if label == 'mic_vs_linein_ai4_ai3':
            res.eq(f'{tag}:AUDIO 4 retry LINEIN after MICIN closes',
                   (s32(ocall(oe, 'MHAL_AUDIO_OpenPcmIn', [3])),
                    s32(ocall(oe, 'MHAL_AUDIO_ClosePcmIn', [3]))), (0, 0))

    for suffix, dev in (('In', 1), ('Out', 4)):
        sym = f'MHAL_AUDIO_OpenPcm{suffix}'
        for refuse_irq in (False, True):
            ve, oe = init_pair()
            irq_handlers = []
            if refuse_irq:
                for e, fn in ((ve, vcall), (oe, ocall)):
                    cfg, _ = alloc_pcm_cfg(e)
                    fn(e, f'MHAL_AUDIO_ConfigPcm{suffix}', [dev, cfg])
                    irq_handlers.append(e.ko.h['request_threaded_irq'])
                    e.ko.h['request_threaded_irq'] = lambda m, a: -16
                    e.clear_trace()
            res.eq(f'{tag}:AUDIO 4 stock {suffix} open, IRQ refused={refuse_irq}',
                   (s32(vcall(ve, sym, [dev])), bool(snap_writes(ve))), (-1, True))
            res.eq(f'{tag}:AUDIO 4 decided {suffix} open, IRQ refused={refuse_irq}',
                   (s32(ocall(oe, sym, [dev])), snap_writes(oe),
                    bool(any(oe.aud['irqs'].values()))), (-1, [], False))
            if refuse_irq:
                oe.ko.h['request_threaded_irq'] = irq_handlers[1]
                res.eq(f'{tag}:AUDIO 4 {suffix} retry after IRQ refusal',
                       s32(ocall(oe, sym, [dev])), 0)

    ve, oe = init_pair(dt=full_dt)
    for e, fn in ((ve, vcall), (oe, ocall)):
        for suffix, dev in (('In', 0), ('In', 6), ('Out', 0), ('Out', 5)):
            cfg, _ = alloc_pcm_cfg(e)
            res.eq(f'{tag}:AUDIO 5 configure and start {suffix}{dev}', (
                s32(fn(e, f'MHAL_AUDIO_ConfigPcm{suffix}', [dev, cfg])),
                s32(fn(e, f'MHAL_AUDIO_OpenPcm{suffix}', [dev])),
                s32(fn(e, f'MHAL_AUDIO_StartPcm{suffix}', [dev])),
            ), (0, 0, 0))
        e.clear_trace()
        e.aud['irq_ops'].clear()
        e.aud['gpio_dirs'].clear()

    def active_dma(env):
        return [bool(env.riu_rd16(0x1502, (side + 2) >> 1) & 0x8000)
                for _, side, *_ in ENG_INFO.values()]

    res.eq(f'{tag}:AUDIO 5 stock active DeInit leaves routes running',
           (s32(vcall(ve, 'MHAL_AUDIO_DeInit')), len(ve.aud['irqs'][0x4a]),
            active_dma(ve), snap_writes(ve), ve.clk_ops, ve.aud['gpio_dirs']),
           (0, 4, [True] * 4, [], [], []))
    res.eq(f'{tag}:AUDIO 5 decided active DeInit stops routes',
           (s32(ocall(oe, 'MHAL_AUDIO_DeInit')), oe.aud['irqs'][0x4a], active_dma(oe),
            oe.riu_rd16(0x1034, 0x06 >> 1) & 0x1e77,
            oe.riu_rd16(0x1502, 0xf0 >> 1) & 0x8000, oe.aud['gpio_dirs'], oe.clk_ops),
           (0, [], [False] * 4, 0x1e77, 0, [(12, 0), (13, 1)],
            [('disable', 'CLK_bach', 0), ('unprepare', 'CLK_bach', 0),
             ('put', 'CLK_bach', 0)]))

    # AUDIO 7: the register's physical source selection is unverified.
    ve, oe = init_pair(dt=full_dt)
    for e, fn in ((ve, vcall), (oe, ocall)):
        cfg, _ = alloc_pcm_cfg(e)
        fn(e, 'MHAL_AUDIO_ConfigPcmIn', [1, cfg])
    for sym in ('MHAL_AUDIO_OpenPcmIn', 'MHAL_AUDIO_ClosePcmIn'):
        for e in (ve, oe):
            e.riu_wr16(0x1504, 0x04 >> 1, 0xffff)
        vr = s32(vcall(ve, sym, [1]))
        or_ = s32(ocall(oe, sym, [1]))
        res.eq(f'{tag}:AUDIO 7 DMIC SEL_RECORD_SRC matches stock {sym}',
               (or_, oe.riu_rd16(0x1504, 0x04 >> 1)),
               (vr, ve.riu_rd16(0x1504, 0x04 >> 1)))

    # 7. I2S / TDM (ConfigI2sIn / ConfigI2sOut) + shared padmux + keep-i2s-clk + MCK refcount
    ve, oe = init_pair(dt=full_dt)
    for dev in (2, 7, 0, 9):
        for mode in (0, 1, 2, 3, 4):
            for width, fmt, rate, mclk, ch in (
                (0, 0, 16000, 1, 2),
                (1, 1, 48000, 6, 8),
                (0, 0, 8000, 0, 4),
            ):
                if dev in (0, 9) and (mode != 0 or width != 0):
                    continue
                ve.clear_trace(); oe.clear_trace()
                ve.touched_mmio.clear(); oe.touched_mmio.clear()
                vc = alloc_i2s_cfg(ve, mode=mode, width=width, fmt=fmt, rate=rate, mclk=mclk, ch=ch)
                oc = alloc_i2s_cfg(oe, mode=mode, width=width, fmt=fmt, rate=rate, mclk=mclk, ch=ch)
                or_ = s32(ocall(oe, 'MHAL_AUDIO_ConfigI2sIn', [dev, oc]))
                vr = s32(vcall(ve, 'MHAL_AUDIO_ConfigI2sIn', [dev, vc]))
                o_regs, v_regs = snap_touched_regs(ve, oe)
                if mode >= 4:
                    label = f'd={dev} m={mode} ch={ch}'
                    res.eq(f'{tag}:AUDIO 9 stock reuses RX mode {label}',
                           (vr, bool(snap_writes(ve))), (0, True))
                    res.eq(f'{tag}:AUDIO 9 decided invalid RX mode {label}',
                           (or_, snap_writes(oe)), (-1, []))
                else:
                    res.eq(f'{tag}:ConfigI2sIn d={dev} m={mode} w={width} f={fmt} r={rate} mc={mclk} ch={ch}',
                           (or_, o_regs), (vr, v_regs))
    # ConfigI2sOut across devs, modes, mclks, 4/6-wire, and invalid params
    for dev in (1, 0, 6):
        for mode, w, fmt, rate, mclk, fw, ch in (
            (0, 0, 0, 8000, 0, 1, 2),
            (1, 1, 1, 16000, 2, 0, 2),
            (2, 0, 0, 32000, 3, 1, 4),
            (3, 1, 1, 48000, 4, 0, 8),
            (4, 0, 0, 48000, 5, 1, 2),
            (0, 0, 0, 48000, 6, 1, 2),
            # Error cases
            (0, 2, 0, 16000, 1, 1, 2),
            (0, 0, 2, 16000, 1, 1, 2),
            (0, 0, 0, 12000, 1, 1, 2),
            (0, 0, 0, 16000, 7, 1, 2),
            (0, 0, 0, 16000, 1, 1, 1),
        ):
            if dev != 1 and (mode != 0 or w != 0 or fmt != 0 or mclk != 0):
                continue
            ve.clear_trace(); oe.clear_trace()
            ve.touched_mmio.clear(); oe.touched_mmio.clear()
            vc = alloc_i2s_cfg(ve, mode=mode, width=w, fmt=fmt, rate=rate, mclk=mclk, four_wire=fw, ch=ch)
            oc = alloc_i2s_cfg(oe, mode=mode, width=w, fmt=fmt, rate=rate, mclk=mclk, four_wire=fw, ch=ch)
            or_ = s32(ocall(oe, 'MHAL_AUDIO_ConfigI2sOut', [dev, oc]))
            vr = s32(vcall(ve, 'MHAL_AUDIO_ConfigI2sOut', [dev, vc]))
            o_regs, v_regs = snap_touched_regs(ve, oe)
            res.eq(f'{tag}:ConfigI2sOut d={dev} m={mode} w={w} f={fmt} r={rate} mc={mclk} fw={fw} ch={ch}',
                   (or_, o_regs), (vr, v_regs))

    ve, oe = init_pair()
    for ch in (0, 1):
        reg = 0x60 >> 1  # DEC1 DPGA CFG1
        initial = 0x2803
        for e in (ve, oe):
            e.riu_wr16(0x1502, reg, initial)
        ve.call('HalAudDpgaSetGainOffset', [4, -1, ch])
        oe.call('src_gain_set_offset', [-1, ch])
        stock_word = ve.riu_rd16(0x1502, reg)
        if ch == 0:
            res.eq(f'{tag}:AUDIO 9 stock negative left DPGA offset spills',
                   stock_word, 0x3fc3)
            res.eq(f'{tag}:AUDIO 9 decided negative left DPGA offset stays in field',
                   oe.riu_rd16(0x1502, reg), (stock_word & ~0xf800) | (initial & 0xf800))
        else:
            res.eq(f'{tag}:AUDIO 9 negative right DPGA offset matches stock',
                   oe.riu_rd16(0x1502, reg), stock_word)

    # Shared RX/TX padmux rejects 6-wire TX & keep-i2s-clk=0 vs 1 with AI2 + AO1 MCK refcount
    for shared, keep_clk in ((1, 0), (0, 0), (0, 1)):
        dt_i2s = {
            'sstar,audio': {
                'i2s-rx-padmux': [2], 'i2s-tx-padmux': [3],
                'i2smck-padmux': [2],
                'i2s-trx-shared-padmux': [shared],
                'keep-i2s-clk': [keep_clk],
            }
        }
        ve, oe = init_pair(fill=0xFFFF, dt=dt_i2s)
        # Check 6-wire TX (rejected when shared=1)
        vc = alloc_i2s_cfg(ve, mode=0, four_wire=0, mclk=1)
        oc = alloc_i2s_cfg(oe, mode=0, four_wire=0, mclk=1)
        res.eq(f'{tag}:I2s shared={shared} 6wire TX',
               s32(ocall(oe, 'MHAL_AUDIO_ConfigI2sOut', [1, oc])),
               s32(vcall(ve, 'MHAL_AUDIO_ConfigI2sOut', [1, vc])))
        # Configure 4-wire on AI2 + AO1, open both, close AI2 (MCK stays on), close AO1
        for e, fn in ((ve, vcall), (oe, ocall)):
            c_in, _ = alloc_pcm_cfg(e, rate=16000, ch=2)
            c_out, _ = alloc_pcm_cfg(e, rate=16000, ch=2)
            fn(e, 'MHAL_AUDIO_ConfigPcmIn', [2, c_in])
            fn(e, 'MHAL_AUDIO_ConfigPcmOut', [1, c_out])
            fn(e, 'MHAL_AUDIO_ConfigI2sIn', [2, alloc_i2s_cfg(e, mclk=1, four_wire=1)])
            fn(e, 'MHAL_AUDIO_ConfigI2sOut', [1, alloc_i2s_cfg(e, mclk=5, four_wire=1)])
        for step, fn, arg in (
            ('open_ai2', 'MHAL_AUDIO_OpenPcmIn', 2),
            ('open_ao1', 'MHAL_AUDIO_OpenPcmOut', 1),
            ('close_ai2', 'MHAL_AUDIO_ClosePcmIn', 2),
            ('close_ao1', 'MHAL_AUDIO_ClosePcmOut', 1),
        ):
            ve.clear_trace(); oe.clear_trace()
            ve.touched_mmio.clear(); oe.touched_mmio.clear()
            or_ = s32(ocall(oe, fn, [arg]))
            vr = s32(vcall(ve, fn, [arg]))
            o_regs, v_regs = snap_touched_regs(ve, oe)
            res.eq(f'{tag}:I2s sh={shared} keep={keep_clk} {step}',
                   (or_, o_regs, snap_writes(oe)), (vr, v_regs, rate_fields_joined(snap_writes(ve))))

    # 8. All Gain APIs: SetGainIn, SetGainOut, SetSrcGain, SetAdcGain, SetDmicGain
    def gain_effects(oe, ve, ch):
        # A channel other than 0 or 1 changes no register: stock writes a word back as it
        # is, ours writes nothing, so the words either side wrote are compared there.
        # Stages are set one after another: the words' end values are compared.
        if ch in (0, 1):
            return final_words(snap_writes(oe)), final_words(snap_writes(ve))
        addrs = sorted({w[0] for e in (oe, ve) for w in snap_writes(e)})
        return tuple([(a, e.rd16(a + RIU_VA)) for a in addrs] for e in (oe, ve))

    ve, oe = init_pair(fill=0x0000)
    for dev in range(10):
        for db in (-70, -64, -63, -10, 0, 12, 34, 40):
            for ch in (-1, 0, 1, 2):
                if dev not in (0, 5, 9) and db not in (-64, 0, 34):
                    continue
                ve.clear_trace(); oe.clear_trace()
                or_ = s32(ocall(oe, 'MHAL_AUDIO_SetGainIn', [dev, db, ch]))
                vr = s32(vcall(ve, 'MHAL_AUDIO_SetGainIn', [dev, db, ch]))
                res.eq(f'{tag}:SetGainIn d={dev} db={db} ch={ch}',
                       *zip((or_, vr), gain_effects(oe, ve, ch)))

    for dev in range(7):
        for db, fade, ch in (
            (-70, 0, 0), (-64, 1, 1), (-15, 5, 0), (0, 8, 1), (34, 99, 0),
            (40, 0, -1), (0, 0, 2),
        ):
            if dev not in (0, 1, 2, 6) and (fade not in (0, 1) or ch not in (0, 1)):
                continue
            ve.clear_trace(); oe.clear_trace()
            or_ = s32(ocall(oe, 'MHAL_AUDIO_SetGainOut', [dev, db, ch, fade]))
            vr = s32(vcall(ve, 'MHAL_AUDIO_SetGainOut', [dev, db, ch, fade]))
            res.eq(f'{tag}:SetGainOut d={dev} db={db} ch={ch} f={fade}',
                   *zip((or_, vr), gain_effects(oe, ve, ch)))

    # As stock, the gain is taken as s8 before its clamp, the fading as u8.
    for sym, args in (
        ('MHAL_AUDIO_SetGainIn', [0, 300, 0]), ('MHAL_AUDIO_SetGainIn', [0, -200, 0]),
        ('MHAL_AUDIO_SetGainIn', [5, -129, 1]), ('MHAL_AUDIO_SetSrcGain', [0, 300, 1]),
        ('MHAL_AUDIO_SetGainOut', [0, 290, 0, 256]), ('MHAL_AUDIO_SetGainOut', [2, -10, 1, 257]),
    ):
        ve.clear_trace(); oe.clear_trace()
        res.eq(f'{tag}:{sym} narrowed {args}',
               (s32(ocall(oe, sym, args)), final_words(snap_writes(oe))),
               (s32(vcall(ve, sym, args)), final_words(snap_writes(ve))))

    for dev in range(7):
        for db, ch in ((-64, 0), (0, 1), (20, 2)):
            ve.clear_trace(); oe.clear_trace()
            or_ = s32(ocall(oe, 'MHAL_AUDIO_SetSrcGain', [dev, db, ch]))
            vr = s32(vcall(ve, 'MHAL_AUDIO_SetSrcGain', [dev, db, ch]))
            res.eq(f'{tag}:SetSrcGain d={dev} db={db} ch={ch}',
                   *zip((or_, vr), gain_effects(oe, ve, ch)))

    # SetAdcGain: all 22 indices on AMIC (dev 0), LINEIN (dev 3), AMIC23 (dev 4), 4CH (dev 5), dev 8, DMIC (dev 1)
    for dev in (0, 3, 4, 5, 8, 1, 9):
        idxs = range(-1, 23) if dev in (0, 3) else (0, 7, 10, 12, 21, 22)
        chs = (0, 1, 2, 3, 4) if dev == 5 else (-1, 0, 1, 2)
        for idx in idxs:
            for ch in chs:
                if dev in (0, 3) and idx not in (-1, 0, 21, 22) and ch not in (0, 1):
                    continue
                ve.clear_trace(); oe.clear_trace()
                or_ = s32(ocall(oe, 'MHAL_AUDIO_SetAdcGain', [dev, idx, ch]))
                vr = s32(vcall(ve, 'MHAL_AUDIO_SetAdcGain', [dev, idx, ch]))
                res.eq(f'{tag}:SetAdcGain d={dev} idx={idx} ch={ch}',
                       (or_, snap_writes(oe)), (vr, snap_writes(ve)))

    # SetDmicGain at 16 kHz and 48 kHz (+1 shift at 32/48 kHz)
    for rate in (16000, 48000):
        ve, oe = init_pair(dt=full_dt)
        for e, fn in ((ve, vcall), (oe, ocall)):
            c, _ = alloc_pcm_cfg(e, rate=rate, ch=4)
            fn(e, 'MHAL_AUDIO_ConfigPcmIn', [1, c])
        for dev in (1, 6, 8, 0, 9):
            for g in (-1, 0, 2, 4, 5):
                for ch in (-1, 0, 1, 2, 3, 4):
                    if dev in (6, 8, 0, 9) and (g not in (2, 5) or ch not in (0, 3)):
                        continue
                    ve.clear_trace(); oe.clear_trace()
                    or_ = s32(ocall(oe, 'MHAL_AUDIO_SetDmicGain', [dev, g, ch]))
                    vr = s32(vcall(ve, 'MHAL_AUDIO_SetDmicGain', [dev, g, ch]))
                    res.eq(f'{tag}:SetDmicGain r={rate} d={dev} g={g} ch={ch}',
                           (or_, snap_writes(oe)), (vr, snap_writes(ve)))

    # 9. DMA ring runtime: CurrDataLen, StartPts, ReadDataIn, WriteDataOut, blocking, wrap, N16
    # 9a. GetPcmInCurrDataLen & GetPcmOutCurrDataLen
    ve, oe = init_pair()
    vp_len, op_len = ve.ko.alloc(bytes(4)), oe.ko.alloc(bytes(4))
    for dev, eng in ((0, 'WR1'), (4, 'WR2')):
        for e, fn in ((ve, vcall), (oe, ocall)):
            c, _ = alloc_pcm_cfg(e); fn(e, 'MHAL_AUDIO_ConfigPcmIn', [dev, c])
            fn(e, 'MHAL_AUDIO_OpenPcmIn', [dev])
        for u in range(10):
            set_dma_level_units(ve, eng, u)
            set_dma_level_units(oe, eng, u)
            or_ = s32(ocall(oe, 'MHAL_AUDIO_GetPcmInCurrDataLen', [dev, op_len]))
            vr = s32(vcall(ve, 'MHAL_AUDIO_GetPcmInCurrDataLen', [dev, vp_len]))
            res.eq(f'{tag}:GetPcmInCurrDataLen d={dev} u={u}',
                   (or_, oe.ko.u32(op_len)), (vr, ve.ko.u32(vp_len)))
    for dev, eng in ((0, 'RD1'), (1, 'RD2')):
        for e, fn in ((ve, vcall), (oe, ocall)):
            c, _ = alloc_pcm_cfg(e); fn(e, 'MHAL_AUDIO_ConfigPcmOut', [dev, c])
            fn(e, 'MHAL_AUDIO_OpenPcmOut', [dev])
        for u in range(10):
            set_dma_level_units(ve, eng, u)
            set_dma_level_units(oe, eng, u)
            or_ = s32(ocall(oe, 'MHAL_AUDIO_GetPcmOutCurrDataLen', [dev, op_len]))
            vr = s32(vcall(ve, 'MHAL_AUDIO_GetPcmOutCurrDataLen', [dev, vp_len]))
            res.eq(f'{tag}:AUDIO 7 reader level d={dev} u={u}',
                   (or_, oe.ko.u32(op_len)), (vr, ve.ko.u32(vp_len)))
    # Invalid devs for CurrDataLen
    res.eq(f'{tag}:GetPcmInCurrDataLen(9)',
           s32(ocall(oe, 'MHAL_AUDIO_GetPcmInCurrDataLen', [9, op_len])),
           s32(vcall(ve, 'MHAL_AUDIO_GetPcmInCurrDataLen', [9, vp_len])))
    res.eq(f'{tag}:GetPcmOutCurrDataLen(6)',
           s32(ocall(oe, 'MHAL_AUDIO_GetPcmOutCurrDataLen', [6, op_len])),
           s32(vcall(ve, 'MHAL_AUDIO_GetPcmOutCurrDataLen', [6, vp_len])))

    # 9b. GetPcmOutStartPts lifecycle (before Start, after Start, Pause/Resume, Stop, invalid dev)
    ve, oe = init_pair(mono_sec=1234, mono_nsec=567_890_000)
    vp_pts, op_pts = ve.ko.alloc(bytes(8)), oe.ko.alloc(bytes(8))
    for e, fn in ((ve, vcall), (oe, ocall)):
        c, _ = alloc_pcm_cfg(e); fn(e, 'MHAL_AUDIO_ConfigPcmOut', [0, c])
        fn(e, 'MHAL_AUDIO_OpenPcmOut', [0])
    for step, fn in (
        ('before_start', None),
        ('after_start', 'MHAL_AUDIO_StartPcmOut'),
        ('after_pause', 'MHAL_AUDIO_PausePcmOut'),
        ('after_resume', 'MHAL_AUDIO_ResumePcmOut'),
        ('after_stop', 'MHAL_AUDIO_StopPcmOut'),
    ):
        if fn:
            vcall(ve, fn, [0]); ocall(oe, fn, [0])
        vr = s32(vcall(ve, 'MHAL_AUDIO_GetPcmOutStartPts', [0, vp_pts]))
        or_ = s32(ocall(oe, 'MHAL_AUDIO_GetPcmOutStartPts', [0, op_pts]))
        v_pts = struct.unpack('<Q', ve.ko.read(vp_pts, 8))[0]
        o_pts = struct.unpack('<Q', oe.ko.read(op_pts, 8))[0]
        res.eq(f'{tag}:GetPcmOutStartPts {step}', (or_, o_pts), (vr, v_pts))
    res.eq(f'{tag}:GetPcmOutStartPts invalid dev 6',
           s32(ocall(oe, 'MHAL_AUDIO_GetPcmOutStartPts', [6, op_pts])),
           s32(vcall(ve, 'MHAL_AUDIO_GetPcmOutStartPts', [6, vp_pts])))

    def without_pts_latch(writes):
        # Stock latches the capture level a second time for a PTS its ReadDataIn drops; ours
        # latches it once: stock's second set / clear pair of bit 12 is left out.
        pairs = [i for i in range(len(writes) - 1)
                 if writes[i][0] == writes[i + 1][0] and writes[i][2] & 0x1000
                 and writes[i][2] ^ writes[i + 1][2] == 0x1000]
        if len(pairs) >= 2 and pairs[1] == pairs[0] + 2:
            return writes[:pairs[1]] + writes[pairs[1] + 2:]
        return writes

    # 9c. ReadDataIn: I16 (normal, sub-16B remainder, wrap, non-aligned, partial nonblock -2, empty)
    ring_sz = 256
    ring_pat = bytes((i * 37 + 11) & 0xFF for i in range(ring_sz))
    for label, dev, ch, inter in (
        ('I16_ai0_ch2', 0, 2, 1),
        ('I16_ai0_ch1', 0, 1, 1),
        ('N16_ai0_ch2_4slot', 0, 2, 0),
        ('N16_ai0_ch1_2slot', 0, 1, 0),
        ('N16_ai2_ch4_4slot', 2, 4, 0),
        ('N16_ai8_ch8_8slot', 8, 8, 0),
    ):
        ve, oe = init_pair(dt=full_dt)
        eng = 'WR2' if dev == 8 else 'WR1'
        vc, vbuf = alloc_pcm_cfg(ve, ch=ch, interleaved=inter,
                                 buf_bytes=ring_sz, period_bytes=64)
        oc, obuf = alloc_pcm_cfg(oe, ch=ch, interleaved=inter,
                                 buf_bytes=ring_sz, period_bytes=64)
        for e, fn, cfg_p in ((ve, vcall, vc), (oe, ocall, oc)):
            fn(e, 'MHAL_AUDIO_ConfigPcmIn', [dev, cfg_p])
            fn(e, 'MHAL_AUDIO_OpenPcmIn', [dev])
            fn(e, 'MHAL_AUDIO_StartPcmIn', [dev])
        # Fill DMA rings after Open (Open/Prepare zeros the ring!)
        ve.ko.write(vbuf, ring_pat)
        oe.ko.write(obuf, ring_pat)

        # Read sequence including small remainder, wrap around 256 B, non-frame-aligned, < frame
        # Note: WR1/WR2 level_bytes = (units - 4) * 16; units=14 -> 160 B available.
        for rstep, units, req_bytes in (
            ('sub_frame', 14, 1),
            ('small_rem', 14, 24),
            ('more_rem', 14, 40),
            ('non_aligned', 14, 51),
            ('wrap1', 14, 96),
            ('wrap2', 14, 96),
            ('empty_nonblock', 4, 32),
            ('partial_nonblock', 6, 64),  # 32 B avail, asks 64 B -> copies 32 B then -2
        ):
            set_dma_level_units(ve, eng, units)
            set_dma_level_units(oe, eng, units)
            vout = ve.ko.alloc(b'\xCC' * max(req_bytes, 16))
            oout = oe.ko.alloc(b'\xCC' * max(req_bytes, 16))
            ve.clear_trace(); oe.clear_trace()
            ve.aud['miu_flushes'] = 0; oe.aud['miu_flushes'] = 0
            vr = s32(vcall(ve, 'MHAL_AUDIO_ReadDataIn', [dev, vout, req_bytes, 0]))
            or_ = s32(ocall(oe, 'MHAL_AUDIO_ReadDataIn', [dev, oout, req_bytes, 0]))
            res.eq(f'{tag}:ReadDataIn {label} {rstep}',
                   (or_, oe.ko.read(oout, max(req_bytes, 16)),
                    oe.aud['miu_flushes'], snap_writes(oe)),
                   (vr, ve.ko.read(vout, max(req_bytes, 16)),
                    ve.aud['miu_flushes'], without_pts_latch(snap_writes(ve))))

    # 9d. ReadDataIn blocking (timeout 5000 ms -> -1; woken -> succeeds; woken with less than a
    # period free -> sleeps again, as stock)
    for woken in (False, True, 'short'):
        ve, oe = init_pair()
        vc, vbuf = alloc_pcm_cfg(ve, ch=2, interleaved=1, buf_bytes=256, period_bytes=64)
        oc, obuf = alloc_pcm_cfg(oe, ch=2, interleaved=1, buf_bytes=256, period_bytes=64)
        for e, fn, cfg_p, b in ((ve, vcall, vc, vbuf), (oe, ocall, oc, obuf)):
            fn(e, 'MHAL_AUDIO_ConfigPcmIn', [0, cfg_p])
            fn(e, 'MHAL_AUDIO_OpenPcmIn', [0])
            fn(e, 'MHAL_AUDIO_StartPcmIn', [0])
            e.ko.write(b, ring_pat)
            set_dma_level_units(e, 'WR1', 4)  # 0 B available

        def make_wake(do_wake):
            # 6 units: 32 B, less than the 64 B period; 12 units: 128 B
            levels = {False: [], True: [12], 'short': [6, 12]}[do_wake]
            def cb(env, _sem, _ms):
                if levels:
                    set_dma_level_units(env, 'WR1', levels.pop(0))
                    return True
                return False
            return cb

        ve.aud['on_wait'] = make_wake(woken)
        oe.aud['on_wait'] = make_wake(woken)
        ve.aud['sem_ops'].clear(); oe.aud['sem_ops'].clear()
        vout, oout = ve.ko.alloc(b'\xAA' * 64), oe.ko.alloc(b'\xAA' * 64)
        vr = s32(vcall(ve, 'MHAL_AUDIO_ReadDataIn', [0, vout, 64, 1]))
        or_ = s32(ocall(oe, 'MHAL_AUDIO_ReadDataIn', [0, oout, 64, 1]))
        res.eq(f'{tag}:ReadDataIn block woken={woken}',
               (or_, oe.ko.read(oout, 64), oe.aud['sem_ops']),
               (vr, ve.ko.read(vout, 64), ve.aud['sem_ops']))

    # 9e. WriteDataOut: I16, N16, wrap, remainder, non-aligned, partial nonblock, blocking
    src_pat = bytes((i * 53 + 7) & 0xFF for i in range(256))
    for label, width, ch, inter in (
        ('I16_ch2', 0, 2, 1),
        ('I16_ch1', 0, 1, 1),
        ('N16_ch2', 0, 2, 0),
    ):
        ve, oe = init_pair()
        vc, vbuf = alloc_pcm_cfg(ve, width=width, ch=ch, interleaved=inter,
                                 buf_bytes=256, period_bytes=64)
        oc, obuf = alloc_pcm_cfg(oe, width=width, ch=ch, interleaved=inter,
                                 buf_bytes=256, period_bytes=64)
        for e, fn, cfg_p in ((ve, vcall, vc), (oe, ocall, oc)):
            fn(e, 'MHAL_AUDIO_ConfigPcmOut', [0, cfg_p])
            fn(e, 'MHAL_AUDIO_OpenPcmOut', [0])
            fn(e, 'MHAL_AUDIO_StartPcmOut', [0])
        vsrc, osrc = ve.ko.alloc(src_pat), oe.ko.alloc(src_pat)
        for wstep, units, req_bytes in (
            ('sub_frame', 0, 1),
            ('small_rem', 0, 20),
            ('rem_near_full', 15, 32),   # 16 B HW free - 4 B rem = 12 B free, partial -> -2
            ('more_rem', 0, 44),
            ('non_aligned', 0, 51),
            ('wrap1', 0, 112),
            ('wrap2', 0, 96),
            # Flush pending_rem back to 0 before setting HW level = 256 (stock underflows buf - lvl - rem)
            ('flush_rem', 0, 2 if (width == 0 and ch == 1) else (8 if width == 1 else 4)),
            ('full_nonblock', 16, 32),   # 256 B full, rem=0 -> 0 space -> -2
            ('partial_nonblock', 14, 64),  # 32 B space, writes 32 B then -2
        ):
            set_dma_level_units(ve, 'RD1', units)
            set_dma_level_units(oe, 'RD1', units)
            ve.clear_trace(); oe.clear_trace()
            ve.aud['miu_flushes'] = 0; oe.aud['miu_flushes'] = 0
            vr = s32(vcall(ve, 'MHAL_AUDIO_WriteDataOut', [0, vsrc, req_bytes, 0]))
            or_ = s32(ocall(oe, 'MHAL_AUDIO_WriteDataOut', [0, osrc, req_bytes, 0]))
            res.eq(f'{tag}:WriteDataOut {label} {wstep}',
                   (or_, oe.ko.read(obuf, 256),
                    oe.aud['miu_flushes'], snap_writes(oe)),
                   (vr, ve.ko.read(vbuf, 256),
                    ve.aud['miu_flushes'], snap_writes(ve)))

    # WriteDataOut blocking (timeout 5000 ms -> -1; woken -> succeeds)
    for woken in (False, True):
        ve, oe = init_pair()
        vc, vbuf = alloc_pcm_cfg(ve, ch=2, interleaved=1, buf_bytes=256, period_bytes=64)
        oc, obuf = alloc_pcm_cfg(oe, ch=2, interleaved=1, buf_bytes=256, period_bytes=64)
        for e, fn, cfg_p in ((ve, vcall, vc), (oe, ocall, oc)):
            fn(e, 'MHAL_AUDIO_ConfigPcmOut', [0, cfg_p])
            fn(e, 'MHAL_AUDIO_OpenPcmOut', [0])
            fn(e, 'MHAL_AUDIO_StartPcmOut', [0])
            set_dma_level_units(e, 'RD1', 16)  # 0 B space

        def make_wake_wr(do_wake):
            def cb(env, _sem, _ms):
                if do_wake:
                    set_dma_level_units(env, 'RD1', 0)  # 256 B space
                    return True
                return False
            return cb

        ve.aud['on_wait'] = make_wake_wr(woken)
        oe.aud['on_wait'] = make_wake_wr(woken)
        ve.aud['sem_ops'].clear(); oe.aud['sem_ops'].clear()
        vsrc, osrc = ve.ko.alloc(src_pat[:64]), oe.ko.alloc(src_pat[:64])
        vr = s32(vcall(ve, 'MHAL_AUDIO_WriteDataOut', [0, vsrc, 64, 1]))
        or_ = s32(ocall(oe, 'MHAL_AUDIO_WriteDataOut', [0, osrc, 64, 1]))
        res.eq(f'{tag}:WriteDataOut block woken={woken}',
               (or_, oe.ko.read(obuf, 256), oe.aud['sem_ops']),
               (vr, ve.ko.read(vbuf, 256), ve.aud['sem_ops']))

    # 10. Deferred IRQ state machine across all 4 engines (WR1=AI0, WR2=AI4, RD1=AO0, RD2=AO1)
    for eng, is_in, dev in (
        ('WR1', True, 0), ('WR2', True, 4), ('RD1', False, 0), ('RD2', False, 1),
    ):
        ve, oe = init_pair(mono_sec=500, mono_nsec=123_000)
        vc, vbuf = alloc_pcm_cfg(ve, ch=2, interleaved=1, buf_bytes=256, period_bytes=64)
        oc, obuf = alloc_pcm_cfg(oe, ch=2, interleaved=1, buf_bytes=256, period_bytes=64)
        for e, fn, cfg_p in ((ve, vcall, vc), (oe, ocall, oc)):
            if is_in:
                fn(e, 'MHAL_AUDIO_ConfigPcmIn', [dev, cfg_p])
                fn(e, 'MHAL_AUDIO_OpenPcmIn', [dev])
                fn(e, 'MHAL_AUDIO_StartPcmIn', [dev])
            else:
                fn(e, 'MHAL_AUDIO_ConfigPcmOut', [dev, cfg_p])
                fn(e, 'MHAL_AUDIO_OpenPcmOut', [dev])
                fn(e, 'MHAL_AUDIO_StartPcmOut', [dev])

        # 10a. Spurious IRQ (no flags set) -> IRQ_NONE
        set_dma_irq_flags(ve, eng, trig=False, bound=False)
        set_dma_irq_flags(oe, eng, trig=False, bound=False)
        ve.clear_trace(); oe.clear_trace()
        res.eq(f'{tag}:IRQ {eng} spurious',
               (fire_shared_irq(oe, 0x4A), snap_writes(oe)),
               (fire_shared_irq(ve, 0x4A), snap_writes(ve)))

        # 10b. Threshold IRQ -> switches to boundary IRQ + up(&sem)
        set_dma_irq_flags(ve, eng, trig=True, bound=False)
        set_dma_irq_flags(oe, eng, trig=True, bound=False)
        ve.clear_trace(); oe.clear_trace()
        ve.aud['sem_ops'].clear(); oe.aud['sem_ops'].clear()
        res.eq(f'{tag}:IRQ {eng} threshold',
               (fire_shared_irq(oe, 0x4A), oe.aud['sem_ops'], snap_writes(oe)),
               (fire_shared_irq(ve, 0x4A), ve.aud['sem_ops'], snap_writes(ve)))

        # 10c. Re-arm test: transfer that does NOT re-arm vs transfer that DOES re-arm
        if is_in:
            # lvl = (12 - 4)*16 = 128 B; copy 32 -> 96 >= 64 (no re-arm); next lvl=(10-4)*16=96, copy 48 -> 48 < 64 (re-arm!)
            for rlabel, u, sz in (('no_rearm', 12, 32), ('rearm', 10, 48)):
                set_dma_level_units(ve, eng, u); set_dma_level_units(oe, eng, u)
                vout, oout = ve.ko.alloc(bytes(sz)), oe.ko.alloc(bytes(sz))
                ve.clear_trace(); oe.clear_trace()
                vr = s32(vcall(ve, 'MHAL_AUDIO_ReadDataIn', [dev, vout, sz, 0]))
                or_ = s32(ocall(oe, 'MHAL_AUDIO_ReadDataIn', [dev, oout, sz, 0]))
                res.eq(f'{tag}:IRQ {eng} {rlabel}',
                       (or_, snap_writes(oe)), (vr, without_pts_latch(snap_writes(ve))))
        else:
            # buf=256, period=64 -> rearm when lvl + copy >= 192
            # u=6 (96 B) + copy 32 = 128 < 192 (no re-arm); u=10 (160 B) + copy 32 = 192 >= 192 (re-arm!)
            for rlabel, u, sz in (('no_rearm', 6, 32), ('rearm', 10, 32)):
                set_dma_level_units(ve, eng, u); set_dma_level_units(oe, eng, u)
                vsrc, osrc = ve.ko.alloc(bytes(sz)), oe.ko.alloc(bytes(sz))
                ve.clear_trace(); oe.clear_trace()
                vr = s32(vcall(ve, 'MHAL_AUDIO_WriteDataOut', [dev, vsrc, sz, 0]))
                or_ = s32(ocall(oe, 'MHAL_AUDIO_WriteDataOut', [dev, osrc, sz, 0]))
                res.eq(f'{tag}:IRQ {eng} {rlabel}',
                       (or_, snap_writes(oe)), (vr, snap_writes(ve)))

        # 10d. Second IRQ: threshold -> boundary -> XRUN + PTS clear + IsXrun recovery
        set_dma_irq_flags(ve, eng, trig=True, bound=False)
        set_dma_irq_flags(oe, eng, trig=True, bound=False)
        fire_shared_irq(ve, 0x4A); fire_shared_irq(oe, 0x4A)

        set_dma_irq_flags(ve, eng, trig=False, bound=True)
        set_dma_irq_flags(oe, eng, trig=False, bound=True)
        ve.clear_trace(); oe.clear_trace()
        res.eq(f'{tag}:IRQ {eng} boundary->XRUN',
               (fire_shared_irq(oe, 0x4A), snap_writes(oe)),
               (fire_shared_irq(ve, 0x4A), snap_writes(ve)))

        # Verify PTS cleared on AO XRUN
        if not is_in:
            vp, op = ve.ko.alloc(bytes(8)), oe.ko.alloc(bytes(8))
            vcall(ve, 'MHAL_AUDIO_GetPcmOutStartPts', [dev, vp])
            ocall(oe, 'MHAL_AUDIO_GetPcmOutStartPts', [dev, op])
            res.eq(f'{tag}:IRQ {eng} PTS cleared on XRUN',
                   oe.ko.read(op, 8), ve.ko.read(vp, 8))

        # IsPcm*Xrun returns 1 + prepares ring; second call returns 0
        xrun_fn = 'MHAL_AUDIO_IsPcmInXrun' if is_in else 'MHAL_AUDIO_IsPcmOutXrun'
        ve.ko.write(vbuf, b'\x55' * 256); oe.ko.write(obuf, b'\x55' * 256)
        ve.clear_trace(); oe.clear_trace()
        or1 = s32(ocall(oe, xrun_fn, [dev]))
        vr1 = s32(vcall(ve, xrun_fn, [dev]))
        or2 = s32(ocall(oe, xrun_fn, [dev]))
        vr2 = s32(vcall(ve, xrun_fn, [dev]))
        res.eq(f'{tag}:IRQ {eng} {xrun_fn}',
               (or1, or2, oe.sleeps, oe.ko.read(obuf, 256), snap_writes(oe)),
               (vr1, vr2, ve.sleeps, ve.ko.read(vbuf, 256), snap_writes(ve)))

        # 10e. AO IRQ while PAUSED -> disables both ints
        if not is_in:
            vcall(ve, 'MHAL_AUDIO_StartPcmOut', [dev])
            ocall(oe, 'MHAL_AUDIO_StartPcmOut', [dev])
            vcall(ve, 'MHAL_AUDIO_PausePcmOut', [dev])
            ocall(oe, 'MHAL_AUDIO_PausePcmOut', [dev])
            set_dma_irq_flags(ve, eng, trig=True, bound=False)
            set_dma_irq_flags(oe, eng, trig=True, bound=False)
            ve.clear_trace(); oe.clear_trace()
            res.eq(f'{tag}:IRQ {eng} while PAUSED',
                   (fire_shared_irq(oe, 0x4A), snap_writes(oe)),
                   (fire_shared_irq(ve, 0x4A), snap_writes(ve)))

    # 10f. Shared IRQ with all 4 engines registered simultaneously on 0x4A
    ve, oe = init_pair()
    for e, fn in ((ve, vcall), (oe, ocall)):
        for d in (0, 4):
            c, _ = alloc_pcm_cfg(e); fn(e, 'MHAL_AUDIO_ConfigPcmIn', [d, c])
            fn(e, 'MHAL_AUDIO_OpenPcmIn', [d]); fn(e, 'MHAL_AUDIO_StartPcmIn', [d])
        for d in (0, 1):
            c, _ = alloc_pcm_cfg(e); fn(e, 'MHAL_AUDIO_ConfigPcmOut', [d, c])
            fn(e, 'MHAL_AUDIO_OpenPcmOut', [d]); fn(e, 'MHAL_AUDIO_StartPcmOut', [d])
    for active_eng in ('WR1', 'WR2', 'RD1', 'RD2'):
        for eng in ('WR1', 'WR2', 'RD1', 'RD2'):
            set_dma_irq_flags(ve, eng, trig=(eng == active_eng))
            set_dma_irq_flags(oe, eng, trig=(eng == active_eng))
        res.eq(f'{tag}:shared IRQ 4-eng active={active_eng}',
               fire_shared_irq(oe, 0x4A), fire_shared_irq(ve, 0x4A))

    # AUDIO 8: each device shows its own successful configuration.
    ve, oe = init_pair()
    for fname, suffix, devs, rates in (
        ('ai', 'In', (0, 1), (8000, 48000)),
        ('ao', 'Out', (0, 2), (12000, 44000)),
    ):
        for dev, rate in zip(devs, rates):
            for e, fn in ((ve, vcall), (oe, ocall)):
                cfg, _ = alloc_pcm_cfg(e, rate=rate)
                res.eq(f'{tag}:AUDIO 8 configure {fname}{dev}',
                       s32(fn(e, f'MHAL_AUDIO_ConfigPcm{suffix}', [dev, cfg])), 0)
        stock_read = read_proc_file(ve, fname)
        res.eq(f'{tag}:AUDIO 8 stock rates {fname}',
               set(re.findall(r'SampleRate   = (\d+)', stock_read)), {'0'})
        res.eq(f'{tag}:AUDIO 8 decided configured rates {fname}',
               read_proc_file(oe, fname), proc_with_configured_rates(stock_read, dict(zip(devs, rates))))
        mode, write_fn = proc_write_handler(ve, fname)
        res.eq(f'{tag}:AUDIO 8 stock {fname} mode and no-op write',
               (mode, bool(write_fn), write_proc_file(ve, fname, b'0' * 12),
                read_proc_file(ve, fname)), (0o444, True, 11, stock_read))
        res.eq(f'{tag}:AUDIO 8 decided {fname} read-only',
               proc_write_handler(oe, fname), (mode, 0))

    # AUDIO 1: a pending partial MIU word must not turn zero availability into space.
    for suffix, eng, io, first_level, last_level in (
        ('Out', 'RD1', 'WriteDataOut', 0, 16),
        ('In', 'WR1', 'ReadDataIn', 8, 4),
    ):
        ve, oe = init_pair()
        buffers = []
        for e, fn in ((ve, vcall), (oe, ocall)):
            cfg, ring = alloc_pcm_cfg(e, ch=1, buf_bytes=256, period_bytes=64)
            res.eq(f'{tag}:AUDIO 1 setup {suffix}', (
                s32(fn(e, f'MHAL_AUDIO_ConfigPcm{suffix}', [0, cfg])),
                s32(fn(e, f'MHAL_AUDIO_OpenPcm{suffix}', [0])),
                s32(fn(e, f'MHAL_AUDIO_StartPcm{suffix}', [0])),
            ), (0, 0, 0))
            e.ko.write(ring, bytes(range(256)))
            buf = e.ko.alloc(bytes(64))
            set_dma_level_units(e, eng, first_level)
            res.eq(f'{tag}:AUDIO 1 partial word {suffix}',
                   s32(fn(e, 'MHAL_AUDIO_' + io, [0, buf, 20, 0])), 20)
            set_dma_level_units(e, eng, last_level)
            buffers.append((ring, buf))
        vring, vbuf = buffers[0]
        oring, obuf = buffers[1]
        before = oe.ko.read(oring, 256), oe.ko.read(obuf, 64)
        if suffix == 'Out':
            # Stop at the oversized copy before Unicorn's Python binding
            # tries to allocate a host buffer of the size passed to memcpy.
            attempted = []
            memcpy = ve.ko.h['memcpy']

            def bounded_memcpy(m, args):
                if args[2] <= 32:
                    return memcpy(m, args)
                attempted.append(args[2])
                m.stop = 'copy exceeds the PCM request'
                m.u.emu_stop()
                return args[0]

            ve.ko.h['memcpy'] = bounded_memcpy
            try:
                vcall(ve, 'MHAL_AUDIO_' + io, [0, vbuf, 32, 0])
            except RuntimeError as exc:
                if not str(exc).endswith(': copy exceeds the PCM request'):
                    raise
            res.check(f'{tag}:AUDIO 1 stock playback attempts an oversized copy',
                      len(attempted) == 1 and attempted[0] > 32, repr(attempted))
        else:
            res.eq(f'{tag}:AUDIO 1 stock capture reads past available data',
                   (s32(vcall(ve, 'MHAL_AUDIO_' + io, [0, vbuf, 32, 0])),
                    ve.ko.read(vbuf, 32)), (32, ve.ko.read(vring + 20, 32)))
        res.eq(f'{tag}:AUDIO 1 decided saturated {suffix}',
               (s32(ocall(oe, 'MHAL_AUDIO_' + io, [0, obuf, 32, 0])),
                oe.ko.read(oring, 256), oe.ko.read(obuf, 64)),
               (-2, *before))

    # AUDIO 2: run each faulting stock call in its own instance.
    for suffix, eng, io, i2s_dev, level, io_fault in (
        ('Out', 'RD1', 'WriteDataOut', 1, 0, 'UC_ERR_READ_UNMAPPED'),
        ('In', 'WR1', 'ReadDataIn', 2, 8, 'UC_ERR_WRITE_UNMAPPED'),
    ):
        for sym, args, fault in (
            (f'StopPcm{suffix}', [0], 'UC_ERR_WRITE_UNMAPPED'),
            (f'ConfigPcm{suffix}', [0, 0], 'UC_ERR_READ_UNMAPPED'),
            (f'ConfigI2s{suffix}', [i2s_dev, 0], 'UC_ERR_READ_UNMAPPED'),
            (io, [0, 0, 32, 0], io_fault),
            ('GetPcmOutStartPts', [0, 0], 'UC_ERR_WRITE_UNMAPPED'),
        ):
            if sym == 'GetPcmOutStartPts' and suffix == 'In':
                continue
            ve, oe = init_pair()
            if sym in (io, 'GetPcmOutStartPts'):
                for e, fn in ((ve, vcall), (oe, ocall)):
                    cfg, _ = alloc_pcm_cfg(e)
                    fn(e, f'MHAL_AUDIO_ConfigPcm{suffix}', [0, cfg])
                    fn(e, f'MHAL_AUDIO_OpenPcm{suffix}', [0])
                    fn(e, f'MHAL_AUDIO_StartPcm{suffix}', [0])
                    set_dma_level_units(e, eng, level)
            oe.clear_trace()
            res.eq(f'{tag}:AUDIO 2 stock {sym}', stock_call_result(
                ve, 'MHAL_AUDIO_' + sym, args), fault)
            res.eq(f'{tag}:AUDIO 2 decided {sym}',
                   (s32(ocall(oe, 'MHAL_AUDIO_' + sym, args)), snap_writes(oe)),
                   (-1, []))

    ve, oe = init_pair()
    for suffix, dev in (('In', 9), ('Out', 6)):
        sym = f'MHAL_AUDIO_IsPcm{suffix}Xrun'
        # A device that does not exist answers 0xff, as stock.
        res.eq(f'{tag}:invalid {sym}', s32(ocall(oe, sym, [dev])), s32(vcall(ve, sym, [dev])))

    # Behaviour as stock.
    # Init reads each byte before it writes it.
    ve, oe = pair()
    for e in (ve, oe):
        fill_audio_banks(e, 0)
        e.clear_trace()
    vcall(ve, 'MHAL_AUDIO_Init', [0]); ocall(oe, 'MHAL_AUDIO_Init', [0])
    # Stock writes 0x1503:0x1D twice, ours once: its second read is left out.
    v_reads = [a for a, sz in ve.mmio_reads if sz == 1]
    twice = riu_va(0x1503, 0x1D >> 1) + 1
    v_reads.pop(len(v_reads) - 1 - v_reads[::-1].index(twice))
    res.eq(f'{tag}:Init byte reads', [a for a, sz in oe.mmio_reads if sz == 1], v_reads)
    # HDMI output clears the whole 0x1502:0xF2 word.
    ve, oe = init_pair()
    for e, fn in ((ve, vcall), (oe, ocall)):
        e.riu_wr16(0x1502, 0xF2 >> 1, 0xABCD)
        cfg, _ = alloc_pcm_cfg(e)
        fn(e, 'MHAL_AUDIO_ConfigPcmOut', [4, cfg])
        fn(e, 'MHAL_AUDIO_OpenPcmOut', [4])
    res.eq(f'{tag}:HDMI open F2 word', oe.riu_rd16(0x1502, 0xF2 >> 1), ve.riu_rd16(0x1502, 0xF2 >> 1))
    # Read or write of size 0 answers 0 before the device is open.
    for sym, dev in (('MHAL_AUDIO_ReadDataIn', 0), ('MHAL_AUDIO_WriteDataOut', 0)):
        res.eq(f'{tag}:{sym} size 0 closed',
               s32(ocall(oe, sym, [dev, oe.ko.alloc(bytes(16)), 0, 0])),
               s32(vcall(ve, sym, [dev, ve.ko.alloc(bytes(16)), 0, 0])))
    # A capture period of 0 leaves the threshold at 0.
    ve, oe = init_pair()
    for e, fn in ((ve, vcall), (oe, ocall)):
        cfg, _ = alloc_pcm_cfg(e, period_bytes=0)
        fn(e, 'MHAL_AUDIO_ConfigPcmIn', [0, cfg])
    o_regs, v_regs = snap_touched_regs(ve, oe)
    res.eq(f'{tag}:ConfigPcmIn period 0', o_regs, v_regs)
    # An I2S slave port pulses no bit clock; TX closed while RX has no master clock turns it off.
    dt_i2s = {'sstar,audio': {'i2s-rx-padmux': [2], 'i2s-tx-padmux': [3], 'i2smck-padmux': [2],
                              'i2s-trx-shared-padmux': [0], 'keep-i2s-clk': [0]}}
    for label, rx_mode, rx_mclk in (('slave RX', 1, 1), ('RX without MCK', 0, 0)):
        ve, oe = init_pair(fill=0xFFFF, dt=dt_i2s)
        for e, fn in ((ve, vcall), (oe, ocall)):
            c_in, _ = alloc_pcm_cfg(e, rate=16000, ch=2)
            c_out, _ = alloc_pcm_cfg(e, rate=16000, ch=2)
            fn(e, 'MHAL_AUDIO_ConfigPcmIn', [2, c_in])
            fn(e, 'MHAL_AUDIO_ConfigPcmOut', [1, c_out])
            fn(e, 'MHAL_AUDIO_ConfigI2sIn', [2, alloc_i2s_cfg(e, mode=rx_mode, mclk=rx_mclk, four_wire=1)])
            fn(e, 'MHAL_AUDIO_ConfigI2sOut', [1, alloc_i2s_cfg(e, mclk=1, four_wire=1)])
        for step, sym, dev in (('open AI2', 'MHAL_AUDIO_OpenPcmIn', 2), ('open AO1', 'MHAL_AUDIO_OpenPcmOut', 1),
                               ('close AO1', 'MHAL_AUDIO_ClosePcmOut', 1)):
            ve.clear_trace(); oe.clear_trace()
            res.eq(f'{tag}:I2s {label} {step}',
                   (s32(ocall(oe, sym, [dev])), snap_writes(oe)),
                   (s32(vcall(ve, sym, [dev])), rate_fields_joined(snap_writes(ve))))

    # AUDIO 10: omit stock-only dead functions and the unread AO word.
    dead = ('HalAudAtopSwap', 'HalAudI2sSetTdmSlotConfig', 'HalBachReadRegByte')
    def dead_offsets(elf):
        return sorted((sym.name, sym['st_value'])
                      for sym in elf.get_section_by_name('.symtab').iter_symbols()
                      if sym.name in dead and sym['st_info']['type'] == 'STT_FUNC')

    with open(vendor_ko, 'rb') as f:
        original_dead = dead_offsets(ELFFile(f))
    res.eq(f'{tag}:AUDIO 10 dead functions are present in stock',
           [name for name, _ in original_dead], sorted(dead))
    card = ve.ko.syms['card']
    vendor_ao = ve.ko.u32(card + 4)
    count = ve.ko.u32(card + 0xc)
    vendor_tail = [ve.ko.u32(ve.ko.u32(vendor_ao + dev * 12 + 4) + 0x50)
                   for dev in range(count)]
    res.eq(f'{tag}:AUDIO 10 stock AO descriptor tail words', vendor_tail, [1, 2, 3, 2, 3, 2])
    with open(ours_ko, 'rb') as f:
        elf = ELFFile(f)
        res.eq(f'{tag}:AUDIO 10 dead functions absent from replacement',
               dead_offsets(elf), original_dead if ksym_override is not None else [])
        table, = elf.get_section_by_name('.symtab').get_symbol_by_name('aud_ao_devs')
        res.eq(f'{tag}:AUDIO 10 compact AO descriptors', table['st_size'], count * 36)


def main():
    ap = argparse.ArgumentParser(description='Compare microcam-mhal AUDIO block against vendor mhal.ko')
    ap.add_argument('--vendor', default=DEF_VENDOR, help='vendor mhal.ko path')
    ap.add_argument('--ours', default=DEF_OURS, help='our full mhal.ko')
    ap.add_argument('-v', '--verbose', action='store_true')
    args = ap.parse_args()

    res = Runner(verbose=args.verbose)
    run_audio_suite(res, args.vendor, args.ours, tag='full-audio')

    print(f'\nSUMMARY: {res.passed} passed, {res.failed} failed')
    sys.exit(1 if res.failed else 0)


if __name__ == '__main__':
    main()

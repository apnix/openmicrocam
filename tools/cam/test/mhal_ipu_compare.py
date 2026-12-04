#!/usr/bin/env python3
"""Compare microcam-mhal's frame (INIT) and IPU block against vendor mhal.ko under Unicorn.

Feeds identical calls, inputs, and initial MMIO states (RIU 0x1F00_0000 / 0xFD00_0000 and
IPU 0x1800_0000) to both compiled ARM Thumb-2 modules via mhal_emu.py (koload.py) and compares:
  - the 23 IPU exports: return values, output structs, final RIU and IPU register state, PLL latch
    write order, MDRV_IPU_Init's hardware staging, non-immediate bus-drain polling in
    MDRV_IPU_Shutdown_RISCV_IPU, and DLA IRQ clearing (static and W1C hardware models, a group
    raised during the clear);
  - the module frame: IMI heap allocator, ISRCB 60x8 registry, the parts init_module starts and
    cleanup_module stops (and a start that fails), all 33 __param entries, and DT / device
    frame helpers compared directly against vendor mhal.ko's DT and device registrations.

usage: mhal_ipu_compare.py [--vendor KO] [--ours KO] [-v]
  needs: uv run --with-requirements tools/cam/test/requirements.txt (the pinned unicorn, pyelftools).
  Exits 0 when all checks pass, 1 on any mismatch."""
import argparse
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
from mhal_emu import (  # noqa: E402
    CLOCK_BANK, MhalEmu, RIU_VA, clock_levels, riu_va, s32,
    read_elf_params,
)
import klayout  # noqa: E402

# 7.3: the clock generator is the clock framework's: ours starts and stops the IPU's clocks through it, so the
# generator's bank is left out of the writes and registers compared and the clocks are compared as levels
# (mhal_emu.clock_levels)
CLOCKS_BY_FRAMEWORK = False


def no_generator(addrs):
    return [a for a in addrs if not CLOCKS_BY_FRAMEWORK or (a - RIU_VA) >> 9 != CLOCK_BANK]


def writes_but_generator(writes):
    return [w for w in writes if no_generator([w[0]])]
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

SYSROOT = hostconf.get('MICROCAM_SYSROOT')
DEF_VENDOR = os.path.join(SYSROOT, 'miservice/modules/4.9.227/mhal.ko')
DEF_OURS = os.path.join(REPO, 'kmods/microcam-mhal/mhal.ko')

IPU_PHYS = 0x18000000
IPU_VA = 0x18000000
IPU_SIZE = 0x00800000

PLL_TABLE = [
    (1200, 0x2E, 0x14, 0x7B),
    (1100, 0x32, 0x44, 0xE3),
    (1000, 0x37, 0x4B, 0xC7),
    (900,  0x3D, 0x70, 0xA4),
    (800,  0x45, 0x1E, 0xB8),
    (700,  0x4E, 0xFE, 0x8A),
    (600,  0x5C, 0x28, 0xF6),
    (500,  0x6E, 0x97, 0x8D),
    (400,  0x8A, 0x3D, 0x71),
    (300,  0xB8, 0x51, 0xEB),
]

IRQ_TABLE = [
    (0,  0x410014, 0x410010),
    (1,  0x420060, 0x420058),
    (2,  0x42006C, 0x420064),
    (2,  0x420078, 0x420070),
    (3,  0x420084, 0x42007C),
    (3,  0x420090, 0x420088),
    (3,  0x42009C, 0x420094),
    (3,  0x4200A8, 0x4200A0),
    (4,  0x4200B4, 0x4200AC),
    (6,  0x00006C, 0x000074),
    (7,  0x000078, 0x000080),
    (8,  0x0000D8, 0x0000E0),
    (9,  0x0000E4, 0x0000EC),
    (9,  0x4200C0, 0x4200B8),
    (10, 0x0000F0, 0x0000F8),
    (10, 0x400018, 0x400020),
]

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
        """A case ours answers otherwise on purpose: the vendor's answer as recorded, ours
        as decided."""
        self.eq(f'{name} [decided: {why}]', (stock, ours), (want_stock, want_ours))

    def eq(self, name, got, want):
        if got == want:
            self.passed += 1
            if self.verbose:
                print(f'PASS {name}')
        else:
            self.failed += 1
            print(f'FAIL {name}:\n  ours  = {got!r}\n  stock = {want!r}')


def make_ipu_env(ko_path, **kwargs):
    return MhalEmu(ko_path, extra_mmio=[(IPU_PHYS, IPU_SIZE, IPU_VA)], **kwargs)


def make_opp_buf(env, freqs):
    raw = b''.join(struct.pack('<II', f, 1000) for f in freqs)
    return env.ko.alloc(raw) if raw else env.ko.alloc(b'\0' * 8)


def run_ipu_suite(res, vendor_ko, ours_ko, tag='ipu'):
    """Compare all 28 IPU functions between vendor_ko and ours_ko."""
    v = make_ipu_env(vendor_ko)
    o = make_ipu_env(ours_ko)

    # 1. MappingIO: same set of physical->VA mappings (order of ioremap is not hardware-fixed)
    v.call('MDRV_IPU_MappingIO')
    o.call('MDRV_IPU_MappingIO')
    res.eq(f'{tag}:MappingIO ranges', set(o.ioremaps), set(v.ioremaps))
    res.eq(f'{tag}:MappingIO exact windows',
           set(o.ioremaps), {(IPU_PHYS, IPU_SIZE, IPU_VA), (0x1F000000, 0x800000, RIU_VA)})

    # 2. CCIF & constant accessors
    for fn in ('MDRV_IPU_Get_CCIF_Base', 'MDRV_IPU_Get_CCIF_Ctrl',
               'MDRV_IPU_Get_CCIF_TxPkg', 'MDRV_IPU_Get_CCIF_TxWord',
               'MDRV_IPU_Get_FirmwareDataStart', 'MDRV_IPU_Get_FirmwareDataEnd',
               'MDRV_IPU_Get_MappingOffset'):
        res.eq(f'{tag}:{fn}', o.call(fn), v.call(fn))

    # 3. Get_Firmware_Info
    vb, ob = v.ko.alloc(bytes(16)), o.ko.alloc(bytes(16))
    v.call('MDRV_IPU_Get_Firmware_Info', [vb])
    o.call('MDRV_IPU_Get_Firmware_Info', [ob])
    res.eq(f'{tag}:Get_Firmware_Info',
           struct.unpack('<3I', o.ko.read(ob, 12)),
           struct.unpack('<3I', v.ko.read(vb, 12)))

    # 4. Get_Hal_Ver across lengths (including truncation and 1-byte buffer)
    for n in (32, 16, 13, 6, 1):
        fill = b'\x5A' * 36
        vb, ob = v.ko.alloc(fill), o.ko.alloc(fill)
        vr = v.call('MDRV_IPU_Get_Hal_Ver', [vb, n])
        or_ = o.call('MDRV_IPU_Get_Hal_Ver', [ob, n])
        vbuf = v.ko.read(vb, 36)
        if vbuf[n - 1]:
            # stock copies at most len - 1 bytes and leaves the last one as it was
            res.decided(f'{tag}:Get_Hal_Ver(len={n}) buf', 'the text ends with a NUL',
                        vbuf[n - 1], o.ko.read(ob, 36), fill[n - 1], vbuf[:n - 1] + b'\0' + vbuf[n:])
        else:
            res.eq(f'{tag}:Get_Hal_Ver(len={n}) buf', o.ko.read(ob, 36), vbuf)
        res.eq(f'{tag}:Get_Hal_Ver(len={n}) ret==buf', or_ == ob, vr == vb)
    # Safe len=0 check on ours alone (vendor wraps len-1 to 0xFFFFFFFF)
    ob0 = o.ko.alloc(b'\xAA' * 8)
    or0 = o.call('MDRV_IPU_Get_Hal_Ver', [ob0, 0])
    res.eq(f'{tag}:Get_Hal_Ver(len=0) safe on ours',
           (or0 == ob0, o.ko.read(ob0, 8)), (True, b'\xAA' * 8))

    # 5. Power status / on / off
    for init_val in (0, 1, 0x1234):
        v.riu_wr16(0x101E, 0x6C, init_val)
        o.riu_wr16(0x101E, 0x6C, init_val)
        res.eq(f'{tag}:GET_DLAPowerSts(reg={init_val:#x})',
               o.call('MDRV_IPU_GET_DLAPowerSts'), v.call('MDRV_IPU_GET_DLAPowerSts'))

    for drv_fn in ('MDRV_IPU_DLA_PowerOff', 'MDRV_IPU_DLA_PowerOn'):
        v.call(drv_fn); o.call(drv_fn)
        res.eq(f'{tag}:{drv_fn} reg', o.riu_rd16(0x101E, 0x6C), v.riu_rd16(0x101E, 0x6C))
        res.eq(f'{tag}:{drv_fn} sts', o.call('MDRV_IPU_GET_DLAPowerSts'), v.call('MDRV_IPU_GET_DLAPowerSts'))
        v.riu_wr16(0x101E, 0x6C, 0x55); o.riu_wr16(0x101E, 0x6C, 0x55)
        v.call(drv_fn); o.call(drv_fn)
        res.eq(f'{tag}:{drv_fn} reg from 0x55', o.riu_rd16(0x101E, 0x6C), v.riu_rd16(0x101E, 0x6C))

    # 6. Clocks: NULL OPP, empty OPP, board OPP, missing 900, all 10 freqs, Get_Clk_Rate, Show_Freq
    def run_clk_scenario(sname, setup_fn):
        ve, oe = make_ipu_env(vendor_ko), make_ipu_env(ours_ko)
        ve.call('MDRV_IPU_MappingIO')
        oe.call('MDRV_IPU_MappingIO')
        setup_fn(ve, oe, sname)

    def sc_null_opp(ve, oe, sn):
        ve.clear_trace(); oe.clear_trace()
        res.eq(f'{tag}:{sn} ClkInit', s32(oe.call('MDRV_IPU_ClkInit')), s32(ve.call('MDRV_IPU_ClkInit')))
        res.eq(f'{tag}:{sn} ClkInit writes', oe.mmio_writes, ve.mmio_writes)
        res.check(f'{tag}:{sn} ClkInit warned', len(oe.logs) > 0, str(oe.logs))
        ve.clear_trace(); oe.clear_trace()
        res.eq(f'{tag}:{sn} Scaling(800)', s32(oe.call('MDRV_IPU_Scaling_Freq', [800])),
               s32(ve.call('MDRV_IPU_Scaling_Freq', [800])))
        res.eq(f'{tag}:{sn} Scaling writes', oe.mmio_writes, ve.mmio_writes)
        vb, ob = ve.ko.alloc(bytes(256)), oe.ko.alloc(bytes(256))
        res.eq(f'{tag}:{sn} Show_Freq len', oe.call('MDRV_IPU_Show_Freq', [ob]),
               ve.call('MDRV_IPU_Show_Freq', [vb]))
        res.eq(f'{tag}:{sn} Show_Freq text', oe.ko.cstr(ob), ve.ko.cstr(vb))
        oe.call('MDRV_IPU_ClkDeinit'); ve.call('MDRV_IPU_ClkDeinit')
    run_clk_scenario('clk_null_opp', sc_null_opp)

    def sc_empty_opp(ve, oe, sn):
        vt, ot = make_opp_buf(ve, []), make_opp_buf(oe, [])
        ve.call('MDRV_IPU_Set_OPP_TB', [vt, 0])
        oe.call('MDRV_IPU_Set_OPP_TB', [ot, 0])
        ve.clear_trace(); oe.clear_trace()
        res.eq(f'{tag}:{sn} ClkInit(cnt=0)', s32(oe.call('MDRV_IPU_ClkInit')),
               s32(ve.call('MDRV_IPU_ClkInit')))
        res.eq(f'{tag}:{sn} ClkInit(cnt=0) writes', oe.mmio_writes, ve.mmio_writes)
        ve.clear_trace(); oe.clear_trace()
        res.eq(f'{tag}:{sn} Scaling(800)', s32(oe.call('MDRV_IPU_Scaling_Freq', [800])),
               s32(ve.call('MDRV_IPU_Scaling_Freq', [800])))
        res.eq(f'{tag}:{sn} Scaling(800) writes', oe.mmio_writes, ve.mmio_writes)
    run_clk_scenario('clk_empty_opp', sc_empty_opp)

    def sc_board_opp(ve, oe, sn):
        freqs = [300, 400, 500, 600, 700, 800, 900, 1000]
        ve.call('MDRV_IPU_Set_OPP_TB', [make_opp_buf(ve, freqs), len(freqs)])
        oe.call('MDRV_IPU_Set_OPP_TB', [make_opp_buf(oe, freqs), len(freqs)])
        ve.clear_trace(); oe.clear_trace()
        res.eq(f'{tag}:{sn} ClkInit', s32(oe.call('MDRV_IPU_ClkInit')), s32(ve.call('MDRV_IPU_ClkInit')))
        # Hardware-dictated latch order: 1035.61lo -> 1035.60hi -> 1035.60lo
        res.eq(f'{tag}:{sn} ClkInit latch writes', oe.mmio_writes, ve.mmio_writes)
        res.decided(f'{tag}:{sn} ClkInit voltage', 'no dead voltage read',
                    ve.voltage_calls, oe.voltage_calls,
                    ve.voltage_calls, [c for c in ve.voltage_calls if c[0] != 'get'])
        res.check(f'{tag}:{sn} ClkInit voltage: stock reads one', any(c[0] == 'get' for c in ve.voltage_calls))

        # Idempotent repeat scaling to 900: 0 MMIO writes, 0 voltage calls
        ve.clear_trace(); oe.clear_trace()
        res.eq(f'{tag}:{sn} Scaling(900) same', s32(oe.call('MDRV_IPU_Scaling_Freq', [900])),
               s32(ve.call('MDRV_IPU_Scaling_Freq', [900])))
        res.eq(f'{tag}:{sn} Scaling(900) noop writes', oe.mmio_writes, ve.mmio_writes)
        res.eq(f'{tag}:{sn} Scaling(900) noop voltage', oe.voltage_calls, ve.voltage_calls)

        # Invalid freq not in OPP
        ve.clear_trace(); oe.clear_trace()
        res.eq(f'{tag}:{sn} Scaling(750) invalid', s32(oe.call('MDRV_IPU_Scaling_Freq', [750])),
               s32(ve.call('MDRV_IPU_Scaling_Freq', [750])))
        res.eq(f'{tag}:{sn} Scaling(750) writes', oe.mmio_writes, ve.mmio_writes)

        # Show_Freq output (external /sys/dla/clk_rate contract)
        vb, ob = ve.ko.alloc(bytes(512)), oe.ko.alloc(bytes(512))
        res.eq(f'{tag}:{sn} Show_Freq len', oe.call('MDRV_IPU_Show_Freq', [ob]),
               ve.call('MDRV_IPU_Show_Freq', [vb]))
        res.eq(f'{tag}:{sn} Show_Freq text', oe.ko.cstr(ob), ve.ko.cstr(vb))
    run_clk_scenario('clk_board_opp', sc_board_opp)

    def sc_no_900_and_all_10(ve, oe, sn):
        freqs = [300, 600, 800, 400]
        ve.call('MDRV_IPU_Set_OPP_TB', [make_opp_buf(ve, freqs), len(freqs)])
        oe.call('MDRV_IPU_Set_OPP_TB', [make_opp_buf(oe, freqs), len(freqs)])
        ve.clear_trace(); oe.clear_trace()
        res.eq(f'{tag}:{sn} ClkInit(max=800)', s32(oe.call('MDRV_IPU_ClkInit')),
               s32(ve.call('MDRV_IPU_ClkInit')))
        res.eq(f'{tag}:{sn} ClkInit(max=800) writes', oe.mmio_writes, ve.mmio_writes)

        all_freqs = [f for f, _, _, _ in PLL_TABLE] + [950]
        ve.call('MDRV_IPU_Set_OPP_TB', [make_opp_buf(ve, all_freqs), len(all_freqs)])
        oe.call('MDRV_IPU_Set_OPP_TB', [make_opp_buf(oe, all_freqs), len(all_freqs)])
        ve.core_voltage_ret = -19
        oe.core_voltage_ret = -19
        for mhz, _, _, _ in PLL_TABLE:
            ve.clear_trace(); oe.clear_trace()
            res.eq(f'{tag}:{sn} Scaling({mhz})', s32(oe.call('MDRV_IPU_Scaling_Freq', [mhz])),
                   s32(ve.call('MDRV_IPU_Scaling_Freq', [mhz])))
            res.eq(f'{tag}:{sn} Scaling({mhz}) writes', oe.mmio_writes, ve.mmio_writes)
        ve.clear_trace(); oe.clear_trace()
        res.eq(f'{tag}:{sn} Scaling(950) miss', s32(oe.call('MDRV_IPU_Scaling_Freq', [950])),
               s32(ve.call('MDRV_IPU_Scaling_Freq', [950])))
        res.eq(f'{tag}:{sn} Scaling(950) writes', oe.mmio_writes, ve.mmio_writes)

        for mhz, b61, b60h, b60l in PLL_TABLE:
            for e in (ve, oe):
                e.riu_wr8(0x1035, 0x61, b61, 0)
                e.riu_wr8(0x1035, 0x60, b60h, 1)
                e.riu_wr8(0x1035, 0x60, b60l, 0)
            res.eq(f'{tag}:{sn} Get_Clk_Rate({mhz})', s32(oe.call('MDRV_IPU_Get_Clk_Rate')),
                   s32(ve.call('MDRV_IPU_Get_Clk_Rate')))
            for e in (ve, oe):
                e.riu_wr8(0x1035, 0x60, b60l ^ 0x55, 0)
            res.decided(f'{tag}:{sn} Get_Clk_Rate({mhz}, low byte off)', 'all 24 bits compared',
                        s32(ve.call('MDRV_IPU_Get_Clk_Rate')), s32(oe.call('MDRV_IPU_Get_Clk_Rate')), mhz, -1)
        for e in (ve, oe):
            e.riu_wr8(0x1035, 0x61, 0x11, 0)
            e.riu_wr8(0x1035, 0x60, 0x22, 1)
        res.eq(f'{tag}:{sn} Get_Clk_Rate(unknown)', s32(oe.call('MDRV_IPU_Get_Clk_Rate')),
               s32(ve.call('MDRV_IPU_Get_Clk_Rate')))
    run_clk_scenario('clk_all_rates', sc_no_900_and_all_10)

    # 7. MDRV_IPU_Init + hardware staging order (does not demand vendor's arbitrary order)
    def test_init(sname, fw_addr, heap_s, heap_e):
        ve, oe = make_ipu_env(vendor_ko), make_ipu_env(ours_ko)
        for e in (ve, oe):
            e.call('MDRV_IPU_MappingIO')
            e.riu_wr8(0x1530, 0x17, 0xAB, 0)
            e.clear_trace()
        marks = (ve.clock_mark(), oe.clock_mark())
        clock_starts = []           # 7.3: the writes ours made before each clock start
        enable = oe.ko.h['clk_enable']
        oe.ko.h['clk_enable'] = lambda m, a: (clock_starts.append(len(oe.mmio_writes)), enable(m, a))[1]

        sleep_marks = {'v': [], 'o': []}
        ve.on_sleep_cb = lambda env, u, n: sleep_marks['v'].append((u, n, len(env.mmio_writes)))
        oe.on_sleep_cb = lambda env, u, n: sleep_marks['o'].append((u, n, len(env.mmio_writes)))

        raw = struct.pack('<QQQQQII', fw_addr, heap_s, heap_e, 0, 0, 0, 0)
        vcfg, ocfg = ve.ko.alloc(raw), oe.ko.alloc(raw)

        res.eq(f'{tag}:{sname} ret', oe.call('MDRV_IPU_Init', [ocfg]),
               ve.call('MDRV_IPU_Init', [vcfg]))
        res.eq(f'{tag}:{sname} cfg_out', oe.ko.read(ocfg, 48), ve.ko.read(vcfg, 48))
        res.eq(f'{tag}:{sname} MappingOffset', oe.call('MDRV_IPU_Get_MappingOffset'),
               ve.call('MDRV_IPU_Get_MappingOffset'))

        vblk, vpc, vbr = ve.ko.alloc(bytes(48)), ve.ko.alloc(bytes(4)), ve.ko.alloc(bytes(4))
        oblk, opc, obr = oe.ko.alloc(bytes(48)), oe.ko.alloc(bytes(4)), oe.ko.alloc(bytes(4))
        ve.call('MDRV_IPU_Get_Full_Fw_Info', [vblk, vpc, vbr])
        oe.call('MDRV_IPU_Get_Full_Fw_Info', [oblk, opc, obr])
        res.eq(f'{tag}:{sname} Full_Fw_Info blk', oe.ko.read(oblk, 48), ve.ko.read(vblk, 48))
        res.eq(f'{tag}:{sname} Full_Fw_Info pc_va', oe.ko.u32(opc), ve.ko.u32(vpc))
        res.eq(f'{tag}:{sname} Full_Fw_Info br_va', oe.ko.u32(obr), ve.ko.u32(vbr))

        all_addrs = no_generator(sorted(ve.touched_mmio | oe.touched_mmio))
        if CLOCKS_BY_FRAMEWORK:
            want, got = clock_levels(ve, oe, marks)
            res.eq(f'{tag}:{sname} clocks', got, want)
        res.eq(f'{tag}:{sname} final regs',
               {a: oe.rd32(a & ~3) for a in all_addrs},
               {a: ve.rd32(a & ~3) for a in all_addrs})
        res.eq(f'{tag}:{sname} sleeps', oe.sleeps, ve.sleeps)

        def first_idx(writes, addr, val=None):
            for i, (a, _, wv) in enumerate(writes):
                if a == addr and (val is None or wv == val):
                    return i
            return -1

        w = oe.mmio_writes
        idx_pwr = first_idx(w, riu_va(0x101E, 0x1F), 0x0100)
        idx_pll = first_idx(w, riu_va(0x1035, 0x62), 0x0001)
        idx_clk = first_idx(w, riu_va(0x1038, 0x50), 0x0000)
        if CLOCKS_BY_FRAMEWORK:     # the writes before it: its start comes before the reset's write
            idx_clk = clock_starts[0] - 0.5 if clock_starts else -1
        idx_rst = first_idx(w, riu_va(0x1530, 0x00), 0x00)
        idx_w0s = first_idx(w, IPU_VA + 0x614104)
        idx_w0e = first_idx(w, IPU_VA + 0x614108)
        idx_w0t = first_idx(w, IPU_VA + 0x61410C)
        idx_w0en = first_idx(w, IPU_VA + 0x614100, 1)
        idx_w1s = first_idx(w, IPU_VA + 0x614114)
        idx_w1e = first_idx(w, IPU_VA + 0x614118)
        idx_w1t = first_idx(w, IPU_VA + 0x61411C)
        idx_w1en = first_idx(w, IPU_VA + 0x614110, 1)
        idx_vec = first_idx(w, IPU_VA + 0x420044)
        idx_hl = first_idx(w, IPU_VA + 0x4200C4)
        idx_hh = first_idx(w, IPU_VA + 0x4200C8)
        idx_run = first_idx(w, IPU_VA + 0x42004C, 1)

        sleep_at = sleep_marks['o'][0][2] if sleep_marks['o'] else -1
        res.check(f'{tag}:{sname} power->sleep->pll/clk->reset',
                  0 <= idx_pwr < sleep_at <= idx_pll < idx_rst and sleep_at <= idx_clk < idx_rst,
                  f'pwr={idx_pwr} sleep={sleep_at} pll={idx_pll} clk={idx_clk} rst={idx_rst}')
        res.check(f'{tag}:{sname} win0 setup before enable',
                  max(idx_w0s, idx_w0e, idx_w0t) < idx_w0en,
                  f'setup=({idx_w0s},{idx_w0e},{idx_w0t}) en={idx_w0en}')
        res.check(f'{tag}:{sname} win1 setup before enable',
                  max(idx_w1s, idx_w1e, idx_w1t) < idx_w1en,
                  f'setup=({idx_w1s},{idx_w1e},{idx_w1t}) en={idx_w1en}')
        res.check(f'{tag}:{sname} windows+vec+heap before core_run',
                  max(idx_w0en, idx_w1en, idx_vec, idx_hl, idx_hh) < idx_run and idx_run == len(w) - 1,
                  f'run={idx_run}/{len(w) - 1}')

    test_init('MDRV_IPU_Init', 0x09100000, 0x09200000, 0x095FFFFF)

    # 8. Shutdown_RISCV_IPU with non-immediate bus-drain polling (3 busy polls per port)
    ve, oe = make_ipu_env(vendor_ko), make_ipu_env(ours_ko)
    poll_counts = {'v': {0x611020: 0, 0x611120: 0}, 'o': {0x611020: 0, 0x611120: 0}}
    for key, env in (('v', ve), ('o', oe)):
        env.call('MDRV_IPU_MappingIO')
        env.wr32(IPU_VA + 0x420008, 0xFF)
        env.riu_wr8(0x1530, 0x00, 0x00, 0)
        env.riu_wr8(0x1038, 0x50, 0x00, 0)
        env.clear_trace()
        env.mark = env.clock_mark()
        for port_off in (0x611020, 0x611120):
            def make_cb(k, po):
                def cb(e, addr, sz):
                    poll_counts[k][po] += 1
                    e.wr32(addr, 0x2 if poll_counts[k][po] <= 3 else 0x3)
                return cb
            env.on_mmio_read(IPU_VA + port_off, make_cb(key, port_off))

    # its r0 is mi_ipu DestroyFirmware's result (stock's leaves 0 there)
    res.eq(f'{tag}:Shutdown ret', oe.call('MDRV_IPU_Shutdown_RISCV_IPU'), ve.call('MDRV_IPU_Shutdown_RISCV_IPU'))
    res.eq(f'{tag}:Shutdown writes', writes_but_generator(oe.mmio_writes), writes_but_generator(ve.mmio_writes))
    if CLOCKS_BY_FRAMEWORK:
        want, got = clock_levels(ve, oe, (ve.mark, oe.mark))
        res.eq(f'{tag}:Shutdown clocks', got, want)
    res.eq(f'{tag}:Shutdown poll_counts', poll_counts['o'], poll_counts['v'])
    res.eq(f'{tag}:Shutdown final regs',
           (oe.rd32(IPU_VA + 0x420008), oe.riu_rd8(0x1530, 0x00)) + (() if CLOCKS_BY_FRAMEWORK else (oe.riu_rd8(0x1038, 0x50),)),
           (ve.rd32(IPU_VA + 0x420008), ve.riu_rd8(0x1530, 0x00)) + (() if CLOCKS_BY_FRAMEWORK else (ve.riu_rd8(0x1038, 0x50),)))

    # 8b. a port that never drains: stock polls for ever, ours waits its bounded time and stops the core
    ve, oe = make_ipu_env(vendor_ko), make_ipu_env(ours_ko)
    for env in (ve, oe):
        env.call('MDRV_IPU_MappingIO')
        env.wr32(IPU_VA + 0x420008, 0xFF)
        env.riu_wr8(0x1530, 0x00, 0x00, 0)
        env.riu_wr8(0x1038, 0x50, 0x00, 0)
        env.clear_trace()
        env.on_mmio_read(IPU_VA + 0x611020, lambda e, addr, sz: e.wr32(addr, 0x2))
    try:
        ve.call('MDRV_IPU_Shutdown_RISCV_IPU', limit=2_000_000)
        stock_end = 'returned'
    except RuntimeError:
        stock_end = 'never returns'
    oe.call('MDRV_IPU_Shutdown_RISCV_IPU', limit=200_000_000)
    # the IPU's clock stopped: on 7.3 as its register holds it, (source while running, else None; running)
    stopped = oe.clock_level('ipu') if CLOCKS_BY_FRAMEWORK else oe.riu_rd8(0x1038, 0x50)
    res.decided(f'{tag}:Shutdown, port 0 never drains', 'bounded wait, the core stopped',
                stock_end, (oe.rd32(IPU_VA + 0x420008), oe.riu_rd8(0x1530, 0x00), stopped),
                'never returns', (0, 0xFF, (None, False) if CLOCKS_BY_FRAMEWORK else 0x01))

    # 9. MDRV_IPU_clr_irq (static + dynamic W1C models)
    for case_name, r13_init, top_mask, w1c in (
        ('clr_irq_fix_r13_idle', 0x0000, 0x00000000, False),
        ('clr_irq_keep_r13_idle', 0x1000, 0x00000000, False),
        ('clr_irq_all_bits_static', 0x0123,
         (1 << 0) | (1 << 1) | (1 << 2) | (1 << 3) | (1 << 4) | (1 << 5) |
         (1 << 6) | (1 << 7) | (1 << 8) | (1 << 9) | (1 << 10) | (1 << 31), False),
        ('clr_irq_w1c_hw', 0x1000, (1 << 0) | (1 << 2) | (1 << 3) | (1 << 9) | (1 << 10), True),
    ):
        ve, oe = make_ipu_env(vendor_ko), make_ipu_env(ours_ko)
        for env in (ve, oe):
            env.call('MDRV_IPU_MappingIO')
            env.riu_wr16(0x1530, 0x13, r13_init)
            env.wr32(IPU_VA + 0x420040, top_mask)
            for idx, (iid, sts_off, clr_off) in enumerate(IRQ_TABLE):
                env.wr32(IPU_VA + sts_off, (1 << (idx % 16)) | (1 << ((idx + 17) % 32)))
                env.wr32(IPU_VA + clr_off, 0x00010000 if not w1c else 0)
                if w1c:
                    def make_w1c(so):
                        def cb(e, addr, sz, val):
                            e.wr32(IPU_VA + so, e.rd32(IPU_VA + so) & ~val)
                        return cb
                    env.on_mmio_write(IPU_VA + clr_off, make_w1c(sts_off))
            env.clear_trace()

        res.eq(f'{tag}:{case_name} ret', oe.call('MDRV_IPU_clr_irq'), ve.call('MDRV_IPU_clr_irq'))
        res.eq(f'{tag}:{case_name} log count', len(oe.logs), len(ve.logs))
        res.eq(f'{tag}:{case_name} 1530.13', oe.riu_rd16(0x1530, 0x13), ve.riu_rd16(0x1530, 0x13))
        if case_name == 'clr_irq_keep_r13_idle':
            res.eq(f'{tag}:{case_name} writes', oe.mmio_writes, ve.mmio_writes)
        res.eq(f'{tag}:{case_name} sts+clr regs',
               [(oe.rd32(IPU_VA + s), oe.rd32(IPU_VA + c)) for _, s, c in IRQ_TABLE],
               [(ve.rd32(IPU_VA + s), ve.rd32(IPU_VA + c)) for _, s, c in IRQ_TABLE])
        if w1c:
            for iid, s, _ in IRQ_TABLE:
                if top_mask & (1 << iid):
                    res.eq(f'{tag}:{case_name} id={iid} cleared', oe.rd32(IPU_VA + s), 0)

    # 9b. groups raised while group 2 is cleared: one above it (4) and one below it (1). Stock reads the top status again
    #     for each bit, so it clears 4 in the same call and leaves 1 raised; ours does the same.
    finals = {}
    for key, ko in (('v', vendor_ko), ('o', ours_ko)):
        env = make_ipu_env(ko)
        env.call('MDRV_IPU_MappingIO')
        env.riu_wr16(0x1530, 0x13, 0x1000)
        env.wr32(IPU_VA + 0x420040, 1 << 2)
        for iid, sts_off, clr_off in IRQ_TABLE:
            env.wr32(IPU_VA + sts_off, 0x5 if iid == 2 else 0)
            env.wr32(IPU_VA + clr_off, 0)

            def w1c(e, addr, sz, val, so=sts_off, raise_more=(iid == 2)):
                e.wr32(IPU_VA + so, e.rd32(IPU_VA + so) & ~val)
                if raise_more and not e.rd32(IPU_VA + 0x420040) & (1 << 4):
                    e.wr32(IPU_VA + 0x420040, e.rd32(IPU_VA + 0x420040) | (1 << 4) | (1 << 1))
                    e.wr32(IPU_VA + 0x4200B4, 0x30)     # group 4's source
                    e.wr32(IPU_VA + 0x420060, 0x30)     # group 1's source
            env.on_mmio_write(IPU_VA + clr_off, w1c)
        env.clear_trace()
        ret = env.call('MDRV_IPU_clr_irq')
        finals[key] = (ret, len(env.logs), [env.rd32(IPU_VA + st) for _, st, _ in IRQ_TABLE])
    res.eq(f'{tag}:clr_irq group raised during the clear', finals['o'], finals['v'])
    res.check(f'{tag}:clr_irq group raised during the clear: stock clears 4, leaves 1',
              finals['v'][2][IRQ_TABLE.index((4, 0x4200B4, 0x4200AC))] == 0
              and finals['v'][2][IRQ_TABLE.index((1, 0x420060, 0x420058))] == 0x30, str(finals['v']))


def run_frame_dt_dev_compare(res, vendor_ko, ours_ko, tag):
    """Compare our frame DT and device helpers directly against vendor mhal.ko's DT/device callers."""
    # 1. DT reg resource: vendor DrvJPDModuleInit + JPD_OS_GetResourceBank(0, out) vs ours mhal_dt_reg("sstar,njpd", 0)
    ve, oe = make_ipu_env(vendor_ko), make_ipu_env(ours_ko)
    ve.call('DrvJPDModuleInit')
    vbank_out = ve.ko.alloc(bytes(8))
    v_reg_rc = s32(ve.call('JPD_OS_GetResourceBank', [0, vbank_out]))
    np_jpd = oe.call('mhal_dt_find', [oe.ko.alloc(b'sstar,njpd\0')])
    res_buf = oe.ko.alloc(bytes(40))
    rc_reg = s32(oe.call('mhal_dt_reg', [np_jpd, 0, res_buf]))
    res_start, res_end = struct.unpack('<QQ', oe.ko.read(res_buf, 16))
    v_start, v_len = ve.of_reg_reads[0][2], ve.of_reg_reads[0][3]
    res.eq(f'{tag}:DT reg(sstar,njpd) vs vendor JPD_OS_GetResourceBank',
           (rc_reg, oe.of_reg_reads, res_start, res_end),
           (v_reg_rc, ve.of_reg_reads, v_start, v_start + v_len - 1))

    # 2. DT IRQ lookup: vendor DRV_DIVP_OS_Init + MHAL_DIVP_GetIrqNum vs ours mhal_dt_find_pdev + mhal_dt_irq
    ve, oe = make_ipu_env(vendor_ko), make_ipu_env(ours_ko)
    ve.call('DRV_DIVP_OS_Init')
    virq_p = ve.ko.alloc(bytes(4))
    ve.call('MHAL_DIVP_GetIrqNum', [virq_p])
    v_irq = ve.ko.u32(virq_p)

    node_out = oe.ko.alloc(bytes(4))
    pdev_dip = oe.call('mhal_dt_find_pdev', [oe.ko.alloc(b'sstar,dip\0'), node_out])
    o_irq = oe.call('mhal_dt_irq', [oe.ko.u32(node_out), 0])
    res.check(f'{tag}:DT find_pdev(sstar,dip) non-NULL', pdev_dip != 0)
    res.eq(f'{tag}:DT irq(sstar,dip) vs vendor DRV_DIVP_OS_Init', o_irq, v_irq)

    # 3. DT clocks enable/disable: vendor DRV_DIVP_OS_ClkOn/Off vs ours mhal_dt_clks_enable/disable
    ve.clear_trace(); oe.clear_trace()
    ve.call('DRV_DIVP_OS_ClkOn')
    v_clk_on = [(op, name) for op, name, _ in ve.clk_ops if op in ('prepare', 'enable')]
    ve.clear_trace()
    ve.call('DRV_DIVP_OS_ClkOff')
    v_clk_off = [(op, name) for op, name, _ in ve.clk_ops if op in ('disable', 'unprepare', 'put')]

    clk_set = oe.ko.alloc(bytes(16))
    rc_on = s32(oe.call('mhal_dt_clks_enable', [oe.ko.u32(node_out), clk_set]))
    o_clk_on = [(op, name) for op, name, _ in oe.clk_ops if op in ('prepare', 'enable')]
    oe.clear_trace()
    oe.call('mhal_dt_clks_disable', [clk_set])
    o_clk_off = [(op, name) for op, name, _ in oe.clk_ops if op in ('disable', 'unprepare', 'put')]
    res.eq(f'{tag}:DT clks enable(sstar,dip) vs vendor DRV_DIVP_OS_ClkOn', (rc_on, o_clk_on), (0, v_clk_on))
    res.eq(f'{tag}:DT clks disable(sstar,dip) vs vendor DRV_DIVP_OS_ClkOff', o_clk_off, v_clk_off)

    # 4. Misc + sysfs twin device: vendor mstar_sensorif_probe/remove vs ours mhal_misc_dev_register/unregister
    ve, oe = make_ipu_env(vendor_ko), make_ipu_env(ours_ko)
    vpdev = ve.make_dt_pdev('sstar,sensorif')
    opdev = oe.make_dt_pdev('sstar,sensorif')
    v_pr = s32(ve.call('mstar_sensorif_probe', [vpdev]))

    md_buf = oe.ko.alloc(bytes(192))
    fops_buf = oe.ko.alloc(bytes(128))
    o_pr = s32(oe.call('mhal_misc_dev_register', [
        md_buf, oe.ko.alloc(b'sensorif\0'), fops_buf, opdev,
        oe.ko.alloc(b'sensorif0\0'), 1, 0,
    ]))

    def misc_state(env):
        return (
            sorted(env.misc_devs.keys()),
            sorted(name for _, name in env.chr_regions.values()),
            sorted((d['class_name'], d['name']) for d in env.devices.values()),
        )

    res.eq(f'{tag}:misc+sysfs register vs vendor mstar_sensorif_probe',
           (o_pr, misc_state(oe)), (v_pr, misc_state(ve)))

    ve.call('mstar_sensorif_remove', [vpdev])
    oe.call('mhal_misc_dev_unregister', [md_buf])
    res.eq(f'{tag}:misc+sysfs unregister vs vendor mstar_sensorif_remove',
           misc_state(oe), misc_state(ve))

    # 5. Character device + own class: vendor mload_init/cleanup vs ours mhal_chr_dev_register/unregister
    ve, oe = make_ipu_env(vendor_ko), make_ipu_env(ours_ko)
    v_mi = s32(ve.call('mload_init'))

    cd_buf = oe.ko.alloc(bytes(192))
    fops_buf = oe.ko.alloc(bytes(128))
    # struct mhal_chr_dev_cfg: name, region_name, own_class_name, count, fixed_devt, skip_region_alloc(bool+pad), fops, parent, drvdata
    cfg_buf = oe.ko.alloc(struct.pack(
        '<IIIIIIIII',
        oe.ko.alloc(b'mload\0'),
        oe.ko.alloc(b'chr_arr_dev\0'),
        oe.ko.alloc(b'chardrv\0'),
        1, 0, 0, fops_buf, 0, 0,
    ))
    o_mi = s32(oe.call('mhal_chr_dev_register', [cd_buf, cfg_buf]))

    def chr_state(env):
        return (
            sorted(env.chr_regions.values()),
            len(env.cdevs),
            sorted(env.classes.values()),
            sorted((d['class_name'], d['name']) for d in env.devices.values()),
        )

    res.eq(f'{tag}:chr_dev register vs vendor mload_init',
           (o_mi, chr_state(oe)), (v_mi, chr_state(ve)))

    ve.call('mload_cleanup')
    oe.call('mhal_chr_dev_unregister', [cd_buf])
    res.eq(f'{tag}:chr_dev unregister vs vendor mload_cleanup',
           chr_state(oe), chr_state(ve))


def run_frame_suite(res, vendor_ko, ours_ko, tag='frame'):
    """Compare INIT frame services (params, IMI heap, ISRCB, init/exit, DT/dev)."""
    # 1. All 33 module parameters: exact metadata on all 33, exact defaults on 32 operational params
    vp = read_elf_params(vendor_ko)
    op = read_elf_params(ours_ko)
    res.eq(f'{tag}:__param count', len(op), len(vp))
    res.eq(f'{tag}:__param metadata (all 33)',
           {k: (v['perm'], v['level'], v['flags'], v['ops']) for k, v in op.items()},
           {k: (v['perm'], v['level'], v['flags'], v['ops']) for k, v in vp.items()})
    res.eq(f'{tag}:__param operational defaults (32)',
           {k: v['default'] for k, v in op.items() if k != 'mhal_module_version'},
           {k: v['default'] for k, v in vp.items() if k != 'mhal_module_version'})
    res.check(f'{tag}:__param mhal_module_version non-empty',
              isinstance(op['mhal_module_version']['default'], str) and
              len(op['mhal_module_version']['default']) > 0,
              repr(op['mhal_module_version']['default']))

    # 2. IMI heap: full functional & edge-case compare
    ve, oe = make_ipu_env(vendor_ko), make_ipu_env(ours_ko)
    res.eq(f'{tag}:ImiHeapQueryMaxFree initial', oe.call('ImiHeapQueryMaxFree', [0]),
           ve.call('ImiHeapQueryMaxFree', [0]))
    res.eq(f'{tag}:ImiHeapFree unused', s32(oe.call('ImiHeapFree', [0, 0])),
           s32(ve.call('ImiHeapFree', [0, 0])))

    vout, oout = ve.ko.alloc(bytes(4)), oe.ko.alloc(bytes(4))
    ve.ko.write(vout, struct.pack('<I', 0x11223344))
    oe.ko.write(oout, struct.pack('<I', 0x11223344))
    res.eq(f'{tag}:ImiHeapMalloc(0) ret', s32(oe.call('ImiHeapMalloc', [0, 0, oout])),
           s32(ve.call('ImiHeapMalloc', [0, 0, vout])))
    res.eq(f'{tag}:ImiHeapMalloc(0) out', oe.ko.u32(oout), ve.ko.u32(vout))

    res.eq(f'{tag}:ImiHeapMalloc(0x20001) ret', s32(oe.call('ImiHeapMalloc', [0, 0x20001, oout])),
           s32(ve.call('ImiHeapMalloc', [0, 0x20001, vout])))
    res.eq(f'{tag}:ImiHeapMalloc(0x20001) out', oe.ko.u32(oout), ve.ko.u32(vout))

    res.eq(f'{tag}:ImiHeapMalloc(0x20000) ret', s32(oe.call('ImiHeapMalloc', [0, 0x20000, oout])),
           s32(ve.call('ImiHeapMalloc', [0, 0x20000, vout])))
    res.eq(f'{tag}:ImiHeapMalloc(0x20000) out', oe.ko.u32(oout), ve.ko.u32(vout))
    res.eq(f'{tag}:ImiHeapQueryMaxFree full', oe.call('ImiHeapQueryMaxFree', [0]),
           ve.call('ImiHeapQueryMaxFree', [0]))
    res.eq(f'{tag}:ImiHeapFree(0) full', s32(oe.call('ImiHeapFree', [0, 0])),
           s32(ve.call('ImiHeapFree', [0, 0])))
    res.eq(f'{tag}:ImiHeapQueryMaxFree after full free', oe.call('ImiHeapQueryMaxFree', [0]),
           ve.call('ImiHeapQueryMaxFree', [0]))

    # 3-way coalescing (free A, free C, free B)
    offs_v, offs_o = [], []
    for sz in (0x4000, 0x6000, 0x8000):
        res.eq(f'{tag}:ImiHeapMalloc({sz:#x}) ret', s32(oe.call('ImiHeapMalloc', [0, sz, oout])),
               s32(ve.call('ImiHeapMalloc', [0, sz, vout])))
        offs_v.append(ve.ko.u32(vout))
        offs_o.append(oe.ko.u32(oout))
    res.eq(f'{tag}:ImiHeap 3-split offs', offs_o, offs_v)
    for idx in (0, 2, 1):
        res.eq(f'{tag}:ImiHeapFree(idx={idx})', s32(oe.call('ImiHeapFree', [0, offs_o[idx]])),
               s32(ve.call('ImiHeapFree', [0, offs_v[idx]])))
        res.eq(f'{tag}:ImiHeapMaxFree(after idx={idx})', oe.call('ImiHeapQueryMaxFree', [0]),
               ve.call('ImiHeapQueryMaxFree', [0]))

    # First-fit hole reuse
    h_o, h_v = [], []
    for sz in (0x1000, 0x2000, 0x1000):
        oe.call('ImiHeapMalloc', [0, sz, oout]); h_o.append(oe.ko.u32(oout))
        ve.call('ImiHeapMalloc', [0, sz, vout]); h_v.append(ve.ko.u32(vout))
    oe.call('ImiHeapFree', [0, h_o[1]])
    ve.call('ImiHeapFree', [0, h_v[1]])
    oe.call('ImiHeapMalloc', [0, 0x1800, oout])
    ve.call('ImiHeapMalloc', [0, 0x1800, vout])
    res.eq(f'{tag}:ImiHeap first-fit hole', oe.ko.u32(oout), ve.ko.u32(vout))
    for a, b in zip((h_o[0], oe.ko.u32(oout), h_o[2]), (h_v[0], ve.ko.u32(vout), h_v[2])):
        oe.call('ImiHeapFree', [0, a])
        ve.call('ImiHeapFree', [0, b])

    # Exhaust 17-segment table: 16 splits ok, 17th split returns -2 without touching *out, exact-fit ok
    ve.clear_trace(); oe.clear_trace()
    for i in range(16):
        res.eq(f'{tag}:ImiHeap spare[{i}] ret', s32(oe.call('ImiHeapMalloc', [0, 0x100, oout])),
               s32(ve.call('ImiHeapMalloc', [0, 0x100, vout])))
    sentinel = 0xCAFEBABE
    oe.ko.write(oout, struct.pack('<I', sentinel))
    ve.ko.write(vout, struct.pack('<I', sentinel))
    res.eq(f'{tag}:ImiHeap 17th split ret (-2)', s32(oe.call('ImiHeapMalloc', [0, 0x100, oout])),
           s32(ve.call('ImiHeapMalloc', [0, 0x100, vout])))
    res.eq(f'{tag}:ImiHeap 17th split *out untouched', oe.ko.u32(oout), ve.ko.u32(vout))
    res.check(f'{tag}:ImiHeap 17th split warned', len(oe.logs) > 0, str(oe.logs))
    rem_sz = 0x20000 - 16 * 0x100
    res.eq(f'{tag}:ImiHeap exact-fit 17th block', s32(oe.call('ImiHeapMalloc', [0, rem_sz, oout])),
           s32(ve.call('ImiHeapMalloc', [0, rem_sz, vout])))
    res.eq(f'{tag}:ImiHeap exact-fit offset', oe.ko.u32(oout), ve.ko.u32(vout))

    # 3. ISRCB 60x8 registry
    cb_hits = {'v': [], 'o': []}

    def make_isrcb_env(ko_path, key):
        def on_cb(m, a):
            cb_hits[key].append(a[0])
            return 0
        e = make_ipu_env(ko_path, extra_handlers={'__test_isrcb_fn': on_cb})
        return e, e.ko.add_stub('__test_isrcb_fn')

    ve, vcb = make_isrcb_env(vendor_ko, 'v')
    oe, ocb = make_isrcb_env(ours_ko, 'o')
    res.eq(f'{tag}:ISRCB_EarlyInit', oe.call('ISRCB_EarlyInit'), ve.call('ISRCB_EarlyInit'))

    for ev_id in (0, 0x18, 59):
        vh, oh = [], []
        for slot in range(8):
            h_v = ve.call('ISRCB_RegisterCallback', [ev_id, vcb, 0x1000 + ev_id * 16 + slot])
            h_o = oe.call('ISRCB_RegisterCallback', [ev_id, ocb, 0x1000 + ev_id * 16 + slot])
            res.check(f'{tag}:ISRCB reg(id={ev_id},slot={slot}) non-NULL', h_v != 0 and h_o != 0)
            vh.append(h_v); oh.append(h_o)
        res.eq(f'{tag}:ISRCB reg 9th NULL(id={ev_id})',
               oe.call('ISRCB_RegisterCallback', [ev_id, ocb, 0x9999]),
               ve.call('ISRCB_RegisterCallback', [ev_id, vcb, 0x9999]))

        cb_hits['v'].clear(); cb_hits['o'].clear()
        ve.call('ISRCB_Proc', [ev_id]); oe.call('ISRCB_Proc', [ev_id])
        res.eq(f'{tag}:ISRCB_Proc(id={ev_id}) 8 hits', cb_hits['o'], cb_hits['v'])

        ve.call('ISRCB_UnRegisterCallback', [vh[3]])
        oe.call('ISRCB_UnRegisterCallback', [oh[3]])
        cb_hits['v'].clear(); cb_hits['o'].clear()
        ve.call('ISRCB_Proc', [ev_id]); oe.call('ISRCB_Proc', [ev_id])
        res.eq(f'{tag}:ISRCB_Proc(id={ev_id}) after unreg 3', cb_hits['o'], cb_hits['v'])

        h_v2 = ve.call('ISRCB_RegisterCallback', [ev_id, vcb, 0x7777])
        h_o2 = oe.call('ISRCB_RegisterCallback', [ev_id, ocb, 0x7777])
        res.eq(f'{tag}:ISRCB slot 3 reused(id={ev_id})', h_o2 == oh[3], h_v2 == vh[3])

    ve.call('ISRCB_EarlyInit'); oe.call('ISRCB_EarlyInit')
    cb_hits['v'].clear(); cb_hits['o'].clear()
    ve.call('ISRCB_Proc', [0x18]); oe.call('ISRCB_Proc', [0x18])
    res.eq(f'{tag}:ISRCB_Proc after EarlyInit', cb_hits['o'], cb_hits['v'])

    # Bounds/NULL safety on ours alone: verify live slot 0 survives OOB register, NULL/bogus unreg, and OOB Proc
    live_h = oe.call('ISRCB_RegisterCallback', [0, ocb, 0x4242])
    oob_h = oe.call('ISRCB_RegisterCallback', [60, ocb, 0x9999])
    oe.call('ISRCB_UnRegisterCallback', [0])
    oe.call('ISRCB_UnRegisterCallback', [0x1234])
    cb_hits['o'].clear()
    oe.call('ISRCB_Proc', [60])
    oob_hits = list(cb_hits['o'])
    oe.call('ISRCB_Proc', [0])
    live_hits = list(cb_hits['o'])
    res.eq(f'{tag}:ISRCB bounds/NULL safety on ours',
           (live_h != 0, oob_h, oob_hits, live_hits),
           (True, 0, [], [0x4242]))

    # 4. init_module / cleanup_module: every part's start and stop is caught and answers 0 at once on both modules.
    #    Ours starts the parts stock's camdriver_init starts, each once and by a direct call (no lookup by name;
    #    PNL's start under its own name, pnl_module_init),
    #    ISRCB_EarlyInit first and Isp_Driver_Init before IspMid_Driver_Init (IspMid's start asks ISP for its handle),
    #    and answers what stock's init_module answers; its unload stops the started parts in the reverse order.
    #    Decided: the unload also stops VIF and MIPITX, which stock leaves registered, and a
    #    start that fails stops the parts started before it and fails the load.
    from mhal_module_compare import PARTS
    stop_of = dict(zip(PARTS[1::2], PARTS[2::2]))
    stop_of[PARTS[0]] = None
    undone = ('DrvVif_Deinit', 'mipitx_module_exit')
    v_direct, v_hooks = lifecycle_targets(vendor_ko, 'camdriver_init')
    v_starts = v_direct | v_hooks
    v_ex_direct, v_ex_hooks = lifecycle_targets(vendor_ko, 'camdriver_exit')
    caught = set(PARTS)
    v_ret, _, v_calls = run_lifecycle_caught(vendor_ko, 'init_module', caught)
    o_ret, o_look, starts = run_lifecycle_caught(ours_ko, 'init_module', caught)
    res.eq(f'{tag}:init_module return vs vendor', o_ret, v_ret)
    res.eq(f'{tag}:init_module looks no part up by name', o_look, [])
    own_name = {'_DrvPnlModuleInit': 'pnl_module_init'}
    res.eq(f'{tag}:init_module starts the parts stock starts, each once', sorted(starts),
           sorted(own_name.get(n, n) for n in v_starts))
    res.check(f'{tag}:init_module starts ISRCB first, ISP before ISPMID',
              starts[:1] == ['ISRCB_EarlyInit'] and 'Isp_Driver_Init' in starts and 'IspMid_Driver_Init' in starts
              and starts.index('Isp_Driver_Init') < starts.index('IspMid_Driver_Init'), str(starts))
    _, _, v_stops = run_lifecycle_caught(vendor_ko, 'cleanup_module', caught)
    _, o_look, stops = run_lifecycle_caught(ours_ko, 'cleanup_module', caught)
    res.eq(f'{tag}:cleanup_module looks no part up by name', o_look, [])
    res.decided(f'{tag}:cleanup_module stops', 'VIF and MIPITX stopped too; the reverse of the starts',
                sorted(v_stops), stops, sorted(v_ex_direct | v_ex_hooks),
                [stop_of[n] for n in reversed(starts) if stop_of[n]])

    # a start that fails: stock goes on and returns 0, ours stops what started before it and fails
    v_ret, _, v_calls = run_lifecycle_caught(vendor_ko, 'init_module', caught, fail={'Isp_Driver_Init': -5})
    o_ret, _, o_calls = run_lifecycle_caught(ours_ko, 'init_module', caught, fail={'Isp_Driver_Init': -5})
    before = starts[:starts.index('Isp_Driver_Init')]
    res.decided(f'{tag}:init_module, Isp_Driver_Init fails', 'the start undone and failed',
                (v_ret, 'Isp_Driver_Exit' in v_calls, len(v_calls)), (o_ret, o_calls),
                (0, False, len(v_starts)),
                (-5, before + ['Isp_Driver_Init'] + [stop_of[n] for n in reversed(before) if stop_of[n]]))

    # 5. DT & device frame helpers compared directly against vendor mhal.ko
    run_frame_dt_dev_compare(res, vendor_ko, ours_ko, tag)


def lifecycle_targets(ko_path, fn_name):
    """(direct callees, looked-up names) of a frame function, read from its relocations in the ELF."""
    from elftools.elf.elffile import ELFFile
    direct, hooks = set(), set()
    with open(ko_path, 'rb') as fp:
        elf = ELFFile(fp)
        syms = list(elf.get_section_by_name('.symtab').iter_symbols())
        fn = next(x for x in syms if x.name == fn_name and x['st_info']['type'] == 'STT_FUNC')
        sec = elf.get_section(fn['st_shndx'])
        lo = fn['st_value'] & ~1
        hi = lo + fn['st_size']
        sdata = sec.data()
        for rel in elf.get_section_by_name('.rel' + sec.name).iter_relocations():
            if not lo <= rel['r_offset'] < hi:
                continue
            ts = syms[rel['r_info_sym']]
            if rel['r_info_type'] in (10, 30):          # R_ARM_THM_CALL, R_ARM_THM_JUMP24
                if not ts.name.startswith('find_exec_symbol'):
                    direct.add(ts.name)
            elif rel['r_info_type'] == 2 and isinstance(ts['st_shndx'], int):   # R_ARM_ABS32 to a string
                tsec = elf.get_section(ts['st_shndx'])
                if tsec['sh_type'] == 'SHT_NOBITS':
                    continue
                pos = ts['st_value'] + struct.unpack_from('<I', sdata, rel['r_offset'])[0]
                td = tsec.data()
                end = td.find(b'\0', pos)
                if 0 <= pos < end:
                    hooks.add(td[pos:end].decode('latin1'))
    return direct, hooks


def run_lifecycle_caught(ko_path, entry, names, fail=None):
    """Run entry with every function in names caught (recorded, returns 0, or fail[name]); (ret, lookups, calls)."""
    from unicorn import UC_HOOK_CODE
    from unicorn.arm_const import UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_R0
    from isp_world import own_names

    env = make_ipu_env(ko_path)
    own_names(env.ko)
    calls = []
    for name in sorted(names):
        if name not in env.ko.syms:
            continue
        addr = env.ko.syms[name] & ~1

        def caught(u, a, size, _, name=name):
            calls.append(name)
            u.reg_write(UC_ARM_REG_R0, (fail or {}).get(name, 0) & 0xFFFFFFFF)
            u.reg_write(UC_ARM_REG_PC, u.reg_read(UC_ARM_REG_LR))
        env.ko.u.hook_add(UC_HOOK_CODE, caught, begin=addr, end=addr)
    env.clear_trace()
    ret = s32(env.call(entry))
    return ret, list(env.find_symbol_calls), calls


def main():
    ap = argparse.ArgumentParser(description='Compare microcam-mhal frame + IPU against vendor mhal.ko')
    ap.add_argument('--vendor', default=DEF_VENDOR, help='vendor mhal.ko path')
    ap.add_argument('--ours', default=DEF_OURS, help='our full mhal.ko')
    ap.add_argument('-v', '--verbose', action='store_true')
    args = ap.parse_args()
    global CLOCKS_BY_FRAMEWORK
    CLOCKS_BY_FRAMEWORK = klayout.release(args.ours) != '4.9.227'

    res = Runner(verbose=args.verbose)

    if os.path.exists(args.ours):
        run_ipu_suite(res, args.vendor, args.ours, tag='mhal-ipu')
        run_frame_suite(res, args.vendor, args.ours, tag='mhal-frame')
    else:
        print(f'ERROR: missing ours module {args.ours}', file=sys.stderr)
        sys.exit(2)

    print(f'summary: {res.passed} passed, {res.failed} failed')
    sys.exit(1 if res.failed else 0)


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""Compare our ISP hal part against stock mhal.ko under ARM32 emulation.

Each hal entry point here is called on both modules after the world's bring-up, with
arguments across their ranges, once with direct register stores and once through a writer
as ispmid installs one; the return values and every register store or writer call must be
the same.

Usage: mhal_isp_hal_compare.py [--vendor KO] [--ours KO]
"""

import argparse
import struct
import sys
from pathlib import Path

import klayout  # noqa: E402
from isp_world import IQ_FILE, VENDOR, IspWorld, attr_record, bringup, buffer_read, hardware_view, riu_banks, words

ROOT = Path(__file__).resolve().parents[3]
OURS_KO = ROOT / 'kmods/microcam-mhal/mhal.ko'
WRITER = 0x148          # struct isp_hal: the writer pointer

EMPTY = ('ISP_RMUXSrc', 'ISP_GetISPCrop', 'ISP_SetISPCrop', 'ISP_SetWDMACrop', 'ISP_SetBayerScaler',
         'ISP_Raw_GatedClk', 'ISP_ISPDP_GatedClk', 'ISP_Kernel_GatedClk', 'ISP_DisableISPDPClk',
         'ISP_DisableRawDNClk', 'ISP_EnableRawDNWDMAClk', 'ISP_IQ_WBG_LSC_ALSC_SrcSel',
         'ISP_IQ_Init_Cfg_CameraOpen')


def grid(*axes):
    out = [()]
    for axis in axes:
        out = [a + (v,) for a in out for v in axis]
    return out


PIPES = range(4)


def wbg(mode, select, unity, gains):
    """isp-1-hal.md §10.2: u16 mode, u32 set select, {gain, offset} x 4, u8 unity."""
    return struct.pack('<HxxI8iB3x', mode, select, *gains, unity)


def inout(mode, w, h, crop, bayer, yc, rotation, hdr, post_3dnr, yuv, ack):
    """isp-1-hal.md §5.2: the channel's in/out mode record, the fields DrvIsp_InOutModeConfig reads; built in the
    module's layout when the call runs."""
    return lambda ko: attr_record(ko, {
        'mode': mode, 'plane_w': w, 'plane_h': h, 'in': words(*crop), 'bayer_phase': bayer, 'yuv_order': yc,
        'rotation': rotation, 'hdr_pipe': hdr, 'post_3dnr': post_3dnr, 'yuv': yuv, 'ack_tie': ack})


INOUT = [
    inout(0, 3840, 2160, (0, 0, 2160, 3840), 1, 0, 0, 0, 0, 0, 1),
    inout(0, 1920, 1080, (8, 4, 1072, 1912), 3, 1, 0, 0, 0, 1, 0),
    inout(2, 1920, 1080, (0, 0, 1080, 1920), 2, 0, 0, 0, 1, 1, 1),
    inout(0, 3840, 2160, (0, 0, 2160, 3840), 0, 0, 1, 1, 1, 0, 0),
    inout(0, 3840, 2160, (0, 0, 2160, 0x2100), 0, 0, 7, 1, 1, 1, 1),
    inout(3, 3840, 2160, (0, 0, 2160, 3840), 4, 1, 2, 1, 1, 0, 0),
    inout(0, 3840, 2160, (0, 0, 2160, 3840), 0, 0, 6, 0, 1, 0, 0),
    inout(0, 0, 0, (0, 0, 0, 0), 9, 2, 3, 1, 0, 1, 2),
]
# Bytes stand for a buffer the call gets a pointer to.
WBG = [
    wbg(1, 0, 0, (0x500, 0x10, 0x400, 0x20, 0x2100, 0x900, 0x7ff, -5)),
    wbg(0, 1, 0, (0x1fff, 0x7ff, 0x1, 0x0, 0x123, 0x456, 0x3000, 0x800)),
    wbg(1, 1, 1, (0x500, 0x10, 0x4000, 0x20, 0x3fff, 0x900, 0x123, 0)),
    wbg(0, 0, 1, (0, 0, 0x2abc, 0, 0x5000, 0, 0x3ffe, 0)),
]
# Registers a call reads back, set to each value before it: (bank, registers, values).
PRESETS = {
    'ISP_EnableISP_HDR': (0x1302, (0x0c,), (0, 0x8000)),
    'DrvIsp_HDREnable': (0x1302, (0x0c,), (0, 0x8000)),
    'HalIspGetInputMask': (0x1302, (0x0e, 0x0f), (0, 0x0100)),
    'HalIspInputMask': (0x1302, (0x0e, 0x0f), (0, 0x0101)),
    'DrvIsp_GetIspInputMask': (0x1302, (0x0e, 0x0f), (0, 0x0100)),
    'DrvIsp_SetIspInputMask': (0x1302, (0x0e, 0x0f), (0, 0x0101)),
    'HalIspVif_SensorMask': (0x1307, (0x08, 0x09, 0x0a, 0x0b), (0, 0x1a5)),
    'HalIspVif_GetSensorMask': (0x1305, (0x08, 0x0a), (0, 1)),
    'DrvIsp_GetDbgInputLineCnt': (0x1302, (0x27,), (0, 0x1234)),
    # The ISP clock generator byte, RIU + 0x207185: 1038.61[15:8].
    'HalClkgenCtrl': (0x1038, (0x61,), (0, 0xff00)),
    'HalClkgenGetFreq': (0x1038, (0x61,), (0, 0x1500, 0x1c00)),
    'HalIspSetClockRate': (0x1038, (0x61,), (0, 0xff00)),
    'DrvIsp_SetClockRate': (0x1038, (0x61,), (0xff00,)),
    # The WDMA routes 1303.10-17: all on VIF pipe 0, all on pipe 1, all off.
    'ISP_IrqResetIp': (0x1303, range(0x10, 0x18), (0, 1, 4)),
}
# Registers set once before a function's cases: (bank, register, value).
SETUP = {
    # WDMA idle; YUV-to-Bayer units 0 and 5 on; 1342.46 set for routes 0-3.
    'ISP_IrqResetIp': ((0x1302, 0x48, 0), (0x1309, 0x00, 1), (0x1309, 0x50, 1), (0x1342, 0x46, 0x0f)),
}
# Module state a call leaves, read after it: (symbol, offset).
READBACK = {
    'ISP_IrqResetIpFlag': (('gtIspFrameIntervalInfo', 0xb0c),),
}
# Registers outside the traced ISP banks, read after a call: (bank, register).
RIU_READBACK = {name: ((0x1038, 0x61),) for name in
                ('HalClkgenCtrl', 'HalIspSetClockRate', 'DrvIsp_SetClockRate')}
# 7.3: the generator is the clock framework's, and these calls without a device tree node leave it alone in ours
# (decided): the register read back is the one set before the call, on both.
# Returns no caller reads: ISP_IrqResetIp's is its last log's length in stock
# (callers HalIsp_InitSwIfWdma, HalIsp_DeinitSwIfWdma, ISP_IrqResetIpFlag, DrvIsp_ResetIp).
RET_IGNORED = {'ISP_IrqResetIp', 'DrvIspModuleSetClkByIndex', 'DrvIspModuleClkInit',
               'Isp_Driver_Exit'}   # r0 left over
RESET_FLAGS = (0, 1, 2, 4, 8, 0x10, 0x20, 0x80, 0x180, 0x280, 0x380, 0x100, 0x200, 0x400, 0x800, 0xfff)
HAL_CASES = [(n, ()) for n in EMPTY] + [
    ('ISP_EnableISP', grid(PIPES, (0, 1, 2))),
    ('ISP_BayerTopClkEnable', grid((0, 1, 5))),
    ('ISP_PixelTopClkEnable', grid((0, 1, 5))),
    ('ISP_DpcClkEnable', grid((0, 1, 5))),
    ('ISP_WdrClkEnable', grid((0, 1, 5))),
    ('ISP_Isp2SclEnable', grid((0, 1, 5))),
    ('ISP_InterfaceClkEnable', grid(PIPES, (0, 3))),
    ('ISP_SWReset', grid(PIPES, (0, 1))),
    ('ISP_IrqResetSwIf', grid(PIPES, (0, 1))),
    ('ISP_LatchMode', grid((0, 1, 3))),
    ('ISP_EnableDblBuf', grid((0,), (0, 1, 2))),
    ('ISP_ICPASync', grid(PIPES, (0, 1, 3))),
    ('ISP_SenDataType', grid((0, 1), (0, 1, 2))),
    ('ISP_SenYCOrder', grid((0, 1), (0, 1, 2))),
    ('ISP_SenFmtConv', grid(range(9))),
    ('ISP_SenBayerFmt', grid((0, 1), range(5))),
    ('ISP_SenRGBIRFmt', grid((0, 5, 7, 8))),
    ('ISP_SenDataPrecision', grid(range(17), (1, 6))),
    ('ISP_InputImageResolution', [(p, 3839, 2159) for p in PIPES] + [(0, 0x2fff, 0x1234)]),
    ('ISP_WMUXSrc', [(0, 7), (0, 3)]),
    ('ISP_SetLineCountInt0', grid((0, 100, 0x1ffe, 0x1fff, 0x5000))),
    ('ISP_SetIspOutputLineCountInt', grid((0, 1, 2), (0, 1, 0x1fff, 0x2000, 0x3000))),
    ('ISP_SetHDRBufLineCountY', grid((0, 0xfffe, 0xffff, 0x10000))),
    ('ISP_SetHDRCoreLineCountY', grid((0, 0xfffe, 0xffff, 0x10000))),
    ('ISP_EnableISP_HDR', grid((1, 0))),
    ('ISP_SaveDebugValue', grid((0x1234,))),
    ('ISP_Gamma16to12_Enable', grid((0, 1, 2))),
    ('ISP_IQEnable', grid(range(0x18), (0, 1))),
    ('HalIsp_ApplyIspBypassMode', [()]),
    ('ISP_IQ_WBG_Cfg', [(c,) for c in WBG]),
    ('ISP_IQ_Init_Cfg', [()]),
    ('HalIspGetInputMask', grid(range(3))),
    ('HalIspInputMask', grid(range(3), (0, 2))),
    ('HalIspVif_SensorMask', grid(range(5), (0, 0x5a))),
    ('HalIspVif_GetSensorMask', [()]),
    ('ISP_ConfigIspPipeSrcMux', grid(range(9), (0, 3, 4, 7), (0, 2, 3, 9))),
    ('ISP_IrqResetIp', grid(RESET_FLAGS)),
    ('HalIsp_InitReg', [()]),
    ('ISP_IrqResetIpFlag', [(struct.pack('<I', v),) for v in (0, 0x101, 0x8212, 0x80, 0x8000)]),
]
DRV_CASES = [
    ('DrvIsp_SaveDebugValue', grid((0x55aa,))),
    ('DrvIsp_SetWdrClk', grid((0, 1))),
    ('DrvIsp_HDREnable', grid((1, 0))),
    ('DrvIsp_ConfigAckTie1', grid((0, 5))),
    ('DrvIspEnableHwRegShadow', [(0, 0, 0), (0, 1, 0)]),
    ('DrvIsp_Init_Cfg_CameraOpen', [()]),
    ('DrvIsp_ApplyIspBypassMode', [()]),
    ('DrvIsp_ApplyDGain', [(WBG[0], 0, 0x12345, 0x400, 0x30000), (WBG[2], 1, 0, 0x2ffff, 0)]),
    ('DrvIsp_GetIspInputMask', grid((0, 1))),
    ('DrvIsp_SetIspInputMask', grid((0, 1), (0, 1))),
    ('DrvIsp_Vif_InputMask', grid((1,), (0, 0x0f))),
    ('DrvIsp_Vif_GetInputMask', [()]),
    ('DrvIsp_ConfigIspPipeSrcMux', [(0, 4, 3), (2, 1, 1)]),
    ('DrvIsp_PowerOff', [(0,)]),
    ('DrvIsp_PowerOn', [(0,)]),
    ('DrvIsp_PowerOffYuvPipe', [()]),
    ('DrvIsp_GetDbgInputLineCnt', [()]),
    ('DrvIsp_InitHw', [(0, 0, 0)]),
    ('DrvIsp_InOutModeConfig', [(c,) for c in INOUT]),
    ('DrvIsp_Suspend', [()]),
    ('DrvIsp_Resume', [()]),
]
# Entry points without a handle.
PLAIN_CASES = [
    ('_DrvIsp_IsFrameMode', grid(range(7))),
    ('HalIspGetSupportClockNum', [()]),
    ('DrvIsp_GetSupportClockNum', [()]),
    ('HalIspGetDefaultClock', [(bytes(4),)]),
    ('DrvIsp_GetDefaultClock', [(bytes(4),)]),
    ('HalClkgenCtrl', grid((0, 1, 2, 3), (0, 3, 7, 9), (0, 1))),
    ('HalClkgenGetFreq', grid((0, 1), (bytes(4),), (bytes(1),))),
    ('HalIspSetClockRate', grid((0, 480000000, 432000000, 172800000, 72000000, 1234))),
    ('DrvIsp_SetClockRate', grid((0, 480000000, 432000000, 172800000, 72000000, 1234))),
]

# The kernel glue, once, in this order: it changes the module state the next call reads.
GLUE = [
    ('isp_clk show', 'sysfs', ('isp_clk',)),
    ('isp_clk 480 MHz', 'sysfs', ('isp_clk', '480000000')),
    ('isp_clk show', 'sysfs', ('isp_clk',)),
    ('isp_clk no such rate', 'sysfs', ('isp_clk', '123')),
    ('isp_clk off', 'sysfs', ('isp_clk', '0')),
    ('isp_clk 432 MHz', 'sysfs', ('isp_clk', '432000000')),
    ('DrvIspModuleGetClkRate', 'call', ()),
    ('DrvIspModuleGetClkIndex', 'call', ()),
    ('DrvIsp_GetIrqNum', 'call', ()),
    ('Isp_Clock_Suspend', 'call', ()),
    ('Isp_Clock_Suspend', 'call', ()),
    ('DrvIspModuleGetClkIndex', 'call', ()),
    ('Isp_Clock_Resume', 'call', ()),
    ('Isp_Clock_Resume', 'call', ()),
    ('platform suspend', 'pm', ('isp', 12)),
    ('platform resume', 'pm', ('isp', 16)),
    ('no preset index', 'poke', ('g_s32PreSetClkIdx', 0xffffffff)),
    ('no preset rate', 'poke', ('g_u32PreSetClkRate', 0)),
    ('DrvIspModuleGetClkRate', 'call', ()),
    ('DrvIspModuleGetClkIndex', 'call', ()),
    ('DrvIspModuleClkInit', 'call', ()),
    ('Isp_Clock_Resume', 'call', ()),
    ('DrvIspModuleSetClkByIndex', 'call', (0, 9)),
    ('DrvIspModuleSetClkByIndex', 'call', (0, 6)),
    ('DrvIspModuleGetClkRate', 'call', ()),
    ('isp_clk show', 'sysfs', ('isp_clk',)),
    ('platform remove', 'pm', ('isp', 4)),
    ('Isp_Driver_Exit', 'call', ()),
]

# isp-1-hal.md §4.1: groups 1-7 at 1302.(0x28 + 4(g-1)): mask, force, clear, status; their widths.
ISP_BANK = 0x1302
IRQ_WIDTH = {1: 16, 2: 16, 3: 11, 4: 12, 5: 16, 6: 12, 7: 7}
IRQ_INFO_BYTES = 0xb98
LINE_STATS_BYTES = 112 * 16 * 4


def run_irq_bits(w, results):
    """Every interrupt bit alone, as DrvIsp_Resume masks them and all unmasked: the decode with the
    real listeners, then the driver worker; the counters, time stamps and line hits it leaves."""
    drv = w.ko.u32(w.ko.syms['gIspDrvHandle'])
    info, lines = w.ko.syms['gtIspFrameIntervalInfo'], w.ko.syms['gIspIrqLineCntStats']
    flag = w.ko.syms['g_nIspResetIpFlag']
    for masks in ('table', 'open'):
        w.step('DrvIsp_Resume', 'DrvIsp_Resume', ())
        if masks == 'open':
            for g in IRQ_WIDTH:
                w.riu_wr16(ISP_BANK, 0x28 + 4 * (g - 1), 0)
        for g, width in IRQ_WIDTH.items():
            for bit in range(width):
                w.now_us += 1000
                status = 0x2b + 4 * (g - 1)
                w.riu_wr16(ISP_BANK, status, w.riu_rd16(ISP_BANK, status) | 1 << bit)
                label = f'irq {masks} g{g} bit {bit}'
                step = w.step(label, lambda: w.call_in_irq('DrvIspISR', (drv,), limit=5_000_000))
                work = w.step(label + ' worker', w.workers)
                w.riu_wr16(ISP_BANK, status, 0)
                left = [w.ko.read(info, IRQ_INFO_BYTES).hex(), w.ko.read(lines, LINE_STATS_BYTES).hex(),
                        w.ko.u32(flag)]
                results.append((label, step['ret'] & 0xffffffff, step['events'] + work['events'] + left))


OUR_PARAM = {'g_s32PreSetClkIdx': 'mhal_param_isp_clk_idx', 'g_u32PreSetClkRate': 'mhal_param_isp_clk_rate'}


def run_glue(w, results, levels):
    """The register handle's first bank as a RIU offset, then GLUE. levels (7.3): a store to isp_clk is compared by
    the ISP clock's level, as the generator's register holds it."""
    hal = w.ko.u32(w.ko.syms['g_pIspHalHandler'])
    step = w.step('IspSysRegV2R', 'IspSysRegV2R', (w.ko.u32(hal),))
    results.append(('IspSysRegV2R', step['ret'] & 0xffffffff, step['events']))
    for label, kind, args in GLUE:
        if kind == 'poke':  # a parameter's variable: ours (core/params/isp.c) where the module has it
            name = OUR_PARAM.get(args[0]) if OUR_PARAM.get(args[0]) in w.ko.syms else args[0]
            w.ko.write(w.ko.syms[name], words(args[1]))
            continue
        before = riu_banks(w)
        if kind == 'call':
            step = w.step(f'glue {label}{args}', label, args)
        else:
            step = w.step(f'glue {label}', getattr(w, kind), args)
        ret = step['ret'] if isinstance(step['ret'], str) else step['ret'] & 0xffffffff
        ret = 0 if label in RET_IGNORED else ret
        # Suspend and resume run the dma part's WDMA entries: compared as the hardware sees them, as its test does.
        events = hardware_view(before, step['events']) if kind == 'pm' else step['events']
        if levels and kind == 'sysfs' and len(args) > 1 and args[0] == 'isp_clk':
            events = events + [w.clock_level('isp')]
        results.append((f'glue {label}{args}', ret, events))


def run_suite(ko_path, iq, framework=False):
    """framework: the stock's side of a 7.3 run: its generator readback is the register as set before the call, as
    ours leaves it (RIU_READBACK)."""
    w = IspWorld(ko_path, iq)
    framework = framework and w.k49
    for _ in bringup(w):
        pass
    hal = w.ko.u32(w.ko.syms['g_pIspHalHandler'])
    drv = w.ko.u32(w.ko.syms['gIspDrvHandle'])
    # A writer as ispmid installs one: {write, write_mask}; each call is recorded.
    writer = w.ko.alloc(words(
        w.callback('hal_writer_w', lambda m, a: (w.rec('writer', a[1], a[2] & 0xffff), 0)[1]),
        w.callback('hal_writer_wm', lambda m, a: (w.rec('writer', a[1], a[2] & 0xffff, a[3] & 0xffff), 0)[1]),
        0, 0, 0))
    # The handle the probe's DrvIsp_Open made: 82 bank pointers, the writer, a reserved word.
    results = [('handle after probe', 0, [w.ko.u32(hal + 4 * i) for i in range(0x150 // 4)])]
    get = w.step('DrvIsp_GetHandle', 'DrvIsp_GetHandle', ())
    results.append(('DrvIsp_GetHandle is the probe handle', int(get['ret'] & 0xffffffff == drv), get['events']))
    for mode, writer in (('cpu', 0), ('writer', writer)):
        w.ko.write(hal + WRITER, words(writer))
        for first, cases in ((hal, HAL_CASES), (drv, DRV_CASES), (None, PLAIN_CASES)):
            for name, arg_sets in cases:
                bank, regs, values = PRESETS.get(name, (0, (), (None,)))
                for b, reg, v in SETUP.get(name, ()):
                    w.riu_wr16(b, reg, v)
                for args in arg_sets or [()]:
                    args = [a(w.ko) if callable(a) else a for a in args]
                    call = [w.ko.alloc(a) if isinstance(a, bytes) else a for a in args]
                    for preset in values:
                        # 7.3: a preset in the generator is for this call only, the register is the clock driver's
                        kept = [(reg, w.riu_rd16(bank, reg)) for reg in regs if bank == 0x1038 and not w.k49]
                        for reg in regs:
                            w.riu_wr16(bank, reg, preset)
                        shown = tuple('buf' if isinstance(a, bytes) else a for a in args)
                        label = f'{mode} {name}{shown}'
                        label += '' if preset is None else f' preset {preset:#x}'
                        watch = [w.ko.syms[sym] + off for sym, off in READBACK.get(name, ())]
                        for at in watch:
                            w.ko.write(at, words(0))
                        step = w.step(label, name, tuple(call) if first is None else (first, *call))
                        # A buffer the call gets and the state it leaves are compared with its stores.
                        left = [buffer_read(w.ko, c, a) for c, a in zip(call, args) if isinstance(a, bytes)]
                        left += [w.ko.u32(at) for at in watch]
                        left += [preset if framework else w.riu_rd16(b, r) for b, r in RIU_READBACK.get(name, ())]
                        for reg, value in kept:
                            w.riu_wr16(bank, reg, value)
                        ret = 0 if name in RET_IGNORED else step['ret'] & 0xffffffff
                        results.append((label, ret, step['events'] + left))
        w.ko.write(hal + WRITER, words(0))
    run_irq_bits(w, results)
    run_glue(w, results, framework or not w.k49)
    # 7.3: ours holds the ISP clock once, however often a rate was chosen (the probe, then DrvIspModuleClkInit), so
    # the remove stops it; the stock's every choice adds a count (decided)
    if framework or not w.k49:
        results.append(('the ISP clock after the remove', 0, [(None, False) if w.k49 else w.clock_level('isp')]))
    return results


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--vendor', type=Path, default=VENDOR)
    ap.add_argument('--ours', type=Path, default=OURS_KO, help='our full mhal.ko')
    args = ap.parse_args()

    iq = IQ_FILE.read_bytes()
    framework = klayout.release(str(args.ours)) != '4.9.227'
    stock, ours = run_suite(args.vendor, iq, framework), run_suite(args.ours, iq)
    failed = 0
    for (label, ret_s, ev_s), (_, ret_m, ev_m) in zip(stock, ours):
        if (ret_s, ev_s) != (ret_m, ev_m):
            failed += 1
            print(f'FAIL {label}: ret {ret_s!r} / {ret_m!r}')
            for i, (a, b) in enumerate(zip(ev_s + [None], ev_m + [None])):
                if a != b:
                    print(f'  first difference at event {i}: stock {a!r}, ours {b!r}')
                    break
    print(f'mhal_isp_hal_compare: {len(stock) - failed}/{len(stock)} calls alike')
    sys.exit(1 if failed else 0)


if __name__ == '__main__':
    main()

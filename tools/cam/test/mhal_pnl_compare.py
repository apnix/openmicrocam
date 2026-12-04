#!/usr/bin/env python3
"""Compare the microcam-mhal PNL block against vendor mhal.ko under Unicorn.

Where ours answers otherwise on purpose a check marked «decided» holds both sides: what the
vendor's block does and what ours does.

Usage:
    uv run --with-requirements openmicrocam/tools/cam/test/requirements.txt python3 \\
        openmicrocam/tools/cam/test/mhal_pnl_compare.py [--ours KO] [-k SUBSTR] [-v]
"""
import argparse
import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, '..', '..'))
import hostconf  # noqa: E402
import klayout  # noqa: E402
from mhal_emu import (
    MhalEmu,
    RIU_VA,
    riu_va,
    s32,
)


class Runner:
    def __init__(self, verbose=False):
        self.verbose = verbose
        self.passed = 0
        self.failed = 0

    def check(self, label, ok, detail=''):
        if ok:
            self.passed += 1
            if self.verbose:
                print(f'  PASS {label}')
        else:
            self.failed += 1
            print(f'  FAIL {label}: {detail}')

    def decided(self, label, why, stock, ours, want_stock, want_ours):
        """A case ours answers otherwise on purpose: the vendor's answer as it is, ours as
        decided. A want built from a vendor run keeps ours held to the vendor's everywhere the decision is silent."""
        self.eq(f'{label} [decided: {why}]', (stock, ours), (want_stock, want_ours))

    def eq(self, label, got, want):
        got, want = by_effect(got), by_effect(want)
        if got == want:
            self.passed += 1
            if self.verbose:
                print(f'  PASS {label}')
        else:
            self.failed += 1
            gs = repr(got)
            ws = repr(want)
            if len(gs) > 300:
                gs = gs[:300] + '...'
            if len(ws) > 300:
                ws = ws[:300] + '...'
            print(f'  FAIL {label}:\n    ours:   {gs}\n    vendor: {ws}')

REPO = os.path.abspath(os.path.join(HERE, '..', '..', '..'))
DEF_VENDOR = os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'miservice', 'modules', '4.9.227', 'mhal.ko')
DEF_OURS = os.path.join(REPO, 'kmods', 'microcam-mhal', 'mhal.ko')
MI_DISP_IMPORTS = {
    'MhalPnlCreateInstanceEx',
    'MhalPnlDestroyInstance',
    'MhalPnlSetUnifiedParamConfig',
}

MI_PANEL_IMPORTS = {
    'MhalPnlCreateInstanceEx',
    'MhalPnlDestroyInstance',
    'MhalPnlGetBackLightLevelConfig',
    'MhalPnlGetBackLightOnOffConfig',
    'MhalPnlGetMipiDsiConfig',
    'MhalPnlGetPowerConfig',
    'MhalPnlGetTimingConfig',
    'MhalPnlSetBackLightLevelConfig',
    'MhalPnlSetBackLightOnOffConfig',
    'MhalPnlSetDrvCurrentConfig',
    'MhalPnlSetMipiDsiConfig',
    'MhalPnlSetParamConfig',
    'MhalPnlSetPowerConfig',
    'MhalPnlSetSscConfig',
    'MhalPnlSetTestPatternConfig',
    'MhalPnlSetTimingConfig',
    'MhalPnlSetUnifiedParamConfig',
}

PNL_BANKS = (
    0x101E, 0x1033, 0x1037, 0x1038, 0x103C,
    0x1150, 0x1151, 0x1154, 0x1156, 0x1161, 0x116D,
    0x1535, 0x1A38, 0x1A39,
)


def _h_strsep(m, a):
    sp, delim = a[0], m.cstr(a[1])
    s = m.u32(sp)
    if s == 0:
        return 0
    bs = m.cstr(s)
    for idx, ch in enumerate(bs):
        if ch in delim:
            m.write(s + idx, b'\0')
            m.write(sp, struct.pack('<I', s + idx + 1))
            return s
    m.write(sp, struct.pack('<I', 0))
    return s


def make_emu(ko_path, riu_fill=0, padmux_active=0, rev=0x0100, dsi_done_after=0, dt=None, handlers=None):
    eh = {
        'strsep': _h_strsep,
        'CamOsGetMonotonicTime': lambda m, a: 0,
        'mdrv_padmux_active': lambda m, a: padmux_active,
        'mdrv_padmux_getmode': lambda m, a: 0,
        **(handlers or {}),
    }
    e = MhalEmu(ko_path, dt=dt or {'sstar,pnl': {'status': 'okay'}}, extra_handlers=eh)
    if riu_fill:
        fill = struct.pack('<HH', riu_fill, 0) * 128
        for bank in PNL_BANKS:
            e.ko.write(RIU_VA + (bank << 9), fill)
    e.riu_wr16(0x001E, 0x67, rev)
    e.on_sleep_cb = lambda env, kind, amount: env.mmio_writes.append((None, kind, amount))
    polls = [0]
    if dsi_done_after is not None:
        intsta_va = riu_va(0x1A38, 0x03)

        def on_intsta_rd(env, addr, sz):
            c = polls[0]
            polls[0] += 1
            if dsi_done_after >= 0 and c >= dsi_done_after:
                env.wr32(addr, env.rd32(addr) | 2)
            else:
                env.wr32(addr, env.rd32(addr) & ~2)

        e.on_mmio_read(intsta_va, on_intsta_rd)
    e._dsi_polls = polls
    return e


def pair(vk, ok, **kw):
    return make_emu(vk, **kw), make_emu(ok, **kw)


# On 7.3 the pin controller sets the pads from the DT's pinctrl states, never mhal: the chip-top pad banks and the
# panel's other all-pads-in register are left out of the comparison there (on 4.9 they are compared).
PADS_BY_PINCTRL = False
PAD_BANKS = (0x101E, 0x103C)
PAD_REGS = ((0x116D, 0x71),)


def norm_writes(writes):
    """The RIU writes as (bank, register, byte, size, value), a wait between them as ('wait', 'ms', ms) or
    ('wait', 'us')."""
    out = []
    for va, sz, val in writes:
        if va is None:
            out.append(('wait', 'ms', val) if sz == 'ms' else ('wait', 'us'))
            continue
        off = va - RIU_VA
        if PADS_BY_PINCTRL and (off >> 9 in PAD_BANKS or (off >> 9, (off & 0x1FF) >> 2) in PAD_REGS):
            continue
        out.append((off >> 9, (off & 0x1FF) >> 2, off & 3, sz, val))
    return out


# ---- Writes by what the device sees ----

# The writes whose order the device reads: the outputs' enables (1154.18 the RGB output, 1156.23 the timing
# generator), the MCU's command start, status clear and trigger (1154.00, .0D, .08), the D-PHY's power (1535.00),
# the DSI clock lane's HS mode (1A38.41), and the DSI start and reset pulses (1A38.00, .04).
ORDERED = {(0x1154, 0x18), (0x1156, 0x23), (0x1154, 0x00), (0x1154, 0x0D), (0x1154, 0x08),
           (0x1535, 0x00), (0x1A38, 0x41), (0x1A38, 0x00), (0x1A38, 0x04)}
PULSES = {(0x1A38, 0x00), (0x1A38, 0x04)}


def is_write_log(x):
    return isinstance(x, list) and bool(x) and all(
        isinstance(w, tuple) and (w[:1] == ('wait',) or (len(w) == 5 and isinstance(w[0], int) and w[0] >= 0x1000))
        for w in x)


def effect(log):
    """What the device sees of a write log: the ordered writes and the waits in sequence, each run of writes between
    them as the bytes it leaves {(bank, register, byte): value}. An ordered register written again with nothing
    between keeps the last value, a pulse register every value; the polls of one wait are one. The D-PHY reads
    its registers once powered: one written before the power-on counts as written right after it."""
    on = next((i for i, w in enumerate(log) if w[:2] == (0x1535, 0x00) and w[4] & 1), None)
    early = [i for i, w in enumerate(log[:on]) if w[0] == 0x1535 and w[1] != 0x00] if on is not None else []
    out, run, held = [], {}, []

    def put(w):
        for k in range(w[3]):
            run[(w[0], w[1], w[2] + k)] = (w[4] >> (8 * k)) & 0xFF

    def close():
        if run:
            out.append(('writes', tuple(sorted(run.items()))))
            run.clear()

    for i, w in enumerate(log):
        if i in early:
            continue
        if w[0] == 'wait':
            close()
            if not (w == ('wait', 'us') and out and out[-1] == w):
                out.append(w)
            continue
        for h in held:
            put(h)
        held.clear()
        if w[:2] in ORDERED:
            close()
            if out and out[-1][:2] == w[:2] and w[:2] not in PULSES:
                out[-1] = w
            else:
                out.append(w)
            if i == on:
                held = [log[j] for j in early]
            continue
        put(w)
    for h in held:
        put(h)
    close()
    return out


def by_effect(x):
    """x with every write log in it replaced by its effect."""
    if is_write_log(x):
        return effect(x)
    if isinstance(x, (list, tuple)):
        return type(x)(by_effect(v) for v in x)
    return x


def create_ctx(e, link=0, cid=0):
    pp = e.ko.alloc(bytes(4))
    rc = e.call('MhalPnlCreateInstanceEx', [pp, link, cid])
    return rc, e.ko.u32(pp)


def sysfs_map(e):
    out = {}
    for dev_ptr, attr_ptr in e.dev_files:
        name_p, mode, show_p, store_p = struct.unpack('<IH2xII', e.ko.read(attr_ptr, 16))
        name = e.ko.cstr(name_p).decode('latin1')
        out[name] = {
            'dev': dev_ptr,
            'attr': attr_ptr,
            'mode': mode,
            'show': show_p,
            'store': store_p,
        }
    return out


def pack_dsi(**kw):
    phy = kw.get('phy', [5, 4, 3, 2, 1, 6, 7, 8, 9, 10, 11, 12, 13, 14])
    tim = kw.get('tim', [720, 20, 40, 40, 1280, 4, 12, 12, 100, 60])
    pol = kw.get('pol', [0, 1, 2, 0, 1])
    return struct.pack(
        '<14B10H2xIIIII B x HHHH 5B x I',
        *phy, *tim,
        kw.get('lanes', 4), kw.get('fmt', 3), kw.get('ctrl', 2),
        kw.get('cmd_ptr', 0), kw.get('cmd_sz', 0),
        kw.get('sync_cal', 0),
        kw.get('vir_hst', 0), kw.get('vir_hend', 0), kw.get('vref', 0),
        kw.get('skew', 0),
        *pol,
        kw.get('pkt', 0),
    )


def pack_unified(**kw):
    buf = bytearray(0xD4)

    def u8(o, v):
        buf[o] = v & 0xFF

    def u16(o, v):
        struct.pack_into('<H', buf, o, v & 0xFFFF)

    def u32(o, v):
        struct.pack_into('<I', buf, o, v & 0xFFFFFFFF)

    u32(0x00, kw.get('pPanelName', 0))
    u32(0x04, kw.get('eLinkType', 0))
    flags = (
        'TgnTiming', 'TgnPolarity', 'TgnRgbSwap', 'TgnOutputBitMd',
        'TgnFixedDclk', 'TgnSsc', 'TgnPadMux', 'McuPhase',
        'McuPolarity', 'McuRsPolarity', 'McuConfig', 'RgbData',
        'RgbDeltaMd', 'Mpd',
    )
    for i, fn in enumerate(flags):
        u8(0x08 + i, kw.get(fn, 0))
    tgn = kw.get('tgn', {})
    for i, k in enumerate(('hsw', 'hbp', 'vsw', 'vbp', 'hst', 'vst', 'hact', 'vact', 'htt', 'vtt')):
        u16(0x18 + i * 2, tgn.get(k, 0))
    u32(0x2C, tgn.get('dclk', 0))
    pol = kw.get('pol', (0, 0, 0, 0))
    for i in range(4):
        u8(0x34 + i, pol[i])
    swp = kw.get('swap', (0, 0, 0, 0))
    for i in range(4):
        u8(0x38 + i, swp[i])
    u32(0x3C, kw.get('bitmd', 0))
    u32(0x40, kw.get('fdclk', 0))
    u16(0x46, kw.get('ssc_step', 0))
    u16(0x48, kw.get('ssc_span', 0))
    u16(0x4A, kw.get('padmux', 0))
    u8(0x4C, kw.get('mcu_phase', 0))
    u8(0x4D, kw.get('mcu_pol', 0))
    u8(0x4E, kw.get('mcu_rspol', 0))
    mcu = kw.get('mcu', {})
    u32(0x50, mcu.get('hact', 0))
    u32(0x54, mcu.get('vact', 0))
    u8(0x58, mcu.get('wr', 0))
    u8(0x59, mcu.get('cs', 0))
    u8(0x5A, mcu.get('rs', 0))
    u32(0x5C, mcu.get('type', 0))
    u32(0x60, mcu.get('bus', 0))
    u32(0x64, mcu.get('init_ptr', 0))
    u32(0x68, mcu.get('init_sz', 0))
    u32(0x6C, mcu.get('auto_ptr', 0))
    u32(0x70, mcu.get('auto_sz', 0))
    u8(0x74, kw.get('rgb_dswap', 0))
    u32(0x78, kw.get('rgb_dtype', 0))
    u32(0x7C, kw.get('odd', 0))
    u32(0x80, kw.get('even', 0))
    mpd = kw.get('mpd', {})
    phy = mpd.get('phy', [0] * 14)
    for i in range(14):
        u8(0x84 + i, phy[i])
    tim = mpd.get('tim', [0] * 10)
    for i in range(10):
        u16(0x92 + i * 2, tim[i])
    u32(0xA8, mpd.get('lanes', 0))
    u32(0xAC, mpd.get('fmt', 0))
    u32(0xB0, mpd.get('ctrl', 0))
    u32(0xB4, mpd.get('cmd_ptr', 0))
    u32(0xB8, mpd.get('cmd_sz', 0))
    u8(0xBC, mpd.get('sync_cal', 0))
    u16(0xBE, mpd.get('vir_hst', 0))
    u16(0xC0, mpd.get('vir_hend', 0))
    u16(0xC2, mpd.get('vref', 0))
    u16(0xC4, mpd.get('skew', 0))
    mpol = mpd.get('pol', [0] * 5)
    for i in range(5):
        u8(0xC6 + i, mpol[i])
    mswp = mpd.get('swap', [0] * 5)
    for i in range(5):
        u8(0xCB + i, mswp[i])
    u32(0xD0, mpd.get('pkt', 0))
    return bytes(buf)


# ---- Answers of the getters as decided ----

WHY_GET = 'a read returns every field in its own place'
POL_CH, SWAP_CH = slice(0xC6, 0xCB), slice(0xCB, 0xD0)  # MIPI-DSI pol_ch / swap_ch in the 0xD4 struct


def unified_swap_in_pol(out):
    """What the vendor's unified get leaves of a buffer prefilled 0xAA: swap_ch itself is not written."""
    assert out[SWAP_CH] == b'\xAA' * 5, 'the vendor wrote swap_ch'
    return out


def unified_each_member(vendor_out, set_in):
    """Ours: pol_ch as set; swap_ch the values the vendor's get put into pol_ch; the rest the vendor's."""
    want = bytearray(vendor_out)
    want[POL_CH] = set_in[POL_CH]
    want[SWAP_CH] = vendor_out[POL_CH]
    return bytes(want)


def legacy_each_member(vendor_out):
    """Ours of the legacy get: the four members the vendor skips read as their neighbours it does write."""
    want = bytearray(vendor_out)
    want[0x26:0x28] = vendor_out[0x24:0x26]  # off_timing2 as off_timing1
    want[0x51] = vendor_out[0x50]            # deinter_mode as pwm_duty
    want[0x8C:0x90] = vendor_out[0x88:0x8C]  # ch[4] as ch[3]
    want[0x90:0x94] = vendor_out[0x88:0x8C]  # packet_type, zero as the rest of the never-set block
    return bytes(want)


def legacy_skips(vendor_out):
    for part in (vendor_out[0x26:0x28], vendor_out[0x51:0x52], vendor_out[0x8C:0x94]):
        assert part == b'\xAA' * len(part), 'the vendor wrote a member listed as skipped'
    return vendor_out


# ---- DSI writes as decided ----

WHY_LPLL = 'the DSI clock is not computed in 32 bits'
WHY_PHY = 'a default PHY time is its picoseconds in whole byte-clock cycles, rounded up'
LPLL_REGS = {0x40, 0x41, 0x42, 0x43, 0x48, 0x49, 0x4A, 0x4B}


def dsi_cycle_ps(tim, lanes, fmt):
    """The byte clock's period as both blocks derive it from the panel timing."""
    hact, hpw, hbp, hfp, vact, vpw, vbp, vfp, bllp, fps = tim
    bpp = {0: 16, 1: 18}.get(fmt, 24)
    n = lanes if lanes in (2, 3, 4) else 1
    khz = ((hact + hpw + hfp + hbp + bllp) * (vact + vpw + vfp + vbp) * fps & 0xFFFFFFFF) // 1000
    return 8 * (1000000000 // ((khz * bpp & 0xFFFFFFFF) // n))


def phy_word(writes, reg):
    vals = [w[4] for w in writes if w[:2] == (0x1A38, reg)]
    assert len(vals) == 1, f'1A38.{reg:02x} written {len(vals)} times'
    return vals[0]


def phy_words(phy, tim, lanes, fmt, stock):
    """The four PHY timing words 1A38.44..47 from the config: as the vendor computes the defaults (nanoseconds and
    picoseconds added, its rounding term on the nanoseconds) or as ours does (picoseconds rounded up, saturated)."""
    hs_trail, hs_prpr, hs_zero, clk_hs_prpr, clk_hs_exit, clk_trail, clk_zero, clk_hs_post, da_hs_exit, cont_det, \
        lpx, ta_get, ta_sure, ta_go = phy
    cyc = dsi_cycle_ps(tim, lanes, fmt)
    ui = cyc // 8
    n = lanes if lanes in (2, 3, 4) else 1
    m = 0xFFFFFFFF

    def ns(given, t, less=0):
        """A default of t ns (the vendor's reading), less `less` cycles."""
        if given:
            return given
        t = (t - less * cyc) & m
        return ((t * 1000 & m) // cyc + (1 if t % cyc else 0)) & 0xFF

    def ps(given, t, less=0):
        return given or min(max(-(-t // cyc) - less, 0), 255)

    if stock:
        lpx = ns(lpx, 130) or 1
        hs_prpr = ns(hs_prpr, 60 + 5 * ui) or 1
        hs_zero = ns(hs_zero, 200 + 10 * ui, hs_prpr)
        hs_trail = ns(hs_trail, n * 4 * ui + 60)
        clk_hs_prpr = ns(clk_hs_prpr, 64) or 1
        clk_zero = ((400 - clk_hs_prpr * cyc * 1000) & m) // cyc + (1 if ((400 - clk_hs_prpr * cyc) & m) % cyc else 0) \
            if not clk_zero else clk_zero
        clk_zero &= 0xFF
        clk_trail = ns(clk_trail, 100)
        clk_hs_post = ns(clk_hs_post, 80 + 52 * ui)
    else:
        lpx = ps(lpx, 130000)
        hs_prpr = ps(hs_prpr, 60000 + 5 * ui)
        hs_zero = ps(hs_zero, 200000 + 10 * ui, hs_prpr)
        hs_trail = ps(hs_trail, 60000 + n * 4 * ui)
        clk_hs_prpr = ps(clk_hs_prpr, 64000)
        clk_zero = ps(clk_zero, 400000, clk_hs_prpr)
        clk_trail = ps(clk_trail, 100000)
        clk_hs_post = ps(clk_hs_post, 80000 + 52 * ui)
    clk_trail = max((clk_trail + 10) & 0xFF, 2)
    ta_go = ta_go or 4 * lpx & 0xFF
    ta_sure = ta_sure or 3 * lpx // 2 & 0xFF
    ta_get = ta_get or 5 * lpx & 0xFF
    da_hs_exit = da_hs_exit or 2 * lpx & 0xFF
    clk_hs_exit = clk_hs_exit or 2 * lpx & 0xFF
    return (lpx | hs_prpr << 8 | hs_zero << 16 | hs_trail << 24,
            ta_go | ta_sure << 8 | ta_get << 16 | da_hs_exit << 24,
            cont_det | 1 << 8 | clk_zero << 16 | clk_trail << 24,
            clk_hs_prpr | clk_hs_post << 8 | clk_hs_exit << 16)


def phy_sides(vendor_writes, phy, tim, lanes, fmt):
    """(the vendor's PHY words, its formula's, ours decided, the writes ours must make)."""
    got = tuple(phy_word(vendor_writes, r) for r in (0x44, 0x45, 0x46, 0x47))
    ours = phy_words(phy, tim, lanes, fmt, False)
    want = [w[:4] + (ours[w[1] - 0x44],) if w[0] == 0x1A38 and 0x44 <= w[1] <= 0x47 else w for w in vendor_writes]
    return got, phy_words(phy, tim, lanes, fmt, True), ours, want


def check_phy(res, label, vendor_out, ours_out, phy, tim, lanes, fmt):
    """ours against the vendor, the PHY timing as decided where ours computes it otherwise."""
    got, formula, decided, want = phy_sides(vendor_out[-1], phy, tim, lanes, fmt)
    if decided == formula:
        res.eq(label, ours_out, vendor_out)
    else:
        res.decided(label, WHY_PHY, (got, vendor_out), ours_out, (formula, vendor_out), vendor_out[:-1] + (want,))
    return decided


def final_lpll(writes):
    """Indices of the PLL row writes for the panel's own clock (those after the D-PHY power-up)."""
    power = next(i for i, w in enumerate(writes) if w[:2] == (0x1535, 0x00))
    return [i for i, w in enumerate(writes) if i > power and w[0] == 0x1033 and w[1] in LPLL_REGS]


def with_final_lpll(writes, group):
    drop = set(final_lpll(writes))
    rest = [w for i, w in enumerate(writes) if i not in drop]
    at = next(i for i, w in enumerate(rest) if w[:2] == (0x1A38, 0x44))
    return rest[:at] + group + rest[at:]


def dsi_call(e, cid, mode, phy, tim, lanes, fmt):
    """One DSI bring-up on a fresh context: (rc, polls, sleeps, writes)."""
    _, ctx = create_ctx(e, 11, cid)
    kw = dict(phy=list(phy), tim=list(tim), lanes=lanes, fmt=fmt, ctrl=2, pol=[0, 1, 2, 0, 1])
    e.clear_trace()
    e._dsi_polls[0] = 0
    if mode == 'legacy':
        rc = e.call('MhalPnlSetMipiDsiConfig', [ctx, e.ko.alloc(pack_dsi(**kw))])
    else:
        u = pack_unified(eLinkType=11, Mpd=1, mpd=dict(kw, swap=[0, 1, 2, 3, 4]))
        rc = e.call('MhalPnlSetUnifiedParamConfig', [ctx, e.ko.alloc(u)])
    return rc, e._dsi_polls[0], list(e.sleeps), norm_writes(e.mmio_writes)


def suite_dsi_clock(res, vk, ok, tag):
    # The PLL: ours against the vendor on one lane and 1/lanes of the frame rate, which is the same byte clock
    # without the 32-bit overflow. (name, htotal parts, vtotal parts, lanes, fmt, fps)
    cases = (
        ('under_32_bits', (1920, 44, 148, 88), (1080, 5, 36, 4), 4, 3, 60),
        ('just_past_32_bits', (2150, 10, 20, 20), (1360, 4, 8, 8), 4, 3, 60),
        ('byte_148M5', (2150, 10, 20, 20), (1480, 4, 8, 8), 4, 3, 60),
        ('byte_180M', (1960, 10, 15, 15), (1980, 4, 8, 8), 4, 3, 60),
        ('byte_222M_unsupported', (1920, 44, 148, 88), (1080, 5, 36, 4), 4, 3, 120),
        ('2L_565_past_32_bits', (2150, 10, 20, 20), (2380, 4, 8, 8), 2, 0, 60),
        ('3L_666_past_32_bits', (2150, 10, 20, 20), (1980, 4, 8, 8), 3, 1, 60),
    )
    for name, h, v_, lanes, fmt, fps in cases:
        for mode in ('legacy', 'unified'):
            tim = (h[0], h[1], h[2], h[3], v_[0], v_[1], v_[2], v_[3], 0, fps)
            phy = [5] * 14
            bits = sum(h) * sum(v_) * fps * {0: 16, 1: 18}.get(fmt, 24)
            assert fps % lanes == 0 and sum(h) * sum(v_) * (fps // lanes) * 24 < 1 << 32
            raw = dsi_call(make_emu(vk, dsi_done_after=0), 0, mode, phy, tim, lanes, fmt)
            same = dsi_call(make_emu(vk, dsi_done_after=0), 0, mode, phy, tim[:9] + (fps // lanes,), 1, fmt)
            ours = dsi_call(make_emu(ok, dsi_done_after=0), 0, mode, phy, tim, lanes, fmt)
            group = [same[3][i] for i in final_lpll(same[3])]
            want = raw[:3] + (with_final_lpll(raw[3], group),)
            label = f'{tag}:DSI LPLL {mode} {name}'
            if bits < 1 << 32:
                res.eq(label, ours, raw)
            else:
                # the vendor's row is that of the wrapped product: another one, or none
                assert want != raw, name
                res.decided(label, WHY_LPLL, raw, ours, raw, want)

    # The bands by the lane's bit rate, a few bits on each side of their bounds (three lanes of RGB565: the rate is
    # 16/3 of the pixel count, any value; the top bound's rates pass the vendor's 32 bits and are not compared)
    def lane_timing(lo, hi):
        """A timing and format whose lane rate on three lanes (bpp/3 of htotal x vtotal x fps) is in [lo, hi]."""
        for fmt, bpp in ((0, 16), (1, 18)):
            for m in range(-(-lo * 3 // bpp), hi * 3 // bpp + 2):
                if not lo <= bpp * m // 3 <= hi:
                    continue
                for fps in range(1, 200):
                    for v in range(4, 65536):
                        if m % (fps * v) == 0 and 4 < m // (fps * v) < 65536:
                            return (m // fps // v - 4, 1, 1, 2, v - 3, 1, 1, 1, 0, fps), fmt, bpp * m // 3
        return None  # no 16-bit timing gives a rate there

    for edge in (100000000, 200000000, 400000000, 800000000):
        for lo, hi in ((edge - 7, edge - 1), (edge, edge), (edge + 1, edge + 7), (edge + 8, edge + 15)):
            found = lane_timing(lo, hi)
            if found is None:
                assert lo > edge + 7 or edge > 200000000, (lo, hi)
                continue
            tim, fmt, got = found
            for mode in ('legacy', 'unified'):
                raw = dsi_call(make_emu(vk, dsi_done_after=0), 0, mode, [5] * 14, tim, 3, fmt)
                ours = dsi_call(make_emu(ok, dsi_done_after=0), 0, mode, [5] * 14, tim, 3, fmt)
                res.eq(f'{tag}:DSI LPLL {mode} lane rate {got}', ours, raw)

    # A byte clock past 32 bits: no row, as the vendor answers a clock of zero (not the low 32 bits' row)
    huge = (25000, 0, 0, 0, 23440, 0, 0, 0, 0, 10)
    raw = dsi_call(make_emu(vk, dsi_done_after=0), 0, 'legacy', [5] * 14, huge, 4, 3)
    ours = dsi_call(make_emu(ok, dsi_done_after=0), 0, 'legacy', [5] * 14, huge, 4, 3)
    assert (25000 * 23440 * 10 * 24 // 32) > 0xFFFFFFFF
    res.decided(f'{tag}:DSI LPLL byte clock past 32 bits', WHY_LPLL, raw, ours, raw,
                raw[:3] + (with_final_lpll(raw[3], []),))

    # Default PHY times across rates: the clock lane's prepare and zero, the data lanes' HS times, all of them; an
    # explicit time is kept. The last timing's byte clock (16 ns) divides 64 ns exactly.
    tims = ((720, 20, 40, 40, 1280, 4, 12, 12, 0, 60), (480, 20, 40, 40, 320, 4, 12, 12, 50, 60),
            (1920, 44, 148, 88, 1080, 5, 36, 4, 0, 60), (320, 20, 40, 40, 240, 4, 12, 12, 0, 30),
            (1170, 20, 30, 30, 480, 4, 8, 8, 0, 50))
    assert dsi_cycle_ps(tims[-1], 1, 0) == 16000
    zeros, sides = set(), set()
    for tim in tims:
        for lanes, fmt in ((1, 0), (2, 1), (4, 3)):
            for prpr, zero, hs in ((0, 0, 5), (1, 0, 5), (3, 0, 5), (200, 0, 5), (0, 9, 5), (3, 200, 5), (5, 5, 0),
                                   (0, 0, 0)):
                phy = [hs, hs, hs, prpr, 5, 5, zero, hs, 5, 5, 5, 5, 5, 5]
                if not hs and not prpr:
                    phy = [0] * 14
                for mode in ('legacy', 'unified'):
                    raw = dsi_call(make_emu(vk, dsi_done_after=0), 0, mode, phy, tim, lanes, fmt)
                    ours = dsi_call(make_emu(ok, dsi_done_after=0), 0, mode, phy, tim, lanes, fmt)
                    label = (f'{tag}:DSI PHY {mode} tim={tim[0]}x{tim[4]}@{tim[9]} L={lanes} prpr={prpr} '
                             f'zero={zero} hs={hs}')
                    decided = check_phy(res, label, raw, ours, phy, tim, lanes, fmt)
                    zeros.add(decided[2] >> 16 & 0xFF)
                    sides.add(decided == phy_words(phy, tim, lanes, fmt, True))
    res.check(f'{tag}:DSI PHY cases reach clk_zero 0 and others, ours equal to and other than the vendor',
              0 in zeros and len(zeros) > 2 and sides == {True, False}, (zeros, sides))


# ---- Sysfs answers as decided ----

WHY_DBG = 'dbgmg shows the mask in force'
WHY_CLK = 'clk shows the MIPI-TX-DSI clock'


def dsi_clock_text(vendor, reg):
    """The line ours shows for 1038.5E = reg, from what the vendor's own clock reader makes of it."""
    vendor.riu_wr16(0x1038, 0x5E, reg)
    on, idx = vendor.ko.alloc(bytes(4)), vendor.ko.alloc(bytes(4))
    vendor.call('HalPnlClkGetMipiTxDsi', [on, idx])
    return f'mipi_tx_dsi: enable {vendor.ko.read(on, 1)[0]}, rate index {vendor.ko.u32(idx)}\n'.encode()


def sysfs_show(e, attr, handler=None):
    sf = handler or sysfs_map(e)[attr]
    ob = e.ko.alloc(b'\xAA' * 512)
    e.clear_trace()
    n = s32(e.call(sf['show'], [sf['dev'], sf['attr'], ob]))
    return n, e.ko.read(ob, n if n > 0 else 16), norm_writes(e.mmio_writes)


def sysfs_store(e, attr, text):
    sf = sysfs_map(e)[attr]
    return e.call(sf['store'], [sf['dev'], sf['attr'], e.ko.alloc(text + b'\0'), len(text)])


# ---- Unload as decided ----

WHY_EXIT = 'the last exit leaves no sysfs file, device or number behind'


def registered(e):
    """(char regions, devices, attribute files) the module holds."""
    return (sorted(v[1] for v in e.chr_regions.values()), sorted(d['name'] for d in e.devices.values()),
            sorted(sysfs_map(e)), len(e.dev_files))


# ---- Suites ----

def module_fn(e, which):
    """The part's start or stop: stock's _DrvPnlModuleInit / _DrvPnlModuleDeInit, ours pnl_module_init / _exit."""
    ours = {'Init': 'pnl_module_init', 'DeInit': 'pnl_module_exit'}[which]
    return e.call(ours if ours in e.ko.syms else f'_DrvPnlModule{which}', [])


def suite_module(res, vk, ok, tag):
    v, o = pair(vk, ok, dt={'sstar,pnl': {'status': 'okay', 'clocks': ['c0', 'c1']}})
    seq_v, seq_o, starts = [], [], []
    for e, out in ((v, seq_v), (o, seq_o)):
        e.clear_trace()
        r1 = module_fn(e, 'Init')
        s1 = (len(e.chr_regions), sorted(e.chr_regions.values()), registered(e),
              sorted((k, d['mode']) for k, d in sysfs_map(e).items()), norm_writes(e.mmio_writes))
        r2 = module_fn(e, 'Init')
        s2 = (len(e.chr_regions), len(e.devices))
        module_fn(e, 'DeInit')
        s3 = (registered(e),)
        module_fn(e, 'DeInit')
        s4 = registered(e)
        module_fn(e, 'DeInit')
        s5 = registered(e)
        r6 = module_fn(e, 'Init')
        s6 = (registered(e), sorted((k, d['mode']) for k, d in sysfs_map(e).items()))
        out.extend([s1, s2, s3, s4, s5, s6])
        starts.append((r1, r2, r6))
    # stock's start returns nothing (r0 is what its last call left); ours answers 0, a start that went well
    res.eq(f'{tag}:module start answers 0', starts[1], (0, 0, 0))
    res.eq(f'{tag}:module init/deinit refcount & sysfs', seq_o[:3], seq_v[:3])
    # a module that was never initialised: the vendor's own empty state
    empty = registered(make_emu(vk))
    one = seq_v[0][2]
    assert one == (['mpnl'], ['mpnl'], ['clk', 'dbgmg'], 2), one
    kept = (empty[0],) + one[1:]  # the vendor gives the number back and keeps the device with its files
    for i, step in ((3, 'last exit'), (4, 'exit past the last')):
        res.decided(f'{tag}:module {step}', WHY_EXIT, seq_v[i], seq_o[i], kept, empty)
    res.eq(f'{tag}:module load after the last exit', seq_o[5], seq_v[5])
    got = []
    for e in pair(vk, ok):
        for fn in ('Init', 'DeInit', 'Init', 'DeInit'):
            module_fn(e, fn)
        got.append(registered(e))
    res.decided(f'{tag}:module exit after a second load', WHY_EXIT, got[0], got[1],
                (empty[0],) + seq_v[5][0][1:], empty)
    got = []
    for e in pair(vk, ok):
        module_fn(e, 'DeInit')
        got.append(registered(e))
    res.eq(f'{tag}:module exit before any init', got[1], got[0])

    # Without the msys class the start makes its own; without a device number the device still comes up
    got = []
    for ko in (vk, ok):
        e = make_emu(ko)
        e.msys_class_ptr = 0
        module_fn(e, 'Init')
        got.append((sorted(e.classes.values()), registered(e)))
    res.eq(f'{tag}:module start without the msys class', got[1], got[0])
    got = []
    for ko in (vk, ok):
        e = make_emu(ko, handlers={'alloc_chrdev_region': lambda m, a: -16})
        module_fn(e, 'Init')
        got.append(registered(e))
    res.eq(f'{tag}:module start without a device number', got[1], got[0])

    # The OS memory exports are the platform allocator's
    got = []
    for ko in (vk, ok):
        calls = []

        def alloc(m, a, calls=calls):
            calls.append(('alloc', a[0]))
            return m.alloc(bytes(max(a[0], 4)))

        # ours allocates through the kernel's own call (kvzalloc: kmalloc first), the vendor through CamOsMemAlloc
        e = make_emu(ko, handlers={'CamOsMemAlloc': alloc, '__kmalloc': alloc,
                                   'CamOsMemRelease': lambda m, a, calls=calls: calls.append(('release', a[0])) or 0})
        for size in (0, 300):
            p = e.call('DrvPnlOsMemAlloc', [size])
            e.call('DrvPnlOsMemRelease', [p])
            calls[-1] = ('release', calls[-1][1] == p)
        got.append(calls)
    res.eq(f'{tag}:DrvPnlOsMemAlloc / Release', got[1], got[0])

    # dbgmg store's kernel log: a line for a text that is not one field, the level in force after any other
    def dbg_lines(logs):
        """Each line as the level it reports, or as the refusal of a text that is not one field."""
        out = []
        for line in logs:
            level = re.search(r'level[ =]([0-9a-f]+)\s*$', line)
            out.append(('level', int(level.group(1), 16)) if level else ('not one field',))
        return out

    got = []
    for e in pair(vk, ok):
        module_fn(e, 'Init')
        sf = sysfs_map(e)['dbgmg']
        lines = []
        for text in (b'1\n', b'bad\n', b'a b\n', b'\n', b'6', b'0x3\n\n', b' 5\n', b'zz\n'):
            e.logs.clear()
            e.call(sf['store'], [sf['dev'], sf['attr'], e.ko.alloc(text + b'\0'), len(text)])
            lines.append((text, dbg_lines(e.logs)))
        got.append(lines)
    res.eq(f'{tag}:sysfs dbgmg store kernel log', got[1], got[0])

    # Sysfs dbgmg show/store + MhalPnlSetDebugLevel isolation
    dbg_v, dbg_o = [], []
    for e, out in ((v, dbg_v), (o, dbg_o)):
        sf = sysfs_map(e)['dbgmg']
        ob = e.ko.alloc(bytes(512))
        n0 = e.call(sf['show'], [sf['dev'], sf['attr'], ob])
        out.append(('init', n0, e.ko.read(ob, n0)))
        for text in (b'1\n', b'f\n', b'0x1a\n', b'31\n', b'bad\n', b'  0x5\n', b'\n', b'0\n', b'7\n',
                     b'+3\n', b'-1\n', b'-0x2\n', b'9z\n', b'123456789\n', b'0x\n', b'a b\n',
                     b'ffffffff\n', b'7fffffff\n', b'-80000000\n', b'6', b'0x3\n\n', b'\t4\n'):
            ib = e.ko.alloc(text + b'\0')
            wrc = e.call(sf['store'], [sf['dev'], sf['attr'], ib, len(text)])
            n = e.call(sf['show'], [sf['dev'], sf['attr'], ob])
            out.append((text, wrc, n, e.ko.read(ob, n)))
    res.eq(f'{tag}:sysfs dbgmg show/store', dbg_o, dbg_v)

    # dbgmg after MhalPnlSetDebugLevel, then after a rejected and an accepted store
    steps = (('set', 0xA5), ('null', 0), ('store', b'zz\n'), ('set', 0x12345678), ('store', b'a b\n'),
             ('store', b'3\n'), ('set', 0))
    got = []
    for e in (v, o):
        run = []
        for what, arg in steps:
            if what == 'store':
                rc = sysfs_store(e, 'dbgmg', arg)
            else:
                rc = e.call('MhalPnlSetDebugLevel', [e.ko.alloc(struct.pack('<I', arg)) if what == 'set' else 0])
            run.append((what, arg, rc, sysfs_show(e, 'dbgmg')))
        got.append(run)
    # what the vendor shows once the same mask has come through sysfs, and what it shows unchanged
    by_sysfs = make_emu(vk)
    module_fn(by_sysfs, 'Init')

    def shown(mask):
        sysfs_store(by_sysfs, 'dbgmg', b'%x\n' % mask)
        return sysfs_show(by_sysfs, 'dbgmg')

    in_force = (0xA5, 0xA5, 0xA5, 0x12345678, 0x12345678, 3, 0)
    vendor_shows = (0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 3, 3)
    first = dbg_v[-1][3]  # the vendor's show at the end of the loop above: untouched by MhalPnlSetDebugLevel
    for i, step_v in enumerate(got[0]):
        vendor_text = first if i < 5 else shown(vendor_shows[i])[1]
        res.decided(f'{tag}:dbgmg after {steps[i]}', WHY_DBG, step_v, got[1][i],
                    step_v[:3] + ((len(vendor_text), vendor_text, []),),
                    step_v[:3] + (shown(in_force[i]),))

    # Sysfs clk show over clock settings: the vendor refuses, ours reads 1038.5E
    reader = make_emu(vk)
    for reg in (0x0000, 0x0100, 0x0400, 0x0500, 0x0800, 0x0C00, 0x1000, 0x1400, 0x1800, 0x1C00, 0x1D00,
                0xE2FF, 0xFFFF):
        for e in (v, o):
            e.riu_wr16(0x1038, 0x5E, reg)
        text = dsi_clock_text(reader, reg)
        res.decided(f'{tag}:sysfs clk show reg={reg:#06x}', WHY_CLK, sysfs_show(v, 'clk'), sysfs_show(o, 'clk'),
                    (-1, b'\xAA' * 16, []), (len(text), text, []))

    # Sysfs clk store
    clk_v, clk_o = [], []
    for e, out in ((v, clk_v), (o, clk_o)):
        sf = sysfs_map(e)['clk']
        for text in (b'clkon 0 1\n', b'clkoff 0\n', b'\n'):
            e.clear_trace()
            ib = e.ko.alloc(text + b'\0')
            wrc = e.call(sf['store'], [sf['dev'], sf['attr'], ib, len(text)])
            out.append(('store', text, wrc, norm_writes(e.mmio_writes)))
    res.eq(f'{tag}:sysfs clk store', clk_o, clk_v)


def suite_instances(res, vk, ok, tag):
    # MemAlloc / MemRelease
    v, o = pair(vk, ok)
    mem_v, mem_o = [], []
    for e, out in ((v, mem_v), (o, mem_o)):
        p32 = e.call('DrvPnlOsMemAlloc', [32])
        b32 = e.ko.read(p32, 32)
        p0 = e.call('DrvPnlOsMemAlloc', [0])
        e.call('DrvPnlOsMemRelease', [p32])
        e.call('DrvPnlOsMemRelease', [p0])
        e.call('DrvPnlOsMemRelease', [0])
        out.append((p32 != 0, b32, p0 != 0))
    res.eq(f'{tag}:DrvPnlOsMemAlloc/Release', mem_o, mem_v)

    # Lifecycle: CreateInstance (id=0), CreateInstanceEx (id=1), exhaustion, Destroy, re-open
    for rfill in (0, 0xFFFF):
        v, o = pair(vk, ok, riu_fill=rfill)
        tr_v, tr_o = [], []
        for e, out in ((v, tr_v), (o, tr_o)):
            p0 = e.ko.alloc(bytes(4))
            p1 = e.ko.alloc(bytes(4))
            p2 = e.ko.alloc(bytes(4))
            e.clear_trace()
            r0 = e.call('MhalPnlCreateInstance', [p0, 0])
            c0 = e.ko.u32(p0)
            w0 = norm_writes(e.mmio_writes)
            e.clear_trace()
            r1 = e.call('MhalPnlCreateInstanceEx', [p1, 11, 1])
            c1 = e.ko.u32(p1)
            w1 = norm_writes(e.mmio_writes)
            e.clear_trace()
            r2 = e.call('MhalPnlCreateInstanceEx', [p2, 0, 0])
            c2 = e.ko.u32(p2)
            w2 = norm_writes(e.mmio_writes)
            e.clear_trace()
            d0 = e.call('MhalPnlDestroyInstance', [c0])
            wd0 = norm_writes(e.mmio_writes)
            d0_again = e.call('MhalPnlDestroyInstance', [c0])
            d_null = e.call('MhalPnlDestroyInstance', [0])
            # Re-open freed slot
            r3 = e.call('MhalPnlCreateInstanceEx', [p2, 15, 0])
            c3 = e.ko.u32(p2)
            d1 = e.call('MhalPnlDestroyInstance', [c1])
            d3 = e.call('MhalPnlDestroyInstance', [c3])
            out.append((r0, c0 != 0, w0, r1, c1 != 0, c1 != c0, w1, r2, c2 == 0, w2,
                        d0, wd0, d0_again, d_null, r3, c3 != 0, d1, d3))
        res.eq(f'{tag}:instance lifecycle fill={rfill:#x}', tr_o, tr_v)

    # An id past the two timing generators: the vendor takes a slot and answers 0, ours takes none
    why = 'a rejected create leaves the slot free'

    def create(e, cid, link=0):
        pp = e.ko.alloc(struct.pack('<I', 0xAAAAAAAA))
        e.clear_trace()
        rc = e.call('MhalPnlCreateInstanceEx', [pp, link, cid])
        return rc, e.ko.u32(pp), norm_writes(e.mmio_writes)

    def two_creates(e):
        out = []
        for cid in (1, 0):
            rc, ctx, w = create(e, cid)
            out.append((rc, ctx != 0, w))
        return out

    for bad in ((2,), (3,), (0xFFFF,), (2, 2, 7)):
        v, o = pair(vk, ok)
        got = []
        for e in (v, o):
            first = [create(e, cid) for cid in bad]
            got.append(([(rc, 'null' if not ctx else 'slot', w) for rc, ctx, w in first], two_creates(e)))
        clean = two_creates(make_emu(vk))
        refused = [(0, 'null', [])] * len(bad)
        # vendor: each bad call keeps a slot, so the later creates find one slot fewer
        left = [clean[i] if i < 2 - len(bad) else (0, False, []) for i in range(2)]
        res.decided(f'{tag}:CreateInstanceEx bad id {bad}', why, got[0], got[1],
                    ([(0, 'slot' if i < 2 else 'null', []) for i in range(len(bad))], left),
                    (refused, clean))

    # A full table with a bad id answers as the vendor's full table
    v, o = pair(vk, ok)
    full = []
    for e in (v, o):
        two_creates(e)
        full.append(create(e, 9))
    res.eq(f'{tag}:CreateInstanceEx bad id on a full table', full[1], full[0])

    # No output pointer: the vendor writes through it, ours refuses and keeps both slots
    for fn, args in (('MhalPnlCreateInstance', [0, 0]), ('MhalPnlCreateInstanceEx', [0, 0, 0]),
                     ('MhalPnlCreateInstanceEx', [0, 0, 5])):
        for before in (0, 2):
            v, o = pair(vk, ok)
            got = []
            for e in (v, o):
                if before:
                    two_creates(e)
                e.clear_trace()
                try:
                    ans = (e.call(fn, args), norm_writes(e.mmio_writes))
                except RuntimeError as exc:
                    if 'UC_ERR_WRITE_UNMAPPED' not in str(exc):
                        raise
                    ans = ('fault', 'write to unmapped memory')
                got.append(ans if before else (ans, two_creates(e)) if e is o else ans)
            clean = two_creates(make_emu(vk))
            res.decided(f'{tag}:{fn}{tuple(args)} after {before} creates', why, got[0], got[1],
                        ('fault', 'write to unmapped memory'), (0, []) if before else ((0, []), clean))

    # NULL arg handling on all config exports
    v, o = pair(vk, ok)
    null_v, null_o = [], []
    cfg_fns = (
        'MhalPnlSetParamConfig', 'MhalPnlGetParamConfig',
        'MhalPnlSetMipiDsiConfig', 'MhalPnlGetMipiDsiConfig',
        'MhalPnlSetSscConfig',
        'MhalPnlSetTimingConfig', 'MhalPnlGetTimingConfig',
        'MhalPnlSetPowerConfig', 'MhalPnlGetPowerConfig',
        'MhalPnlSetBackLightOnOffConfig', 'MhalPnlGetBackLightOnOffConfig',
        'MhalPnlSetBackLightLevelConfig', 'MhalPnlGetBackLightLevelConfig',
        'MhalPnlSetDrvCurrentConfig', 'MhalPnlSetTestPatternConfig',
        'MhalPnlSetUnifiedParamConfig', 'MhalPnlGetUnifiedParamConfig',
    )
    for e, out in ((v, null_v), (o, null_o)):
        _, ctx = create_ctx(e, 0, 0)
        dummy = e.ko.alloc(bytes(0xE0))
        for fn in cfg_fns:
            out.append((fn, e.call(fn, [0, 0]), e.call(fn, [ctx, 0]), e.call(fn, [0, dummy])))
    res.eq(f'{tag}:NULL guards across config exports', null_o, null_v)


WHY_SSC = 'the SSC call on its own works'

# (enable, step, span, modulation kHz, deviation 1/1000): given, computed, refused, off
SSC_CASES = (
    (1, 30, 100, 10, 20),
    (1, 0, 0, 30, 20),
    (1, 0x1234, 0, 400, 5),
    (1, 0, 0, 14, 20),
    (1, 0, 0, 0, 0),
    (0, 7, 9, 0, 0),
)


def ssc_call(e, case, cid=0, link=0, lpll=0x002B_4F3A, param_first=False):
    """One SetSscConfig on a fresh instance with the LPLL SET word preloaded; param_first sets the vendor's
    PARAM flag (bit 0 of the hal context's first word), which no call of its build sets."""
    _, ctx = create_ctx(e, link, cid)
    e.riu_wr16(0x1033, 0x48, lpll & 0xFFFF)
    e.riu_wr16(0x1033, 0x49, lpll >> 16)
    if param_first:
        hal = e.ko.u32(ctx + 8)
        e.ko.write(hal, struct.pack('<I', e.ko.u32(hal) | 1))
    e.clear_trace()
    rc = e.call('MhalPnlSetSscConfig', [ctx, e.ko.alloc(struct.pack('<B x HHHH', *case))])
    return rc, norm_writes(e.mmio_writes)


def suite_ssc(res, vk, ok, tag):
    for case in SSC_CASES:
        for rfill in (0, 0xFFFF):
            stock = ssc_call(make_emu(vk, riu_fill=rfill), case)
            meant = ssc_call(make_emu(vk, riu_fill=rfill), case, param_first=True)
            ours = ssc_call(make_emu(ok, riu_fill=rfill), case)
            res.decided(f'{tag}:SetSscConfig {case} fill {rfill:#x}', WHY_SSC, stock, ours, (0, []), meant)


def suite_legacy(res, vk, ok, tag):
    # Legacy Param, Power, BackLight, SSC, DrvCurrent
    v, o = pair(vk, ok)
    lv, lo, param = [], [], []
    for e, out in ((v, lv), (o, lo)):
        _, ctx = create_ctx(e, 0, 0)
        e.clear_trace()
        pin = e.ko.alloc(b'\x55' * 0x94)
        pout = e.ko.alloc(b'\xAA' * 0x94)
        rs = e.call('MhalPnlSetParamConfig', [ctx, pin])
        rg = e.call('MhalPnlGetParamConfig', [ctx, pout])
        param.append((rs, rg, e.ko.read(pout, 0x94), norm_writes(e.mmio_writes)))

        # Power / Backlight / SSC / DrvCurrent
        for fn_s, fn_g, sz in (
            ('MhalPnlSetPowerConfig', 'MhalPnlGetPowerConfig', 4),
            ('MhalPnlSetBackLightOnOffConfig', 'MhalPnlGetBackLightOnOffConfig', 4),
            ('MhalPnlSetBackLightLevelConfig', 'MhalPnlGetBackLightLevelConfig', 8),
        ):
            e.clear_trace()
            pi = e.ko.alloc(b'\x01' * sz)
            po = e.ko.alloc(b'\xAA' * sz)
            r1 = e.call(fn_s, [ctx, pi])
            r2 = e.call(fn_g, [ctx, po])
            out.append((fn_s, r1, r2, e.ko.read(po, sz), norm_writes(e.mmio_writes)))

        e.clear_trace()
        cur_p = e.ko.alloc(struct.pack('<H', 0x1234))
        r_cur = e.call('MhalPnlSetDrvCurrentConfig', [ctx, cur_p])
        out.append(('drv_cur', r_cur, e.ko.read(cur_p, 2), norm_writes(e.mmio_writes)))
    res.eq(f'{tag}:legacy param/power/backlight/ssc/drv_current', lo, lv)
    pv, po_ = param
    res.decided(f'{tag}:legacy param set/get', WHY_GET, pv, po_,
                (pv[0], pv[1], legacy_skips(pv[2]), pv[3]), (pv[0], pv[1], legacy_each_member(pv[2]), pv[3]))

    # SetTimingConfig / GetTimingConfig
    for rfill in (0, 0xFFFF):
        for link, cid, vals in (
            (0, 0, (10, 20, 30, 4, 8, 12, 5, 6, 1280, 720, 1650, 750, 74)),
            (11, 1, (0, 20, 30, 0, 8, 12, 5, 6, 800, 480, 928, 525, 0)),
        ):
            v, o = pair(vk, ok, riu_fill=rfill)
            tv, to = [], []
            for e, out in ((v, tv), (o, to)):
                _, ctx = create_ctx(e, link, cid)
                e.clear_trace()
                tin = struct.pack('<13H', *vals)
                rs = e.call('MhalPnlSetTimingConfig', [ctx, e.ko.alloc(tin)])
                ws = norm_writes(e.mmio_writes)
                po = e.ko.alloc(b'\xAA' * 0x1A)
                rg = e.call('MhalPnlGetTimingConfig', [ctx, po])
                out.append((rs, rg, e.ko.read(po, 0x1A), ws))
            res.eq(f'{tag}:timing link={link} cid={cid} fill={rfill:#x}', to, tv)

    # SetTestPatternConfig: R wider than its byte. Ours writes what the vendor writes for R & 0xFF.
    why = 'only the low byte of R reaches its register'
    cases = ((0, 0x123, 0x456, 0x789), (1, 0x223, 0xAB, 0xCD), (1, 0x05, 0x10, 0x20),
             (0, 0x8000, 0, 0), (0, 0xFFFF, 0xFFFF, 0xFFFF), (1, 0xFF, 0, 0), (1, 0x100, 1, 2))

    def pattern(e, ctx, en, r, g, b):
        e.clear_trace()
        rc = e.call('MhalPnlSetTestPatternConfig', [ctx, e.ko.alloc(struct.pack('<B x HHH', en, r, g, b))])
        return rc, norm_writes(e.mmio_writes)

    for cid in (0, 1):
        for rfill in (0, 0xFFFF):
            for case in cases:
                en, r, g, b = case
                envs = (make_emu(vk, riu_fill=rfill), make_emu(vk, riu_fill=rfill), make_emu(ok, riu_fill=rfill))
                ctxs = [create_ctx(e, 0, cid)[1] for e in envs]
                raw = pattern(envs[0], ctxs[0], *case)
                masked = pattern(envs[1], ctxs[1], en, r & 0xFF, g, b)
                ours = pattern(envs[2], ctxs[2], *case)
                label = f'{tag}:test_pattern cid={cid} fill={rfill:#x} en={en} r={r:#x}'
                if r <= 0xFF:
                    res.eq(label, ours, raw)
                    continue
                # the vendor ORs the whole R into the last write of .1C
                last = masked[1][-1]
                spilled = (masked[0], masked[1][:-1] + [last[:4] + (last[4] | (r & 0xFF00),)])
                res.decided(label, why, raw, ours, spilled, masked)

            # one context through all cases: no bit of an earlier R stays behind
            v, o = pair(vk, ok, riu_fill=rfill)
            cv, co = (create_ctx(e, 0, cid)[1] for e in (v, o))
            want = [pattern(v, cv, en, r & 0xFF, g, b) for en, r, g, b in cases]
            got = [pattern(o, co, *case) for case in cases]
            res.eq(f'{tag}:test_pattern sequence cid={cid} fill={rfill:#x}', got, want)


def suite_unified_lcd(res, vk, ok, tag):
    # All 19 link types (no flags) on 0x0000 and 0xFFFF
    for rfill in (0, 0xFFFF):
        v, o = pair(vk, ok, riu_fill=rfill)
        lv, lo = [], []
        for e, out in ((v, lv), (o, lo)):
            _, ctx = create_ctx(e, 0, 0)
            for lt in list(range(21)) + [0xFFFFFFFF]:
                e.clear_trace()
                rc = e.call('MhalPnlSetUnifiedParamConfig', [ctx, e.ko.alloc(pack_unified(eLinkType=lt))])
                po = e.ko.alloc(b'\xAA' * 0xD4)
                e.call('MhalPnlGetUnifiedParamConfig', [ctx, po])
                # the link code as Get reads it back: stock folds a code past 17 into TTL
                out.append((lt, rc, norm_writes(e.mmio_writes), e.ko.u32(po + 4)))
        res.eq(f'{tag}:unified link prototypes fill={rfill:#x}', lo, lv)

    # LPLL frequency sweep + FixedDclk ignored + zero htt/vtt
    freqs = (
        0, 9000000, 9200000, 12500000, 12500001, 20000000, 25000000, 25000001,
        33123456, 50000000, 50000001, 74249999, 74250000, 74250001, 100000000,
        100000001, 148499999, 148500000, 148500001, 187500000, 187500001,
    )
    v, o = pair(vk, ok)
    fv, fo = [], []
    for e, out in ((v, fv), (o, fo)):
        _, ctx = create_ctx(e, 0, 0)
        for hz in freqs:
            e.clear_trace()
            u = pack_unified(
                eLinkType=0, TgnTiming=1, TgnFixedDclk=1, fdclk=55000000,
                tgn={'hsw': 10, 'hbp': 20, 'vsw': 4, 'vbp': 8, 'hact': 800, 'vact': 480,
                     'htt': 0 if hz == 0 else 928, 'vtt': 0 if hz == 0 else 525, 'dclk': hz},
            )
            rc = e.call('MhalPnlSetUnifiedParamConfig', [ctx, e.ko.alloc(u)])
            out.append((hz, rc, norm_writes(e.mmio_writes)))
    res.eq(f'{tag}:unified LPLL sweep & timing', fo, fv)

    # DISPPLL dual-display bank 0x1037 (both slot orders + teardown)
    for dsi_id, ttl_id in ((0, 1), (1, 0)):
        v, o = pair(vk, ok)
        dv, do = [], []
        for e, out in ((v, dv), (o, do)):
            _, c_dsi = create_ctx(e, 11, dsi_id)
            _, c_ttl = create_ctx(e, 0, ttl_id)
            e.clear_trace()
            u = pack_unified(
                eLinkType=0, TgnTiming=1, TgnSsc=1, ssc_step=120, ssc_span=240,
                tgn={'hsw': 10, 'hbp': 20, 'vsw': 4, 'vbp': 8, 'hact': 1280, 'vact': 720,
                     'htt': 1650, 'vtt': 750, 'dclk': 74250000},
            )
            rc1 = e.call('MhalPnlSetUnifiedParamConfig', [c_ttl, e.ko.alloc(u)])
            w1 = norm_writes(e.mmio_writes)
            e.call('MhalPnlDestroyInstance', [c_dsi])
            e.clear_trace()
            rc2 = e.call('MhalPnlSetUnifiedParamConfig', [c_ttl, e.ko.alloc(u)])
            w2 = norm_writes(e.mmio_writes)
            out.append((rc1, w1, rc2, w2))
        res.eq(f'{tag}:DISPPLL bank 0x1037 dsi={dsi_id} ttl={ttl_id}', do, dv)

    # BT656 / BT601 / BT1120 vs TTL timing HBP calculation
    v, o = pair(vk, ok, riu_fill=0xFFFF)
    bv, bo = [], []
    for e, out in ((v, bv), (o, bo)):
        _, ctx = create_ctx(e, 0, 0)
        for lt in (0, 12, 13, 14, 16):
            e.clear_trace()
            u = pack_unified(
                eLinkType=lt, TgnTiming=1,
                tgn={'hsw': 10, 'hbp': 20, 'vsw': 4, 'vbp': 8, 'hact': 720, 'vact': 576,
                     'htt': 864, 'vtt': 625, 'dclk': 27000000},
            )
            rc = e.call('MhalPnlSetUnifiedParamConfig', [ctx, e.ko.alloc(u)])
            out.append((lt, rc, norm_writes(e.mmio_writes)))
    res.eq(f'{tag}:unified BT vs TTL timegen', bo, bv)

    # Polarity, RGB swap, OutputBitMd, SSC, Delta on ctx 0/1 and 0x0000/0xFFFF
    for cid in (0, 1):
        for rfill in (0, 0xFFFF):
            v, o = pair(vk, ok, riu_fill=rfill)
            fv, fo = [], []
            for e, out in ((v, fv), (o, fo)):
                _, ctx = create_ctx(e, 0, cid)
                for pol in ((0, 0, 0, 0), (1, 1, 1, 1), (2, 0, 1, 0), (0, 1, 0, 1)):
                    e.clear_trace()
                    e.call('MhalPnlSetUnifiedParamConfig', [ctx, e.ko.alloc(pack_unified(TgnPolarity=1, pol=pol))])
                    out.append(('pol', pol, norm_writes(e.mmio_writes)))
                for swp in ((0, 0, 0, 0), (1, 2, 3, 0), (3, 2, 1, 1), (4, 1, 2, 2)):
                    e.clear_trace()
                    e.call('MhalPnlSetUnifiedParamConfig', [ctx, e.ko.alloc(pack_unified(TgnRgbSwap=1, swap=swp))])
                    out.append(('swp', swp, norm_writes(e.mmio_writes)))
                for bm in range(6):
                    e.clear_trace()
                    e.call('MhalPnlSetUnifiedParamConfig', [ctx, e.ko.alloc(pack_unified(TgnOutputBitMd=1, bitmd=bm))])
                    out.append(('bm', bm, norm_writes(e.mmio_writes)))
                for en, st, sp in ((0, 0, 0), (1, 100, 200), (1, 0xFFFF, 0xFFFF)):
                    e.clear_trace()
                    e.call('MhalPnlSetUnifiedParamConfig', [ctx, e.ko.alloc(pack_unified(TgnSsc=en, ssc_step=st, ssc_span=sp))])
                    out.append(('ssc', en, st, sp, norm_writes(e.mmio_writes)))
                for odd, even in ((0, 0), (2, 3), (7, 5)):
                    e.clear_trace()
                    e.call('MhalPnlSetUnifiedParamConfig', [ctx, e.ko.alloc(pack_unified(RgbDeltaMd=1, odd=odd, even=even))])
                    out.append(('delta', odd, even, norm_writes(e.mmio_writes)))
            res.eq(f'{tag}:unified flags cid={cid} fill={rfill:#x}', fo, fv)

    # PadMux across link types, bit modes, MCU buses, padmux_active=0/1
    for rfill in (0, 0xFFFF):
        for pa in (0, 1):
            v, o = pair(vk, ok, riu_fill=rfill, padmux_active=pa)
            pv, po = [], []
            for e, out in ((v, pv), (o, po)):
                _, ctx = create_ctx(e, 0, 0)
                cases = [
                    (0, 0, 0, 0), (0, 0, 1, 0), (0, 2, 5, 0),
                    (12, 0, 1, 0), (12, 0, 3, 0),
                    (13, 0, 2, 0), (14, 0, 2, 0),
                    (16, 0, 1, 0), (16, 1, 1, 0), (16, 2, 2, 0), (16, 3, 2, 0),
                    (11, 0, 1, 0), (17, 0, 5, 0), (18, 0, 5, 0), (40, 0, 3, 0),
                ] + [(15, 0, 1 + (b % 2), b) for b in range(20)]
                for lt, bm, pm, bus in cases:
                    e.clear_trace()
                    u = pack_unified(
                        eLinkType=lt, TgnPadMux=1, TgnOutputBitMd=1, bitmd=bm, padmux=pm,
                        McuConfig=(1 if lt == 15 else 0), mcu={'bus': bus},
                    )
                    e.call('MhalPnlSetUnifiedParamConfig', [ctx, e.ko.alloc(u)])
                    out.append((lt, bm, pm, bus, norm_writes(e.mmio_writes)))
            res.eq(f'{tag}:unified padmux pa={pa} fill={rfill:#x}', po, pv)

    # RGB data types 0..21 on TTL, SRGB, BT656, BT601, BT1120
    v, o = pair(vk, ok, riu_fill=0xFFFF)
    rv, ro = [], []
    for e, out in ((v, rv), (o, ro)):
        _, ctx = create_ctx(e, 0, 0)
        for lt in (0, 16, 12, 13, 14):
            for dt_v in range(22):
                for flag in (1, 0):  # the type goes out also without its flag
                    e.clear_trace()
                    u = pack_unified(eLinkType=lt, RgbData=flag, rgb_dswap=(dt_v & 1), rgb_dtype=dt_v)
                    e.call('MhalPnlSetUnifiedParamConfig', [ctx, e.ko.alloc(u)])
                    out.append((lt, dt_v, flag, norm_writes(e.mmio_writes)))
    res.eq(f'{tag}:unified rgb_data all 22 types x 5 links, with and without the flag', ro, rv)

    # Unified Get roundtrip (exact 0xD4 bytes incl. untouched gaps, clamping, swap->pol quirk)
    v, o = pair(vk, ok)
    gv, go = [], []
    for e, out in ((v, gv), (o, go)):
        rich = []
        _, ctx = create_ctx(e, 0, 0)
        # Fresh get
        po0 = e.ko.alloc(b'\xAA' * 0xD4)
        r0 = e.call('MhalPnlGetUnifiedParamConfig', [ctx, po0])
        out.append(('fresh', r0, e.ko.read(po0, 0xD4)))
        # Set rich config across link types (incl. MCU=15, SRGB=16, out-of-range bitmd & rgb_dtype)
        for lt, bm, rdt in ((0, 2, 13), (15, 5, 25), (16, 1, 19)):
            u = pack_unified(
                pPanelName=0x12345678, eLinkType=lt,
                TgnTiming=1, TgnPolarity=1, TgnRgbSwap=1, TgnOutputBitMd=1, TgnFixedDclk=1,
                TgnSsc=1, TgnPadMux=1, McuPhase=1, McuPolarity=1, McuRsPolarity=1,
                RgbData=1, RgbDeltaMd=1,
                tgn={'hsw': 10, 'hbp': 20, 'vsw': 4, 'vbp': 8, 'hst': 30, 'vst': 12,
                     'hact': 800, 'vact': 480, 'htt': 928, 'vtt': 525, 'dclk': 33000000},
                pol=(1, 0, 1, 0), swap=(3, 2, 1, 1), bitmd=bm, fdclk=40000000,
                ssc_step=11, ssc_span=22, padmux=2, mcu_phase=1, mcu_pol=1, mcu_rspol=1,
                mcu={'hact': 320, 'vact': 240, 'wr': 3, 'cs': 2, 'rs': 1, 'type': 1, 'bus': 7},
                rgb_dswap=1, rgb_dtype=rdt, odd=2, even=3,
                mpd={'phy': list(range(1, 15)), 'tim': [720, 20, 40, 40, 1280, 4, 12, 12, 50, 60],
                     'lanes': 4, 'fmt': 3, 'ctrl': 2, 'skew': 5,
                     'pol': [1, 0, 1, 0, 1], 'swap': [4, 3, 2, 1, 0], 'pkt': 1},
            )
            rs = e.call('MhalPnlSetUnifiedParamConfig', [ctx, e.ko.alloc(u)])
            po = e.ko.alloc(b'\xAA' * 0xD4)
            rg = e.call('MhalPnlGetUnifiedParamConfig', [ctx, po])
            rich.append((lt, u))
            out.append((lt, rs, rg, e.ko.read(po, 0xD4)))
    res.decided(f'{tag}:unified GetUnifiedParamConfig before any set', WHY_GET, gv[0], go[0],
                gv[0][:2] + (unified_swap_in_pol(gv[0][2]),),
                gv[0][:2] + (unified_each_member(gv[0][2], bytes(0xD4)),))
    for (lt, u), got_v, got_o in zip(rich, gv[1:], go[1:]):
        res.decided(f'{tag}:unified GetUnifiedParamConfig 0xD4 roundtrip link={lt}', WHY_GET, got_v, got_o,
                    got_v[:3] + (unified_swap_in_pol(got_v[3]),),
                    got_v[:3] + (unified_each_member(got_v[3], u),))


def suite_unified_mcu(res, vk, ok, tag):
    for rfill, sta_0b in ((0, 0), (0, 0x0002), (0, 0x0004), (0xFFFF, 0xFFFF)):
        v, o = pair(vk, ok, riu_fill=rfill)
        mv, mo = [], []
        for e, out in ((v, mv), (o, mo)):
            e.riu_wr16(0x1154, 0x0B, sta_0b)
            _, ctx = create_ctx(e, 15, 0)
            init_cmds = struct.pack('<12I', 0x2A, 0, 0x55, 1, 0xFFFFFE, 12, 0x1002C, 0, 0xFFFFFF, 0, 0x99, 1)
            # the kinds: a word past its low byte reads by the low byte alone
            auto_cmds = struct.pack('<14I', *[(0x10 + i) if i % 4 else (0x100 if i % 8 else 0x101) for i in range(14)])
            for typ, bus, ac_sz in ((0, 0, 2), (1, 6, 14), (1, 10, 16), (1, 18, 0), (1, 3, 13)):
                e.clear_trace()
                u = pack_unified(
                    eLinkType=15, McuPhase=1, McuPolarity=1, McuRsPolarity=1, McuConfig=1,
                    mcu_phase=typ, mcu_pol=(1 - typ), mcu_rspol=typ,
                    mcu={
                        'hact': 320, 'vact': 240, 'wr': 3, 'cs': 2, 'rs': 1,
                        'type': typ, 'bus': bus,
                        'init_ptr': e.ko.alloc(init_cmds), 'init_sz': 12,
                        'auto_ptr': e.ko.alloc(auto_cmds) if ac_sz else 0,
                        'auto_sz': ac_sz,
                    },
                )
                rc = e.call('MhalPnlSetUnifiedParamConfig', [ctx, e.ko.alloc(u)])
                out.append((typ, bus, ac_sz, rc, list(e.sleeps), norm_writes(e.mmio_writes)))
        res.eq(f'{tag}:unified MCU fill={rfill:#x} 0B={sta_0b:#x}', mo, mv)


def suite_dsi(res, vk, ok, tag):
    # Legacy validation: non-DSI link, lanes=0, U01 vs U02 burst
    for link, lanes, ctrl, rev in (
        (0, 4, 2, 0x0100),
        (11, 0, 2, 0x0100),
        (11, 4, 3, 0x0000),
        (11, 4, 3, 0x0200),
        (11, 4, 3, 0x0100),
        (11, 4, 3, 0x0300),
    ):
        v, o = pair(vk, ok, rev=rev, dsi_done_after=0)
        rv, ro = [], []
        for e, out in ((v, rv), (o, ro)):
            _, ctx = create_ctx(e, link, 0)
            e.clear_trace()
            rc = e.call('MhalPnlSetMipiDsiConfig', [ctx, e.ko.alloc(pack_dsi(lanes=lanes, ctrl=ctrl))])
            gout = e.ko.alloc(b'\xAA' * 0x4C)
            rg = e.call('MhalPnlGetMipiDsiConfig', [ctx, gout])
            out.append((rc, list(e.sleeps), norm_writes(e.mmio_writes), rg, e.ko.read(gout, 0x4C)))
        res.eq(f'{tag}:DSI legacy validation link={link} L={lanes} ctrl={ctrl} rev={rev:#x}', ro, rv)

    # Codes past the ones the hardware has: lanes, format, mode and packet kind read as their fallbacks, in the
    # writes and in what Get returns (legacy: lanes past 4 read as 0 and are refused, the config still kept)
    for lanes, fmt, ctrl, pkt in ((5, 3, 2, 0), (4, 7, 2, 0), (4, 3, 9, 0), (4, 3, 2, 2), (9, 4, 4, 7)):
        for mode in ('legacy', 'unified'):
            got = []
            for e in pair(vk, ok, rev=0x0100, dsi_done_after=0):
                _, ctx = create_ctx(e, 11, 0)
                e.clear_trace()
                kw = dict(lanes=lanes, fmt=fmt, ctrl=ctrl, pkt=pkt)
                if mode == 'legacy':
                    rc = e.call('MhalPnlSetMipiDsiConfig', [ctx, e.ko.alloc(pack_dsi(**kw))])
                    get, size = 'MhalPnlGetMipiDsiConfig', 0x4C
                else:
                    u = pack_unified(eLinkType=11, Mpd=1, mpd=dict(kw, phy=[5] * 14, swap=[0, 1, 2, 3, 4]))
                    rc = e.call('MhalPnlSetUnifiedParamConfig', [ctx, e.ko.alloc(u)])
                    get, size = 'MhalPnlGetUnifiedParamConfig', 0xD4
                writes = norm_writes(e.mmio_writes)
                gout = e.ko.alloc(b'\xAA' * size)
                got.append((rc, list(e.sleeps), writes, e.call(get, [ctx, gout]), e.ko.read(gout, size)))
            label = f'{tag}:DSI {mode} codes L={lanes} fmt={fmt} ctrl={ctrl} pkt={pkt}'
            if mode == 'legacy':
                res.eq(label, got[1], got[0])
            else:
                res.decided(label, WHY_GET, got[0], got[1], got[0][:4] + (unified_swap_in_pol(got[0][4]),),
                            got[0][:4] + (unified_each_member(got[0][4], u),))

    # Legacy vs Unified across padmux_active, ctx 0/1, 0x0000/0xFFFF, lanes, formats, ctrls, zero-PHY, overflow
    cmd_script = bytes([
        0x11, 0, 0x00,
        0x36, 1, 0x48,
        0xFE, 0xFE, 15,
        0xB1, 2, 0x01, 0x02,
        0xB2, 3, 0x11, 0x22, 0x33,
        0xB3, 4, 0xAA, 0xBB, 0xCC, 0xDD,
        0xB4, 5, 0x01, 0x02, 0x03, 0x04, 0x05,
        0xFF, 0xFF,
        0x99, 0, 0x00,
    ])
    dsi_configs = [
        # (name, cid, pa, rfill, phy, tim, lanes, fmt, ctrl, skew, pol, swap, pkt, use_cmds)
        ('std4L_dcs', 0, 0, 0, [5, 4, 3, 2, 1, 6, 7, 8, 9, 10, 11, 12, 13, 14],
         [720, 20, 40, 40, 1280, 4, 12, 12, 100, 60], 4, 3, 2, 0, [0, 1, 2, 0, 1], [2, 0, 1, 3, 4], 0, True),
        ('std2L_gen_pa1', 1, 1, 0xFFFF, [0] * 14,
         [800, 20, 40, 40, 480, 4, 12, 12, 0, 60], 2, 1, 1, 5, [2, 2, 1, 0, 2], [0, 1, 2, 3, 4], 1, True),
        ('1L_565_cmd', 0, 0, 0, [0] * 14,
         [480, 20, 40, 40, 320, 4, 12, 12, 50, 60], 1, 0, 0, 3, [1, 0, 1, 0, 1], [1, 2, 3, 4, 0], 0, False),
        ('3L_loose666_burst', 0, 0, 0, [0] * 14,
         [720, 20, 40, 40, 1280, 4, 12, 12, 0, 60], 3, 2, 3, 0, [0, 0, 0, 0, 0], [4, 3, 2, 1, 0], 1, False),
        ('overflow_148M', 0, 0, 0, [5] * 14,
         [2150, 10, 20, 20, 1480, 4, 8, 8, 0, 60], 4, 3, 2, 0, [0, 1, 2, 1, 0], [0, 1, 2, 3, 4], 0, False),
        ('lowrate_skip', 0, 0, 0, [5] * 14,
         [320, 20, 40, 40, 240, 4, 12, 12, 0, 30], 4, 0, 2, 0, [0, 1, 2, 1, 0], [0, 1, 2, 3, 4], 0, False),
    ]
    for name, cid, pa, rfill, phy, tim, lanes, fmt, ctrl, skew, pol, swp, pkt, use_cmds in dsi_configs:
        for mode in ('legacy', 'unified'):
            v, o = pair(vk, ok, riu_fill=rfill, padmux_active=pa, rev=0x0100, dsi_done_after=3)
            rv, ro = [], []
            for e, out in ((v, rv), (o, ro)):
                _, ctx = create_ctx(e, 11, cid)
                cp = e.ko.alloc(cmd_script) if use_cmds else 0
                csz = len(cmd_script) if use_cmds else 0
                e.clear_trace()
                e._dsi_polls[0] = 0
                if mode == 'legacy':
                    din = pack_dsi(phy=phy, tim=tim, lanes=lanes, fmt=fmt, ctrl=ctrl,
                                   cmd_ptr=cp, cmd_sz=csz, skew=skew, pol=pol, pkt=pkt)
                    rc = e.call('MhalPnlSetMipiDsiConfig', [ctx, e.ko.alloc(din)])
                    gout = e.ko.alloc(b'\xAA' * 0x4C)
                    rg = e.call('MhalPnlGetMipiDsiConfig', [ctx, gout])
                    # Mask out pointer bytes (+0x30..+0x33) which hold different heap addresses
                    gb = bytearray(e.ko.read(gout, 0x4C))
                    gb[0x30:0x34] = b'\x00' * 4
                    out.append((rc, rg, bytes(gb), e._dsi_polls[0], list(e.sleeps), norm_writes(e.mmio_writes)))
                else:
                    u = pack_unified(
                        eLinkType=11, Mpd=1,
                        mpd={'phy': phy, 'tim': tim, 'lanes': lanes, 'fmt': fmt, 'ctrl': ctrl,
                             'cmd_ptr': cp, 'cmd_sz': csz, 'skew': skew, 'pol': pol, 'swap': swp, 'pkt': pkt},
                    )
                    rc = e.call('MhalPnlSetUnifiedParamConfig', [ctx, e.ko.alloc(u)])
                    gout = e.ko.alloc(b'\xAA' * 0x4C)
                    rg = e.call('MhalPnlGetMipiDsiConfig', [ctx, gout])
                    out.append((rc, rg, e.ko.read(gout, 0x4C), e._dsi_polls[0], list(e.sleeps), norm_writes(e.mmio_writes)))
            label = f'{tag}:DSI {mode} {name}'
            got_v, got_o = rv[0], ro[0]
            if 0 in phy:
                check_phy(res, label, got_v, got_o, phy, tim, lanes, fmt)
            elif name == 'overflow_148M':
                same = dsi_call(make_emu(vk, dsi_done_after=3), cid, mode, phy, tim[:9] + [tim[9] // 4], 1, fmt)
                group = [same[3][i] for i in final_lpll(same[3])]
                res.decided(label, WHY_LPLL, got_v, got_o, got_v,
                            got_v[:-1] + (with_final_lpll(got_v[-1], group),))
            else:
                res.eq(label, got_o, got_v)

    # Unified: the DSI link with the LCD timing flag (no LCD timing, the PLL from the DSI timing), and the DSI flag on
    # another link (the PLL from the LCD pixel clock)
    tgn = {'hsw': 10, 'hbp': 20, 'vsw': 4, 'vbp': 8, 'hact': 800, 'vact': 480, 'htt': 928, 'vtt': 525,
           'dclk': 33000000}
    mpd = {'phy': [5] * 14, 'tim': [720, 20, 40, 40, 1280, 4, 12, 12, 0, 60], 'lanes': 4, 'fmt': 3, 'ctrl': 2,
           'pol': [0, 1, 0, 1, 0], 'swap': [0, 1, 2, 3, 4]}
    for create, link, timing, mpd_flag in ((11, 11, 1, 0), (11, 11, 1, 1), (0, 0, 1, 1), (0, 0, 0, 1),
                                           (0, 16, 0, 1), (11, 0, 0, 1)):
        got = []
        for e in pair(vk, ok, rev=0x0100, dsi_done_after=0):
            _, ctx = create_ctx(e, create, 0)
            e.clear_trace()
            u = pack_unified(eLinkType=link, TgnTiming=timing, Mpd=mpd_flag, tgn=tgn, mpd=mpd)
            rc = e.call('MhalPnlSetUnifiedParamConfig', [ctx, e.ko.alloc(u)])
            got.append((rc, list(e.sleeps), norm_writes(e.mmio_writes)))
        res.eq(f'{tag}:unified create={create} link={link} timing={timing} mpd={mpd_flag}', got[1], got[0])

    # DSI CMD_DONE timeout (255 udelay(1) polls when 1A38.03 bit 1 never sets)
    v, o = pair(vk, ok, rev=0x0100, dsi_done_after=-1)
    tv, to = [], []
    for e, out in ((v, tv), (o, to)):
        _, ctx = create_ctx(e, 11, 0)
        cb = bytes([0x11, 0, 0x00, 0xFF, 0xFF])
        e.clear_trace()
        e._dsi_polls[0] = 0
        rc = e.call('MhalPnlSetMipiDsiConfig', [ctx, e.ko.alloc(pack_dsi(cmd_ptr=e.ko.alloc(cb), cmd_sz=len(cb)))])
        ns = list(e.sleeps)
        out.append((rc, e._dsi_polls[0], len(ns), ns[:2], ns[-2:], norm_writes(e.mmio_writes)))
    res.eq(f'{tag}:DSI CMD_DONE timeout (255 polls)', to, tv)


# ---- Run ----

def run_all(res, vk, ok, tag, only=None):
    suites = [
        ('module', lambda: suite_module(res, vk, ok, tag)),
        ('instances', lambda: suite_instances(res, vk, ok, tag)),
        ('legacy', lambda: suite_legacy(res, vk, ok, tag)),
        ('ssc', lambda: suite_ssc(res, vk, ok, tag)),
        ('unified_lcd', lambda: suite_unified_lcd(res, vk, ok, tag)),
        ('unified_mcu', lambda: suite_unified_mcu(res, vk, ok, tag)),
        ('dsi', lambda: suite_dsi(res, vk, ok, tag)),
        ('dsi_clock', lambda: suite_dsi_clock(res, vk, ok, tag)),
    ]
    for name, fn in suites:
        if only and only not in name:
            continue
        fn()


def main():
    ap = argparse.ArgumentParser(description='Compare microcam-mhal PNL block against vendor mhal.ko')
    ap.add_argument('--vendor', default=DEF_VENDOR)
    ap.add_argument('--ours', default=DEF_OURS, help='our full mhal.ko')
    ap.add_argument('-k', dest='only', help='run only suites matching substring')
    ap.add_argument('-v', '--verbose', action='store_true')
    args = ap.parse_args()
    global PADS_BY_PINCTRL
    PADS_BY_PINCTRL = klayout.release(args.ours) != '4.9.227'

    res = Runner(args.verbose)
    run_all(res, args.vendor, args.ours, 'full', args.only)

    total = res.passed + res.failed
    print(f'mhal_pnl_compare: {res.passed} passed, {res.failed} failed (total {total})')
    sys.exit(0 if res.failed == 0 and total > 0 else 1)


if __name__ == '__main__':
    main()

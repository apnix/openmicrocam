#!/usr/bin/env python3
"""Compare microcam-mhal's MIPITX block against vendor mhal.ko under Unicorn.

Feeds identical calls, inputs, DT configs, and initial RIU states to both compiled ARM Thumb-2
modules via mhal_emu.py (koload.py) and compares all 12 MIPITX exports and all 3 sysfs attributes:
  - _DrvMipiTxCsiModuleInit: chrdev region, sysfs device/attributes (dbgmg/thd/interval), DT IRQ,
    idempotency, no boot-time register writes;
  - sysfs show/store for dbgmg, thd, interval, and MhalMipiTxCsiSetDebugLevel;
  - MhalMipiTxCsiCreateInstance / DestroyInstance: HwInit register values and bit masks (0x0000 and
    0xFFFF fills), Burst/Thd presets, CCF clock programming and RIU clock fallback, single-instance
    enforcement, re-create after destroy;
  - MhalMipiTxCsiSetParamConfig / GetParamConfig: LPLL synthesis across all frequency bands and
    boundaries, D-PHY lane map/polarity masks, MAC output format/size/blanking/sync registers,
    data-type and lane-count clamping, untouched padding/polarity bytes;
  - MhalMipiTxCsiSetMipiTimingConfig / GetMipiTimingConfig: D-PHY power-up ordering across the
    100 ms sleep and all 9 timing bitfields;
  - MhalMipiTxCsiProcess, MHalMipiTxCsiGetIrqNum, MHalMipiTxCsiEnableIrq, MHalMipiTxCsiCheckIrq:
    DMA addr/size write-before-trigger snapshots, stateful IRQ status/clear-pulse hardware model,
    and an end-to-end transmit + deferred IRQ delivery cycle.

usage: mhal_mipitx_compare.py [--vendor KO] [--ours KO] [-v]
  needs: uv run --with-requirements tools/cam/test/requirements.txt (the pinned unicorn, pyelftools).
  Exits 0 when all checks pass, 1 on any mismatch."""
import argparse
import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
from mhal_emu import (  # noqa: E402
    MhalEmu, riu_va, s32,
)
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402
import klayout  # noqa: E402

SYSROOT = hostconf.get('MICROCAM_SYSROOT')
DEF_VENDOR = os.path.join(SYSROOT, 'miservice/modules/4.9.227/mhal.ko')
DEF_OURS = os.path.join(REPO, 'kmods/microcam-mhal/mhal.ko')
RIU_BANKS = (0x1033, 0x1038, 0x103C, 0x103E, 0x1132, 0x1535, 0x1536)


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
        """A case ours answers otherwise on purpose: the vendor's answer as recorded, ours as
        decided."""
        self.eq(f'{name} [decided: {why}]', (stock, ours), (want_stock, want_ours))

    def eq(self, name, got, want):
        if got == want:
            self.passed += 1
            if self.verbose:
                print(f'PASS {name}')
        else:
            self.failed += 1
            print(f'FAIL {name}:\n  ours  = {got!r}\n  stock = {want!r}')


# Extra stubs needed by vendor's MIPITX sysfs/timestamp helpers (not in mhal_emu defaults).
def _h_strsep(m, a):
    sp = a[0]
    delim = m.cstr(a[1])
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


def _h_camos_strtol(m, a):
    # The kernel's CamOsStrtol: a leading '-' negates simple_strtoul of the rest, anything else goes to
    # simple_strtoull as it is (no whitespace skipped, no '+').
    s_addr, endp, base = a[0], a[1], a[2]
    if s_addr == 0:
        return 0
    raw = m.cstr(s_addr).decode('latin1')
    i = 0
    sign = 1
    if raw[:1] == '-':
        sign = -1
        i = 1
    b = base
    if b == 0:
        if raw[i:i + 2].lower() == '0x':
            b = 16
            i += 2
        elif raw[i:i + 1] == '0':
            b = 8
        else:
            b = 10
    elif b == 16 and raw[i:i + 2].lower() == '0x':
        i += 2
    j = i
    digits = '0123456789abcdefghijklmnopqrstuvwxyz'[:b]
    while j < len(raw) and raw[j].lower() in digits:
        j += 1
    val = int(raw[i:j], b) * sign if j > i else 0
    if endp:
        m.write(endp, struct.pack('<I', s_addr + (j if j > i else 0)))
    return val & 0xFFFFFFFF


BASE_EXTRA = {
    'strsep': _h_strsep,
    'CamOsStrtol': _h_camos_strtol,
    'CamOsGetMonotonicTime': lambda m, a: 0,
}


def make_env(ko_path, *, dt=None, extra=None):
    h = dict(BASE_EXTRA)
    if extra:
        h.update(extra)
    return MhalEmu(ko_path, dt=dt, extra_handlers=h)


def fill_riu(env, val16):
    for bank in RIU_BANKS:
        for reg in range(0x80):
            env.riu_wr16(bank, reg, val16)


# On 7.3 the pin controller sets the pads from the DT's pinctrl states, never mhal, and the transmitter's are not
# wired: its pad registers are left out of the comparison there (on 4.9 they are compared).
PADS_BY_PINCTRL = False
PAD_ADDRS = {riu_va(0x103C, 0x64)} | {riu_va(0x103E, reg) for reg in range(0x43, 0x4D)}


# On 7.3 the clock generator is the clock framework's: where the DT gives no clock ours leaves it alone (decided),
# so its bank is left out there too.
GENERATOR = range(riu_va(0x1038, 0), riu_va(0x1039, 0))


def snap_riu(env, addrs):
    return {a: env.rd16(a) for a in sorted(addrs) if not (PADS_BY_PINCTRL and (a in PAD_ADDRS or a in GENERATOR))}


def get_sysfs_attrs(env):
    attrs = {}
    for dev_p, attr_p in env.dev_files:
        name_p, mode, show_p, store_p = struct.unpack('<IHxxII', env.ko.read(attr_p, 16))
        name = env.ko.cstr(name_p).decode('latin1')
        attrs[name] = (dev_p, attr_p, mode, show_p, store_p)
    return attrs


def sysfs_show(env, attrs, name):
    dev_p, attr_p, _, show_p, _ = attrs[name]
    buf = env.ko.alloc(bytes(4096))
    rc = s32(env.call(show_p, [dev_p, attr_p, buf]))
    return rc, env.ko.cstr(buf)


def sysfs_store(env, attrs, name, text):
    dev_p, attr_p, _, _, store_p = attrs[name]
    sb = env.ko.alloc(text.encode('latin1') + b'\0')
    return s32(env.call(store_p, [dev_p, attr_p, sb, len(text)]))


def pack_param(w, h, dt, lanes, dclk_delay, dclk, lmap, pol):
    return struct.pack('<IIIIB3xI5I5B3x', w, h, dt, lanes, dclk_delay, dclk, *lmap, *pol)


def pack_frame(trig, pixels, addr, dt):
    return struct.pack('<B3xIII', trig, pixels, addr, dt)


SUPPORTED_DT = {4, 5, 6, 8, 9}
# the sysfs writes with leading spaces: (attribute, text) -> (stock's show after it, ours)
_DBG = (b'======================== MIPITX Debug Message Level ========================\nDbgLvl: 0x%08x\n'
        b'  NONE:   0x00000000\n   DRV:   0x00000001\n   HAL:   0x00000002\nMODULE:   0x00000004\n'
        b'  MHAL:   0x00000008\n   IRQ:   0x00000010\n')
LEADING_SPACES = {
    ('interval', '  0x11   0x22 \n'): (b'Interval_1: 0x0, Interval_2: 0x0\n', b'Interval_1: 0x11, Interval_2: 0x22\n'),
    ('thd', '  256   0xaa\n'): (b'BC: 0, Thd: 0x0\n', b'BC: 256, Thd: 0xaa\n'),
    ('dbgmg', '  0x0a\n'): (_DBG % 0, _DBG % 0x0a),
}       # data types with a CSI-2 packet type (panel-mipitx.md §7)
MAC_DT_REG = riu_va(0x1536, 0x18)    # the packet type in its low byte


def run_mipitx_suite(res, vendor_ko, ours_ko, tag='mipitx'):
    """Compare all 12 MIPITX exports and 3 sysfs attributes between vendor_ko and ours_ko."""

    def get_param(name, ve, vctx, oe, octx, pol, fill=0xAA):
        # stock leaves the five polarity bytes (+0x2c..+0x30) as they were; ours gives back the ones set
        vgp, ogp = ve.ko.alloc(bytes([fill]) * 0x34), oe.ko.alloc(bytes([fill]) * 0x34)
        rv = ve.call('MhalMipiTxCsiGetParamConfig', [vctx, vgp])
        ro = oe.call('MhalMipiTxCsiGetParamConfig', [octx, ogp])
        vb, ob = ve.ko.read(vgp, 0x34), oe.ko.read(ogp, 0x34)
        res.decided(name, 'polarity read back', (rv, vb[0x2c:0x31]), (ro, ob),
                    (1, bytes([fill]) * 5), (rv, vb[:0x2c] + bytes(pol) + vb[0x31:]))

    def set_param(name, ve, vctx, oe, octx, raw):
        # an unsupported format: stock programs it (0 / 0 sizes), ours refuses it untouched; RAW14 has its own packet type
        dt = struct.unpack_from('<I', raw, 8)[0]
        ve.clear_trace(); oe.clear_trace()
        ve.touched_mmio.clear(); oe.touched_mmio.clear()
        rv = ve.call('MhalMipiTxCsiSetParamConfig', [vctx, ve.ko.alloc(raw)])
        ro = oe.call('MhalMipiTxCsiSetParamConfig', [octx, oe.ko.alloc(raw)])
        if dt not in SUPPORTED_DT:
            res.decided(name, 'an unsupported format refused', rv, (ro, oe.mmio_writes),
                        1, (0, []))
            return False
        addrs = ve.touched_mmio | oe.touched_mmio
        vr, orr = snap_riu(ve, addrs), snap_riu(oe, addrs)
        if dt == 9:
            want = dict(vr)
            want[MAC_DT_REG] = (vr[MAC_DT_REG] & 0xFF00) | 0x2D
            res.decided(name, 'RAW14 sent as 0x2D', (rv, vr[MAC_DT_REG] & 0xFF), (ro, orr),
                        (1, 0x2C), (rv, want))
        else:
            res.eq(name, (ro, orr), (rv, vr))
        return True

    # 1. _DrvMipiTxCsiModuleInit: device/sysfs/DT registration, idempotency, GetIrqNum
    ve, oe = make_env(vendor_ko), make_env(ours_ko)

    # GetIrqNum before ModuleInit and with NULL
    vp, op = ve.ko.alloc(struct.pack('<I', 0xDEAD)), oe.ko.alloc(struct.pack('<I', 0xDEAD))
    res.eq(f'{tag}:GetIrqNum(before init)',
           (oe.call('MHalMipiTxCsiGetIrqNum', [op]), oe.ko.u32(op)),
           (ve.call('MHalMipiTxCsiGetIrqNum', [vp]), ve.ko.u32(vp)))
    res.decided(f'{tag}:GetIrqNum(NULL)', 'a NULL is refused',
                ve.call('MHalMipiTxCsiGetIrqNum', [0]), oe.call('MHalMipiTxCsiGetIrqNum', [0]), 1, 0)

    ve.clear_trace(); oe.clear_trace()
    ve.call('_DrvMipiTxCsiModuleInit')
    oe.call('_DrvMipiTxCsiModuleInit')

    def dev_state(env):
        attrs = get_sysfs_attrs(env)
        return (
            sorted(env.chr_regions.values()),
            len(env.cdevs),
            sorted((d['class_name'], d['name']) for d in env.devices.values()),
            sorted((k, v[2]) for k, v in attrs.items()),
        )

    res.eq(f'{tag}:ModuleInit dev+sysfs state', dev_state(oe), dev_state(ve))
    res.eq(f'{tag}:ModuleInit mmio writes', oe.mmio_writes, ve.mmio_writes)

    # Second ModuleInit call must be a no-op
    ve.clear_trace(); oe.clear_trace()
    ve.call('_DrvMipiTxCsiModuleInit')
    oe.call('_DrvMipiTxCsiModuleInit')
    res.eq(f'{tag}:ModuleInit idempotent', dev_state(oe), dev_state(ve))

    # GetIrqNum across default DT (0x56), custom DT IRQ (0x42), and missing DT node
    res.eq(f'{tag}:GetIrqNum(board DT 0x56)',
           (oe.call('MHalMipiTxCsiGetIrqNum', [op]), oe.ko.u32(op)),
           (ve.call('MHalMipiTxCsiGetIrqNum', [vp]), ve.ko.u32(vp)))
    for dt_name, dt_ov in (
        ('custom_irq', {'sstar,mipitx': {'status': 'ok', 'interrupts': [0x42], 'clocks': ['CLK_mipi_tx_csi']}}),
        ('no_dt_node', {'sstar,mipitx': None}),
    ):
        v1, o1 = make_env(vendor_ko, dt=dt_ov), make_env(ours_ko, dt=dt_ov)
        v1.call('_DrvMipiTxCsiModuleInit'); o1.call('_DrvMipiTxCsiModuleInit')
        vp1, op1 = v1.ko.alloc(struct.pack('<I', 0xBEEF)), o1.ko.alloc(struct.pack('<I', 0xBEEF))
        res.eq(f'{tag}:GetIrqNum({dt_name})',
               (o1.call('MHalMipiTxCsiGetIrqNum', [op1]), o1.ko.u32(op1)),
               (v1.call('MHalMipiTxCsiGetIrqNum', [vp1]), v1.ko.u32(vp1)))

    # a device that cannot be registered does not stop the DT / IRQ binding; a second call reads the IRQ again
    fail_ret = lambda m, a: (-16) & 0xFFFFFFFF
    for case, extra in (
        ('no chrdev region', {'alloc_chrdev_region': fail_ret}),
        ('device_create fails', {'device_create': lambda m, a: 0, 'CamDeviceCreate': lambda m, a: 0}),
        ('renewed IRQ', None),
    ):
        v1, o1 = make_env(vendor_ko, extra=extra), make_env(ours_ko, extra=extra)
        got = {}
        for key, env in (('v', v1), ('o', o1)):
            env.call('_DrvMipiTxCsiModuleInit')
            if extra is None:
                env.dt['sstar,mipitx']['interrupts'] = [0x42]
                env.call('_DrvMipiTxCsiModuleInit')
            p = env.ko.alloc(bytes(4))
            got[key] = (env.call('MHalMipiTxCsiGetIrqNum', [p]), env.ko.u32(p))
        res.eq(f'{tag}:ModuleInit({case}) irq', got['o'], got['v'])

    # 1b. unload: stock's camdriver_exit has no MIPITX step, so mmipitx, its region and files stay; ours has
    #     mipitx_module_exit, which the frame's unload runs, and it takes them down (the DT node stays)
    def registered(env):
        return (sorted(d['name'] for d in env.devices.values()), len(env.chr_regions), len(env.dev_files))
    v1, o1 = make_env(vendor_ko), make_env(ours_ko)
    v1.call('_DrvMipiTxCsiModuleInit'); o1.call('_DrvMipiTxCsiModuleInit')
    up = registered(v1)
    try:
        v1.call('cleanup_module', limit=5_000_000)
        stock_after = registered(v1)
    except RuntimeError:
        stock_after = 'cleanup_module did not run here'
    o1.call('mipitx_module_exit')
    res.decided(f'{tag}:unload takes mmipitx down', 'the device, its number and files go',
                stock_after, registered(o1), up, ([], 0, 0))

    # 2. Sysfs show/store (dbgmg, thd, interval) & MhalMipiTxCsiSetDebugLevel
    va, oa = get_sysfs_attrs(ve), get_sysfs_attrs(oe)
    for attr_name in ('dbgmg', 'thd', 'interval'):
        res.eq(f'{tag}:sysfs default show({attr_name})',
               sysfs_show(oe, oa, attr_name), sysfs_show(ve, va, attr_name))

    for attr_name, samples in (
        ('interval', ('0x10 0x20\n', '10 20\n', '0x123 0x456\n', 'a b\n',
                      '0x33 0x44 0x55\n', '0x12345 0x23456\n', '  0x11   0x22 \n',
                      '-1 -2\n', '-0x10 0x-5\n', '--3 +4\n',
                      # a line longer than 64 bytes is read whole, as stock's in-place split reads it
                      '0x' + '0' * 70 + '11 0x22\n')),
        ('thd', ('128 0x55\n', '256 0x0\n', '1024 42\n', '0x100 0x10\n',
                 '70000 0x1ff\n', '  256   0xaa\n', '-5 0x1\n', '-128 -0x1\n', '+256 \t0x2\n',
                 '0' * 100 + '256 0x33\n')),
        ('dbgmg', ('0x1f\n', '16\n', '0\n', '0x3\n', 'bad\n', '  0x0a\n', '-1\n', '-0x10\n')),
    ):
        for s in samples:
            rc_o = sysfs_store(oe, oa, attr_name, s)
            rc_v = sysfs_store(ve, va, attr_name, s)
            res.eq(f'{tag}:sysfs store({attr_name},{s!r}) rc', rc_o, rc_v)
            if (attr_name, s) in LEADING_SPACES:
                stock_text, ours_text = LEADING_SPACES[(attr_name, s)]
                res.decided(f'{tag}:sysfs show after({attr_name},{s!r})', 'leading spaces skipped',
                            sysfs_show(ve, va, attr_name), sysfs_show(oe, oa, attr_name),
                            (len(stock_text), stock_text), (len(ours_text), ours_text))
            else:
                res.eq(f'{tag}:sysfs show after({attr_name},{s!r})',
                       sysfs_show(oe, oa, attr_name), sysfs_show(ve, va, attr_name))

    res.eq(f'{tag}:SetDebugLevel(NULL)',
           oe.call('MhalMipiTxCsiSetDebugLevel', [0]),
           ve.call('MhalMipiTxCsiSetDebugLevel', [0]))
    stock_before = sysfs_show(ve, va, 'dbgmg')
    for lvl in (0x15, 0x00, 0x1F):
        vl, ol = ve.ko.alloc(struct.pack('<I', lvl)), oe.ko.alloc(struct.pack('<I', lvl))
        res.eq(f'{tag}:SetDebugLevel({lvl:#x}) ret',
               oe.call('MhalMipiTxCsiSetDebugLevel', [ol]),
               ve.call('MhalMipiTxCsiSetDebugLevel', [vl]))
        # stock's dbgmg shows the last level written to it, ours the level in force
        ours_text = re.sub(rb'DbgLvl: 0x[0-9a-f]{8}', b'DbgLvl: 0x%08x' % lvl, stock_before[1])
        res.decided(f'{tag}:SetDebugLevel({lvl:#x}) dbgmg show', 'the level in force shown',
                    sysfs_show(ve, va, 'dbgmg'), sysfs_show(oe, oa, 'dbgmg'),
                    stock_before, (len(ours_text), ours_text))

    # 3. CreateInstance / DestroyInstance lifecycle, HwInit masks, single instance, re-create
    for initv in (0x0000, 0xFFFF):
        ve, oe = make_env(vendor_ko), make_env(ours_ko)
        ve.call('_DrvMipiTxCsiModuleInit'); oe.call('_DrvMipiTxCsiModuleInit')
        fill_riu(ve, initv); fill_riu(oe, initv)
        ve.clear_trace(); oe.clear_trace()

        vcp, ocp = ve.ko.alloc(struct.pack('<I', 0xCAFE)), oe.ko.alloc(struct.pack('<I', 0xCAFE))
        rv1 = ve.call('MhalMipiTxCsiCreateInstance', [vcp])
        ro1 = oe.call('MhalMipiTxCsiCreateInstance', [ocp])
        vctx, octx = ve.ko.u32(vcp), oe.ko.u32(ocp)
        res.eq(f'{tag}:Create1(init={initv:#06x}) ret+nonnull', (ro1, octx != 0), (rv1, vctx != 0))
        res.eq(f'{tag}:Create1(init={initv:#06x}) clk_ops', oe.clk_ops, ve.clk_ops)
        addrs = ve.touched_mmio | oe.touched_mmio
        res.eq(f'{tag}:Create1(init={initv:#06x}) final regs', snap_riu(oe, addrs), snap_riu(ve, addrs))

        # Second create while active fails and clears *ctx_out
        ve.clear_trace(); oe.clear_trace()
        vcp2, ocp2 = ve.ko.alloc(struct.pack('<I', 0x1234)), oe.ko.alloc(struct.pack('<I', 0x1234))
        rv2 = ve.call('MhalMipiTxCsiCreateInstance', [vcp2])
        ro2 = oe.call('MhalMipiTxCsiCreateInstance', [ocp2])
        res.eq(f'{tag}:Create2(init={initv:#06x}) fail',
               (ro2, oe.ko.u32(ocp2), oe.mmio_writes, oe.clk_ops),
               (rv2, ve.ko.u32(vcp2), ve.mmio_writes, ve.clk_ops))

        # DestroyInstance(NULL)
        ve.clear_trace(); oe.clear_trace()
        res.eq(f'{tag}:Destroy(NULL,init={initv:#06x})',
               (oe.call('MhalMipiTxCsiDestroyInstance', [0]), oe.mmio_writes),
               (ve.call('MhalMipiTxCsiDestroyInstance', [0]), ve.mmio_writes))

        # DestroyInstance(ctx)
        ve.clear_trace(); oe.clear_trace()
        rdv = ve.call('MhalMipiTxCsiDestroyInstance', [vctx])
        rdo = oe.call('MhalMipiTxCsiDestroyInstance', [octx])
        res.eq(f'{tag}:Destroy1(init={initv:#06x}) ret+clk', (rdo, oe.clk_ops), (rdv, ve.clk_ops))
        res.eq(f'{tag}:Destroy1(init={initv:#06x}) writes', oe.mmio_writes, ve.mmio_writes)

        # Re-Create after Destroy re-runs HwInit
        fill_riu(ve, initv); fill_riu(oe, initv)
        ve.clear_trace(); oe.clear_trace()
        ve.touched_mmio.clear(); oe.touched_mmio.clear()
        rv3 = ve.call('MhalMipiTxCsiCreateInstance', [vcp])
        ro3 = oe.call('MhalMipiTxCsiCreateInstance', [ocp])
        addrs3 = ve.touched_mmio | oe.touched_mmio
        res.eq(f'{tag}:ReCreate(init={initv:#06x}) ret+nonnull',
               (ro3, oe.ko.u32(ocp) != 0), (rv3, ve.ko.u32(vcp) != 0))
        res.eq(f'{tag}:ReCreate(init={initv:#06x}) final regs',
               snap_riu(oe, addrs3), snap_riu(ve, addrs3))

    # 3b. Clock variations (CCF round_rate + RIU fallback cases)
    for rrate in (160000000, 216000000, 240000000, 288000000, 320000000):
        ex = {'clk_round_rate': lambda m, a, rr=rrate: rr,
              'CamClkRoundRate': lambda m, a, rr=rrate: rr}
        ve, oe = make_env(vendor_ko, extra=ex), make_env(ours_ko, extra=ex)
        ve.call('_DrvMipiTxCsiModuleInit'); oe.call('_DrvMipiTxCsiModuleInit')
        ve.clear_trace(); oe.clear_trace()
        ve.call('MhalMipiTxCsiCreateInstance', [ve.ko.alloc(bytes(4))])
        oe.call('MhalMipiTxCsiCreateInstance', [oe.ko.alloc(bytes(4))])
        res.eq(f'{tag}:CCF round_rate={rrate} clk_ops', oe.clk_ops, ve.clk_ops)
    # a clock that will not prepare is not enabled; one that will not enable is unprepared again
    for case, calls in (('prepare', ('clk_prepare', 'CamClkPrepare')), ('enable', ('clk_enable', 'CamClkEnable'))):
        ex = {c: (lambda m, a: (-5) & 0xFFFFFFFF) for c in calls}
        ve, oe = make_env(vendor_ko, extra=ex), make_env(ours_ko, extra=ex)
        ve.call('_DrvMipiTxCsiModuleInit'); oe.call('_DrvMipiTxCsiModuleInit')
        ve.clear_trace(); oe.clear_trace()
        rv = ve.call('MhalMipiTxCsiCreateInstance', [ve.ko.alloc(bytes(4))])
        ro = oe.call('MhalMipiTxCsiCreateInstance', [oe.ko.alloc(bytes(4))])
        res.eq(f'{tag}:CCF {case} fails: ret+clk_ops', (ro, oe.clk_ops), (rv, ve.clk_ops))

    for label, do_init, dt_ov, extra_ov, initv in (
        ('no_init_0', False, None, None, 0x0000),
        ('no_init_f', False, None, None, 0xFFFF),
        ('no_dt', True, {'sstar,mipitx': None}, None, 0xFFFF),
        ('0_clks', True, {'sstar,mipitx': {'status': 'ok', 'interrupts': [0x56], 'clocks': []}}, None, 0xFFFF),
        ('2_clks', True, {'sstar,mipitx': {'status': 'ok', 'interrupts': [0x56], 'clocks': ['CLK_a', 'CLK_b']}}, None, 0xFFFF),
        ('clk_err', True, None, {'of_clk_get': lambda m, a: (-2) & 0xFFFFFFFF}, 0xFFFF),
    ):
        ve = make_env(vendor_ko, dt=dt_ov, extra=extra_ov)
        oe = make_env(ours_ko, dt=dt_ov, extra=extra_ov)
        if do_init:
            ve.call('_DrvMipiTxCsiModuleInit'); oe.call('_DrvMipiTxCsiModuleInit')
        fill_riu(ve, initv); fill_riu(oe, initv)
        ve.clear_trace(); oe.clear_trace()
        ve.touched_mmio.clear(); oe.touched_mmio.clear()
        vcp, ocp = ve.ko.alloc(bytes(4)), oe.ko.alloc(bytes(4))
        rv = ve.call('MhalMipiTxCsiCreateInstance', [vcp])
        ro = oe.call('MhalMipiTxCsiCreateInstance', [ocp])
        addrs = ve.touched_mmio | oe.touched_mmio
        res.eq(f'{tag}:clk_fallback({label}) Create',
               (ro, oe.clk_ops, snap_riu(oe, addrs)),
               (rv, ve.clk_ops, snap_riu(ve, addrs)))
        ve.clear_trace(); oe.clear_trace()
        ve.touched_mmio.clear(); oe.touched_mmio.clear()
        rdv = ve.call('MhalMipiTxCsiDestroyInstance', [ve.ko.u32(vcp)])
        rdo = oe.call('MhalMipiTxCsiDestroyInstance', [oe.ko.u32(ocp)])
        addrs = ve.touched_mmio | oe.touched_mmio
        res.eq(f'{tag}:clk_fallback({label}) Destroy',
               (rdo, oe.clk_ops, snap_riu(oe, addrs)),
               (rdv, ve.clk_ops, snap_riu(ve, addrs)))

    # 3c. BcSel / BufThd presets via sysfs thd before CreateInstance
    for thd_s in ('128 0x0\n', '256 0x0\n', '512 0x0\n', '1024 0x0\n', '300 0x0\n', '128 0x33\n', '1024 0x77\n'):
        ve, oe = make_env(vendor_ko), make_env(ours_ko)
        ve.call('_DrvMipiTxCsiModuleInit'); oe.call('_DrvMipiTxCsiModuleInit')
        sysfs_store(ve, get_sysfs_attrs(ve), 'thd', thd_s)
        sysfs_store(oe, get_sysfs_attrs(oe), 'thd', thd_s)
        fill_riu(ve, 0xFFFF); fill_riu(oe, 0xFFFF)
        ve.call('MhalMipiTxCsiCreateInstance', [ve.ko.alloc(bytes(4))])
        oe.call('MhalMipiTxCsiCreateInstance', [oe.ko.alloc(bytes(4))])
        res.eq(f'{tag}:HwInit thd={thd_s.strip()}',
               (oe.riu_rd16(0x1536, 0x47), oe.riu_rd16(0x1536, 0x40)),
               (ve.riu_rd16(0x1536, 0x47), ve.riu_rd16(0x1536, 0x40)))

    # 4. SetParamConfig / GetParamConfig
    def fresh_pair():
        ve, oe = make_env(vendor_ko), make_env(ours_ko)
        ve.call('_DrvMipiTxCsiModuleInit'); oe.call('_DrvMipiTxCsiModuleInit')
        vcp, ocp = ve.ko.alloc(bytes(4)), oe.ko.alloc(bytes(4))
        ve.call('MhalMipiTxCsiCreateInstance', [vcp])
        oe.call('MhalMipiTxCsiCreateInstance', [ocp])
        return ve, ve.ko.u32(vcp), oe, oe.ko.u32(ocp)

    ve, vctx, oe, octx = fresh_pair()
    res.eq(f'{tag}:SetParam(NULL ctx)',
           oe.call('MhalMipiTxCsiSetParamConfig', [0, oe.ko.alloc(bytes(0x34))]),
           ve.call('MhalMipiTxCsiSetParamConfig', [0, ve.ko.alloc(bytes(0x34))]))
    res.eq(f'{tag}:SetParam(NULL cfg)',
           oe.call('MhalMipiTxCsiSetParamConfig', [octx, 0]),
           ve.call('MhalMipiTxCsiSetParamConfig', [vctx, 0]))
    res.eq(f'{tag}:GetParam(NULL ctx)',
           oe.call('MhalMipiTxCsiGetParamConfig', [0, oe.ko.alloc(bytes(0x34))]),
           ve.call('MhalMipiTxCsiGetParamConfig', [0, ve.ko.alloc(bytes(0x34))]))
    res.eq(f'{tag}:GetParam(NULL cfg)',
           oe.call('MhalMipiTxCsiGetParamConfig', [octx, 0]),
           ve.call('MhalMipiTxCsiGetParamConfig', [vctx, 0]))

    # GetParam before any Set (sentinel 0xAA verifies untouched padding & polarity bytes)
    get_param(f'{tag}:GetParam before Set', ve, vctx, oe, octx, [0] * 5)

    # Full SetParam + custom interval on both 0x0000 and 0xFFFF fills
    for initv in (0x0000, 0xFFFF):
        ve, vctx, oe, octx = fresh_pair()
        sysfs_store(ve, get_sysfs_attrs(ve), 'interval', '0x123 0x456\n')
        sysfs_store(oe, get_sysfs_attrs(oe), 'interval', '0x123 0x456\n')
        fill_riu(ve, initv); fill_riu(oe, initv)
        pol = [1, 0, 1, 0, 1]
        set_param(f'{tag}:SetParam(1080p,init={initv:#06x}) ret+regs', ve, vctx, oe, octx,
                  pack_param(1920, 1080, 4, 4, 7, 600000000, [2, 0, 1, 3, 4], pol))
        get_param(f'{tag}:GetParam(1080p,init={initv:#06x})', ve, vctx, oe, octx, pol)

    # Data-type sweep (including odd sizes and >16 MiB frame byte count)
    ve, vctx, oe, octx = fresh_pair()
    for dt, w, h in (
        (0, 101, 51), (1, 101, 51), (2, 101, 51), (3, 101, 51),
        (4, 101, 51), (5, 101, 51), (6, 101, 51), (7, 101, 51),
        (8, 101, 51), (9, 101, 51), (10, 101, 51), (99, 101, 51),
        (4, 3000, 3000), (5, 10000, 500000),
    ):
        ve, vctx, oe, octx = fresh_pair()
        fill_riu(ve, 0xFFFF); fill_riu(oe, 0xFFFF)
        if set_param(f'{tag}:SetParam(dt={dt},{w}x{h})', ve, vctx, oe, octx,
                     pack_param(w, h, dt, 4, 3, 400000000, [0, 1, 2, 3, 4], [0, 0, 0, 0, 0])):
            get_param(f'{tag}:SetParam(dt={dt},{w}x{h}) get', ve, vctx, oe, octx, [0] * 5, 0x55)

    # Lanes, lane map clamping, polarity (0/1/2/3/0xFF), and height=0 underflow mask
    for lanes, lmap, pol, h in (
        (0, [0, 1, 2, 3, 5], [0, 1, 2, 3, 0xFF], 0),
        (1, [4, 9, 0, 1, 2], [0xFE, 0xFD, 0, 1, 2], 1),
        (2, [3, 2, 1, 0, 4], [1, 1, 1, 1, 1], 720),
        (3, [1, 1, 1, 1, 1], [0, 0, 0, 0, 0], 1080),
        (4, [2, 0, 1, 3, 4], [0, 1, 0, 1, 0], 2160),
        (5, [0, 1, 2, 3, 4], [1, 0, 1, 0, 1], 480),
        (99, [7, 6, 5, 4, 3], [2, 2, 2, 2, 2], 480),
    ):
        fill_riu(ve, 0xFFFF); fill_riu(oe, 0xFFFF)
        set_param(f'{tag}:SetParam(lanes={lanes},h={h})', ve, vctx, oe, octx,
                  pack_param(640, h, 4, lanes, 1, 400000000, lmap, pol))
        get_param(f'{tag}:SetParam(lanes={lanes},h={h}) get', ve, vctx, oe, octx, pol)

    # DCLK LPLL boundary sweep
    for dclk in (0, 500, 999, 1000, 50000000, 99999000, 100000000, 100000500, 100001000,
                 199999000, 200000000, 200001000, 399999000, 400000000, 400001000,
                 600000000, 799999000, 800000000, 800001000,
                 1499999000, 1500000000, 1500001000, 2000000000):
        fill_riu(ve, 0xFFFF); fill_riu(oe, 0xFFFF)
        ve.touched_mmio.clear(); oe.touched_mmio.clear()
        raw = pack_param(640, 480, 4, 4, 0, dclk, [2, 0, 1, 3, 4], [0] * 5)
        rv = ve.call('MhalMipiTxCsiSetParamConfig', [vctx, ve.ko.alloc(raw)])
        ro = oe.call('MhalMipiTxCsiSetParamConfig', [octx, oe.ko.alloc(raw)])
        addrs = ve.touched_mmio | oe.touched_mmio
        res.eq(f'{tag}:LPLL(dclk={dclk})',
               (ro, snap_riu(oe, addrs)), (rv, snap_riu(ve, addrs)))

    # 5. SetMipiTimingConfig / GetMipiTimingConfig + 100 ms sleep ordering
    ve, vctx, oe, octx = fresh_pair()
    res.eq(f'{tag}:SetTiming(NULL ctx)',
           oe.call('MhalMipiTxCsiSetMipiTimingConfig', [0, oe.ko.alloc(bytes(9))]),
           ve.call('MhalMipiTxCsiSetMipiTimingConfig', [0, ve.ko.alloc(bytes(9))]))
    res.eq(f'{tag}:SetTiming(NULL buf)',
           oe.call('MhalMipiTxCsiSetMipiTimingConfig', [octx, 0]),
           ve.call('MhalMipiTxCsiSetMipiTimingConfig', [vctx, 0]))
    res.eq(f'{tag}:GetTiming(NULL ctx)',
           oe.call('MhalMipiTxCsiGetMipiTimingConfig', [0, oe.ko.alloc(bytes(9))]),
           ve.call('MhalMipiTxCsiGetMipiTimingConfig', [0, ve.ko.alloc(bytes(9))]))
    res.eq(f'{tag}:GetTiming(NULL buf)',
           oe.call('MhalMipiTxCsiGetMipiTimingConfig', [octx, 0]),
           ve.call('MhalMipiTxCsiGetMipiTimingConfig', [vctx, 0]))

    def phy_sleep_ordered(writes, sleep_marks):
        if len(sleep_marks) != 1:
            return False
        _, ms, s_idx = sleep_marks[0]
        i00 = next((i for i, (a, _, _) in enumerate(writes) if a == riu_va(0x1535, 0x00)), -1)
        i01 = next((i for i, (a, _, _) in enumerate(writes) if a == riu_va(0x1535, 0x01)), -1)
        return ms == 100 and 0 <= i00 < s_idx <= i01

    for tname, tbytes in (
        ('typical', bytes([0x15, 0x0A, 0x2B, 0x03, 0x1C, 0x0D, 0x07, 0x09, 0x0E])),
        ('zeros', bytes([0x00] * 9)),
        ('ones', bytes([0xFF] * 9)),
    ):
        for initv in (0x0000, 0xFFFF):
            fill_riu(ve, initv); fill_riu(oe, initv)
            ve.clear_trace(); oe.clear_trace()
            ve.touched_mmio.clear(); oe.touched_mmio.clear()
            vm, om = [], []
            ve.on_sleep_cb = lambda env, u, n, out=vm: out.append((u, n, len(env.mmio_writes)))
            oe.on_sleep_cb = lambda env, u, n, out=om: out.append((u, n, len(env.mmio_writes)))
            rv = ve.call('MhalMipiTxCsiSetMipiTimingConfig', [vctx, ve.ko.alloc(tbytes)])
            ro = oe.call('MhalMipiTxCsiSetMipiTimingConfig', [octx, oe.ko.alloc(tbytes)])
            addrs = ve.touched_mmio | oe.touched_mmio
            vgt, ogt = ve.ko.alloc(b'\xAA' * 12), oe.ko.alloc(b'\xAA' * 12)
            grv = ve.call('MhalMipiTxCsiGetMipiTimingConfig', [vctx, vgt])
            gro = oe.call('MhalMipiTxCsiGetMipiTimingConfig', [octx, ogt])
            res.eq(f'{tag}:Timing({tname},init={initv:#06x}) regs+get',
                   (ro, oe.sleeps, snap_riu(oe, addrs), gro, oe.ko.read(ogt, 12)),
                   (rv, ve.sleeps, snap_riu(ve, addrs), grv, ve.ko.read(vgt, 12)))
            res.eq(f'{tag}:Timing({tname},init={initv:#06x}) sleep order',
                   phy_sleep_ordered(oe.mmio_writes, om),
                   phy_sleep_ordered(ve.mmio_writes, vm))
            res.check(f'{tag}:Timing({tname},init={initv:#06x}) vendor sleep order valid',
                      phy_sleep_ordered(ve.mmio_writes, vm))

    # 6. Process: NULLs, formats, trigger values, write-before-trigger DMA snapshot
    ve, vctx, oe, octx = fresh_pair()
    res.eq(f'{tag}:Process(NULL ctx)',
           oe.call('MhalMipiTxCsiProcess', [0, oe.ko.alloc(bytes(16))]),
           ve.call('MhalMipiTxCsiProcess', [0, ve.ko.alloc(bytes(16))]))
    res.eq(f'{tag}:Process(NULL buf)',
           oe.call('MhalMipiTxCsiProcess', [octx, 0]),
           ve.call('MhalMipiTxCsiProcess', [vctx, 0]))

    for dt, trig, pixels, addr, initv in (
        (4, 1, 1920 * 1080, 0x12345678, 0x0000),
        (4, 1, 1920 * 1080, 0x12345678, 0xFFFF),
        (4, 0, 1000, 0xAABBCCDD, 0xFFFF),
        (4, 2, 1000, 0xAABBCCDD, 0xFFFF),
        (5, 1, 101, 0x00100000, 0xFFFF),
        (6, 1, 101, 0x00200000, 0xFFFF),
        (8, 1, 101, 0x00300000, 0xFFFF),
        (9, 1, 101, 0x00400000, 0xFFFF),
        (0, 1, 1000, 0x00500000, 0xFFFF),
        (4, 1, 0x01234567, 0xDEADBEEF, 0xFFFF),
    ):
        fill_riu(ve, initv); fill_riu(oe, initv)
        ve.touched_mmio.clear(); oe.touched_mmio.clear()
        vsnap, osnap = [], []

        def make_trig_hook(snaps):
            def cb(env, va, sz, val):
                snaps.append((val & 0x0100,
                              env.riu_rd16(0x1536, 0x30),
                              env.riu_rd16(0x1536, 0x31),
                              env.riu_rd16(0x1536, 0x32),
                              env.riu_rd16(0x1536, 0x33)))
            return cb

        ve.on_mmio_write(riu_va(0x1536, 0x14), make_trig_hook(vsnap))
        oe.on_mmio_write(riu_va(0x1536, 0x14), make_trig_hook(osnap))
        raw = pack_frame(trig, pixels, addr, dt)
        rv = ve.call('MhalMipiTxCsiProcess', [vctx, ve.ko.alloc(raw)])
        ro = oe.call('MhalMipiTxCsiProcess', [octx, oe.ko.alloc(raw)])
        addrs = ve.touched_mmio | oe.touched_mmio
        res.eq(f'{tag}:Process(dt={dt},trig={trig},px={pixels:#x},init={initv:#06x})',
               (ro, osnap, snap_riu(oe, addrs)),
               (rv, vsnap, snap_riu(ve, addrs)))

    # 7. EnableIrq / CheckIrq with stateful clear-pulse hardware model
    #    EnableIrq by what TX_DONE sees: the mask it ends with and each value its clear bit is written; the order of
    #    the mask and the clear is free. Ours leaves the other sources' clear bits as they are.
    a72 = riu_va(0x1536, 0x72)
    for initv in (0x0000, 0xFFFF):
        for en in (0, 1, 2):
            ve, oe = make_env(vendor_ko), make_env(ours_ko)
            fill_riu(ve, initv); fill_riu(oe, initv)
            ve.clear_trace(); oe.clear_trace()
            rv = ve.call('MHalMipiTxCsiEnableIrq', [en])
            ro = oe.call('MHalMipiTxCsiEnableIrq', [en])
            res.eq(f'{tag}:EnableIrq(en={en},init={initv:#06x}) ret+mask+done clear',
                   (ro, oe.riu_rd16(0x1536, 0x70), [v & 0x0002 for a, _, v in oe.mmio_writes if a == a72]),
                   (rv, ve.riu_rd16(0x1536, 0x70), [v & 0x0002 for a, _, v in ve.mmio_writes if a == a72]))
            res.decided(f'{tag}:EnableIrq(en={en},init={initv:#06x}) other clear bits',
                        'only the done clear touched',
                        ve.riu_rd16(0x1536, 0x72) & ~0x0002, oe.riu_rd16(0x1536, 0x72) & ~0x0002,
                        initv & 0xF000, initv & ~0x0002)

    for mask_v, sts_v, clr_v in (
        (0x0FFF, 0x0002, 0x0000),
        (0x0FFD, 0x0002, 0x0000),
        (0x0FFD, 0x0000, 0x0000),
        (0x0FFD, 0x0003, 0xFFFF),
        (0x0000, 0x0FFF, 0x0000),
        (0x0000, 0x0001, 0x0000),
        (0xFFFF, 0x0002, 0xFFFF),
    ):
        ve, oe = make_env(vendor_ko), make_env(ours_ko)
        for env in (ve, oe):
            env.riu_wr16(0x1536, 0x70, mask_v)
            env.riu_wr16(0x1536, 0x72, clr_v)
            env.riu_wr16(0x1536, 0x73, sts_v)
            # Hardware clear-pulse model: asserting 1536.72 bit 1 clears 1536.73 bit 1.
            def make_clr_cb():
                def cb(e, va, sz, val):
                    if val & 0x0002:
                        e.riu_wr16(0x1536, 0x73, e.riu_rd16(0x1536, 0x73) & ~0x0002)
                return cb
            env.on_mmio_write(riu_va(0x1536, 0x72), make_clr_cb())
            env.clear_trace()

        rv1 = ve.call('MHalMipiTxCsiCheckIrq')
        ro1 = oe.call('MHalMipiTxCsiCheckIrq')
        ow1 = [(a, v) for a, _, v in oe.mmio_writes]
        os1 = oe.riu_rd16(0x1536, 0x73)
        rv2 = ve.call('MHalMipiTxCsiCheckIrq')
        ro2 = oe.call('MHalMipiTxCsiCheckIrq')
        # stock reports TX_DONE masked or not and zeroes 1536.72[11:0] on every call; ours reports and pulses the
        # clear of a pending, unmasked TX_DONE only
        pending = sts_v & ~mask_v & 0x0002
        a72 = riu_va(0x1536, 0x72)
        want = ((1, [(a72, clr_v | 0x0002), (a72, clr_v & ~0x0002)], sts_v & ~0x0002, 0) if pending
                else (0, [], sts_v, 0))
        res.decided(f'{tag}:CheckIrq(m={mask_v:#06x},s={sts_v:#06x},c={clr_v:#06x})',
                    'only a pending unmasked TX_DONE', (rv1, rv2), (ro1, ow1, os1, ro2),
                    (1 if sts_v & 0x0002 else 0, 0), want)

    # 8. End-to-end stateful transmit + deferred IRQ delivery cycle (like mi_mipitx)
    e2e_res = {}
    for key, ko_path in (('v', vendor_ko), ('o', ours_ko)):
        env = make_env(ko_path)
        env.call('_DrvMipiTxCsiModuleInit')
        irq_p = env.ko.alloc(bytes(4))
        env.call('MHalMipiTxCsiGetIrqNum', [irq_p])
        irq_num = env.ko.u32(irq_p)

        # Register deferred IRQ handler that calls MHalMipiTxCsiCheckIrq when fired
        irq_hits = []
        check_sym = env.ko.syms['MHalMipiTxCsiCheckIrq']
        env.irqs[irq_num] = {
            'handler': check_sym, 'thread_fn': 0, 'flags': 0,
            'name': 'MI_MipiTx-IRQ', 'dev_id': 0,
        }

        dma_events = []

        def on_trig(e, va, sz, val, evs=dma_events):
            if val & 0x0100:
                evs.append((
                    e.riu_rd16(0x1536, 0x30) | (e.riu_rd16(0x1536, 0x31) << 16),
                    e.riu_rd16(0x1536, 0x32) | (e.riu_rd16(0x1536, 0x33) << 16),
                    e.riu_rd16(0x1536, 0x70),
                ))
                # Hardware completes frame transmission and raises TX_DONE (bit 1)
                e.riu_wr16(0x1536, 0x73, e.riu_rd16(0x1536, 0x73) | 0x0002)

        def on_clr(e, va, sz, val):
            if val & 0x0002:
                e.riu_wr16(0x1536, 0x73, e.riu_rd16(0x1536, 0x73) & ~0x0002)

        env.on_mmio_write(riu_va(0x1536, 0x14), on_trig)
        env.on_mmio_write(riu_va(0x1536, 0x72), on_clr)

        ctxp = env.ko.alloc(bytes(4))
        rc_create = env.call('MhalMipiTxCsiCreateInstance', [ctxp])
        ctx = env.ko.u32(ctxp)
        rc_param = env.call('MhalMipiTxCsiSetParamConfig', [
            ctx, env.ko.alloc(pack_param(1920, 1080, 4, 4, 0, 600000000, [2, 0, 1, 3, 4], [0] * 5)),
        ])
        rc_tim = env.call('MhalMipiTxCsiSetMipiTimingConfig', [
            ctx, env.ko.alloc(bytes([0x10, 0x05, 0x18, 0x02, 0x10, 0x06, 0x05, 0x08, 0x07])),
        ])
        rc_en = env.call('MHalMipiTxCsiEnableIrq', [1])
        rc_proc = env.call('MhalMipiTxCsiProcess', [
            ctx, env.ko.alloc(pack_frame(1, 1920 * 1080, 0x24000000, 4)),
        ])
        sts_before = env.riu_rd16(0x1536, 0x73)
        # Drive deferred IRQ twice: first sees TX_DONE & clears it, second sees idle
        irq_hits.append(env.fire_irq(irq_num))
        sts_after = env.riu_rd16(0x1536, 0x73)
        irq_hits.append(env.fire_irq(irq_num))
        rc_dis = env.call('MHalMipiTxCsiEnableIrq', [0])
        rc_dest = env.call('MhalMipiTxCsiDestroyInstance', [ctx])

        e2e_res[key] = (
            irq_num, rc_create, rc_param, rc_tim, rc_en, rc_proc,
            dma_events, sts_before, irq_hits, sts_after, rc_dis, rc_dest,
            env.riu_rd16(0x1536, 0x70),
        )

    res.eq(f'{tag}:e2e transmit + deferred IRQ cycle', e2e_res['o'], e2e_res['v'])


def run_full_frame_hook_check(res, vendor_ko, ours_ko, tag='full'):
    """MIPITX's start as each module's load makes it: stock's by find_exec_symbol, ours by the direct call."""
    ve, oe = make_env(vendor_ko), make_env(ours_ko)
    ve.call('find_exec_symbol', [ve.ko.alloc(b'_DrvMipiTxCsiModuleInit\0')])
    oe.call('_DrvMipiTxCsiModuleInit')
    vp, op = ve.ko.alloc(bytes(4)), oe.ko.alloc(bytes(4))
    res.eq(f'{tag}:MIPITX start irq',
           (oe.call('MHalMipiTxCsiGetIrqNum', [op]), oe.ko.u32(op)),
           (ve.call('MHalMipiTxCsiGetIrqNum', [vp]), ve.ko.u32(vp)))
    res.eq(f'{tag}:MIPITX start devices',
           sorted((d['class_name'], d['name']) for d in oe.devices.values()),
           sorted((d['class_name'], d['name']) for d in ve.devices.values()))


def main():
    ap = argparse.ArgumentParser(description='Compare microcam-mhal MIPITX block against vendor mhal.ko')
    ap.add_argument('--vendor', default=DEF_VENDOR, help='vendor mhal.ko path')
    ap.add_argument('--ours', default=DEF_OURS, help='full microcam-mhal mhal.ko path')
    ap.add_argument('-v', '--verbose', action='store_true')
    args = ap.parse_args()
    global PADS_BY_PINCTRL
    PADS_BY_PINCTRL = klayout.release(args.ours) != '4.9.227'

    res = Runner(verbose=args.verbose)

    run_mipitx_suite(res, args.vendor, args.ours, tag='full')
    run_full_frame_hook_check(res, args.vendor, args.ours, tag='full')

    total = res.passed + res.failed
    print(f'mhal_mipitx_compare: {res.passed} passed, {res.failed} failed (total {total})')
    sys.exit(0 if res.failed == 0 and total > 0 else 1)


if __name__ == '__main__':
    main()

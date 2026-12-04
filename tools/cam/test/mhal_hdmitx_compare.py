#!/usr/bin/env python3
"""Compare microcam-mhal's HDMITX block against the vendor's mhal.ko under Unicorn.

Both modules get the same calls, inputs, device tree, sink (EDID on a software DDC bus, hot-plug pin, Rx sense) and
start state, in a world that plays their thread, their 100 ms hot-plug timer and their waits on one virtual clock
(hdmitx_world.py). After every step it compares what each did:
  - the return value (calls that return one) and every output buffer;
  - the registers: for every byte of the HDMI-TX banks (1459 DTOP, 145A ATOP), CLKGEN 1038 and the old pattern
    register 1125:05, the sequence of values it took where time passed: the writes of one instant on the virtual
    clock fold into their result (the sink sees the registers once per frame, so the order and the halves of writes
    within one instant are not its to see), a value equal to the one before is no change. The packets' ready byte
    1459:1D low, whose write starts a single send, keeps every value;
  - the DDC bus: every transaction (address, bytes written, bytes read with their acknowledges, refusals), and the
    kernel I2C messages on the adapter path;
  - the GPIOs other than the bus lines, the clock framework calls, device and sysfs registration, sysfs text;
  - the virtual time a call took, and the time the output thread and the timer took to act.
Every exported HDMITX function is called (the list is checked against the vendor's export table).

usage: mhal_hdmitx_compare.py [--vendor KO] [--ours KO] [--only NAME] [-v]
  needs: uv run --with-requirements tools/cam/test/requirements.txt (the pinned unicorn, pyelftools).
  Exits 0 when every check passes, 1 on any mismatch."""
import argparse
import hashlib
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
from mhal_emu import clock_levels, read_elf_exports, s32  # noqa: E402
from hdmitx_world import World  # noqa: E402
import klayout  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

SYSROOT = hostconf.get('MICROCAM_SYSROOT')
DEF_VENDOR = os.path.join(SYSROOT, 'miservice/modules/4.9.227/mhal.ko')
DEF_OURS = os.path.join(REPO, 'kmods/microcam-mhal/mhal.ko')
READY_BYTE = (0x1459, 0x1D * 2)  # the packets' single-send bits
# Stock polls its new output thread's started flag every 10 ms; ours does not wait for it.
THREAD_START = {'MApi_HDMITx_Init', 'MhalHdmitxCreateInstance'}
START_WAIT_MS = 10.0

RIU = 0xFD000000
BANKS = (0x1459, 0x145A, 0x1038)
EXTRA_REGS = ((0x1125, 0x05),)
# 7.3: the clock generator (1038) is the clock framework's: its bytes are left out, and a step in which either side
# set a clock is compared by the clocks' levels (mhal_emu.clock_levels), not by the clock calls
CLOCKS_BY_FRAMEWORK = False
# 7.3: where ours stops the clock and the stock's stays running
OWN_HOLD = ('ours releases its own hold of the clock, the framework way; the stock\'s keeps running on the count its '
            'board started it with')
STOPPED, RUNNING = {'disp_432': (None, False)}, {'disp_432': (0, True)}


def clock_view(o, v, eo, ev, dec=None):
    """7.3: where either side set a clock or the stock wrote the generator, each side's 'clk' its clocks' levels; a
    decision on the clock calls holds no more there, one on the levels ('clk_levels') does."""
    dec = dict(dec or {})
    levels = dec.pop('clk_levels', None)
    if CLOCKS_BY_FRAMEWORK and (len(v.w.gen_writes) > v.clock_at[0] or ev['clk'] or eo['clk']):
        ev['clk'], eo['clk'] = clock_levels(v.w, o.w, (v.clock_at, o.clock_at))
        dec.pop('clk', None)
        if levels:
            dec['clk'] = levels
    return dec

CAMERA_DT = {'sstar,hdmitx': {'status': 'ok', 'clocks': ['CLK_disp_432'], 'i2c_id': [0], 'hpd_gpio': [131],
                              'i2c_sw': [1], 'i2c_sda_gpio': [132], 'i2c_scl_gpio': [133]}}

# Calls without a return value: their r0 is whatever was left there.
VOID = {
    'MApi_HDMITx_TurnOnOff', 'MApi_HDMITx_EnablePacketGen', 'MApi_HDMITx_SetHDMITxMode', 'MApi_HDMITx_SetHDMITxMode_CD',
    'MApi_HDMITx_SetTMDSOnOff', 'MApi_HDMITx_DisableTMDSCtrl', 'MApi_HDMITx_DisableAvMuteCtrl',
    'MApi_HDMITx_SetRBChannelSwap', 'MApi_HDMITx_Exhibit', 'MApi_HDMITx_PKT_User_Define_Clear',
    'MApi_HDMITx_PKT_User_Define', 'MApi_HDMITx_SetVideoOnOff', 'MApi_HDMITx_SetColorFormat',
    'MApi_HDMITx_Set_VS_InfoFrame', 'MApi_HDMITx_SetVideoOutputTiming', 'MApi_HDMITx_SetVideoOutputAsepctRatio',
    'MApi_HDMITx_SetVideoOutputOverscan_AFD', 'MApi_HDMITx_SetVideoOutputOverscan_AFD_II', 'MApi_HDMITx_SetAudioOnOff',
    'MApi_HDMITx_SetAudioFrequency', 'MApi_HDMITx_SetAudioConfiguration', 'MApi_HDMITx_SetAudioSourceFormat',
    'MApi_HDMITx_MuteAudioFIFO', 'MApi_HDMITx_GetHdcpKey', 'MApi_HDMITx_SetHDCPOnOff', 'MApi_HDMITx_SetAVMUTE',
    'MApi_HDMITx_HDCP_StartAuth', 'MApi_HDMITx_UnHDCPRxControl', 'MApi_HDMITx_HDCPRxFailControl',
    'MApi_HDMITx_SetHPDGpioPin', 'MApi_HDMITx_GetEDIDPhyAdr', 'MApi_HDMITx_SetCECOnOff', 'MApi_HDMITx_HDCP2TxInit',
    'MApi_HDMITx_HDCP2TxEnableEncrypt', 'MApi_HDMITx_HDCP2TxFillCipherKey', 'MApi_HDMITx_AnalogTuning',
    'MApi_HDMITX_SetAnalogDrvCur', 'DrvHdmitxOsMemRelease',
    # its r0 is what the vendor's API lock calls left: the argument mostly, not always
    'MApi_HDMITx_DisableRegWrite',
}
# Calls that return a pointer: compared as null / not null.
POINTER = {'DrvHdmitxOsMemAlloc'}


# ---- EDIDs ----

def edid_base(ext_count=0, vendor=b'\x10\xac', magic=True):
    b = bytearray(128)
    if magic:
        b[0:8] = bytes([0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0])
    b[8:10] = vendor
    b[10:12] = b'\x34\x12'
    b[0x7e] = ext_count
    b[127] = (-sum(b[:127])) & 0xff
    return bytes(b)


def cea(blocks, caps=0x70, tag=2, rev=3, d=None):
    body = b''.join(blocks)
    e = bytearray(128)
    e[0], e[1], e[3] = tag, rev, caps
    e[2] = 4 + len(body) if d is None else d
    e[4:4 + len(body)] = body
    e[127] = (-sum(e[:127])) & 0xff
    return bytes(e)


def db(tag, payload):
    return bytes([(tag << 5) | len(payload)]) + bytes(payload)


def ext(code, payload):
    return db(7, [code] + list(payload))


VSDB_SIMPLE = db(3, [0x03, 0x0c, 0x00, 0x10, 0x00])
VID_SIMPLE = db(2, [0x90, 0x04, 0x10, 0x1f])
AUDIO = db(1, [0x09, 0x07, 0x07, 0x0a, 0x1f, 0x07])
VIDEO = db(2, [0x90, 0x04, 0x10, 0x1f, 0x22, 0x5f, 0x60, 0x61, 0x20, 0x05, 0x13, 0x14])
VSDB_3D = db(3, [0x03, 0x0c, 0x00, 0x10, 0x00, 0xf8, 0x3c, 0x20, 0xc0, 0x45, 0x01, 0x02, 0x03, 0x04, 0x05, 0x00,
                 0x51, 0x02, 0x08, 0x10])
VSDB_3D_M1 = db(3, [0x03, 0x0c, 0x00, 0x21, 0x00, 0xb8, 0x2d, 0xa0, 0x11, 0x22, 0x33, 0x44, 0xa0, 0x26, 0x07,
                    0x01, 0x30, 0x41, 0x83, 0x10, 0x56, 0x0f])
VSDB_SHORT = db(3, [0x03, 0x0c, 0x00, 0x20, 0x00])
HFVSDB = db(3, [0xd8, 0x5d, 0xc4, 0x01, 0x78, 0xcf, 0x07])
SPEAKER = db(4, [0x01, 0x00, 0x00])
EXTS = [ext(0, [0xc0]), ext(5, [0x81, 0x00]), ext(6, [0x05, 0x01]), ext(14, [0x60, 0x61]), ext(15, [0x03]),
        ext(1, [0x11, 0x22, 0x33])]

EDIDS = {
    'hdmi': edid_base(1) + cea([VSDB_SIMPLE, VID_SIMPLE]),
    'rich': edid_base(1) + cea([AUDIO, VIDEO, VSDB_3D, HFVSDB] + EXTS + [SPEAKER]),
    'dvi': edid_base(1) + cea([VID_SIMPLE], caps=0x00),
    'yuv422': edid_base(1) + cea([VSDB_SHORT, VID_SIMPLE], caps=0x10),
    'yuv444': edid_base(1) + cea([VSDB_SHORT, VID_SIMPLE], caps=0x20),
    'rgbonly': edid_base(1) + cea([VSDB_SHORT, VID_SIMPLE], caps=0x00),
    'm1': edid_base(1) + cea([VIDEO, VSDB_3D_M1, AUDIO]),
    'noext': edid_base(0),
    'badhdr': edid_base(1, magic=False) + cea([VSDB_SIMPLE]),
    'badext': edid_base(1) + cea([VSDB_SIMPLE], tag=3),
    'badext2': edid_base(1) + cea([ext(0, [1, 2])]),
    'zerolen': edid_base(1) + cea([b'\x00', b'\x40', VSDB_SIMPLE, b'\x20', VID_SIMPLE]),
    'four': edid_base(6) + cea([VSDB_SIMPLE, VID_SIMPLE]) + cea([AUDIO]) + cea([VIDEO]) + cea([HFVSDB]) +
    cea([SPEAKER]) + cea([VIDEO]),
}


# ---- the comparison ----

class Runner:
    def __init__(self, verbose=False):
        self.verbose = verbose
        self.passed = 0
        self.failed = 0
        self.called = set()

    def eq(self, name, got, want):
        if got == want:
            self.passed += 1
            if self.verbose:
                print(f'PASS {name}')
        else:
            self.failed += 1
            print(f'FAIL {name}:\n  ours  = {got!r}\n  stock = {want!r}')

    def decided(self, name, why, stock, ours, want_stock, want_ours):
        """A case ours answers otherwise on purpose: stock as it is, ours as decided."""
        if (stock, ours) == (want_stock, want_ours):
            self.passed += 1
            if self.verbose:
                print(f'PASS {name} [decided: {why}]')
        else:
            self.failed += 1
            print(f'FAIL {name} [decided: {why}]:\n  got   = (stock={stock!r}, ours={ours!r})\n  want  = (stock={want_stock!r}, ours={want_ours!r})')


class Side:
    """One module in its world, with what it did since the last step."""

    def __init__(self, ko, edid, dt, hpd, rx_sense, ddc_present):
        self.w = World(ko, edid=edid, dt=dt, hpd=hpd, rx_sense=rx_sense, ddc_present=ddc_present)
        self.bytes = self.snap()
        self.mark()
        self.requests_seen = True

    def snap(self):
        out = {}
        for bank in BANKS:
            for off in range(0x100):
                out[(bank, off)] = self.w.riu_rd8(bank, off >> 1, off & 1)
        for bank, reg in EXTRA_REGS:
            for b in (0, 1):
                out[(bank, reg * 2 + b)] = self.w.riu_rd8(bank, reg, b)
        return out

    def mark(self):
        w = self.w
        w.mmio_writes.clear()
        w.time_marks.clear()
        w.ddc.txns.clear()
        w.i2c_msgs.clear()
        w.gpio_ops.clear()
        w.clk_ops.clear()
        self.clock_at = w.clock_mark()
        self.t0 = w.now_us
        self.n_timer = len(w.timer_log)
        self.n_thread = len(w.thread_log)

    def effects(self):
        """Per-byte value sequences of the compared registers since the mark."""
        w = self.w
        cur = dict(self.bytes)
        seq = {}
        now = {}
        marks = set(w.time_marks)

        def take(key, v):
            if cur[key] != v:
                seq.setdefault(key, [cur[key]]).append(v)
                cur[key] = v

        def instant_ends():
            for key, v in now.items():
                take(key, v)
            now.clear()

        for n, (va, size, val) in enumerate(w.mmio_writes):
            if n in marks:
                instant_ends()
            for i in range(size):
                a = va + i - RIU
                bank, rest = a >> 9, a & 0x1FF
                key = (bank, ((rest >> 2) << 1) | ((rest & 3) and 1))
                if key not in cur or CLOCKS_BY_FRAMEWORK and bank == 0x1038:
                    continue
                v = (val >> (8 * i)) & 0xFF
                if key == READY_BYTE:
                    instant_ends()
                    take(key, v)
                else:
                    now[key] = v
        instant_ends()
        self.bytes = cur
        return {f'{b:04x}:{o >> 1:02x}{"H" if o & 1 else "L"}': [f'{x:02x}' for x in v] for (b, o), v in seq.items()}

    def report(self):
        w = self.w
        return {
            'regs': self.effects(),
            'ddc': w.ddc.summary(),
            'i2c': list(w.i2c_msgs),
            'gpio': [op for op in w.gpio_ops if self.requests_seen or op[0] != 'request'],
            'clk': list(w.clk_ops),
            'ms': (w.now_us - self.t0) / 1000,
            'timer': w.timer_log[self.n_timer:],
            'thread': [op for op, _ in w.thread_log[self.n_thread:]],
        }


class Pair:
    def __init__(self, res, vendor, ours, tag, edid=EDIDS['hdmi'], dt=CAMERA_DT, hpd=1, rx_sense=0, ddc_present=True):
        self.res, self.tag = res, tag
        self.v = Side(vendor, edid, dt, hpd, rx_sense, ddc_present)
        self.o = Side(ours, edid, dt, hpd, rx_sense, ddc_present)
        # on 7.3 ours takes its GPIO lines once, at their DT lookup: stock's requests at each call have no pair
        self.v.requests_seen = self.o.w.layout['RELEASE'] == '4.9.227'
        self.n = 0
        self.h = {}

    def both(self, f):
        return f(self.o), f(self.v)

    def set_sink(self, hpd=None, rx_sense=None, present=None, edid=None):
        for s in (self.v, self.o):
            if hpd is not None:
                s.w.hpd = hpd
            if rx_sense is not None:
                s.w.riu_wr16(0x145A, 0x18, rx_sense)
                s.bytes[(0x145A, 0x30)] = rx_sense & 0xFF
                s.bytes[(0x145A, 0x31)] = rx_sense >> 8
            if present is not None:
                s.w.ddc.present = present
            if edid is not None:
                s.w.ddc.edid = edid

    def alloc(self, data):
        return self.v.w.ko.alloc(data), self.o.w.ko.alloc(data)

    def call(self, fn, args=(), out=None, name=None, ret=True, decided=None):
        """args: ints, or ('buf', bytes) placed in each world; out: list of (arg index, length) to compare after.
        decided: optional {field: (why, want_stock, want_ours)} for intentional differences from stock."""
        self.res.called.add(fn)
        self.n += 1
        label = f'{self.tag}#{self.n} {name or fn}'
        dec = decided or {}
        if not self.v.requests_seen:
            dec = self.hpd_line_kept(fn, args, dec)
        if fn in THREAD_START and 'ms' not in dec:
            dec = dict(dec, ms=('no wait for the output thread to start',
                                lambda sv, ov: (sv, sv - START_WAIT_MS if sv >= START_WAIT_MS else sv), None))
        results = []
        for side in (self.o, self.v):
            w = side.w
            side.mark()
            real = []
            for a in args:
                if isinstance(a, tuple) and a[0] == 'buf':
                    real.append(w.ko.alloc(a[1]))
                elif isinstance(a, tuple) and a[0] == 'h':
                    real.append(self.h[side][a[1]] if a[1] in self.h.get(side, {}) else 0)
                else:
                    real.append(a)
            try:
                r = w.call(fn, real)
            except RuntimeError as e:
                r = f'crash: {str(e)[:120]}'
            outs = []
            for idx, n in (out or []):
                outs.append(w.ko.read(real[idx], n).hex())
            results.append((r, outs, side.report(), real))
        (ro, oo, eo, _), (rv, ov, ev, _) = results
        if fn == 'MApi_HDMITx_GetRxStatus' and not self.hpd_moved:
            self.rx_on_dt_line = rv
        if ret and fn not in VOID:
            if fn in POINTER and isinstance(ro, int) and isinstance(rv, int):
                ro, rv = ro != 0, rv != 0
            if 'ret' in dec:
                why, ws, wo = dec['ret']
                if callable(ws):
                    ws, wo = ws(rv, ro)
                self.res.decided(f'{label} ret', why, rv, ro, ws, wo)
            else:
                self.res.eq(f'{label} ret', ro, rv)
        elif isinstance(ro, str) or isinstance(rv, str):
            self.res.eq(f'{label} ran', ro if isinstance(ro, str) else 'ok', rv if isinstance(rv, str) else 'ok')
        if out:
            if 'out' in dec:
                why, ws, wo = dec['out']
                if callable(ws):
                    ws, wo = ws(ov, oo)
                self.res.decided(f'{label} out', why, ov, oo, ws, wo)
            else:
                self.res.eq(f'{label} out', oo, ov)
        dec = clock_view(self.o, self.v, eo, ev, dec)
        for k in eo:
            if k in dec:
                why, ws, wo = dec[k]
                if callable(ws):
                    ws, wo = ws(ev[k], eo[k])
                self.res.decided(f'{label} {k}', why, ev[k], eo[k], ws, wo)
            else:
                self.res.eq(f'{label} {k}', eo[k], ev[k])
        return results[0][3], results[1][3], ro, rv

    HPD_PAD_CALLS = {'MApi_HDMITx_SetHPDGpioPin': lambda args: args[0],
                     'MhalHdmitxSetHpdConfig': lambda args: args[1][1][0] if isinstance(args[1], tuple) else None}
    hpd_moved = False
    rx_on_dt_line = None

    def hpd_line_kept(self, fn, args, dec):
        """On 7.3 the DT names the HPD line, and a pad a caller names does not move it: ours takes no pad there, and
        while stock reads the pad it moved to, ours answers as stock did on the DT's line."""
        why = 'on 7.3 the HPD line is the DT\'s'
        if fn in self.HPD_PAD_CALLS:
            pad = self.HPD_PAD_CALLS[fn](args)
            if pad is not None:
                if self.rx_on_dt_line is None:      # what stock answers on the DT's line, before it moves
                    self.rx_on_dt_line = self.v.w.call('MApi_HDMITx_GetRxStatus') & 0xFF
                self.hpd_moved = pad != CAMERA_DT['sstar,hdmitx']['hpd_gpio'][0]
            return dict(dec, gpio=(why, lambda sv, ov: (sv, []), None))
        if fn == 'MApi_HDMITx_GetRxStatus' and self.hpd_moved:
            return dict(dec, ret=(why, lambda sv, ov: (sv, self.rx_on_dt_line), None))
        return dec

    def advance(self, ms, name=None, decided=None):
        self.n += 1
        label = f'{self.tag}#{self.n} {name or f"+{ms} ms"}'
        dec = decided or {}
        reps = []
        for side in (self.o, self.v):
            side.mark()
            side.w.advance(ms)
            reps.append(side.report())
        dec = clock_view(self.o, self.v, *reps, dec)
        for k in reps[0]:
            if k != 'ms':
                if k in dec:
                    why, ws, wo = dec[k]
                    if callable(ws):
                        ws, wo = ws(reps[1][k], reps[0][k])
                    self.res.decided(f'{label} {k}', why, reps[1][k], reps[0][k], ws, wo)
                else:
                    self.res.eq(f'{label} {k}', reps[0][k], reps[1][k])

    # mhal handles, one per side
    def create(self, key='main', ident=0):
        for side in (self.o, self.v):
            hp = side.w.ko.alloc(bytes(4))
            side.hp = hp
        self.res.called.add('MhalHdmitxCreateInstance')
        self.n += 1
        label = f'{self.tag}#{self.n} MhalHdmitxCreateInstance({ident})'
        rets, reps = [], []
        for side in (self.o, self.v):
            side.mark()
            rets.append(side.w.call('MhalHdmitxCreateInstance', [side.hp, ident]))
            self.h.setdefault(side, {})[key] = side.w.ko.u32(side.hp)
            reps.append(side.report())
        clock_view(self.o, self.v, *reps)
        self.res.eq(f'{label} ret', rets[0], rets[1])
        self.res.eq(f'{label} handle set', self.h[self.o][key] != 0, self.h[self.v][key] != 0)
        for k in reps[0]:
            if k == 'ms':
                sv = reps[1][k]
                self.res.decided(f'{label} ms', 'no wait for the output thread to start', sv, reps[0][k], sv,
                                 sv - START_WAIT_MS if sv >= START_WAIT_MS else sv)
            else:
                self.res.eq(f'{label} {k}', reps[0][k], reps[1][k])


# ---- scenarios ----

def mh_attr(video=1, in_c=2, out_c=2, depth=1, mode=2, timing=0xb, audio=1, rate=3, ch=0, coding=0, fmt=0):
    return ('buf', struct.pack('<11I', video, in_c, out_c, depth, mode, timing, audio, rate, ch, coding, fmt))


def _avi_final(sv, ov):
    """Stock's AVI sums between SetAttr's steps dropped: ours sends the AVI of the whole new state only."""
    s = dict(sv)
    seq = s.pop(AVI_SUM, None)
    if seq and seq[0] != seq[-1]:
        s[AVI_SUM] = [seq[0], seq[-1]]
    return sv, s


AVI_SUM = '1459:34L'  # the AVI infoframe's checksum byte
ATTR_ONCE = ('SetAttr sets the whole state, then sends; '
             'no AVI goes out with the new colour and the old colorimetry and aspect', _avi_final, None)


def dec_exit_live(stock_ms=100.0, stock_timer=(('add', 100),)):
    """Decided differences when exiting with the hot-plug timer running."""
    why2 = 'hot-plug timer stopped before thread join'
    why4 = 'output thread wakes on stop instead of waiting 500 ms'
    return {
        'timer': (why2, list(stock_timer), [('del',)]),
        'ms': (why4, stock_ms, 0.0),
    }


def start(p, attr=None, key='main', timer_leaked=False, end_dec=None):
    """mi_hdmi's Start: attributes, then AV mute off, signal on."""
    h = ('h', key)
    dec = {'timer': ('prior exit already stopped the timer', [('del',)], [])} if timer_leaked else None
    p.call('MhalHdmitxSetAttrBegin', [h], decided=dec)
    p.call('MhalHdmitxSetAttr', [h, attr or mh_attr()])
    p.call('MhalHdmitxSetAttrEnd', [h], decided=end_dec)
    p.call('MhalHdmitxSetMute', [h, ('buf', struct.pack('<BxxxI', 0, 7))])
    p.call('MhalHdmitxSetSignal', [h, ('buf', b'\x01')])


# mhal timing id -> Utopia driver timing id (for deriving expected GetSinkInfo type 2 bitmasks from vendor Utopia).
MHAL_TO_DRV_TIMING = [
    3, 4, 6, 5, 9, 10, 11, 12, 13, 17, 18, 19, 20, 21, 30, 34, 28, 35, 29, 36,
    27, 37, 38, 42, 41, 40, 39, 43, 44, 45,
]


def dec_sink_color(p, mhal_timing):
    """Decided difference for MhalHdmitxGetSinkInfo type 2, derived from stock's Utopia query."""
    drv_t = MHAL_TO_DRV_TIMING[mhal_timing] if mhal_timing < len(MHAL_TO_DRV_TIMING) else 46
    fb = p.v.w.ko.alloc(bytes(4))
    ok = p.v.w.call('MApi_HDMITx_GetColorFormatFromEDID', [drv_t, fb])
    if not ok:
        return None
    u = p.v.w.ko.u32(fb)
    stock_m = ((u & 2) >> 1) | ((u & 4) >> 1)
    ours_m = (1 if u & 1 else 0) | (2 if u & 4 else 0) | (4 if u & 2 else 0) | (8 if u & 8 else 0)
    why6 = 'GetSinkInfo type 2 maps to mhal colour enum (1 RGB, 2 YUV444, 4 YUV422, 8 YUV420)'

    def check(ov, oo):
        sv = bytes.fromhex(ov[0])
        ws = sv[:8] + struct.pack('<I', stock_m) + sv[12:]
        wo = sv[:8] + struct.pack('<I', ours_m) + sv[12:]
        return [ws.hex()], [wo.hex()]

    return {'out': (why6, check, None)}


def sc_product(res, vendor, ours):
    """The camera's path: module init, mi_hdmi's start at 4K30 and 1080p60, hot-plug, stop."""
    p = Pair(res, vendor, ours, 'product')
    p.call('_DrvHdmitxModuleInit', ret=False)
    p.create()
    h = ('h', 'main')
    p.call('MhalHdmitxSetDebugLevel', [h, 3])
    start(p)
    p.advance(300)
    for typ, extra in ((0, b'\x00'), (0, b'\x01'), (1, b''), (2, struct.pack('<I', 0xb)), (3, b''), (5, b'')):
        dec = dec_sink_color(p, 0xb) if typ == 2 else None
        p.call('MhalHdmitxGetSinkInfo', [h, ('buf', struct.pack('<I', typ) + extra.ljust(0x84, b'\xee'))],
               out=[(1, 0x88)], name=f'GetSinkInfo({typ})', decided=dec)
    p.set_sink(hpd=0)
    p.advance(250, 'unplug')
    p.call('MhalHdmitxGetSinkInfo', [h, ('buf', struct.pack('<I', 3) + bytes(0x84))], out=[(1, 0x88)])
    p.set_sink(hpd=1)
    p.advance(250, 'replug')
    start(p, mh_attr(timing=8, audio=0))
    p.advance(300)
    p.call('MhalHdmitxDestroyInstance', [h], decided=dec_exit_live())
    p.create()
    start(p, timer_leaked=True)
    p.advance(200)
    p.call('MhalHdmitxDestroyInstance', [h], decided=dec_exit_live())



def boot(res, vendor, ours, tag, started=False, **kw):
    p = Pair(res, vendor, ours, tag, **kw)
    p.call('_DrvHdmitxModuleInit', ret=False)
    p.create()
    if started:
        start(p)
        p.advance(300)
    return p


B64 = ('buf', b'\xee' * 64)

SETTERS = [
    ('MApi_HDMITx_SetTMDSOnOff', [1]), ('MApi_HDMITx_SetTMDSOnOff', [0]),
    ('MApi_HDMITx_SetVideoOnOff', [1]), ('MApi_HDMITx_SetVideoOnOff', [0]), ('MApi_HDMITx_SetVideoOnOff', [1]),
    ('MApi_HDMITx_SetAudioOnOff', [1]), ('MApi_HDMITx_SetAudioOnOff', [0]), ('MApi_HDMITx_SetAudioOnOff', [1]),
    ('MApi_HDMITx_SetAVMUTE', [1]), ('MApi_HDMITx_GetAVMUTEStatus', []), ('MApi_HDMITx_SetAVMUTE', [0]),
    ('MApi_HDMITx_GetAVMUTEStatus', []),
    ('MApi_HDMITx_DisableTMDSCtrl', [1]), ('MApi_HDMITx_SetTMDSOnOff', [1]), ('MApi_HDMITx_TurnOnOff', [0]),
    ('MApi_HDMITx_DisableTMDSCtrl', [0]), ('MApi_HDMITx_SetTMDSOnOff', [1]),
    ('MApi_HDMITx_DisableAvMuteCtrl', [1]), ('MApi_HDMITx_SetAVMUTE', [1]), ('MApi_HDMITx_GetAVMUTEStatus', []),
    ('MApi_HDMITx_DisableAvMuteCtrl', [0]), ('MApi_HDMITx_SetAVMUTE', [1]), ('MApi_HDMITx_SetAVMUTE', [0]),
    ('MApi_HDMITx_EnablePacketGen', [1]), ('MApi_HDMITx_EnablePacketGen', [0]),
    ('MApi_HDMITx_SetRBChannelSwap', [1]), ('MApi_HDMITx_SetRBChannelSwap', [0]),
    ('MApi_HDMITx_SetHDMITxMode', [0]), ('MApi_HDMITx_SetHDMITxMode', [2]),
    ('MApi_HDMITx_SetHDMITxMode', [1]), ('MApi_HDMITx_SetHDMITxMode', [3]),
    ('MApi_HDMITx_SetHDMITxMode_CD', [2, 5]), ('MApi_HDMITx_SetHDMITxMode_CD', [2, 9]),
    ('MApi_HDMITx_SetHDMITxMode_CD', [2, 1]), ('MApi_HDMITx_SetHDMITxMode_CD', [2, 8]),
    ('MApi_HDMITx_SetHDMITxMode_CD', [0, 6]), ('MApi_HDMITx_SetHDMITxMode_CD', [2, 4]),
] + [('MApi_HDMITx_SetColorFormat', [a, b]) for a in (0, 1, 2, 3, 4) for b in (0, 1, 2, 3, 4)] + [
    ('MApi_HDMITx_SetColorFormat', [2, 2]),
] + [('MApi_HDMITx_SetVideoOutputTiming', [t]) for t in list(range(0, 47)) + [0x100]] + [
    ('MApi_HDMITx_SetVideoOutputTiming', [19]),
] + [('MApi_HDMITx_SetVideoOutputAsepctRatio', [a]) for a in (0, 1, 2, 3, 4, 2)] + [
    ('MApi_HDMITx_SetVideoOutputTiming', [3]), ('MApi_HDMITx_SetVideoOutputAsepctRatio', [3]),
    ('MApi_HDMITx_SetVideoOutputTiming', [13]), ('MApi_HDMITx_SetVideoOutputAsepctRatio', [2]),
    ('MApi_HDMITx_SetVideoOutputOverscan_AFD', [1, 1, 9]), ('MApi_HDMITx_SetVideoOutputOverscan_AFD', [0, 2, 10]),
    ('MApi_HDMITx_SetVideoOutputOverscan_AFD_II', [1, 3, 0x1f, 1]),
    ('MApi_HDMITx_SetVideoOutputOverscan_AFD_II', [1, 1, 9, 0]),
    ('MApi_HDMITx_SetVideoOutputOverscan_AFD', [1, 4, 9]), ('MApi_HDMITx_SetVideoOutputOverscan_AFD_II', [1, 5, 9, 1]),
] + [('MApi_HDMITx_SetAVIInfoExtColorimetry', [e, y])
     for e, y in ((0, 0), (1, 1), (3, 2), (7, 0), (2, 1), (8, 0), (1, 0x10), (2, 0x11))] + [
    ('MApi_HDMITx_SetColorFormat', [0, 0]), ('MApi_HDMITx_SetColorFormat', [2, 2]),
] + [('MApi_HDMITx_SetAudioFrequency', [f]) for f in range(9)] + [
    ('MApi_HDMITx_SetAudioConfiguration', [3, 1, 0]), ('MApi_HDMITx_SetAudioConfiguration', [3, 2, 0]),
    ('MApi_HDMITx_SetAudioConfiguration', [5, 8, 1]), ('MApi_HDMITx_SetAudioConfiguration', [7, 2, 1]),
    ('MApi_HDMITx_SetAudioConfiguration', [1, 8, 0]), ('MApi_HDMITx_SetAudioConfiguration', [8, 2, 0]),
    ('MApi_HDMITx_SetAudioConfiguration', [3, 2, 2]), ('MApi_HDMITx_SetAudioOnOff', [1]),
    ('MApi_HDMITx_SetAudioSourceFormat', [1]), ('MApi_HDMITx_SetAudioSourceFormat', [0]),
    ('MApi_HDMITx_MuteAudioFIFO', [1]), ('MApi_HDMITx_GetAudioCTS', []),
    ('MApi_HDMITx_Set_VS_InfoFrame', [1, 0, 1]), ('MApi_HDMITx_Set_VS_InfoFrame', [2, 6, 0]),
    ('MApi_HDMITx_SetHDMITxMode', [2]), ('MApi_HDMITx_Set_VS_InfoFrame', [0, 0, 0]),
    ('MApi_HDMITx_SetVideoOutputAsepctRatio', [3]),
    ('MApi_HDMITx_PKT_User_Define', [0x82, 1, 1, 1]), ('MApi_HDMITx_SetColorFormat', [0, 0]),
    ('MApi_HDMITx_PKT_Content_Define', [0x82, ('buf', bytes(range(1, 14))), 13]),
    ('MApi_HDMITx_PKT_User_Define', [0x82, 1, 1, 1]), ('MApi_HDMITx_SetVideoOutputTiming', [13]),
    ('MApi_HDMITx_PKT_User_Define', [0x82, 0, 1, 1]),
    ('MApi_HDMITx_PKT_User_Define', [0x83, 0, 1, 1]),
    ('MApi_HDMITx_PKT_Content_Define', [0x83, ('buf', b'OPENMICROCAM HDMI OUT   \x05'), 25]),
    ('MApi_HDMITx_PKT_User_Define', [0x83, 1, 1, 1]), ('MApi_HDMITx_SetHDMITxMode', [2]),
    ('MApi_HDMITx_PKT_Content_Define', [0x84, ('buf', bytes([0x11, 2, 3, 4, 5, 6])), 6]),
    ('MApi_HDMITx_PKT_User_Define', [0x84, 1, 1, 1]),
    ('MApi_HDMITx_PKT_Content_Define', [0x81, ('buf', bytes(range(0x30, 0x30 + 27))), 27]),
    ('MApi_HDMITx_PKT_User_Define', [0x81, 1, 1, 1]),
    ('MApi_HDMITx_PKT_Content_Define', [0x85, ('buf', bytes(4)), 4]),
    ('MApi_HDMITx_PKT_User_Define', [3, 1, 0, 2]), ('MApi_HDMITx_PKT_User_Define', [0x82, 1, 0x80, 1]),
    ('MApi_HDMITx_PKT_User_Define', [0x83, 1, 0x80, 1]), ('MApi_HDMITx_PKT_User_Define', [7, 1, 1, 1]),
    ('MApi_HDMITx_PKT_User_Define_Clear', []), ('MApi_HDMITx_SetColorFormat', [0, 0]),
    ('MApi_HDMITx_SetHDMITxMode', [2]), ('MApi_HDMITx_SetAudioFrequency', [3]),
    ('MApi_HDMITx_ForceHDMIOutputMode', [1, 0]), ('MApi_HDMITx_SetHDMITxMode', [2]),
    ('MApi_HDMITx_ForceHDMIOutputMode', [0, 0]), ('MApi_HDMITx_SetHDMITxMode', [2]),
    ('MApi_HDMITx_ForceHDMIOutputColorFormat', [1, 0]), ('MApi_HDMITx_SetColorFormat', [2, 2]),
    ('MApi_HDMITx_ForceHDMIOutputColorFormat', [0, 0]),
    ('MApi_HDMITx_SetHDCPOnOff', [1]), ('MApi_HDMITx_SetHDCPOnOff', [0]), ('MApi_HDMITx_SSC_Enable', [1]),
    ('MApi_HDMITx_SSC_Enable', [0]), ('MApi_HDMITx_SetCECOnOff', [0]), ('MApi_HDMITx_GetCECStatus', []),
    ('MApi_HDMITx_SetCECOnOff', [1]), ('MApi_HDMITx_GetCECStatus', []), ('MApi_HDMITx_SetDbgLevel', [0xff]),
    ('MApi_HDMITx_SetDbgLevel', [0]), ('MApi_HDMITx_UnHDCPRxControl', [0]), ('MApi_HDMITx_HDCPRxFailControl', [1]),
    ('MApi_HDMITx_HDCP_StartAuth', [1]), ('MApi_HDMITx_SetAksv2R0Interval', [300]),
    ('MApi_HDMITx_GetRxStatus', []), ('MApi_HDMITx_GetFsmStatus', []), ('MApi_HDMITx_GetHDCPStatus', []),
    ('MApi_HDMITx_IsHDCPRxValid', []), ('MApi_HDMITx_GetINTHDCPStatus', []), ('MApi_HDMITx_GetHDCP_PreStatus', []),
    ('MApi_HDMITx_HDCP_RevocationKey_Check', []),
    ('MApi_HDMITx_SetPowerState', [0]), ('MApi_HDMITx_SetPowerState', [2]), ('MApi_HDMITx_SetPowerState', [1]),
    ('MApi_HDMITx_SetPowerState', [2]), ('MApi_HDMITx_SetPowerState', [3]), ('MApi_HDMITx_SetPowerState', [4]),
    ('MApi_HDMITx_RxBypass_Mode', [1, 1]), ('MApi_HDMITx_GetFsmStatus', []), ('MApi_HDMITx_Disable_RxBypass', []),
    ('MApi_HDMITx_Exhibit', []), ('MApi_HDMITx_GetFsmStatus', []),
    ('MApi_HDMITx_SetHPDGpioPin', [77]), ('MApi_HDMITx_GetRxStatus', []), ('MApi_HDMITx_SetHPDGpioPin', [131]),
    ('MApi_HDMITx_DisableRegWrite', [1]), ('MApi_HDMITx_SetTMDSOnOff', [1]), ('MApi_HDMITx_SetVideoOnOff', [0]),
    ('MApi_HDMITx_DisableRegWrite', [0]), ('MApi_HDMITx_SetVideoOnOff', [1]),
    ('MApi_HDMITX_SetAnalogDrvCur', [('buf', bytes(11))]), ('MApi_HDMITX_SetAnalogDrvCur', [('buf', bytes(range(1, 12)))]),
    ('MApi_HDMITx_SetVideoOutputTiming', [19]), ('MApi_HDMITX_SetAnalogDrvCur', [('buf', bytes(11))]),
    ('MApi_HDMITx_SetVideoOutputTiming', [13]),
    ('MApi_HDMITx_AnalogTuning', [('buf', bytes(range(32)))]), ('MApi_HDMITx_SetVideoOutputTiming', [19]),
    ('MApi_HDMITx_TurnOnOff', [1]), ('MApi_HDMITx_Exhibit', []),
    # Exhibit's 24-bit limit: 36-bit RGB at 1280x1470p60, then 36-bit 4:2:0 at 2160p60 (no limit)
    ('MApi_HDMITx_SetHDMITxMode_CD', [2, 6]), ('MApi_HDMITx_SetColorFormat', [0, 0]),
    ('MApi_HDMITx_SetVideoOutputTiming', [16]), ('MApi_HDMITx_Exhibit', []),
    ('MApi_HDMITx_SetHDMITxMode_CD', [2, 6]), ('MApi_HDMITx_SetColorFormat', [2, 3]),
    ('MApi_HDMITx_SetVideoOutputTiming', [21]), ('MApi_HDMITx_Exhibit', []),
]
WAITS = {'MApi_HDMITx_Exhibit': 300, 'MApi_HDMITx_Disable_RxBypass': 300, 'MApi_HDMITx_TurnOnOff': 150,
         'MApi_HDMITx_SetTMDSOnOff': 0}


def chain(p, calls, decided_fn=None):
    for fn, args in calls:
        dec = decided_fn(fn, args) if decided_fn else None
        p.call(fn, args, decided=dec)
        if WAITS.get(fn):
            p.advance(WAITS[fn])


def sc_setters_created(res, vendor, ours):
    """Every setter in turn, from the state right after CreateInstance (no sink validated)."""
    p = boot(res, vendor, ours, 'created')
    why8 = 'HDCP modes (1, 3) refused without changing output mode'

    def dec(fn, args):
        if fn == 'MApi_HDMITx_SetHDMITxMode' and args == [1]:
            return {'regs': (why8, {'1459:01L': ['01', '00']}, {})}
        if fn == 'MApi_HDMITx_SetHDMITxMode' and args == [3]:
            return {'regs': (why8, {'1459:01L': ['00', '01']}, {})}
        return None

    chain(p, SETTERS, decided_fn=dec)


def sc_setters_started(res, vendor, ours):
    """Every setter in turn, from mi_hdmi's running 4K30 output."""
    p = boot(res, vendor, ours, 'started', started=True)
    chain(p, SETTERS)


def sc_lock_leak(res, vendor, ours):
    """Item 1: SetHDMITxMode(mode > 3) leaks the API semaphore on stock so the next call hangs; ours stays unlocked."""
    for tag, started, follow_fn, follow_args in (
        ('badmode', False, 'MApi_HDMITx_SetHDMITxMode', [2]),
        ('badmode-started', True, 'MApi_HDMITx_SetVideoOnOff', [0]),
    ):
        p = boot(res, vendor, ours, tag, started=started)
        p.call('MApi_HDMITx_SetHDMITxMode', [4])
        # Reference: what stock does on the follow-up call without the prior bad-mode lock leak.
        ref_s = Side(vendor, EDIDS['hdmi'], CAMERA_DT, 1, 0, True)
        ref_s.w.call('_DrvHdmitxModuleInit')
        hp = ref_s.w.ko.alloc(bytes(4))
        ref_s.w.call('MhalHdmitxCreateInstance', [hp, 0])
        h = ref_s.w.ko.u32(hp)
        if started:
            ref_s.w.call('MhalHdmitxSetAttrBegin', [h])
            ref_s.w.call('MhalHdmitxSetAttr', [h, ref_s.w.ko.alloc(mh_attr()[1])])
            ref_s.w.call('MhalHdmitxSetAttrEnd', [h])
            ref_s.w.call('MhalHdmitxSetMute', [h, ref_s.w.ko.alloc(struct.pack('<BxxxI', 0, 7))])
            ref_s.w.call('MhalHdmitxSetSignal', [h, ref_s.w.ko.alloc(b'\x01')])
            ref_s.w.advance(300)
        ref_s.effects()
        ref_s.mark()
        ref_s.w.call(follow_fn, follow_args, max_ms=50)
        want_regs = ref_s.report()['regs']

        st = []
        for side in (p.v, p.o):
            side.mark()
            try:
                side.w.call(follow_fn, follow_args, max_ms=50)
                st.append(('ok', side.report()['regs']))
            except RuntimeError as e:
                st.append(('hung_sem' if "('sem'," in str(e) else str(e), side.report()['regs']))
        res.decided(f'{tag} next {follow_fn}({follow_args[0]}) after bad mode',
                    'safe refusal keeps the API lock free',
                    st[0][0], st[1], 'hung_sem', ('ok', want_regs))


def sc_exit_timer(res, vendor, ours):
    """Items 2 & 4: exit stops the hot-plug timer synchronously before joining the thread and wakes the thread so
    DestroyInstance / Exit does not wait for the 500 ms event timeout."""
    why2 = 'hot-plug timer stopped before thread join'
    why4 = 'output thread wakes on stop instead of waiting 500 ms'
    for tag, use_mhal in (('exit-timer-mhal', True), ('exit-timer-api', False)):
        p = boot(res, vendor, ours, tag, started=True)
        if use_mhal:
            p.call('MhalHdmitxDestroyInstance', [('h', 'main')], decided=dec_exit_live())
        else:
            p.call('MApi_HDMITx_Exit', decided=dec_exit_live())
        res.decided(f'{tag} timer active at thread stop', why2,
                    p.v.w.stop_saw_live_timer, p.o.w.stop_saw_live_timer, True, False)
        res.decided(f'{tag} timer active after exit', why2,
                    any(p.v.w.timers.values()), any(p.o.w.timers.values()), True, False)
        p.advance(500, 'after exit', decided={
            'timer': (why2, [('add', 100)] * 5, []),
        })
    # Idle thread (no timer ever started): stock waits the rest of the 500 ms timeout (490 ms); ours wakes at once.
    p = boot(res, vendor, ours, 'exit-wake-idle', started=False)
    p.call('MhalHdmitxDestroyInstance', [('h', 'main')], decided={
        'ms': (why4, 490.0, 0.0),
    })


def sc_before_create(res, vendor, ours):
    """The Utopia-style calls before any instance: the block runs on its power-on state."""
    p = Pair(res, vendor, ours, 'pre')
    p.call('_DrvHdmitxModuleInit', ret=False)
    chain(p, [('MApi_HDMITx_GetRxStatus', []), ('MApi_HDMITx_GetFsmStatus', []), ('MApi_HDMITx_GetAVMUTEStatus', []),
              ('MApi_HDMITx_SetTMDSOnOff', [1]), ('MApi_HDMITx_SetVideoOnOff', [1]),
              ('MApi_HDMITx_GetStatus', [B64]), ('MApi_HDMITx_Init', []), ('MApi_HDMITx_GetStatus', [B64]),
              ('MApi_HDMITx_SetHDMITxMode', [2]), ('MApi_HDMITx_SetVideoOutputTiming', [13]),
              ('MApi_HDMITx_Exhibit', []), ('MApi_HDMITx_GetFsmStatus', []), ('MApi_HDMITx_SetPowerState', [1])])
    p.call('MApi_HDMITx_Exit', decided=dec_exit_live())
    p.call('MApi_HDMITx_GetStatus', [B64])
    p.call('MApi_HDMITx_Init')
    p.call('MApi_HDMITx_Exhibit', decided={
        'timer': ('prior exit already stopped the timer', [('del',), ('add', 100)], [('add', 100)]),
    })
    p.advance(WAITS['MApi_HDMITx_Exhibit'])
    p.call('MApi_HDMITx_Exit', decided=dec_exit_live())


GETTERS = [('MApi_HDMITx_GetRxDCInfoFromEDID', [B64], [(0, 4)])] + \
    [('MApi_HDMITx_GetRxVideoFormatFromEDID', [B64, n], [(0, 40)]) for n in (0, 4, 32, 40)] + \
    [('MApi_HDMITx_GetVICListFromEDID', [B64, n], [(0, 40)]) for n in (3, 7, 32)] + \
    [('MApi_HDMITx_GetDataBlockLengthFromEDID', [B64, t], [(0, 2)]) for t in range(10)] + \
    [('MApi_HDMITx_GetRxAudioFormatFromEDID', [B64, n], [(0, 40)]) for n in (3, 32, 40)] + \
    [('MApi_HDMITx_EDID_HDMISupport', [B64], [(0, 4)]), ('MApi_HDMITx_GetRxIDManufacturerName', [B64], [(0, 4)])] + \
    [('MApi_HDMITx_GetEDIDData', [('buf', b'\xee' * 140), b], [(0, 140)]) for b in (0, 1, 2)] + \
    [('MApi_HDMITx_GetEDIDPhyAdr', [B64], [(0, 4)])] + \
    [('MApi_HDMITx_GetRx3DStructureFromEDID', [t, B64], [(1, 4)]) for t in range(0, 47)] + \
    [('MApi_HDMITx_GetColorFormatFromEDID', [t, B64], [(1, 4)]) for t in range(0, 47)] + \
    [('MApi_HDMITx_GetColorFormatFromEDID', [t, ('buf', bytes(8))], [(1, 4)]) for t in (3, 13, 19, 20, 21)] + \
    [('MApi_HDMITx_GetEdidDataBlocks', [tag, e, B64, n, ('buf', b'\xee' * 8)], [(2, 40), (4, 4)])
     for tag, e in ((0, 0), (1, 0), (2, 0), (3, 0), (3, 1), (4, 0), (5, 0), (6, 0), (7, 0), (7, 1), (7, 2), (7, 5),
                    (7, 6), (7, 14), (7, 15), (8, 0), (9, 0), (12, 0)) for n in (2, 32)] + \
    [('MApi_HDMITx_GetEdidDataBlocks', [3, 0, 0, 32, ('buf', b'\xee' * 8)], [(4, 4)])]


def sink_calls(p):
    h = ('h', 'main')
    for blk in (0, 1, 2):
        p.call('MhalHdmitxGetSinkInfo', [h, ('buf', struct.pack('<IB', 0, blk) + b'\xee' * 0x83)], out=[(1, 0x88)],
               name=f'GetSinkInfo(edid {blk})')
    p.call('MhalHdmitxGetSinkInfo', [h, ('buf', struct.pack('<I', 1) + b'\xee' * 0x84)], out=[(1, 0x88)])
    for t in (0, 3, 8, 0xb, 0xc, 0xd, 0x1d, 0x1e, 0x40):
        p.call('MhalHdmitxGetSinkInfo', [h, ('buf', struct.pack('<II', 2, t) + b'\xee' * 0x80)], out=[(1, 0x88)],
               name=f'GetSinkInfo(color {t})', decided=dec_sink_color(p, t))
    for typ in (3, 4, 9):
        p.call('MhalHdmitxGetSinkInfo', [h, ('buf', struct.pack('<I', typ) + b'\xee' * 0x84)], out=[(1, 0x88)])


def sc_edid(res, vendor, ours):
    """Each EDID: the getters before the sink is read, the state machine's read, the getters after, the sink info."""
    for name, data in EDIDS.items():
        p = boot(res, vendor, ours, f'edid-{name}', edid=data)
        if name == 'hdmi':
            for fn, args, out in GETTERS:
                p.call(fn, args, out=out)
        p.call('MApi_HDMITx_SetHDMITxMode', [2])
        p.call('MApi_HDMITx_SetColorFormat', [2, 2])
        p.call('MApi_HDMITx_Exhibit')
        p.advance(800)
        p.call('MApi_HDMITx_GetFsmStatus')
        for fn, args, out in GETTERS:
            p.call(fn, args, out=out)
        sink_calls(p)
        p.call('MApi_HDMITx_EdidChecking')
        p.call('MApi_HDMITx_SetColorFormat', [2, 2])
        p.call('MApi_HDMITx_SetVideoOnOff', [1])


def sc_sink(res, vendor, ours):
    """Sink states: no sink on the bus, no Rx sense, hot-plug low; replug with a different EDID.
    Item 5: GetSinkInfo types 0-2 return HPDERR (4) when disconnected, ERR (5) when connected but EDID fails."""
    why5 = 'GetSinkInfo returns HPDERR (4) when disconnected'
    dec_hpderr = {'ret': (why5, 5, 4)}
    # Connected (hpd=1, rx_sense=0) but DDC absent -> both sides return ERR (5).
    p = boot(res, vendor, ours, 'nosink', ddc_present=False)
    sink_calls(p)
    p.call('MApi_HDMITx_Exhibit')
    p.advance(1200)
    p.call('MApi_HDMITx_GetFsmStatus')
    p.call('MApi_HDMITx_EdidChecking')
    # Disconnected via no Rx sense -> types 0, 1, 2 return HPDERR (4) on ours vs ERR (5) on stock.
    p = boot(res, vendor, ours, 'norxsense', rx_sense=0x4444)
    p.call('MApi_HDMITx_GetRxStatus')
    h = ('h', 'main')
    for typ, extra in ((0, b'\x00'), (1, b''), (2, struct.pack('<I', 8))):
        p.call('MhalHdmitxGetSinkInfo', [h, ('buf', struct.pack('<I', typ) + extra.ljust(0x84, b'\xee'))],
               out=[(1, 0x88)], name=f'GetSinkInfo({typ}) norxsense', decided=dec_hpderr)
    start(p)
    p.advance(400)
    p.call('MApi_HDMITx_GetFsmStatus')
    p.set_sink(rx_sense=0)
    p.advance(200)
    p.call('MApi_HDMITx_GetFsmStatus')
    p.set_sink(hpd=0)
    p.advance(150)
    p.call('MhalHdmitxGetSinkInfo', [h, ('buf', struct.pack('<IB', 0, 0) + b'\xee' * 0x83)],
           out=[(1, 0x88)], name='GetSinkInfo(0) after unplug', decided=dec_hpderr)
    p.set_sink(hpd=1, edid=EDIDS['dvi'])
    p.advance(400)
    p.call('MApi_HDMITx_GetFsmStatus')
    for fn, args, out in GETTERS[:12]:
        p.call(fn, args, out=out)
    p.call('MApi_HDMITx_SetColorFormat', [0, 2])
    # Disconnected via HPD low -> types 0, 1, 2 return HPDERR (4) on ours vs ERR (5) on stock.
    p = boot(res, vendor, ours, 'hpdlow', hpd=0)
    for typ, extra in ((0, b'\x00'), (1, b''), (2, struct.pack('<I', 8))):
        p.call('MhalHdmitxGetSinkInfo', [h, ('buf', struct.pack('<I', typ) + extra.ljust(0x84, b'\xee'))],
               out=[(1, 0x88)], name=f'GetSinkInfo({typ}) hpdlow', decided=dec_hpderr)
    start(p)
    p.advance(300)
    p.call('MApi_HDMITx_GetFsmStatus')
    p.set_sink(hpd=1)
    p.advance(300)
    p.call('MApi_HDMITx_GetFsmStatus')


def sc_ddc(res, vendor, ours):
    """The exported DDC calls: the delay count for every clock, burst reads, the E-DDC segment.
    Item 12: high clocks clamp the delay count at 0 instead of wrapping u32, so the next DDC read completes."""
    why12 = 'DDC delay count clamped at 0 before underflow'
    p = boot(res, vendor, ours, 'ddc', edid=EDIDS['four'])
    p.call('MHal_HDMITx_GetDDCDelayCount')
    for khz in [0, 1, 5, 10, 40, 49, 50, 60, 74, 75, 80, 99, 100, 101, 150, 200, 250, 272, 273, 300, 400, 439, 440,
                441, 500, 1000, 5000, 100000]:
        p.call('MHal_HDMITx_AdjustDDCFreq', [khz])
        if khz >= 273:
            # Stock wraps to ~4e9 for 273..1000 and underflows overhead for 5000/100000; ours clamps to 0.
            dec = {
                'ret': (why12,
                        (lambda sv, ov: (sv, 0) if sv >= 0xFFFF0000 else (0xFFFFFFFF, 0))
                        if khz <= 1000 else (lambda sv, ov: (sv, 0) if sv > 0 else (1, 0)),
                        None),
            }
            p.call('MHal_HDMITx_GetDDCDelayCount', name=f'GetDDCDelayCount({khz})', decided=dec)
        else:
            p.call('MHal_HDMITx_GetDDCDelayCount', name=f'GetDDCDelayCount({khz})')
    # After AdjustDDCFreq(300), stock's wrapped delay (~4.29e9 turns) hangs a DDC read; ours reads cleanly.
    p.call('MHal_HDMITx_AdjustDDCFreq', [300])
    res.decided('ddc GetDDCDelayCount(300)', why12,
                p.v.w.call('MHal_HDMITx_GetDDCDelayCount'), p.o.w.call('MHal_HDMITx_GetDDCDelayCount'),
                4294967257, 0)
    rd_res = []
    for side in (p.v, p.o):
        buf = side.w.ko.alloc(b'\xee' * 16)
        try:
            rc = side.w.call('i2cBurstReadBytes', [0xa0, 0, buf, 16], limit=500_000)
            rd_res.append(('ok', rc, side.w.ko.read(buf, 16)))
        except RuntimeError:
            rd_res.append(('hung', None, None))
    # Reset stock's DDC state by reading at 250 kHz in a clean pair below (stock stopped mid-bit at 300 kHz).
    res.decided('ddc i2cBurstReadBytes after AdjustDDCFreq(300)', why12,
                rd_res[0][0], rd_res[1], 'hung', ('ok', 1, EDIDS['four'][:16]))
    # Fresh pair for the remaining DDC burst/segment/EDID checks (since stock was interrupted mid-transaction above).
    p = boot(res, vendor, ours, 'ddc-xfer', edid=EDIDS['four'])
    p.call('MHal_HDMITx_AdjustDDCFreq', [250])		# 31 turns a half bit: short runs
    for addr, off, n in ((0xa0, 0, 16), (0xa0, 0x10, 4), (0xa0, 0x80, 128), (0x50, 0, 4), (0xa2, 0, 4), (0xa0, 0, 0)):
        p.call('i2cBurstReadBytes', [addr, off, ('buf', b'\xee' * 140), n], out=[(2, 140)])
    for seg in (0, 1, 2):
        p.call('_MHal_HDMITx_EdidSetSegment', [seg])
    p.call('MApi_HDMITx_Exhibit')
    p.advance(400)
    p.call('MApi_HDMITx_GetEDIDData', [('buf', bytes(128)), 1], out=[(0, 128)])
    p.set_sink(present=False)
    p.call('i2cBurstReadBytes', [0xa0, 0, ('buf', bytes(8)), 4], out=[(2, 8)])
    p.call('_MHal_HDMITx_EdidSetSegment', [1])
    p.call('MHal_HDMITx_AdjustDDCFreq', [100])


def sysfs_attrs(w):
    out = {}
    for dev_p, attr_p in w.dev_files:
        name_p, mode, show_p, store_p = struct.unpack('<IHxxII', w.ko.read(attr_p, 16))
        out[w.ko.cstr(name_p).decode('latin1')] = (dev_p, attr_p, mode, show_p, store_p)
    return out


def sysfs(p, name, text=None, decided=None):
    """Show (text None) or store a sysfs file on both sides; the text and the return value are compared."""
    res = []
    for side in (p.o, p.v):
        w = side.w
        side.mark()
        dev_p, attr_p, _, show_p, store_p = sysfs_attrs(w)[name]
        if text is None:
            buf = w.ko.alloc(bytes(4096))
            rc = s32(w.call(show_p, [dev_p, attr_p, buf]))
            res.append((rc, w.ko.cstr(buf).decode('latin1'), side.report()))
        else:
            sb = w.ko.alloc(text.encode('latin1') + b'\0')
            rc = s32(w.call(store_p, [dev_p, attr_p, sb, len(text)]))
            res.append((rc, '', side.report()))
    p.n += 1
    label = f'{p.tag}#{p.n} sysfs {name} ' + ('show' if text is None else repr(text))
    dec = decided or {}
    if 'result' in dec:
        why, ws, wo = dec['result']
        if callable(ws):
            ws, wo = ws(res[1][:2], res[0][:2])
        p.res.decided(f'{label} result', why, res[1][:2], res[0][:2], ws, wo)
    else:
        p.res.eq(f'{label} result', res[0][:2], res[1][:2])
    dec = clock_view(p.o, p.v, res[0][2], res[1][2], dec)
    for k in res[0][2]:
        if k in dec:
            why, ws, wo = dec[k]
            if callable(ws):
                ws, wo = ws(res[1][2][k], res[0][2][k])
            p.res.decided(f'{label} {k}', why, res[1][2][k], res[0][2][k], ws, wo)
        else:
            p.res.eq(f'{label} {k}', res[0][2][k], res[1][2][k])


SYSFS_STORES = [
    ('dbgmg', '5\n'), ('dbgmg', '1f'), ('dbgmg', '0x30001'), ('dbgmg', ''), ('dbgmg', '1f\n'),
    ('ptgen', '1 100'), ('ptgen', '1 7\n'), ('ptgen', '0 0\n'), ('ptgen', '1 255\n'), ('ptgen', '1'),
    ('clk', 'clktree 1 300000000\n'), ('clk', 'clktree 0 0\n'), ('clk', 'clktree 1 432000000\n'),
    ('clk', 'clktree 1 432000000'), ('clk', 'foo\n'), ('clk', 'clktree 1\n'),
    ('forcecfg', 'outputmode 1 dvi\n'), ('forcecfg', 'outputmode 1 hdmi\n'), ('forcecfg', 'outputmode 1 hdmi'),
    ('forcecfg', 'outputmode 0 hdmi\n'), ('forcecfg', 'hpddetect 0\n'), ('forcecfg', 'hpddetect 1\n'),
    ('forcecfg', 'outputmode 1 xyz\n'), ('forcecfg', 'xx\n'), ('forcecfg', 'hpddetect 0\n'),
    ('drvcurcfg', '1 2 3 4 5 6 7 8 9 a b\n'), ('drvcurcfg', '3f 3f 3f 3f 3f 3f 3f 3f f f f\n'),
    ('drvcurcfg', '1 2 3 4 5 6 7 8 9 a b'), ('drvcurcfg', '1 2\n'), ('drvcurcfg', '0 0 0 0 0 0 0 0 0 0 0\n'),
]


def sc_sysfs(res, vendor, ours):
    """The five sysfs files: before any instance, then on a running output, with what echo writes and without."""
    for tag, created in (('sysfs-pre', False), ('sysfs', True)):
        p = Pair(res, vendor, ours, tag)
        p.call('_DrvHdmitxModuleInit', ret=False)
        p.call('_DrvHdmitxModuleInit', ret=False, name='_DrvHdmitxModuleInit again')
        p.res.eq(f'{tag} devices', *p.both(lambda s: sorted((d['class_name'], d['name']) for d in s.w.devices.values())))
        p.res.eq(f'{tag} regions', *p.both(lambda s: sorted(s.w.chr_regions.values())))
        p.res.eq(f'{tag} files', *p.both(lambda s: sorted((k, v[2]) for k, v in sysfs_attrs(s.w).items())))
        if created:
            p.create()
            start(p)
            p.advance(300)
        for n in ('dbgmg', 'ptgen', 'clk', 'forcecfg', 'drvcurcfg'):
            sysfs(p, n)
        why10 = 'ptgen kept as a node, stops writing 1125:05, returns -EOPNOTSUPP'
        why11 = 'sysfs store drops only a trailing newline'
        pt_expected_stock = {
            '1 100': (True, 'ptgen=1 10 \n'),
            '1 7\n': (True, 'ptgen=1 7 \n'),
            '0 0\n': (True, 'ptgen=0 0 \n'),
            '1 255\n': (True, 'ptgen=1 255 \n'),
            '1': (False, 'ptgen=1 255 \n'),
        }
        # Non-newline stores whose last byte stock drops: (stock_show, ours_show) and optional extra diffs.
        nonl_show = {
            ('dbgmg', '1f'): ('dbglevle: 00000001 \n', 'dbglevle: 0000001f \n'),
            ('dbgmg', '0x30001'): ('dbglevle: 00003000 \n', 'dbglevle: 00030001 \n'),
            ('forcecfg', 'outputmode 1 hdmi'): ('Flag:1, ForceOutputMode(1, DVI), HpdDetect:1 \n',
                                                'Flag:1, ForceOutputMode(1, HDMI), HpdDetect:1 \n'),
            ('drvcurcfg', '1 2 3 4 5 6 7 8 9 a b'): (
                'Tap1(0x01 0x02 0x03 0x04) Tap2(0x05 0x06 0x07 0x08), RterM:0x9, LdoPreDrvCh:0xa, LdoMuxCh:0xa \n',
                'Tap1(0x01 0x02 0x03 0x04) Tap2(0x05 0x06 0x07 0x08), RterM:0x9, LdoPreDrvCh:0xa, LdoMuxCh:0xb \n',
            ),
        }
        for n, t in SYSFS_STORES:
            if n == 'ptgen':
                writes_1125, stock_show = pt_expected_stock[t]
                store_dec = {'result': (why10, (len(t), ''), (-95, ''))}
                if writes_1125:
                    store_dec['regs'] = (why10, lambda sv, ov: (sv, {}) if any(k.startswith('1125:05') for k in sv)
                                         else ({'1125:05_expected': True}, ov), None)
                sysfs(p, n, t, decided=store_dec)
                show_dec = {'result': (why10, (len(stock_show), stock_show), (11, 'ptgen=0 0 \n'))} \
                    if stock_show != 'ptgen=0 0 \n' else None
                sysfs(p, n, decided=show_dec)
            elif (n, t) == ('clk', 'clktree 1 432000000'):
                sysfs(p, n, t, decided={
                    'clk': (why11,
                            lambda sv, ov: (sv, [('set_rate', 'CLK_disp_432', 433000000) if x == ('set_rate', 'CLK_disp_432', 44200000) else x for x in sv])
                            if ('set_rate', 'CLK_disp_432', 44200000) in sv else ([('set_rate_44200000',)], ov),
                            None),
                })
                sysfs(p, n)
            elif (n, t) == ('drvcurcfg', '1 2 3 4 5 6 7 8 9 a b'):
                # Stock dropped 'b' so reg 145a:32H became 0x0a instead of 0x0b.
                sysfs(p, n, t, decided={
                    'regs': (why11,
                             lambda sv, ov: (sv, dict(sv, **{'145a:32H': ['0f', '0b']}))
                             if sv.get('145a:32H') == ['0f', '0a'] else ({'145a:32H_0a': True}, ov),
                             None),
                })
                ss, os_ = nonl_show[(n, t)]
                sysfs(p, n, decided={'result': (why11, (len(ss), ss), (len(os_), os_))})
            elif (n, t) in nonl_show:
                sysfs(p, n, t)
                ss, os_ = nonl_show[(n, t)]
                sysfs(p, n, decided={'result': (why11, (len(ss), ss), (len(os_), os_))})
            elif (n, t) == ('clk', 'clktree 0 0\n') and CLOCKS_BY_FRAMEWORK:
                sysfs(p, n, t, decided={'clk_levels': (OWN_HOLD, RUNNING, STOPPED)})
                shown = 'CLK_HDMI       : En:%d, ClkRate:432000000 \n'
                sysfs(p, n, decided={'result': (OWN_HOLD, (len(shown % 1), shown % 1), (len(shown % 0), shown % 0))})
            else:
                sysfs(p, n, t)
                show_dec = None
                # After ('dbgmg', '0x30001') without newline, empty store ('dbgmg', '') leaves prior dbg_written.
                if (n, t) == ('dbgmg', ''):
                    ss, os_ = nonl_show[('dbgmg', '0x30001')]
                    show_dec = {'result': (why11, (len(ss), ss), (len(os_), os_))}
                # After ('drvcurcfg', '1 2 ... b'), bad store ('1 2\n') and all-zero store leave PHY regs untouched.
                elif (n, t) in (('drvcurcfg', '1 2\n'), ('drvcurcfg', '0 0 0 0 0 0 0 0 0 0 0\n')):
                    ss, os_ = nonl_show[('drvcurcfg', '1 2 3 4 5 6 7 8 9 a b')]
                    show_dec = {'result': (why11, (len(ss), ss), (len(os_), os_))}
                sysfs(p, n, decided=show_dec)
            if n == 'forcecfg' and created:
                mode_dec = None
                if t == 'outputmode 1 hdmi':
                    # Stock forced DVI because it dropped 'i', so SetHDMITxMode(2) switches 1459:01L to 00.
                    mode_dec = {'regs': (why11, {'1459:01L': ['01', '00']}, {})}
                elif t == 'outputmode 0 hdmi\n':
                    # Re-aligns stock from DVI back to HDMI; ours was already HDMI.
                    mode_dec = {'regs': (why11, {'1459:01L': ['00', '01']}, {})}
                p.call('MApi_HDMITx_SetHDMITxMode', [2], decided=mode_dec)
                p.call('MApi_HDMITx_GetRxStatus')
        # Also verify hpddetect without trailing newline (stock drops '0' -> stays 1; ours sets 0).
        sysfs(p, 'forcecfg', 'hpddetect 1\n')
        sysfs(p, 'forcecfg', 'hpddetect 0')
        sysfs(p, 'forcecfg', decided={
            'result': (why11,
                       (len('Flag:3, ForceOutputMode(1, DVI), HpdDetect:1 \n'),
                        'Flag:3, ForceOutputMode(1, DVI), HpdDetect:1 \n'),
                       (len('Flag:3, ForceOutputMode(1, DVI), HpdDetect:0 \n'),
                        'Flag:3, ForceOutputMode(1, DVI), HpdDetect:0 \n')),
        })
        sysfs(p, 'forcecfg', 'hpddetect 0\n')
        if created:
            p.call('MApi_HDMITx_Exhibit')
            p.advance(300)
            ss, os_ = nonl_show[('drvcurcfg', '1 2 3 4 5 6 7 8 9 a b')]
            sysfs(p, 'drvcurcfg', decided={'result': (why11, (len(ss), ss), (len(os_), os_))})
        else:
            why3 = 'module deinit removes mhdmitx and its sysfs files'
            p.call('_DrvHdmitxModuleDeInit', ret=False, decided={'clk_levels': (OWN_HOLD, RUNNING, STOPPED)})
            res.decided(f'{tag} deinit devices', why3,
                        sorted((d['class_name'], d['name']) for d in p.v.w.devices.values()),
                        sorted((d['class_name'], d['name']) for d in p.o.w.devices.values()),
                        [('mstar', 'mhdmitx')], [])
            want_files = sorted((k, v[2]) for k, v in sysfs_attrs(p.v.w).items())
            res.decided(f'{tag} deinit files', why3,
                        want_files,
                        sorted((k, v[2]) for k, v in sysfs_attrs(p.o.w).items()),
                        [('clk', 0o644), ('dbgmg', 0o644), ('drvcurcfg', 0o644), ('forcecfg', 0o644), ('ptgen', 0o644)],
                        [])
            res.eq(f'{tag} deinit regions', *p.both(lambda s: sorted(s.w.chr_regions.values())))
            p.call('_DrvHdmitxModuleDeInit', ret=False, name='_DrvHdmitxModuleDeInit again')
            p.call('_DrvHdmitxModuleInit', ret=False, name='_DrvHdmitxModuleInit after deinit')
            res.eq(f'{tag} reinit devices', *p.both(lambda s: sorted((d['class_name'], d['name']) for d in s.w.devices.values())))
            res.eq(f'{tag} reinit files', *p.both(lambda s: sorted((k, v[2]) for k, v in sysfs_attrs(s.w).items())))
            res.eq(f'{tag} reinit regions', *p.both(lambda s: sorted(s.w.chr_regions.values())))


def sc_mhal(res, vendor, ours):
    """The mhal calls' own edges: NULL arguments, instances, mutes, drive current, hot-plug pin, the clock."""
    p = Pair(res, vendor, ours, 'mhal')
    p.call('_DrvHdmitxModuleInit', ret=False)
    p.call('MhalHdmitxCreateInstance', [0, 0])
    p.call('MhalHdmitxGetInstance', [0, 0])
    p.call('MhalHdmitxGetInstance', [('buf', b'\xee' * 4), 0], out=[(0, 4)], name='GetInstance before create')
    p.create()
    h = ('h', 'main')
    p.call('MhalHdmitxGetInstance', [('buf', b'\xee' * 4), 0], name='GetInstance(0)')
    for ident in (1, 2):
        p.call('MhalHdmitxGetInstance', [('buf', b'\xee' * 4), ident], out=[(0, 4)])
    p.create('second', 0)
    p.create('third', 1)
    for fn in ('MhalHdmitxSetAttrBegin', 'MhalHdmitxSetAttrEnd', 'MhalHdmitxDestroyInstance'):
        p.call(fn, [0])
    for fn in ('MhalHdmitxSetAttr', 'MhalHdmitxSetMute', 'MhalHdmitxSetSignal', 'MhalHdmitxGetSinkInfo',
               'MhalHdmitxSetInfoFrame', 'MhalHdmitxSetAnalogDrvCur', 'MhalHdmitxSetHpdConfig'):
        p.call(fn, [0, 0], name=f'{fn}(NULL, NULL)')
        p.call(fn, [h, 0], name=f'{fn}(h, NULL)')
    for m, t in ((1, 1), (1, 2), (1, 4), (1, 7), (0, 7), (1, 0), (1, 8), (0, 3), (0, 4), (1, 6), (0, 1)):
        p.call('MhalHdmitxSetMute', [h, ('buf', struct.pack('<BxxxI', m, t))], name=f'SetMute({m},{t})')
    for cur in (bytes(11), bytes(range(1, 12)), bytes([0x3f] * 8 + [0xf] * 3), bytes([0xff] * 11)):
        p.call('MhalHdmitxSetAnalogDrvCur', [h, ('buf', cur)])
    p.call('MhalHdmitxSetHpdConfig', [h, ('buf', b'\x55')])
    p.call('MApi_HDMITx_GetRxStatus')
    p.call('MhalHdmitxSetHpdConfig', [h, ('buf', bytes([131]))])
    for lvl in (0, 3, 0x30001):
        p.call('MhalHdmitxSetDebugLevel', [h, lvl])
    for s_ in (0, 1, 0, 1):
        p.call('MhalHdmitxSetSignal', [h, ('buf', bytes([s_]))])
    frames = [(0, 1, w) for w in ([0] * 10, [3, 1, 2, 0, 0, 0, 2, 3, 8, 1], [0, 0, 1, 0, 0, 0, 0, 0, 0, 0],
                                   [0, 0, 1, 0, 0, 0, 0, 0, 0, 1], [0, 0, 1, 0, 0, 0, 0, 0, 0, 3],
                                   [0, 0, 0, 1, 0x1f, 1, 4, 9, 1, 0], [0, 0, 4, 0, 0, 2, 5, 6, 2, 0],
                                   [0, 0, 8, 0, 0, 2, 1, 0, 0, 0], [0, 2, 0, 2, 9, 3, 3, 0, 2, 0],
                                   [0, 0, 0, 0, 0, 3, 0, 0, 11, 0], [0, 0, 0, 0, 0, 3, 0, 0, 4, 0],
                                   [0, 0, 0, 0, 0, 0, 0, 0, 0x1d, 0], [0, 0, 0, 0, 0, 0, 13, 13, 0x1c, 0])]
    frames += [(1, 1, b'OPENMICRSUPER CAMERA HDMI'), (1, 0, b'X' * 24), (2, 1, [2, 0, 3]), (2, 1, [8, 1, 5]),
               (2, 1, [9, 2, 0]), (2, 0, [2, 0, 3]), (0, 0, [0] * 10), (3, 1, [0] * 10), (7, 0, [0] * 10)]
    for typ, en, body in frames:
        raw = body if isinstance(body, bytes) else struct.pack(f'<{len(body)}I', *body)
        p.call('MhalHdmitxSetInfoFrame', [h, ('buf', struct.pack('<BxxxI', en, typ) + raw.ljust(0x84, b'\0'))],
               name=f'SetInfoFrame({typ},{en})')
        p.call('MApi_HDMITx_SetVideoOutputTiming', [13])
    for a in (mh_attr(mode=4, out_c=0x10), mh_attr(mode=0, out_c=1, in_c=1), mh_attr(mode=2, depth=3, timing=0x1d),
              mh_attr(mode=7, out_c=5, in_c=8, depth=9, timing=0x30, rate=7, ch=1, coding=1, fmt=2),
              mh_attr(timing=0x15, audio=1, rate=1, ch=1), mh_attr(timing=0xd, depth=2), mh_attr(video=0, timing=4)):
        p.call('MhalHdmitxSetAttrBegin', [h])
        p.call('MhalHdmitxSetAttr', [h, a], decided={'regs': ATTR_ONCE})
        p.call('MhalHdmitxSetAttrEnd', [h])
        p.advance(300)
    why13 = 'DestroyInstance checks handle before powering off and gating clock'
    p.call('MhalHdmitxDestroyInstance', [h], decided=dec_exit_live())
    p.call('MhalHdmitxDestroyInstance', [h], name='DestroyInstance again', decided={
        'ret': (why13, 0, 5),
        'clk': (why13, [('get', 'CLK_disp_432', 0), ('put', 'CLK_disp_432', 0)], []),
    })
    p.create('again', 0)
    why2 = 'hot-plug timer stopped before thread join'
    why4 = 'output thread wakes on stop instead of waiting 500 ms'
    p.call('MhalHdmitxDestroyInstance', [('h', 'again')], decided={
        # On stock, the timer leaked by the first DestroyInstance fires during kthread_stop and turns TMDS back on.
        'regs': (why2,
                 lambda sv, ov: (sv, {k: v for k, v in sv.items() if k != '145a:16L'})
                 if sv.get('145a:16L') == ['00', 'f0'] else ({'145a:16L': ['00', 'f0']}, ov),
                 None),
        'timer': (why2, [('add', 100)], []),
        'ms': (why4, 90.0, 0.0),
    })
    # Item 13 while hardware is powered and clocked ON: free slot 1, recreate slot 0, then destroy freed slot 1 again.
    framework = {'1038:48H'} if CLOCKS_BY_FRAMEWORK else set()     # on 7.3 the generator's bytes are left out
    q13 = Pair(res, vendor, ours, 'mhal-destroy-check')
    q13.call('_DrvHdmitxModuleInit', ret=False)
    q13.create('s0', 0)
    q13.create('s1', 1)
    q13.call('MhalHdmitxDestroyInstance', [('h', 's1')], decided={'ms': (why4, 490.0, 0.0)})
    q13.call('MhalHdmitxDestroyInstance', [('h', 's0')])
    q13.create('live', 0)
    live_before = q13.o.snap()
    q13.call('MhalHdmitxDestroyInstance', [('h', 's1')], name='DestroyInstance freed s1 while s0 live', decided={
        'ret': (why13, 0, 5),
        'regs': (why13, lambda sv, ov: (sv, {}) if {'1459:00L'} | ({'1038:48H'} - framework) <= set(sv)
                 else ({'power_and_clk_off': True}, ov), None),
        'clk_levels': (why13, STOPPED, RUNNING),
        'clk': (why13,
                [('get', 'CLK_disp_432', 0), ('disable', 'CLK_disp_432', -1), ('unprepare', 'CLK_disp_432', -1),
                 ('put', 'CLK_disp_432', 0)],
                []),
        'thread': (why13, ['stop'], []),
        'ms': (why13, 490.0, 0.0),
    })
    res.eq('mhal-destroy-check live regs untouched after freed s1 destroy', q13.o.snap(), live_before)
    # Also verify a bogus (non-slot) pointer is refused safely on ours.
    bogus = q13.o.w.ko.alloc(bytes(64))
    q13.o.mark()
    res.eq('mhal-destroy-check bogus handle ret', q13.o.w.call('MhalHdmitxDestroyInstance', [bogus]), 5)
    res.eq('mhal-destroy-check bogus handle regs', q13.o.report()['regs'], {})
    res.eq('mhal-destroy-check bogus handle clk', q13.o.report()['clk'], [])
    for dt_name, dt in (('noclock', {'sstar,hdmitx': {'status': 'ok', 'i2c_id': [0], 'hpd_gpio': [131], 'i2c_sw': [1],
                                                       'i2c_sda_gpio': [132], 'i2c_scl_gpio': [133]}}),):
        q = boot(res, vendor, ours, f'mhal-{dt_name}', dt=dt)
        start(q)
        q.advance(300)
        sysfs(q, 'clk', 'clktree 1 300000000\n')
        q.call('MhalHdmitxDestroyInstance', [('h', 'main')], decided=dec_exit_live())


def sc_dt(res, vendor, ours):
    """Board wiring variants: the hot-plug interrupt, the kernel I2C adapter, missing properties."""
    base = CAMERA_DT['sstar,hdmitx']
    variants = {
        'hpdirq': dict(base, hpd_irq=[1]),
        'i2chw': dict(base, i2c_sw=[0], i2c_id=[2]),
        'nohpd': {k: v for k, v in base.items() if k != 'hpd_gpio'},
        'noscl': {k: v for k, v in base.items() if k != 'i2c_scl_gpio'},
        'nonode': None,
    }
    for name, props in variants.items():
        p = boot(res, vendor, ours, f'dt-{name}', dt={'sstar,hdmitx': props}, edid=EDIDS['four'])
        nopin = ('decisions.md 2026-12-02 10:1x B: no device-tree node, no hot-plug pin (stock: pin 0)',
                 [('in', 0)], [])
        start(p, end_dec={'gpio': nopin} if name == 'nonode' else None)
        p.advance(400)
        p.call('MApi_HDMITx_GetFsmStatus')
        p.call('MApi_HDMITx_GetEDIDData', [('buf', bytes(128)), 1], out=[(0, 128)])
        if name == 'hpdirq':
            for side in (p.o, p.v):
                side.irq = sorted(side.w.irqs)
            p.res.eq('dt-hpdirq irq names', *p.both(lambda s: [(i['name'], i['flags'], i['thread_fn'])
                                                                for i in s.w.irqs.values()]))
            p.set_sink(hpd=0)
            p.advance(200)
            p.set_sink(hpd=1)
            p.n += 1
            r = []
            for side in (p.o, p.v):
                side.mark()
                irq = sorted(side.w.irqs)[0]
                r.append((side.w.fire_irq(irq), side.report()))
            p.res.eq(f'dt-hpdirq#{p.n} fire ret', r[0][0], r[1][0])
            clock_view(p.o, p.v, r[0][1], r[1][1])
            for k in r[0][1]:
                p.res.eq(f'dt-hpdirq#{p.n} fire {k}', r[0][1][k], r[1][1][k])
            p.advance(300)
            p.call('MApi_HDMITx_GetFsmStatus')
            p.call('MApi_HDMITx_Exhibit')
            p.advance(100)
            p.call('MhalHdmitxSetAttrBegin', [('h', 'main')])
            p.call('MApi_HDMITx_Exhibit')
        if name == 'hpdirq':
            dec_dt = {
                'timer': ('hot-plug timer stopped before thread join',
                          [('add', 100)] * 4, [('del',)]),
                'ms': ('output thread wakes on stop instead of waiting 500 ms', 400.0, 0.0),
            }
        elif name == 'nonode':
            dec_dt = dec_exit_live(stock_ms=90.0)
        else:
            dec_dt = dec_exit_live()
        p.call('MhalHdmitxDestroyInstance', [('h', 'main')], decided=dec_dt)


def sc_hdcp_misc(res, vendor, ours):
    """The HDCP, CEC, bypass and control calls of a transmitter without HDCP, and the OS helpers."""
    p = boot(res, vendor, ours, 'misc')
    calls = [
        ('MApi_HDMITx_GetHdcpKey', [0, B64], [(1, 16)]), ('MApi_HDMITx_GetHdcpKey', [1, B64], [(1, 16)]),
        ('MApi_HDMITx_GetBksv', [B64], [(0, 8)]), ('MApi_HDMITx_GetAksv', [B64], [(0, 8)]),
        ('MApi_HDMITx_GetKSVList', [B64, B64, 16, B64], [(0, 8), (1, 8), (3, 4)]),
        ('MApi_HDMITx_HDCP_RevocationKey_List', [B64, 5], [(0, 8)]),
        ('MApi_HDMITx_HDCP_RevocationKey_List', [B64, 40], [(0, 48)]),
        ('MApi_HDMITx_HDCP_IsSRMSignatureValid', [B64, 5], [(0, 8)]),
    ] + [('MApi_HDMITx_HDCP2AccessX74', [0, 0x10, op, B64, 4, B64, 2], [(3, 8), (5, 8)]) for op in (0, 1, 2, 3)] + [
        ('MApi_HDMITx_HDCP2TxInit', [0, 1], []), ('MApi_HDMITx_HDCP2TxEnableEncrypt', [0, 1], []),
        ('MApi_HDMITx_HDCP2TxFillCipherKey', [0, B64, B64], [(1, 8), (2, 8)]),
    ] + [('MApi_HDMITx_GeneralCtrl', [c, ('buf', bytes([0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88])), n],
          [(1, 8)]) for c in (0, 1, 2, 3, 4, 7, 0x100) for n in (1, 8)] + [
        ('MApi_HDMITx_GetInfo', [B64], [(0, 8)]), ('MApi_HDMITx_GetStatus', [B64], [(0, 8)]),
    ] + [('MApi_HDMITx_GetChipCaps', [c, B64, n], [(1, 8)]) for c in range(6) for n in (2, 4)] + [
        ('DrvHdmitxOsGetSystemTime', [], []), ('DrvHdmitxOsMemAlloc', [16], []), ('DrvHdmitxOsMemRelease', [0], []),
    ]
    # the clock since boot: ours did not wait for the output thread's start
    late = {'ret': ('no wait for the output thread to start', lambda sv, ov: (sv, sv - START_WAIT_MS), None)}
    for fn, args, out in calls:
        p.call(fn, args, out=out, decided=late if fn == 'DrvHdmitxOsGetSystemTime' else None)
    p.advance(1234)
    p.call('DrvHdmitxOsGetSystemTime', decided=late)


def sc_deferred_color(res, vendor, ours):
    """Item 7: a non-RGB output colour requested before EDID is applied once EDID confirms HDMI and support for it."""
    why7 = 'deferred non-RGB colour applied once EDID confirms HDMI and format support'
    cases = [
        # (tag, edid_name, timing, in_c, out_c, should_apply)
        ('defcol-hdmi-y444', 'hdmi', None, 0, 2, True),
        ('defcol-hdmi-y422', 'hdmi', None, 2, 1, True),
        ('defcol-y422-y422', 'yuv422', None, 2, 1, True),
        ('defcol-y422-y444', 'yuv422', None, 0, 2, False),
        ('defcol-rgbonly-y444', 'rgbonly', None, 0, 2, False),
        ('defcol-dvi-y444', 'dvi', None, 0, 2, False),
        ('defcol-rich-y420-ok', 'rich', 20, 3, 3, True),
        ('defcol-rich-y420-no', 'rich', 13, 3, 3, False),
    ]
    for tag, edid_name, timing, in_c, out_c, should_apply in cases:
        p = boot(res, vendor, ours, tag, edid=EDIDS[edid_name])
        if timing is not None:
            p.call('MApi_HDMITx_SetVideoOutputTiming', [timing])
        p.call('MApi_HDMITx_SetColorFormat', [in_c, out_c])
        if should_apply:
            # Reference: what stock writes if SetColorFormat(in_c, out_c) is called right after EdidChecking().
            ref = Side(vendor, EDIDS[edid_name], CAMERA_DT, 1, 0, True)
            ref.w.call('_DrvHdmitxModuleInit')
            hp = ref.w.ko.alloc(bytes(4))
            ref.w.call('MhalHdmitxCreateInstance', [hp, 0])
            if timing is not None:
                ref.w.call('MApi_HDMITx_SetVideoOutputTiming', [timing])
            ref.w.call('MApi_HDMITx_SetColorFormat', [in_c, out_c])
            ref.w.call('MApi_HDMITx_EdidChecking')
            ref.effects()
            ref.mark()
            ref.w.call('MApi_HDMITx_SetColorFormat', [in_c, out_c])
            want_regs = ref.report()['regs']
            dec = {'regs': (why7, {}, want_regs)}
        else:
            dec = None
        p.call('MApi_HDMITx_EdidChecking', decided=dec)


def sc_hdcp_refuse(res, vendor, ours):
    """Item 8 (user decision): HDCP output modes (1 DVI_HDCP, 3 HDMI_HDCP) are refused and the output stays as it was."""
    why8 = 'HDCP output modes refused and output stays unchanged'

    def clean_stock_restart(api_only):
        """What stock writes when restarting the running 4K30 HDMI output without any HDCP request."""
        ref = Side(vendor, EDIDS['hdmi'], CAMERA_DT, 1, 0, True)
        ref.w.call('_DrvHdmitxModuleInit')
        hp = ref.w.ko.alloc(bytes(4))
        ref.w.call('MhalHdmitxCreateInstance', [hp, 0])
        h = ref.w.ko.u32(hp)
        ref.w.call('MhalHdmitxSetAttrBegin', [h])
        ref.w.call('MhalHdmitxSetAttr', [h, ref.w.ko.alloc(mh_attr()[1])])
        ref.w.call('MhalHdmitxSetAttrEnd', [h])
        ref.w.call('MhalHdmitxSetMute', [h, ref.w.ko.alloc(struct.pack('<BxxxI', 0, 7))])
        ref.w.call('MhalHdmitxSetSignal', [h, ref.w.ko.alloc(b'\x01')])
        ref.w.advance(300)
        if api_only:
            ref.w.call('MApi_HDMITx_ForceHDMIOutputMode', [0, 0])
            ref.w.call('MApi_HDMITx_TurnOnOff', [0])
        else:
            ref.w.call('MhalHdmitxSetAttrBegin', [h])
        ref.effects()
        ref.mark()
        if api_only:
            ref.w.call('MApi_HDMITx_Exhibit')
        else:
            ref.w.call('MhalHdmitxSetAttrEnd', [h])
        r1 = ref.report()['regs']
        ref.mark()
        ref.w.advance(300)
        r2 = ref.report()['regs']
        return r1, r2

    ref_attr_end, ref_attr_adv = clean_stock_restart(False)
    ref_api_exh, ref_api_adv = clean_stock_restart(True)

    # 1. MhalHdmitxSetAttr with mode 1 and mode 3 on a running 4K30 HDMI output.
    for mode, tag in ((3, 'hdcp-attr-hdmi'), (1, 'hdcp-attr-dvi')):
        p = boot(res, vendor, ours, tag, started=True)
        h = ('h', 'main')
        before_o = p.o.snap()
        before_v = p.v.snap()
        res.eq(f'{tag} pre-state equal', before_o, before_v)
        # Refused immediately without touching registers when called on a running output.
        p.call('MhalHdmitxSetAttr', [h, mh_attr(mode=mode, depth=3, timing=0x1d)], decided={
            'ret': (why8, 0, 2),
            'regs': (why8, lambda sv, ov: (sv, {}) if sv else ({'nonempty': True}, ov), None),
        })
        res.eq(f'{tag} ours regs untouched after refused SetAttr', p.o.snap(), before_o)
        # Full SetAttrBegin -> SetAttr(HDCP) -> SetAttrEnd: stock ends up muted for good, ours restarts unchanged.
        p.call('MhalHdmitxSetAttrBegin', [h])
        p.call('MhalHdmitxSetAttr', [h, mh_attr(mode=mode, depth=1, timing=8)], decided={
            'ret': (why8, 0, 2),
            'regs': (why8, lambda sv, ov: (sv, {}) if sv else ({'nonempty': True}, ov), None),
        })
        p.call('MhalHdmitxSetAttrEnd', [h], decided={
            'regs': (why8, lambda sv, ov: (sv, ref_attr_end) if sv != ref_attr_end else ({'stock_muted': True}, ref_attr_end), None),
        })
        p.advance(300, 'after hdcp attr end', decided={
            'regs': (why8, lambda sv, ov: (sv, ref_attr_adv), None),
        })
        v_mute = (p.v.w.riu_rd8(0x1459, 0x01, 1) & 0x70, p.v.w.riu_rd8(0x1459, 0x05, 0) & 0x38)
        o_mute = (p.o.w.riu_rd8(0x1459, 0x01, 1) & 0x70, p.o.w.riu_rd8(0x1459, 0x05, 0) & 0x38)
        res.decided(f'{tag} mute bits after SetAttrEnd', why8, v_mute, o_mute, (0x70, 0x38), (0x00, 0x00))

    # 2. Utopia SetHDMITxMode, SetHDMITxMode_CD, ForceHDMIOutputMode with HDCP modes (1, 3).
    for mode, tag in ((3, 'hdcp-api-hdmi'), (1, 'hdcp-api-dvi')):
        p = boot(res, vendor, ours, tag, started=True)
        p.call('MApi_HDMITx_ForceHDMIOutputMode', [0, 0])
        before_o = p.o.snap()
        p.call('MApi_HDMITx_ForceHDMIOutputMode', [1, mode], decided={'ret': (why8, 1, 0)})
        p.call('MApi_HDMITx_ForceHDMIOutputMode', [0, 0])
        p.call('MApi_HDMITx_SetHDMITxMode', [mode], decided={
            'regs': (why8, {'1459:01L': ['01', '00']} if mode == 1 else {}, {}),
        })
        p.call('MApi_HDMITx_SetHDMITxMode_CD', [mode, 5])
        res.eq(f'{tag} ours regs untouched after refused Utopia HDCP calls', p.o.snap(), before_o)
        p.call('MApi_HDMITx_TurnOnOff', [0])
        p.call('MApi_HDMITx_Exhibit', decided={
            'regs': (why8, lambda sv, ov: (sv, ref_api_exh), None),
        })
        p.advance(300, 'after api hdcp exhibit', decided={
            'regs': (why8, lambda sv, ov: (sv, ref_api_adv) if sv != ref_api_adv else ({'stock_muted': True}, ref_api_adv), None),
        })
        v_mute = (p.v.w.riu_rd8(0x1459, 0x01, 1) & 0x70, p.v.w.riu_rd8(0x1459, 0x05, 0) & 0x38)
        o_mute = (p.o.w.riu_rd8(0x1459, 0x01, 1) & 0x70, p.o.w.riu_rd8(0x1459, 0x05, 0) & 0x38)
        res.decided(f'{tag} mute bits after Exhibit', why8, v_mute, o_mute, (0x70, 0x38), (0x00, 0x00))


def sc_infoframe_bounds(res, vendor, ours):
    """Item 9: MhalHdmitxSetInfoFrame refuses timing >= 30 and audio rate > 7, preserving the previous packet."""
    why9 = 'SetInfoFrame refuses out-of-range timing (>= 30) or audio rate (> 7) and keeps prior packet'
    p = boot(res, vendor, ours, 'ifbounds', started=True)
    h = ('h', 'main')

    def mk_if(typ, en, words):
        raw = struct.pack(f'<{len(words)}I', *words)
        return ('buf', struct.pack('<BxxxI', en, typ) + raw.ljust(0x84, b'\0'))

    # Install a valid AVI frame (timing 8 = 1080p60) first, then try out-of-range timings 30 and 31.
    p.call('MhalHdmitxSetInfoFrame', [h, mk_if(0, 1, [0, 1, 2, 0, 0, 2, 2, 0, 8, 0])], name='valid AVI(timing=8)')
    avi_before = p.o.snap()
    for bad_t in (30, 31):
        p.call('MhalHdmitxSetInfoFrame', [h, mk_if(0, 1, [0, 0, 0, 0, 0, 0, 13, 13, bad_t, 0])],
               name=f'AVI(timing={bad_t})', decided={
                   'ret': (why9, 0, 1),
                   'regs': (why9, lambda sv, ov: (sv, {}) if sv else ({'stock_oob_write': True}, ov), None),
               })
        res.eq(f'ifbounds AVI(timing={bad_t}) keeps prior AVI packet', p.o.snap(), avi_before)

    # Install a valid audio frame (rate 5 = 96 kHz, 8 ch) first, then try out-of-range audio rates 8 and 9.
    p = boot(res, vendor, ours, 'ifbounds-aud', started=True)
    p.call('MhalHdmitxSetInfoFrame', [h, mk_if(2, 1, [8, 1, 5])], name='valid AUD(rate=5)')
    aud_before = p.o.snap()
    for bad_r in (8, 9):
        p.call('MhalHdmitxSetInfoFrame', [h, mk_if(2, 1, [2, 0, bad_r])],
               name=f'AUD(rate={bad_r})', decided={
                   'ret': (why9, 0, 1),
                   'regs': (why9, lambda sv, ov: (sv, {}) if sv else ({'stock_oob_write': True}, ov), None),
               })
        res.eq(f'ifbounds AUD(rate={bad_r}) keeps prior audio packet', p.o.snap(), aud_before)

    # Disabling (enable=0) with out-of-range payload fields still succeeds identically to stock.
    p = boot(res, vendor, ours, 'ifbounds-dis', started=True)
    p.call('MhalHdmitxSetInfoFrame', [h, mk_if(0, 0, [0, 0, 0, 0, 0, 0, 0, 0, 31, 0])], name='AVI(enable=0, timing=31)')
    p.call('MhalHdmitxSetInfoFrame', [h, mk_if(2, 0, [2, 0, 8])], name='AUD(enable=0, rate=8)')


SCENARIOS = [sc_product, sc_lock_leak, sc_exit_timer, sc_deferred_color, sc_hdcp_refuse, sc_infoframe_bounds,
             sc_setters_created, sc_setters_started, sc_before_create, sc_edid, sc_sink, sc_ddc, sc_sysfs, sc_mhal,
             sc_dt, sc_hdcp_misc]


def check_coverage(res, vendor, lo=0x36acc, hi=0x420bc):
    """Every exported function of the vendor's block was called by some scenario."""
    exported = set()
    for name, (sec, val) in read_elf_exports(vendor).items():
        if sec == '.text' and lo <= (val & ~1) < hi:
            exported.add(name)
    res.eq('every HDMITX export called', sorted(exported - res.called), [])
    res.eq('HDMITX export count', len(exported), 102)




# ---- a module's symbols and hooks (mhal_module_compare.py) ----

def sha256(path):
    with open(path, 'rb') as f:
        return hashlib.sha256(f.read()).hexdigest()


def global_syms(path):
    """name -> emulator address of every global definition, in koload's section layout."""
    from elftools.elf.elffile import ELFFile
    from koload import IMAGE
    out = {}
    with open(path, 'rb') as f:
        elf = ELFFile(f)
        base, at = {}, IMAGE
        for i, sec in enumerate(elf.iter_sections()):
            if sec['sh_flags'] & 2 and sec['sh_size']:
                al = max(sec['sh_addralign'], 4)
                at = (at + al - 1) & ~(al - 1)
                base[i] = at
                at += sec['sh_size']
        for sym in elf.get_section_by_name('.symtab').iter_symbols():
            if sym['st_info']['bind'] == 'STB_GLOBAL' and sym['st_shndx'] in base:
                out[sym.name] = (base[sym['st_shndx']] + sym['st_value'], sym['st_size'])
    return out


def this_module_hooks(path):
    from elftools.elf.elffile import ELFFile
    with open(path, 'rb') as f:
        elf = ELFFile(f)
        syms = list(elf.get_section_by_name('.symtab').iter_symbols())
        rs = elf.get_section_by_name('.rel.gnu.linkonce.this_module')
        return {r['r_offset']: syms[r['r_info_sym']].name for r in rs.iter_relocations()} if rs else {}


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--vendor', default=DEF_VENDOR)
    ap.add_argument('--ours', default=DEF_OURS, help='our full mhal.ko')
    ap.add_argument('--only', default=None)
    ap.add_argument('-v', action='store_true')
    a = ap.parse_args()
    global CLOCKS_BY_FRAMEWORK
    CLOCKS_BY_FRAMEWORK = klayout.release(a.ours) != '4.9.227'
    res = Runner(a.v)
    for sc in SCENARIOS:
        if a.only and a.only not in sc.__name__:
            continue
        before = res.failed
        sc(res, a.vendor, a.ours)
        print(f'full:{sc.__name__[3:]} done, {res.failed - before} failed')
    if not a.only:
        check_coverage(res, a.vendor)
    print(f'{res.passed} passed, {res.failed} failed')
    return 1 if res.failed else 0


if __name__ == '__main__':
    sys.exit(main())

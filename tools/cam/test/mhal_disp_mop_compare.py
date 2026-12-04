#!/usr/bin/env python3
"""The mop part of mhal's DISP, ours against the vendor's, under the emulator on disp_world.py.

The same export calls on the vendor's mhal.ko and on our full mhal.ko (core, regpath, output and mop real; the
entries of picture, irq and dma caught on ours and answered OK), in CPU mode and in CMDQ mode, on worlds whose MOPs and
rotation engines start in or out of reset: the video layers (create, bind past two layers on one device, SetAttr,
Enable, CheckBufferFired), the input ports of MOPG and MOPS windows on both MOPs through all fourteen InputPort
exports (formats, alignment and crop refusals, ring input, rotation with and without an IMI address, crops of a
rotating window, the one rotating MOPG window, the IMI areas of several rotating layers, AttrBegin / AttrEnd), the flip handshake through regpath's real flip after every call, the access-mode force write and the
RSTMOP hold. Compared per step: the return value; mop's registers (owner map of disp_world.py) as the step leaves
them — on the RIU each one's value and the bits that moved, in CMDQ each run of batch entries between calls as its
image, with the calls; whether mop logs; and the other parts' writes. For the decided differences, the compare uses
the vendor's crop writes and IMI addresses with the new crop lifetime and window selection, and opens the vendor's
MOPS window with ours' 1 x 1 source. Focused cases check the original and new results, and the behaviour taken from
stock where the main run cannot show it.

usage: mhal_disp_mop_compare.py [--vendor KO] [--ours KO] [-k STEP-SUBSTR] [-v] [--dump FILE]"""
import argparse
import difflib
import os
import re
import struct
import sys

from unicorn import UC_HOOK_CODE
from unicorn.arm_const import UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_LR, UC_ARM_REG_PC

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from disp_world import DispWorld, REPO, owners, panel_3840x2160_30, JOIN, every_write  # noqa: E402
from mhal_disp_core_compare import Side as CoreSide, part_entries  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

STUBBED = () if JOIN else ('disp_pic_', 'disp_irq_', 'disp_dma_')
MOP_PRINTS = ('HalDispMop', '_HalDispMop', '_HalDispIfGetInfoInputPort', '_HalDispIfSetInputPort',
              '_HalDispIfGetInfoVidLayer', '_HalDispIfSetVidLayer', 'PHY_ADDR', 'Stride', 'Imi', 'Rot', 'MOP')
# the exports' own refusal lines, the vendor's and ours: core's
CORE_PRINTS = ('MHAL_DISP_', '_DrvDispIf', 'DrvDispIf', 'HalDispIfQuery', '_DrvDispCtx', '_HalDispIfGetInfoVidLayerBind 2162', '_HalDispIfGetInfoHwInfoConfig', 'disp: ')
OUR_PRINT = 'disp: mop: '      # ours: a refusal or warning of mop's own words, one line where the vendor may print two
WORLDS = {'released': (0, 0), 'in reset': (1, 0), 'rot ready': (1, 1)}


def mine(bank, reg, mask=0xFFFF):
    return 'mop' in owners(bank, reg, mask)


class Side:
    _strsep = CoreSide._strsep
    _kstrtouint = CoreSide._kstrtouint

    def __init__(self, ko, ours, mop_reset):
        h = {'strsep': self._strsep, 'kstrtouint': self._kstrtouint, 'mdrv_padmux_active': lambda m, a: 0,
             'CamOsChipRevision': lambda m, a: 1}
        self.w = DispWorld(ko, extra_handlers=h, mop_reset=mop_reset)
        self.ours = ours
        if ours:
            for name in part_entries():
                if name.startswith(STUBBED) and name in self.w.ko.syms:
                    a = self.w.ko.syms[name] & ~1
                    self.w.u.hook_add(UC_HOOK_CODE, self._answer, begin=a, end=a)

    @staticmethod
    def _answer(u, addr, size, _):
        u.reg_write(UC_ARM_REG_R0, 0)
        u.reg_write(UC_ARM_REG_PC, u.reg_read(UC_ARM_REG_LR))


def frame(fmt, y, c, stride, c2=0, stride2=None):
    return struct.pack('<IIII3Q3II', fmt, 0, 0, 0, y, c, c2, stride, stride if stride2 is None else stride2, 0, 0)


def register_value(w, bank, reg, events):
    """Read RIU or replay the corresponding CMDQ entries."""
    word = w.riu_rd16(bank, reg)
    wanted = (bank << 8) | (reg << 1)
    for event in events:
        for addr, val, mask in event.get('batch', ()):
            if addr == wanted:
                word = (word & ~mask) | (val & mask)
    return word


def plane_address(w, bank, reg, events):
    lo = register_value(w, bank, reg, events)
    hi = register_value(w, bank, reg + 1, events)
    return (lo << 4) | ((hi & 0xFFF) << 20)


def rotation_world(ko, ours, reset, cmdq, check, label):
    w = Side(ko, ours, reset).w
    mem, out = w.mem(bytes(8)), w.mem(bytes(4))
    w.step(label, '_DrvDispModuleInit')
    devs, layers, ports = [], {}, {}
    for d in (0, 1):
        w.step(label, 'MHAL_DISP_DeviceCreateInstance', [mem, d, out])
        devs.append(w.u32(out))
        acc = w.mem(struct.pack('<II', cmdq, w.cmdq[d] if cmdq else 0))
        w.step(label, 'MHAL_DISP_SetRegAccessConfig', [devs[d], acc])
    for layer, p in ((0, 1), (1, 0), (2, 0), (2, 1)):
        dev = devs[layer // 2]
        if layer not in layers:
            w.step(label, 'MHAL_DISP_VideoLayerCreateInstance', [mem, layer, out])
            layers[layer] = w.u32(out)
            w.step(label, 'MHAL_DISP_VideoLayerBind', [layers[layer], dev])
        w.step(label, 'MHAL_DISP_InputPortCreateInstance', [mem, layers[layer], p, out])
        ports[layer, p] = w.u32(out)
        w.step(label, 'MHAL_DISP_InputPortSetAttr', [ports[layer, p], w.mem(struct.pack('<6H', 0, 0, 640, 360, 640, 360))])

    def action(layer, port, suffix, arg, ret=1):
        got, events = w.step(label, f'MHAL_DISP_InputPort{suffix}', [ports[layer, port], arg])
        d = layer // 2
        flush = w.mem(struct.pack('<BxxxI', 1, w.cmdq[d] if cmdq else 0))
        flushed, more = w.step(label, 'MHAL_DISP_SetRegFlipConfig', [devs[d], flush])
        check((got, flushed) == (ret, 1), f'{label}: {layer}.{port} {suffix} and flush', (ret, 1), (got, flushed))
        return events + more

    return w, action


def check_imi_base(ko, ours, reset, cmdq, check, tag):
    label = f'{tag} IMI set before first rotate, {"ours" if ours else "vendor"}'
    w, action = rotation_world(ko, ours, reset, cmdq, check, label)
    base = 0x10000
    action(0, 1, 'SetImiAddr', base)
    action(0, 1, 'Rotate', w.mem(struct.pack('<I', 1)))
    events = action(0, 1, 'Flip', w.mem(frame(11, 0x21000000, 0x217E9000, 640)))
    address = plane_address(w, 0x1171, 0x12, events)
    expected = base if ours else 2 * base
    check(address == expected, f'{label}: window Y address', expected, address)


def check_imi_windows(ko, ours, reset, cmdq, check, tag):
    label = f'{tag} IMI with independent windows, {"ours" if ours else "vendor"}'
    w, action = rotation_world(ko, ours, reset, cmdq, check, label)
    f = w.mem(frame(11, 0x21000000, 0x217E9000, 640))
    mode = w.mem(struct.pack('<I', 1))
    # Let the first rotate record a zero base on the vendor side.
    action(0, 1, 'Rotate', mode)
    action(0, 1, 'SetImiAddr', 0x10000)
    independent = action(2, 1, 'Flip', f)
    independent_y = plane_address(w, 0x1176, 0x12, independent)
    check(independent_y == 0x21000000, f'{label}: independent window frame set')
    action(2, 0, 'Rotate', mode)
    action(2, 0, 'Flip', f)
    events = action(0, 1, 'Flip', f)
    later_area = 0x10000 + 24 * 512
    address = plane_address(w, 0x1176, 0x02 if ours else 0x12, events)
    check(address == later_area, f'{label}: later area updated at the selected window', later_area, address)
    if ours:
        address = plane_address(w, 0x1176, 0x12, independent + events)
        check(address == independent_y, f'{label}: independent window keeps frame', independent_y, address)


def check_rotate_crop(ko, ours, reset, cmdq, check, tag):
    label = f'{tag} accepted crop before rotate, {"ours" if ours else "vendor"}'
    w, action = rotation_world(ko, ours, reset, cmdq, check, label)
    action(0, 1, 'SetCropAttr', w.mem(struct.pack('<4H', 34, 18, 100, 60)))
    events = action(0, 1, 'Rotate', w.mem(struct.pack('<I', 1)))
    fields = ((0x1174, 0x11, 0x7FF), (0x1174, 0x2A, 0xCFFF), (0x1174, 0x2C, 0xFFFF), (0x1171, 0x11, 0x1E00))
    got = [register_value(w, b, r, events) & m for b, r, m in fields]
    expected = [80, 0xC002, 16, 2 << 9] if ours else [64, 0, 0, 12 << 9]
    check(got == expected, f'{label}: engine height, crop column and row, window offset', expected, got)


def check_refused_crop(ko, ours, reset, cmdq, check, tag):
    label = f'{tag} refused crop, {"ours" if ours else "vendor"}'
    w, action = rotation_world(ko, ours, reset, cmdq, check, label)
    action(0, 1, 'SetCropAttr', w.mem(struct.pack('<4H', 34, 18, 100, 60)))
    action(0, 1, 'SetCropAttr', w.mem(struct.pack('<4H', 3, 2, 640, 360)), ret=0)
    f = w.mem(frame(11, 0x21000000, 0x217E9000, 640))
    events = action(0, 1, 'Flip', f)
    got = plane_address(w, 0x1171, 0x12, events)
    expected = (0x21000000 + (18 * 640 + 34 if ours else 2 * 640 + 3)) & ~0xF
    check(got == expected, f'{label}: plain flip uses expected crop origin', expected, got)
    events = action(0, 1, 'Rotate', w.mem(struct.pack('<I', 1)))
    height = register_value(w, 0x1174, 0x11, events) & 0x7FF
    check(height == (80 if ours else 368), f'{label}: rotation uses expected crop height', 80 if ours else 368, height)
    events = action(0, 1, 'Flip', f)
    width = register_value(w, 0x1174, 0x10, events) & 0x7FF
    check(width == (144 if ours else 656), f'{label}: rotating flip uses expected crop width', 144 if ours else 656, width)


def opened_world(ko, ours, reset, presets, layer, port=0):
    """The module, device 0 and 1, a layer bound and one port opened, on a world with the registers presets."""
    w = Side(ko, ours, reset).w
    for (b, r), v in presets.items():
        w.riu_wr16(b, r, v)
    mem, out = w.mem(bytes(8)), w.mem(bytes(4))
    w.step('init', '_DrvDispModuleInit')
    w.step('dev', 'MHAL_DISP_DeviceCreateInstance', [mem, layer // 2, out])
    dev = w.u32(out)
    w.step('layer', 'MHAL_DISP_VideoLayerCreateInstance', [mem, layer, out])
    lay = w.u32(out)
    w.step('bind', 'MHAL_DISP_VideoLayerBind', [lay, dev])
    ret, _ = w.step('port', 'MHAL_DISP_InputPortCreateInstance', [mem, lay, port, out])
    return w, dev, ret


def check_stock_cases(ko_v, ko_o, check):
    """The behaviour decided as stock's, where the main run cannot show it."""
    # the defaults' masks keep the bits around them: RDMA words of the engines, the MOPG's high priorities
    presets = {(0x1174, 0x13): 0x4000, (0x1174, 0x16): 0xF0F8, (0x1174, 0x22): 0xC0C0, (0x1170, 0x06): 0xFF00,
               (0x1170, 0x0B): 0xFF00}
    got = {}
    for ours, ko in ((False, ko_v), (True, ko_o)):
        w, _, _ = opened_world(ko, ours, (1, 0), presets, 0)
        got[ours] = [w.riu_rd16(b, r) for b, r in presets]
    check(got[True] == got[False], 'stock: the defaults keep the bits outside their masks', got[False], got[True])
    # a MOPS port opened first, its MOPS out of reset: the MOPG in reset stays untouched
    for ours, ko in ((False, ko_v), (True, ko_o)):
        w, _, _ = opened_world(ko, ours, (1, 1), {}, 1)
        got[ours] = [w.riu_rd16(0x1170, r) for r in (0x00, 0x01, 0x03, 0x52)]
    check(got[True] == got[False], 'stock: a MOPS open leaves the MOPG in reset', got[False], got[True])
    # the RSTMOP hold goes past the register shadow: no trace of it
    for ours, ko in ((False, ko_v), (True, ko_o)):
        w, dev, _ = opened_world(ko, ours, (0, 1), {}, 0)
        w.step('trace on', 'MHAL_DISP_DbgLevel', [w.mem(struct.pack('<I', 0x200))])
        e = len(w.events)
        w.step('hold', 'MHAL_DISP_DeviceSetConfig', [0, w.mem(struct.pack('<I12B', 1 << 4, *([0] * 4 + [1] + [0] * 7)))])
        got[ours] = [x['text'] for x in w.events[e:] if x['k'] == 'print']
    check(len(got[True]) == len(got[False]), 'stock: the RSTMOP hold leaves no shadow trace', got[False], got[True])
    # ours refuses a port past the layer's windows: MOPG 16, MOPS 1 (the vendor's reads past its arrays)
    for layer, port in ((0, 16), (1, 1)):
        _, _, ret = opened_world(ko_o, True, (0, 1), {}, layer, port)
        check(ret == 0, f'ours: port {port} of layer {layer} refused', 0, ret)


def scenario(s, h, cmdq):
    """Yield (step name, export, args, kind); the same on both sides."""
    w = s.w
    mem, out = w.mem(bytes(8)), w.mem(bytes(4))
    dev = lambda d: (lambda: h[f'd{d}'])        # noqa: E731
    lay = lambda i: (lambda: h[f'l{i}'])        # noqa: E731
    port = lambda i, p: (lambda: h[f'p{i}.{p}'])        # noqa: E731

    def flush(d):
        return ('MHAL_DISP_SetRegFlipConfig', [dev(d), w.mem(struct.pack('<BxxxI', 1, w.cmdq[d] if cmdq else 0))])

    def call(name, fn, args, d, kind=None):
        yield name, fn, args, kind
        yield (f'{name}, flushed',) + flush(d) + (None,)

    yield 'module init', '_DrvDispModuleInit', [], None
    yield 'panel table', 'MHAL_DISP_InitPanelConfig', [w.mem(panel_3840x2160_30()), 1], None
    for d in (0, 1):
        yield f'dev{d} create', 'MHAL_DISP_DeviceCreateInstance', [mem, d, out], ('d', d)
        acc = w.mem(struct.pack('<II', 1 if cmdq else 0, w.cmdq[d] if cmdq else 0))
        yield from call(f'dev{d} access', 'MHAL_DISP_SetRegAccessConfig', [dev(d), acc], d)
        yield from call(f'dev{d} hdmi', 'MHAL_DISP_DeviceAddOutInterface', [dev(d), 1], d)
        yield from call(f'dev{d} timing', 'MHAL_DISP_DeviceSetOutputTiming',
                        [dev(d), 1, w.mem(struct.pack('<II', 0x1C, 0))], d)
    for i in range(4):
        yield f'layer{i} create', 'MHAL_DISP_VideoLayerCreateInstance', [mem, i, out], ('l', i)
    # a layer not bound yet: its enable and fired (the vendor's attr and port create read through a NULL device)
    la = lambda x, y, ww, hh, fmt=11: w.mem(struct.pack('<HHHHIII', x, y, ww, hh, ww + 64, hh + 32, fmt))  # noqa
    yield 'layer0 enable unbound', 'MHAL_DISP_VideoLayerEnable', [lay(0), 1], None
    yield 'layer0 fired unbound', 'MHAL_DISP_VideoLayerCheckBufferFired', [lay(0)], None
    binds = ((0, 0), (1, 0), (2, 1), (3, 1))
    for i, d in binds:
        yield from call(f'layer{i} bind dev{d}', 'MHAL_DISP_VideoLayerBind', [lay(i), dev(d)], d)
    for i, d in binds:
        for n, (x, y, ww, hh, fmt) in enumerate(((0, 0, 3840, 2160, 11), (16, 8, 1280, 720, 0),
                                                 (100, 50, 640, 480, 10))):
            yield from call(f'layer{i} attr {n}', 'MHAL_DISP_VideoLayerSetAttr', [lay(i), la(x, y, ww, hh, fmt)], d)
        for on in (1, 0, 1):
            yield from call(f'layer{i} enable {on}', 'MHAL_DISP_VideoLayerEnable', [lay(i), on], d)
        yield from call(f'layer{i} fired', 'MHAL_DISP_VideoLayerCheckBufferFired', [lay(i)], d)
    # ports: MOPG windows 0, 1, 8, 15 of MOP 0 and 0, 9 of MOP 1; the MOPS window of each
    ports = ((0, 0), (0, 1), (0, 8), (0, 15), (1, 0), (2, 0), (2, 9), (3, 0))
    dof = dict(binds)
    for i, p in ports:
        d = dof[i]
        n = f'port{i}.{p}'
        yield from call(f'{n} create', 'MHAL_DISP_InputPortCreateInstance', [mem, lay(i), p, out], d, ('p', i, p))
        pa = w.mem(struct.pack('<HHHHHH', 32 * p, 16 * p, 1920 - 32 * p, 1080 - 16 * p, 1920, 1080))
        yield from call(f'{n} attr', 'MHAL_DISP_InputPortSetAttr', [port(i, p), pa], d)
        for on in (1, 0, 1):
            yield from call(f'{n} enable {on}', 'MHAL_DISP_InputPortEnable', [port(i, p), on], d)
        for c in ((0, 0, 1920, 1080), (34, 18, 1280, 720), (8, 2, 640, 360), (3, 2, 640, 360), (2, 2, 641, 360)):
            yield from call(f'{n} crop {c}', 'MHAL_DISP_InputPortSetCropAttr', [port(i, p), w.mem(struct.pack('<4H', *c))], d)
            for fmt in (11, 0, 10, 13, 1, 4):
                fr = w.mem(frame(fmt, 0x21000000 + 0x100 * p, 0x217E9000 + 0x100 * p, 1920 + 64 * i))
                yield from call(f'{n} crop {c} flip fmt {fmt}', 'MHAL_DISP_InputPortFlip', [port(i, p), fr], d)
        for bad in ((0x21000008, 0x217E9000, 1920), (0x21000000, 0x217E9004, 1920), (0x21000000, 0x217E9000, 1928),
                    (0x21000000, 0x217E9000, 1920, 0x21FFF008)):
            yield from call(f'{n} flip bad {bad}', 'MHAL_DISP_InputPortFlip', [port(i, p), w.mem(frame(11, *bad))], d)
        for r in ((1, 64, 8, 0), (1, 0, 0, 0), (0, 32, 4, 1), (1, 1080, 0, 1)):
            ra = w.mem(struct.pack('<BxHHxxI', *r))
            yield from call(f'{n} ring {r}', 'MHAL_DISP_InputPortSetRingBuffAttr', [port(i, p), ra], d)
        for show in ('Show', 'Hide', 'Show'):
            yield from call(f'{n} {show}', f'MHAL_DISP_InputPort{show}', [port(i, p)], d)
        yield from call(f'{n} begin', 'MHAL_DISP_InputPortAttrBegin', [lay(i)], d)
        yield from call(f'{n} attr in batch', 'MHAL_DISP_InputPortSetAttr', [port(i, p), pa], d)
        yield from call(f'{n} end', 'MHAL_DISP_InputPortAttrEnd', [lay(i)], d)
    # rotation: with and without an IMI address, on a MOPG and a MOPS port of each MOP
    for i, p in ((0, 0), (1, 0), (2, 0), (3, 0), (0, 1)):
        d = dof[i]
        n = f'port{i}.{p}'
        for imi in (None, 0, 0x00010000):
            if imi is not None:
                yield from call(f'{n} imi', 'MHAL_DISP_InputPortSetImiAddr', [port(i, p), imi], d)
            for rot in (1, 3, 2, 0, 3):
                yield from call(f'{n} rotate {rot} imi {imi}', 'MHAL_DISP_InputPortRotate',
                                [port(i, p), w.mem(struct.pack('<I', rot))], d)
                fr = w.mem(frame(11, 0x21000000, 0x217E9000, 1920))
                yield from call(f'{n} rotate {rot} imi {imi} flip', 'MHAL_DISP_InputPortFlip', [port(i, p), fr], d)
        # a crop while the window rotates, each direction; a mode MHal does not have
        for rot in (1, 3):
            yield from call(f'{n} rotate {rot} for crop', 'MHAL_DISP_InputPortRotate',
                            [port(i, p), w.mem(struct.pack('<I', rot))], d)
            for c in ((2, 2, 640, 360), (34, 18, 1280, 720), (0, 16, 100, 250), (18, 20, 100, 60), (4, 2, 0, 64),
                      (3, 2, 640, 360)):
                yield from call(f'{n} rotate {rot} crop {c}', 'MHAL_DISP_InputPortSetCropAttr',
                                [port(i, p), w.mem(struct.pack('<4H', *c))], d)
                fr = w.mem(frame(11, 0x21000000, 0x217E9000, 2048 + 16 * c[0]))
                yield from call(f'{n} rotate {rot} crop {c} flip', 'MHAL_DISP_InputPortFlip', [port(i, p), fr], d)
        yield from call(f'{n} rotate 4', 'MHAL_DISP_InputPortRotate', [port(i, p), w.mem(struct.pack('<I', 4))], d)
        yield from call(f'{n} rotate back', 'MHAL_DISP_InputPortRotate', [port(i, p), w.mem(struct.pack('<I', 0))], d)
    # one rotating MOPG window per MOP; two layers' IMI areas laid out by each one's flip
    # an angle refused on the rotating window frees MOPG's rotation for another
    rots = ((0, 1, 1), (0, 0, 1), (0, 0, 0), (0, 1, 2), (0, 0, 1), (0, 0, 0), (2, 0, 3), (0, 1, 3), (3, 0, 1),
            (1, 0, 1))
    for k, (i, p, rot) in enumerate(rots):
        n = f'port{i}.{p} second rotate {rot} ({k})'
        yield from call(n, 'MHAL_DISP_InputPortRotate', [port(i, p), w.mem(struct.pack('<I', rot))], dof[i])
        fr = w.mem(frame(11, 0x22000000 + 0x100000 * k, 0x227E9000, 1280))
        yield from call(f'{n} flip', 'MHAL_DISP_InputPortFlip', [port(i, p), fr], dof[i])
    for i, p, _ in rots:
        yield from call(f'port{i}.{p} second rotate back', 'MHAL_DISP_InputPortRotate',
                        [port(i, p), w.mem(struct.pack('<I', 0))], dof[i])
    # the MOPG line-buffer order: an hstart moved back, two equal hstarts, the first window right of 0, a closed window
    # that stays in the order, a reopened one
    for p, x in ((15, 40), (8, 32), (0, 64)):
        pa = w.mem(struct.pack('<6H', x, 16, 320, 180, 320, 180))
        yield from call(f'lb: port0.{p} attr x {x}', 'MHAL_DISP_InputPortSetAttr', [port(0, p), pa], 0)
    yield 'lb: port0.1 destroy', 'MHAL_DISP_InputPortDestroyInstance', [port(0, 1)], None
    yield from call('lb: port0.15 enable', 'MHAL_DISP_InputPortEnable', [port(0, 15), 1], 0)
    yield from call('lb: port0.1 create', 'MHAL_DISP_InputPortCreateInstance', [mem, lay(0), 1, out], 0, ('p', 0, 1))
    yield from call('lb: port0.1 enable', 'MHAL_DISP_InputPortEnable', [port(0, 1), 1], 0)
    # the mop hold of RSTMOP (DeviceSetConfig bit 4) and the access mode's force write
    for d in (0, 1):
        for v in (1, 0):
            cfg = w.mem(struct.pack('<I12B', 1 << 4, *([0] * 4 + [v] + [0] * 7)))
            yield from call(f'dev{d} rstmop {v}', 'MHAL_DISP_DeviceSetConfig', [d, cfg], d)
        acc = w.mem(struct.pack('<II', 1 if cmdq else 0, w.cmdq[d] if cmdq else 0))
        yield from call(f'dev{d} access again', 'MHAL_DISP_SetRegAccessConfig', [dev(d), acc], d)
    # past two layers on one device: unbind 2 / 3 from device 1, then all four on device 1
    for i in (2, 3, 0, 1):
        yield f'layer{i} unbind', 'MHAL_DISP_VideoLayerUnBind', [lay(i), dev(dof[i])], None
    for i in range(4):
        yield from call(f'layer{i} bind dev1 (merge)', 'MHAL_DISP_VideoLayerBind', [lay(i), dev(1)], 1)
    yield from call('dev0 timing 1080p', 'MHAL_DISP_DeviceSetOutputTiming',
                    [dev(0), 1, w.mem(struct.pack('<II', 0x1A, 0))], 0)
    yield from call('layer0 attr on merge', 'MHAL_DISP_VideoLayerSetAttr', [lay(0), la(0, 0, 1920, 1080)], 1)
    for i, p in ports:
        yield from call(f'port{i}.{p} destroy', 'MHAL_DISP_InputPortDestroyInstance', [port(i, p)], 1)
    for i in range(4):
        yield f'layer{i} unbind dev1', 'MHAL_DISP_VideoLayerUnBind', [lay(i), dev(1)], None
        yield f'layer{i} destroy', 'MHAL_DISP_VideoLayerDestoryInstance', [lay(i)], None
    for d in (1, 0):
        yield f'dev{d} destroy', 'MHAL_DISP_DeviceDestroyInstance', [dev(d)], None
    yield 'module exit', '_DrvDispModuleDeInit', [], None


def changes(writes):
    """Per bit of a register, how often a run of writes moves it: [(value, mask), ...] from a first known value
    (mask 0: unknown). The device sees a register's run as the value it is left at and the bits that pulse."""
    known, cur, moved = 0, 0, [0] * 16
    for v, m in writes:
        for b in range(16):
            if m >> b & 1:
                if known >> b & 1 and (cur ^ v) >> b & 1:
                    moved[b] += 1
                known |= 1 << b
        cur = cur & ~m | v & m
    return cur & known, known, tuple((b, n) for b, n in enumerate(moved) if n)


def image(writes, before=None):
    """A register's run as the device is left by it: its value and mask, and the bits that moved more than once."""
    if before is not None:
        writes = [(before, 0xFFFF)] + writes
    v, m, moved = changes(writes)
    return f'{v:04x}/{m:04x}' + (f' moved {moved}' if moved else '')


def refresh(w, known, ev):
    """The registers the events wrote, as they are now: the next step's "before"."""
    for e in ev:
        for a in ([(int(e['reg'][:4], 16), int(e['reg'][5:], 16))] if e['k'] == 'w' else
                  [(a >> 8, (a & 0xFF) >> 1) for a, _, _ in e.get('batch', ())] if e['k'] == 'cmdq' else []):
            known[a] = w.riu_rd16(*a)


def collect(w, name, ret, ev, known):
    """A step's writes to mop's registers as the device is left by them: on the RIU, each register's value after the
    step and the bits that moved, a register left as it was dropped; in CMDQ batches, each run of entries with no call
    between them as the image it leaves, register by register in address order, with the calls between the runs."""
    riu, seq, run = {}, [], {}

    def end_run():
        seq.extend(f'{a >> 8:04X}:{(a & 0xFF) >> 1:02X}=' + image(x) for a, x in sorted(run.items()))
        run.clear()

    for e in ev:
        if e['k'] == 'w':
            bank, reg = int(e['reg'][:4], 16), int(e['reg'][5:], 16)
            mask = (0xFF << 8 * e['byte']) if e['size'] == 1 else 0xFFFF
            if mine(bank, reg, mask):
                riu.setdefault(e['reg'], []).append((e['val'] << 8 * e['byte'] if e['size'] == 1 else e['val'], mask))
        elif e['k'] == 'cmdq' and 'batch' in e:
            for a, v, m in e['batch']:
                if mine(a >> 8, (a & 0xFF) >> 1, m):
                    run.setdefault(a, []).append((v, m))
        elif e['k'] == 'cmdq' and e['slot'] != 'check_avail':
            end_run()
            seq.append(f"{e['slot']}{[hex(x) for x in e.get('args', [])]}")
    end_run()
    while seq and not re.match(r'[0-9A-F]{4}:', seq[-1]):
        seq.pop()
    while seq and not re.match(r'[0-9A-F]{4}:', seq[0]):
        seq.pop(0)
    regs = {}
    for r, x in riu.items():
        bank, reg = int(r[:4], 16), int(r[5:], 16)
        before = known.get((bank, reg))
        left = image(x, before)
        if before is None or left != f'{before:04x}/ffff':
            regs[r] = left
    refresh(w, known, ev)
    prints = [p for p in (re.sub(r'^\x01[0-7]|\x1b\[[0-9;]*m', '', e['text']).strip() for e in ev if e['k'] == 'print')
              if p.startswith(OUR_PRINT) or any(k in p for k in MOP_PRINTS) and not p.lstrip('\x01234567').startswith(CORE_PRINTS)]
    every = {x for x in every_write(w, ev) if not (x[0] == 'w' and mine(int(x[1][:4], 16), int(x[1][5:], 16),
                                                                         0xFF << 8 * x[2] if x[3] == 1 else 0xFFFF)
                                                  or x[0] == 'b' and mine(x[1] >> 8, (x[1] & 0xFF) >> 1, x[3]))}
    return {'name': name, 'ret': ret, 'regs': regs, 'seq': seq, 'every': every, 'prints': prints,
            'all_prints': [e['text'].strip() for e in ev if e['k'] == 'print']}


def window_register(layer, port, reg):
    if layer % 2:
        return ((0x1173 + 5 * (layer // 2)) << 8) | ((0x20 + reg) << 1)
    return ((0x1171 + 5 * (layer // 2) + port // 8) << 8) | ((0x10 * (port % 8) + reg) << 1)


def engine_register(layer, reg):
    return ((0x1174 + 5 * (layer // 2)) << 8) | ((reg + 0x20 * (layer % 2)) << 1)


def rewrite_writes(events, map_addr):
    for event in events:
        if event['k'] == 'w':
            bank, reg = (int(x, 16) for x in event['reg'].split(':'))
            addr = map_addr((bank << 8) | (reg << 1))
            if addr is not None:
                yield {**event, 'reg': f'{addr >> 8:04X}:{(addr & 0xFF) >> 1:02X}'}
        elif 'batch' in event:
            batch = [(new, val, mask) for addr, val, mask in event['batch'] if (new := map_addr(addr)) is not None]
            yield {**event, 'batch': batch}
        else:
            yield event


def rotating_flip_writes(events, layer, port, rotating):
    # The vendor trace supplies the IMI values. Its write targets must follow the rotated window of each layer.
    routes = {}
    for other in range(layer + 1, 4):
        for reg in (2, 3, 4, 5):
            routes[window_register(other, port, reg)] = (
                window_register(other, rotating[other], reg) if other in rotating else None)
        if other not in rotating:
            routes.update((engine_register(other, reg), None) for reg in (0x17, 0x18, 0x27, 0x28))
    return list(rewrite_writes(events, lambda addr: routes.get(addr, addr)))


def opened_mops_writes(events, layer):
    # The vendor opens the MOPS window with a 0 x 0 source, written as 0 - 1; ours as the MOPG's, 1 x 1.
    size = {window_register(layer, 0, r) for r in (0xB, 0xC)}
    for e in events:
        if e['k'] == 'w' and int(e['reg'][:4], 16) << 8 | int(e['reg'][5:], 16) << 1 in size:
            yield {**e, 'val': e['val'] & ~(0x1FFF >> 8 * e['byte'] if e['size'] == 1 else 0x1FFF)}
        elif 'batch' in e:
            yield {**e, 'batch': [(a, v & ~0x1FFF if a in size else v, m) for a, v, m in e['batch']]}
        else:
            yield e


def rotation_geometry(layer, port):
    return ({window_register(layer, port, r) for r in (1, 0xA, 0xB, 0xC, 0xD, 0xE)}
            | {engine_register(layer, r) for r in (0x11, 0x21, *range(0x2A, 0x30))})


def rotated_crop_writes(events, crop_events, geometry, cmdq):
    # Replace the vendor's initial geometry by its writes from reapplying the accepted crop.
    def addr_of(event):
        bank, reg = (int(x, 16) for x in event['reg'].split(':'))
        return (bank << 8) | (reg << 1)

    expected, inserted = [], False
    if cmdq:
        crop_batch = [entry for event in crop_events for entry in event.get('batch', ()) if entry[0] in geometry]
        for event in events:
            if 'batch' not in event:
                expected.append(event)
                continue
            batch = []
            for entry in event['batch']:
                if entry[0] not in geometry:
                    batch.append(entry)
                elif not inserted:
                    batch.extend(crop_batch)
                    inserted = True
            expected.append({**event, 'batch': batch})
    else:
        crop_writes = [e for e in crop_events if e['k'] == 'w' and addr_of(e) in geometry]
        for event in events:
            if event['k'] != 'w' or addr_of(event) not in geometry:
                expected.append(event)
            elif not inserted:
                expected.extend(crop_writes)
                inserted = True
    assert inserted, 'vendor rotate did not write geometry'
    return expected


def run(side, cmdq, decided=True):
    w = side.w
    res = []
    known = {(b, r): w.riu_rd16(b, r) for b in range(0x1170, 0x117A) for r in range(0x80)}
    h, crops, rotating = {}, {}, {}
    previous = None
    for name, fn, args, kind in scenario(side, h, cmdq):
        args = [a() if callable(a) else a for a in args]
        ret, events = w.step(name, fn, args)
        if kind:
            h[kind[0] + '.'.join(str(k) for k in kind[1:])] = w.u32(out_arg(fn, args))
        target = re.match(r'port([0-3])\.(\d+) ', name)
        if decided and not side.ours and target:
            layer, port = map(int, target.groups())
            if layer % 2 and (fn == 'MHAL_DISP_InputPortCreateInstance' or name.endswith(' create, flushed')):
                events = list(opened_mops_writes(events, layer))
                for r in (0xB, 0xC):        # the vendor's world as ours leaves it
                    a = window_register(layer, 0, r)
                    w.riu_wr16(a >> 8, (a & 0xFF) >> 1, w.riu_rd16(a >> 8, (a & 0xFF) >> 1) & ~0x1FFF)
            if fn == 'MHAL_DISP_InputPortSetCropAttr' and ret == 1:
                crops[layer, port] = args[1]
            if fn == 'MHAL_DISP_InputPortSetAttr' and ret == 1:
                old = crops.get((layer, port))
                origin = w.ko.read(old, 4) if old else bytes(4)
                crops[layer, port] = w.mem(origin + w.ko.read(args[1] + 8, 4))
            if fn == 'MHAL_DISP_InputPortRotate' and ret == 1:
                if w.u32(args[1]):
                    rotating[layer] = port
                else:
                    rotating.pop(layer, None)
            if name.endswith(', flushed'):
                prev_fn, prev_args, prev_ret, prev_events = previous
                enable_rotation = prev_fn == 'MHAL_DISP_InputPortRotate' and prev_ret == 1 and w.u32(prev_args[1])
                refused_crop = prev_fn == 'MHAL_DISP_InputPortSetCropAttr' and prev_ret == 0
                if enable_rotation or refused_crop:
                    # Use the vendor's crop handler to obtain the writes for the same accepted rectangle.
                    crop_ret, crop = w.step(name, 'MHAL_DISP_InputPortSetCropAttr', [prev_args[0], crops[layer, port]])
                    flush_ret, flush = w.step(name, fn, args)
                    assert (crop_ret, flush_ret) == (1, 1), (name, crop_ret, flush_ret)
                    if enable_rotation:     # a refused crop's replay is the vendor's alone: ours wrote nothing
                        refresh(w, known, crop + flush)
                if enable_rotation:
                    geometry = rotation_geometry(layer, port)
                    if cmdq:
                        events = rotated_crop_writes(events, crop + flush, geometry, cmdq)
                    else:
                        res[-1] = collect(w, res[-1]['name'], prev_ret, rotated_crop_writes(prev_events, crop, geometry, cmdq), dict(before))
                if prev_fn == 'MHAL_DISP_InputPortFlip' and prev_ret == 1 and rotating.get(layer) == port:
                    events = rotating_flip_writes(events, layer, port, rotating)
            elif fn == 'MHAL_DISP_InputPortFlip' and ret == 1 and rotating.get(layer) == port:
                events = rotating_flip_writes(events, layer, port, rotating)
        previous = fn, args, ret, events
        before = dict(known)
        res.append(collect(w, name, ret, events, known))
    return res


def out_arg(fn, args):
    return args[3] if fn == 'MHAL_DISP_InputPortCreateInstance' else args[2]


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('--vendor', default=os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'miservice/modules/4.9.227/mhal.ko'))
    ap.add_argument('--ours', default=os.path.join(REPO, 'kmods/microcam-mhal/mhal.ko'))
    ap.add_argument('-k', help='report only the steps whose name holds this')
    ap.add_argument('-v', action='store_true')
    ap.add_argument('--dump', help="write the vendor's mop writes per step to this file, and compare nothing")
    a = ap.parse_args()
    ok = bad = 0

    def check(cond, what, v=None, o=None):
        nonlocal ok, bad
        ok += bool(cond)
        bad += not cond
        if (not cond or a.v) and (not a.k or a.k in what):
            print(('  ok  ' if cond else 'FAIL  ') + what)
            if not cond and isinstance(v, list) and isinstance(o, list):
                d = list(difflib.unified_diff([str(x) for x in v], [str(x) for x in o], 'vendor', 'ours', n=1,
                                              lineterm=''))[2:]
                print('\n'.join('      ' + x for x in d[:40]))
            elif not cond and v is not None:
                print('      vendor:', str(v)[:1500])
                print('      ours:  ', str(o)[:1500])

    dump = open(a.dump, 'w') if a.dump else None
    for world, reset in WORLDS.items():
        for cmdq in (False, True):
            tag = f'[{world}, {"cmdq" if cmdq else "cpu"}]'
            rv = run(Side(a.vendor, False, reset), cmdq, decided=not dump)
            if dump:
                for v in rv:
                    if v['regs'] or v['seq'] or v['prints'] or v['ret'] not in (1,):
                        dump.write(f"{tag} {v['name']}: ret {v['ret']}\n")
                        for r, l in sorted(v['regs'].items()):
                            dump.write(f"   {r} " + ' '.join(f"{x[2]:04x}" + ('' if x[1] == 2 else f'b{x[0]}')
                                                           for x in l) + '\n')
                        if v['seq']:
                            dump.write('   Q ' + ' '.join(v['seq']) + '\n')
                        for p in v['all_prints']:
                            dump.write(f'   P {p[:160]}\n')
                continue
            ro = run(Side(a.ours, True, reset), cmdq)
            check_imi_base(a.vendor, False, reset, cmdq, check, tag)
            check_imi_base(a.ours, True, reset, cmdq, check, tag)
            check_imi_windows(a.vendor, False, reset, cmdq, check, tag)
            check_imi_windows(a.ours, True, reset, cmdq, check, tag)
            check_rotate_crop(a.vendor, False, reset, cmdq, check, tag)
            check_rotate_crop(a.ours, True, reset, cmdq, check, tag)
            check_refused_crop(a.vendor, False, reset, cmdq, check, tag)
            check_refused_crop(a.ours, True, reset, cmdq, check, tag)
            if (world, cmdq) == ('released', False):
                check_stock_cases(a.vendor, a.ours, check)
            for v, o in zip(rv, ro):
                n = f"{tag} {v['name']}"
                check(v['ret'] == o['ret'], f'{n}: return', v['ret'], o['ret'])
                check(v['regs'] == o['regs'], f'{n}: RIU writes of mop', v['regs'], o['regs'])
                check(v['seq'] == o['seq'], f'{n}: CMDQ entries of mop', v['seq'], o['seq'])
                check(bool(v['prints']) == bool(o['prints']), f'{n}: mop logs', v['prints'], o['prints'])
                extra = o['every'] - v['every']
                check(not extra, f'{n}: ours writes nothing the vendor did not', sorted(v['every'] - o['every'])[:12],
                      sorted(extra)[:12])
    if dump:
        dump.close()
        return 0
    print(f'checks: {ok} passed, {bad} failed')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())

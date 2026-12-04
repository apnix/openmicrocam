#!/usr/bin/env python3
"""The picture part of mhal's DISP, ours against the vendor's, under the emulator on disp_world.py.

The same export calls on the vendor's mhal.ko and on our full mhal.ko (core, regpath, output, mop and picture real;
the entries of irq and dma caught on ours and answered OK), in CPU mode and in CMDQ mode, with colour id 1 (the
default) and 0: both devices' creation (the colour steps), the HDMI, VGA and LCD picture settings over the 0–100
curves and every matrix choice, their getters, the CVBS param, the colour temperature, gamma (on, off, refused), a
device created again, the flip handshake through regpath's real flip after every call. Compared per step: the
return value; the output structure of a getter; the RIU writes to picture's registers (owner map of disp_world.py),
per register in order; the CMDQ batch entries to picture's registers with the CMDQ calls between them, in order; those
of the colour engines and the peaking bands (merged()) as the step and the batch leave them; picture's prints; and that ours writes nothing, in any bank, that the vendor's step did not write. Set-up runs on
both sides; no state is copied.

usage: mhal_disp_picture_compare.py [--vendor KO] [--ours KO] [-k STEP-SUBSTR] [-v]"""
import argparse
import difflib
import os
import re
import struct
import sys

from unicorn import UC_HOOK_CODE
from unicorn.arm_const import UC_ARM_REG_R0, UC_ARM_REG_LR, UC_ARM_REG_PC

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from disp_world import DispWorld, REPO, owners, panel_3840x2160_30, JOIN, every_write, owners_by_map, imaged, merged  # noqa: E402
from mhal_disp_core_compare import Side as CoreSide, part_entries  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

STUBBED = () if JOIN else ('disp_irq_', 'disp_dma_')
PIC_PRINTS = ('Color', 'Gamma', 'Picture', 'Pq', 'PQ', 'Hdmi', 'Vga', 'Lcd', 'Cvbs', 'Csc', 'Mace')
CORE_PRINTS = ('MHAL_DISP_', '_DrvDispIf', 'disp: ')      # the exports' refusal lines, the vendor's and ours: core's
QUERY_PRINTS = ('HalDispIfQuery',)
PQ_BIN = os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'misc', 'PQ.bin')


def mine(bank, reg, mask=0xFFFF):
    """picture's write; in the join every part's but output's and mop's, which every_write compares as the device is
    left"""
    if JOIN:
        return not imaged(bank, reg, mask) or merged(bank, reg)
    return 'picture' in owners(bank, reg, mask)


class Side:
    def __init__(self, ko, ours):
        h = {'strsep': lambda m, a: CoreSide._strsep(self, m, a), 'kstrtouint': lambda m, a: CoreSide._kstrtouint(self, m, a), 'mdrv_padmux_active': lambda m, a: 0,
             'CamOsChipRevision': lambda m, a: 1}
        self.w = DispWorld(ko, extra_handlers=h)
        if ours:
            for name in part_entries():
                if name.startswith(STUBBED) and name in self.w.ko.syms:
                    a = self.w.ko.syms[name] & ~1
                    self.w.u.hook_add(UC_HOOK_CODE, self._answer, begin=a, end=a)

    @staticmethod
    def _answer(u, addr, size, _):
        u.reg_write(UC_ARM_REG_R0, 0)
        u.reg_write(UC_ARM_REG_PC, u.reg_read(UC_ARM_REG_LR))


def csc(m, luma, con, hue, sat):
    return struct.pack('<5I', m, luma, con, hue, sat)


def scenario(s, h, cmdq, color_id, *, accepted_inputs):
    """Yield (step name, export, args, out (pointer, size) or None, kind); the same on both sides."""
    w = s.w
    mem, out = w.mem(bytes(8)), w.mem(bytes(4))
    dev = lambda d: (lambda: h[f'd{d}'])        # noqa: E731

    def flush(d):
        return ('MHAL_DISP_SetRegFlipConfig', [dev(d), w.mem(struct.pack('<BxxxI', 1, w.cmdq[d] if cmdq else 0))])

    def call(name, fn, args, d, res=None):
        yield name, fn, args, res, None
        yield (f'{name}, flushed',) + flush(d) + (None, None)

    yield 'module init', '_DrvDispModuleInit', [], None, None
    yield 'panel table', 'MHAL_DISP_InitPanelConfig', [w.mem(panel_3840x2160_30()), 1], None, None
    for d in (0, 1):
        cfg = w.mem(struct.pack('<I12B', 1 << 1, 0, color_id, *([0] * 10)))
        yield f'dev{d} colour id {color_id}', 'MHAL_DISP_DeviceSetConfig', [d, cfg], None, None
    for rnd in (0, 1):
        for d in (0, 1):
            yield f'dev{d} create ({rnd})', 'MHAL_DISP_DeviceCreateInstance', [mem, d, out], None, ('d', d)
            acc = w.mem(struct.pack('<II', 1 if cmdq else 0, w.cmdq[d] if cmdq else 0))
            yield from call(f'dev{d} access ({rnd})', 'MHAL_DISP_SetRegAccessConfig', [dev(d), acc], d)
            yield from call(f'dev{d} hdmi ({rnd})', 'MHAL_DISP_DeviceAddOutInterface', [dev(d), 1], d)
            yield from call(f'dev{d} timing ({rnd})', 'MHAL_DISP_DeviceSetOutputTiming',
                            [dev(d), 1, w.mem(struct.pack('<II', 0x1C, 0))], d)
            for kind, size in (('Hdmi', 0x18), ('Vga', 0x1C), ('Lcd', 0x18)):
                res = w.mem(bytes(size))
                yield from call(f'dev{d} get {kind} first ({rnd})', f'MHAL_DISP_DeviceGet{kind}Param', [dev(d), res],
                                d, (res, size))
            if rnd:
                break
            values = ((50, 50, 50, 50), (0, 0, 0, 0), (100, 100, 100, 100), (10, 24, 25, 26), (49, 51, 74, 75),
                      (99, 60, 33, 80), (150, 200, 255, 101), (256, 356, 512, 0xffffffff))
            for kind in ('Hdmi', 'Vga', 'Lcd'):
                for m in (0, 3, 4, 1, 2, 5, 6, 7):
                    for k, (l, c, hu, sa) in enumerate(values if m == 4 else values[:2]):
                        for sh in ((0, 50, 100, 37, 180, 256) if m == 4 and k < 2 else (60,)):
                            levels = (l, c, hu, sa)
                            sharpness = sh
                            if accepted_inputs:
                                levels = tuple(min(level, 100) for level in levels)
                                sharpness = min(sh, 100)
                            body = csc(m, *levels) + (struct.pack('<II', 30 + k, sharpness) if kind == 'Vga'
                                                      else struct.pack('<I', sharpness))
                            yield from call(f'dev{d} {kind} m{m} {l}/{c}/{hu}/{sa} sharp {sh}',
                                            f'MHAL_DISP_DeviceSet{kind}Param', [dev(d), w.mem(body)], d)
                    size = 0x1C if kind == 'Vga' else 0x18
                    res = w.mem(bytes(size))
                    yield from call(f'dev{d} get {kind} after m{m}', f'MHAL_DISP_DeviceGet{kind}Param', [dev(d), res],
                                    d, (res, size))
            for en in (1, 0):
                yield from call(f'dev{d} cvbs {en}', 'MHAL_DISP_DeviceSetCvbsParam', [dev(d), w.mem(bytes([en, 0, 0, 0]))],
                                d)
            for ct in ((0, 0, 0, 0x80, 0x80, 0x80), (1, 2, 3, 0x40, 0x90, 0xFF), (0, 0, 0, 0x180, 0, 0x7F)):
                yield from call(f'dev{d} colour temp {ct}', 'MHAL_DISP_DeviceSetColorTempeture',
                                [dev(d), w.mem(struct.pack('<6H', *ct))], d)
            ramp = [w.mem(bytes((i * 7 + c * 40) & 0xFF for i in range(64))) for c in range(3)]
            for en, n in ((1, 33), (0, 33), (1, 32), (0, 32), (0, 40), (1, 33)):
                # The vendor rejects invalid counts with enable set. Use that path in the reference run.
                g = w.mem(struct.pack('<BxHIII', 1 if accepted_inputs and n != 33 else en, n, *ramp))
                yield from call(f'dev{d} gamma {en} n {n}', 'MHAL_DISP_DeviceSetGammaParam', [dev(d), g], d)
            # the engines keep their inputs over a device's destruction: the colour temperature's gains stay
            yield f'dev{d} destroy before bin', 'MHAL_DISP_DeviceDestroyInstance', [dev(d)], None, None
            yield f'dev{d} create before bin', 'MHAL_DISP_DeviceCreateInstance', [mem, d, out], None, ('d', d)
            yield from call(f'dev{d} access before bin', 'MHAL_DISP_SetRegAccessConfig', [dev(d), acc], d)
            yield from call(f'dev{d} Hdmi after create before bin', 'MHAL_DISP_DeviceSetHdmiParam',
                            [dev(d), w.mem(csc(4, 50, 60, 40, 70) + struct.pack('<I', 50))], d)
        if not rnd:
            yield from pq_steps(w, dev, call, flush)
            for d in (1, 0):
                yield f'dev{d} destroy', 'MHAL_DISP_DeviceDestroyInstance', [dev(d)], None, None
    # device 1 is not created again: its handle would be the vendor's freed memory, whose answer is what lies there
    yield 'dev0 destroy again', 'MHAL_DISP_DeviceDestroyInstance', [dev(0)], None, None
    yield 'module exit', '_DrvDispModuleDeInit', [], None, None


def pq_steps(w, dev, call, flush):
    """The PQ bin (§13): flags 1–4 on a device and without one, their refusals, the source each output timing picks,
    the manual load type, the user's picture over the bin's curves, the `pq` attribute."""
    img = open(PQ_BIN, 'rb').read()
    lut = img.find(b'SRCLUT') + 16
    two_panels = img[:lut] + struct.pack('<H', 2) + img[lut + 2:]
    nul = lambda: 0                                     # noqa: E731

    def pq(flags, data=None, size=None):
        n = len(data) if size is None else size
        return w.mem(struct.pack('<III', flags, n, w.mem(data) if data is not None else 0))

    def word(v):
        return struct.pack('<I', v)

    def set_pq(name, d, c, flush_dev=0):
        yield from call(f'pq {name}', 'MHAL_DISP_DeviceSetPqConfig', [dev(d) if d is not None else nul, c],
                        flush_dev if d is None else d)

    def timing(name, d, tid=0x1C, sync=0):
        yield from call(f'pq {name}', 'MHAL_DISP_DeviceSetOutputTiming', [dev(d), 1, w.mem(struct.pack('<II', tid,
                                                                                                         sync))], d)
    yield from timing('dev0 timing before bin', 0)
    yield from set_pq('NULL load size 0', None, pq(1, img, 0))
    yield from set_pq('NULL load no data', None, pq(1, None, len(img)))
    yield from set_pq('NULL load two panels', None, pq(1, two_panels))
    yield from set_pq('NULL load', None, pq(1, img))
    yield from set_pq('dev0 process after load', 0, pq(3, word(1)))
    yield from timing('dev0 timing after bin', 0)
    yield from timing('dev1 timing after bin', 1)
    yield from timing('dev0 timing 720p60', 0, 8)
    # hue 12 on the bin's hue curve (30, 10, 50, …) is 20: the sine table's entry that differs from a rounded sine
    for vals in ((10, 24, 25, 26), (75, 80, 90, 100), (50, 50, 12, 50), (50, 50, 50, 50)):
        yield from call(f'pq dev0 Hdmi m4 {vals}', 'MHAL_DISP_DeviceSetHdmiParam',
                        [dev(0), w.mem(csc(4, *vals) + struct.pack('<I', 70))], 0)
    yield from set_pq('NULL source 20', None, pq(2, word(20)))
    yield from set_pq('dev1 process', 1, pq(3, word(1)))
    yield from set_pq('dev0 source 6 panel 1', 0, pq(2, word(6 | 1 << 16)))
    yield from set_pq('dev0 process', 0, pq(3, word(1)))
    yield from set_pq('dev1 source 25 panel 0', 1, pq(2, word(25)))
    yield from set_pq('dev1 process 25', 1, pq(3, word(1)))
    yield from set_pq('dev1 source 40 panel 0', 1, pq(2, word(40)))     # past the bin's 30 sources: no table
    yield from set_pq('dev1 process 40', 1, pq(3, word(1)))
    for name, d, c in (('source size 8', 0, pq(2, word(5) + word(0))), ('source no data', 0, pq(2, None, 4)),
                       ('process size 8', 0, pq(3, word(1) + word(0))), ('process 0', 0, pq(3, word(0))),
                       ('load type size 8', 0, pq(4, word(1) + word(0))), ('flag 5', 0, pq(5, word(1))),
                       ('flag 0', 0, pq(0, word(1))), ('NULL process', None, pq(3, word(1))),
                       ('NULL flag 5', None, pq(5, word(1)))):
        yield from set_pq(name, d, c)
    yield from set_pq('dev0 manual', 0, pq(4, word(1)))
    yield from set_pq('dev0 source 21 manual', 0, pq(2, word(21)))
    yield from timing('dev0 timing manual', 0)
    yield from timing('dev1 timing manual', 1)
    yield from set_pq('NULL auto', None, pq(4, word(0)))
    yield from timing('dev0 timing auto', 0)
    yield from set_pq('dev0 load again', 0, pq(1, img))
    yield from timing('dev0 timing after load again', 0)
    yield 'pq attribute show', 'sysfs', ['pq'], None, None
    # a file and a flag: the entry's refusal, then the flag's action as stock (LOAD restarts the bin held, an unknown
    # flag is refused again); stock's word for PROCESS and LOAD_TYPE is its stack with no file read, ours none.
    # 'pq.txt 1c' with no newline: the last character goes, as stock, so the flag is 1
    for txt in ('1', '0 1 2', 'load x', 'pq.txt 1\n', 'pq.txt 2\n', 'pq.txt 3\n', 'pq.txt 4\n', 'pq.txt 1c\n', 'pq.txt 1c', 'pq.txt 112233\n'):
        yield f'pq attribute store {txt!r}', 'sysfs', ['pq', txt], None, None
        yield f'pq attribute show after {txt!r}', 'sysfs', ['pq'], None, None


def run(side, cmdq, color_id, *, accepted_inputs=False):
    w = side.w
    res = []
    h = {}
    for name, fn, args, outp, kind in scenario(side, h, cmdq, color_id, accepted_inputs=accepted_inputs):
        w.cur_step = name
        args = [a() if callable(a) else a for a in args]
        n0 = len(w.events)
        if fn == 'sysfs':
            ret = w.sysfs(*args)
        else:
            ret, _ = w.step(name, fn, args)
        if kind:
            h[kind[0] + str(kind[1])] = w.u32(args[2])
        ev = w.events[n0:]
        regs, seq, allw, left = {}, [], [], {}
        for e in ev:
            if e['k'] == 'w':
                bank, reg = int(e['reg'][:4], 16), int(e['reg'][5:], 16)
                mask = (0xFF << 8 * e['byte']) if e['size'] == 1 else 0xFFFF
                if merged(bank, reg):               # as the step leaves the register: its bytes written
                    b = left.setdefault(e['reg'], [None, None])
                    if e['size'] == 1:
                        b[e['byte']] = e['val'] & 0xFF
                    else:
                        b[:] = [e['val'] & 0xFF, e['val'] >> 8]
                    continue
                if not imaged(bank, reg, mask):     # output's and mop's: as every_write leaves them
                    allw.append((e['reg'], e['byte'], e['size'], e['val']))
                if mine(bank, reg, mask):
                    regs.setdefault(e['reg'], []).append((e['byte'], e['size'], e['val']))
            elif e['k'] == 'cmdq' and 'batch' in e:
                image, at = {}, None
                for a, v, m in e['batch']:
                    if merged(a >> 8, (a & 0xFF) >> 1):     # merged per register, in address order where the first stood
                        was, wm = image.get(a, (0, 0))
                        image[a] = (was & ~m | v & m, wm | m)
                        at = len(seq) if at is None else at
                    elif mine(a >> 8, (a & 0xFF) >> 1, m):
                        seq.append(f'{a >> 8:04X}:{(a & 0xFF) >> 1:02X}={v:04x}/{m:04x}')
                if image:
                    seq[at:at] = [f'{a >> 8:04X}:{(a & 0xFF) >> 1:02X}={v:04x}/{m:04x}' for a, (v, m) in sorted(image.items())]
            elif e['k'] == 'cmdq' and e['slot'] != 'check_avail':
                seq.append(f"{e['slot']}{[hex(x) for x in e.get('args', [])]}")
        while seq and not re.match(r'[0-9A-F]{4}:', seq[-1]):
            seq.pop()
        while seq and not re.match(r'[0-9A-F]{4}:', seq[0]):
            seq.pop(0)
        regs.update((r, [('left', b)]) for r, b in left.items())
        texts = [e['text'] for e in ev if e['k'] == 'print']
        if name.startswith('pq '):           # the PQ path's every print, its colours and line ends too; addresses
            texts = [re.sub(r'(pData=|not correct:|BinStartaDDR ID0=)[0-9a-f]+', r'\1<addr>', t) for t in texts]
            if name.startswith('pq attribute store'):   # decided: ours opens no file, its text is
                texts = [t for t in texts if 'Open File Fail' not in t]     # never used; stock's open fails here
            prints = [t for t in texts
                      if not re.sub(r'^\x01.|\x1b\[[0-9;]*m', '', t).startswith(CORE_PRINTS + QUERY_PRINTS)]
        else:
            prints = [p for p in (re.sub(r'\x1b\[[0-9;]*m', '', t).strip() for t in texts)
                      if any(k in p for k in PIC_PRINTS) and not p.lstrip('\x01234567').startswith(CORE_PRINTS)]
        got = w.ko.read(outp[0], outp[1]).hex() if outp else None
        res.append({'name': name, 'ret': ret, 'allw': allw, 'regs': regs, 'seq': seq, 'every': every_write(w, ev), 'prints': prints, 'out': got})
    return res


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('--vendor', default=os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'miservice/modules/4.9.227/mhal.ko'))
    ap.add_argument('--ours', default=os.path.join(REPO, 'kmods/microcam-mhal/mhal.ko'))
    ap.add_argument('-k', help='report only the steps whose name holds this')
    ap.add_argument('-v', action='store_true')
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
            elif not cond and isinstance(v, dict) and isinstance(o, dict):
                for r in sorted(set(v) | set(o)):
                    if v.get(r) != o.get(r):
                        print(f'      {r}: vendor {v.get(r)}, ours {o.get(r)}')
            elif not cond and v is not None:
                print('      vendor:', str(v)[:1500])
                print('      ours:  ', str(o)[:1500])

    for color_id in (1, 0):
        for cmdq in (False, True):
            tag = f'[colour id {color_id}, {"cmdq" if cmdq else "cpu"}]'
            rv = run(Side(a.vendor, False), cmdq, color_id)
            ro = run(Side(a.ours, True), cmdq, color_id)
            # Replay the vendor's full sequence with in-range inputs. RIU read-modify-write operations in later
            # steps carry the previous settings, so a reference from an earlier step would have different state.
            rr = run(Side(a.vendor, False), cmdq, color_id, accepted_inputs=True)
            for v, o, ref in zip(rv, ro, rr, strict=True):
                n = f"{tag} {v['name']}"
                bad_gamma = re.fullmatch(r'dev[01] gamma 0 n (32|40)(, flushed)?', v['name'])
                if bad_gamma and not bad_gamma[2]:
                    check((v['ret'], o['ret']) == (1, 0), f'{n}: vendor accepts, ours refuses', v['ret'], o['ret'])
                else:
                    check(v['ret'] == o['ret'], f'{n}: return', v['ret'], o['ret'])
                if bad_gamma and bool(bad_gamma[2]) == cmdq:
                    check(bool(v['seq'] if cmdq else v['regs']), f'{n}: vendor submits the invalid table')
                over_range = 'dev0 Hdmi m4 150/200/255/101 sharp 60'
                if v['name'] == over_range + (', flushed' if cmdq else ''):
                    field = 'seq' if cmdq else 'regs'
                    check(v[field] != ref[field], f'{n}: vendor goes past the curve endpoint', v[field], ref[field])
                if v['out'] is not None:
                    check(v['out'] == o['out'], f'{n}: output', v['out'], o['out'])
                check(ref['regs'] == o['regs'], f'{n}: RIU writes of picture', ref['regs'], o['regs'])
                if v['name'].startswith('pq '):     # the bin's rows reach other parts' banks: every write, in order
                    check(ref['allw'] == o['allw'], f"{n}: every RIU write but output's, in order", ref['allw'], o['allw'])
                check(ref['seq'] == o['seq'], f'{n}: CMDQ entries of picture', ref['seq'], o['seq'])
                check(ref['prints'] == o['prints'], f'{n}: prints', ref['prints'], o['prints'])
                extra = o['every'] - ref['every']
                check(not extra, f'{n}: ours writes nothing outside the reference', sorted(ref['every'] - o['every'])[:12],
                      sorted(extra)[:12])
    print(f'checks: {ok} passed, {bad} failed')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())

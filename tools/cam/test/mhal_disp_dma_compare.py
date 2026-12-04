#!/usr/bin/env python3
"""The dma part of mhal's DISP, ours against the vendor's, under the emulator on disp_world.py.

The same calls on the vendor's mhal.ko and on our full mhal.ko (every part real): the DMA exports — create, bind both
ways, attr, buffer attr, the DMA's register flip, unbind, destroy — and DeviceAttach / DeviceDetach, five times: the
DMA's channel in CPU mode with the attr and buffer inputs swept (output pixel format, input tap, output access and
mode, compression, sizes, ring geometry, enable), in CMDQ mode with each step's batch sent through the DMA's flip, and
a vendor DMA other than 0 (no channel: its settings go into the devices' batches, flipped after each step).
OpenMicroCam refuses that DMA at creation. Device 1 has
the CVBS interface in the CMDQ run, for the HDMI → CVBS mirror, and once more with an HDMI + VGA source, also for DMA 1. Compared per
step: the return value; the writes as the device is left by them between its barriers (a CMDQ call, the frame write's
enable): each RIU register's value and the bits that pulsed, a CMDQ batch run as the image it leaves, the calls in
order; the dma part's prints (a refusal of ours is its own one line). The scene's set-up (devices, interfaces, timings, access modes) runs on both sides and is compared by its return
only: its writes are the other parts' tests'. No state is copied.

usage: mhal_disp_dma_compare.py [--vendor KO] [--ours KO] [-k STEP-SUBSTR] [-v]"""
import argparse
import difflib
import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from disp_world import DispWorld, REPO, panel_3840x2160_30, JOIN  # noqa: E402
from mhal_disp_core_compare import Side as CoreSide  # noqa: E402
from mhal_disp_mop_compare import changes  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

# core's refusal lines (the vendor's, and ours by OUR_PRINT) are the core test's
OTHER_PRINTS = ('MHAL_DISP_', '_DrvDispIf', 'DrvDispIf', 'HalDispIfQuery', '_DrvDispCtx', '_HalDispIfGetInfoDmaBind 3188', 'disp: ', 'Acess Mode', 'Bank:', '_HalDispUtility', 'HalDispUtility')
RP_PRINT = 'disp: regpath: '     # regpath's refusal lines (its trace is debug-level): a DMA without a channel
DMA_PRINT = 'disp: dma: '        # ours: the dma part's refusal, one own line
FRAME_WRITE = '1158:01'          # bit 15 on: the DMA writes frames with the registers set before it
SETUP = re.compile(r'^(module init|panel table|dev\d (create|access|intf|timing))')


def world(ko):
    return DispWorld(ko, extra_handlers={'strsep': CoreSide._strsep, 'kstrtouint': CoreSide._kstrtouint,
                                         'mdrv_padmux_active': lambda m, a: 0, 'CamOsChipRevision': lambda m, a: 1})


def attr(it=0, ipf=11, ic=0, iw=1920, ih=1080, oa=0, om=0, opf=11, oc=0, ow=720, oh=576):
    return struct.pack('<IIIHHIIIIHH', it, ipf, ic, iw, ih, oa, om, opf, oc, ow, oh)


def buf(en=1, phy=(0x22000000, 0x22065400, 0x23000000), stride=(720, 720, 0), rh=64, rs=8, fi=3):
    return struct.pack('<B7x3Q3IHHH6x', en, *phy, *stride, rh, rs, fi)


def scenario(w, run, ours):
    """Yield (name, export, args); args may be callables read at the step. run: 'cpu', 'cmdq', 'vga' (cmdq with an
    HDMI + VGA source), 'dma1' or 'dma1vga' (DMA 1 on the HDMI + VGA → CVBS scene)."""
    mem, out = w.mem(bytes(8)), w.mem(bytes(4))
    h = {}
    get = lambda k: (lambda: h[k])          # noqa: E731
    p1080 = bytearray(panel_3840x2160_30())
    struct.pack_into('<I', p1080, 0x68, 0x0C)
    yield 'module init', '_DrvDispModuleInit', []
    yield 'panel table', 'MHAL_DISP_InitPanelConfig', [w.mem(bytes(p1080) + panel_3840x2160_30()), 2]
    for d in (0, 1):
        yield f'dev{d} create', 'MHAL_DISP_DeviceCreateInstance', [mem, d, out]
        h[d] = w.u32(out)
        yield f'dev{d} access', 'MHAL_DISP_SetRegAccessConfig', [get(d), w.mem(struct.pack('<II', 1, w.cmdq[d]))]
    yield 'dev0 intf', 'MHAL_DISP_DeviceAddOutInterface', [get(0), 5 if run.endswith('vga') else 1]
    yield 'dev0 timing', 'MHAL_DISP_DeviceSetOutputTiming', [get(0), 1, w.mem(struct.pack('<II', 0x0C, 0))]
    if run != 'cpu' and run != 'dma1':
        yield 'dev1 intf', 'MHAL_DISP_DeviceAddOutInterface', [get(1), 2]
    dma_id = int(run.startswith('dma1'))
    w.ko.write(out, bytes(4))
    yield 'dma create', 'MHAL_DISP_DmaCreateInstance', [mem, dma_id, out]
    if ours and dma_id:
        yield 'dma create output', ('read', lambda: w.u32(out)), []
        yield 'dma recreate', 'MHAL_DISP_DmaCreateInstance', [mem, 0, out]
        return
    h['dma'] = w.u32(out)
    dma = get('dma')
    flip = w.mem(struct.pack('<BxxxI', 1, w.cmdq[2]))
    dev_flip = {d: w.mem(struct.pack('<BxxxI', 1, w.cmdq[d])) for d in (0, 1)}
    if run == 'cpu':
        yield 'dma access', 'MHAL_DISP_SetRegAccessConfig', [dma, w.mem(struct.pack('<II', 0, 0))]
    if run.startswith('dma1'):
        yield 'dma access cmdq', 'MHAL_DISP_SetRegAccessConfig', [dma, w.mem(struct.pack('<II', 1, w.cmdq[2]))]

    def call(name, fn, args):
        yield name, fn, args
        if run in ('cmdq', 'vga'):
            yield f'{name}: flip', 'MHAL_DISP_SetRegFlipConfig', [dma, flip]
        if run.startswith('dma1'):   # no channel of its own: its settings went into the devices' batches
            for d in (0, 1):
                yield f'{name}: dev{d} flip', 'MHAL_DISP_SetRegFlipConfig', [get(d), dev_flip[d]]

    for src, dst in ((0, 1), (1, 0)):
        bind = w.mem(struct.pack('<II', 0, 0))
        yield f'fill {src}->{dst}', ('fill', lambda b=bind, s_=src, d_=dst: w.ko.write(b, struct.pack('<II', h[s_], h[d_]))), []
        yield from call(f'bind {src}->{dst}', 'MHAL_DISP_DmaBind', [dma, bind])
        yield from call(f'{src}->{dst} attr', 'MHAL_DISP_DmaSetAttr', [dma, w.mem(attr())])
        yield from call(f'{src}->{dst} buffer', 'MHAL_DISP_DmaSetBufferAttr', [dma, w.mem(buf())])
        if run == 'cpu':
            for opf in range(0, 24):
                yield f'{src}->{dst} attr out pixfmt {opf}', 'MHAL_DISP_DmaSetAttr', [dma, w.mem(attr(opf=opf))]
            for kw in ({'it': 1}, {'it': 2}, {'oa': 1}, {'oa': 2}, {'om': 1}, {'om': 2}, {'om': 3}, {'oc': 1},
                       {'ic': 2}, {'ipf': 0}, {'iw': 720, 'ih': 576}, {'iw': 640, 'ih': 480, 'ow': 1280, 'oh': 960},
                       {'iw': 3840, 'ih': 2160}, {'iw': 720}, {'ih': 576}, {'iw': 0, 'ih': 0},
                       {'om': 1, 'oa': 1}, {'om': 2, 'oa': 0}, {'om': 1, 'it': 1, 'ow': 1920, 'oh': 1080},
                       {'om': 1, 'opf': 0}, {'om': 1, 'opf': 13}):     # the CVBS reader's second field, 4:2:0 or not
                tag = ' '.join(f'{k}={v}' for k, v in kw.items())
                yield f'{src}->{dst} attr {tag}', 'MHAL_DISP_DmaSetAttr', [dma, w.mem(attr(**kw))]
                for bkw in ({}, {'en': 0}, {'fi': 0}, {'fi': 1}, {'fi': 5}, {'fi': 7}, {'rh': 32, 'rs': 0},
                            {'stride': (1921, 722, 5), 'phy': (0x22000001, 0x2206540F, 0x123456789)},
                            {'rh': 33, 'rs': 3}, {'rh': 0}):    # the ring's ends: an odd height, none
                    btag = ' '.join(f'{k}={v}' for k, v in bkw.items()) or 'default'
                    yield (f'{src}->{dst} attr {tag}, buffer {btag}', 'MHAL_DISP_DmaSetBufferAttr',
                           [dma, w.mem(buf(**bkw))])
        else:
            yield from call(f'{src}->{dst} attr ring', 'MHAL_DISP_DmaSetAttr', [dma, w.mem(attr(om=1))])
            yield from call(f'{src}->{dst} buffer ring', 'MHAL_DISP_DmaSetBufferAttr', [dma, w.mem(buf())])
        yield f'{src}->{dst} regflip', 'MHAL_DISP_SetRegFlipConfig', [dma, flip]
        yield f'{src}->{dst} waitdone', 'MHAL_DISP_SetRegWaitDoneConfig', [dma, w.mem(struct.pack('<II', 0, w.cmdq[2]))]
        yield f'{src}->{dst} attach', 'MHAL_DISP_DeviceAttach', [get(src), get(dst)]
        yield f'{src}->{dst} detach', 'MHAL_DISP_DeviceDetach', [get(src), get(dst)]
        yield from call(f'unbind {src}->{dst}', 'MHAL_DISP_DmaUnBind', [dma, bind])
        yield f'{src}->{dst} buffer unbound', 'MHAL_DISP_DmaSetBufferAttr', [dma, w.mem(buf())]
    yield 'dma destroy', 'MHAL_DISP_DmaDestoryInstance', [dma]
    yield 'dma recreate', 'MHAL_DISP_DmaCreateInstance', [mem, 0, out]


def left(writes, before=None):
    """A register's run as the device is left by it: its value and known bits, and the bits that pulsed (moved more
    than once); a bit that only moved from its old value to its new one is the value."""
    v, m, moved = changes(([(before, 0xFFFF)] if before is not None else []) + writes)
    pulses = tuple(b for b, n in moved if n > 1)
    return v, m, f'{v:04x}/{m:04x}' + (f' pulsed {pulses}' if pulses else '')


def collect(w, ev, known):
    """A step's events as the device sees them, cut at its barriers: a CMDQ call other than a batch, and the frame
    write turned on (1158:01 bit 15 from 0 to 1). Between two barriers, each RIU register's value after the run and its
    pulsed bits (a register left as it was is dropped), and the CMDQ entries as the image they leave, register by
    register in address order."""
    seq, riu, run, now = [], {}, {}, {}

    def cut():
        for r in sorted(riu):
            key = (int(r[:4], 16), int(r[5:], 16))
            before = known.get(key)
            v, m, text = left(riu[r], before)
            if before is None or text != f'{before:04x}/ffff':
                seq.append(f'riu {r}=' + text)
            known[key] = v if m == 0xFFFF else None
        seq.extend(f'cmdq {a >> 8:04X}:{(a & 0xFF) >> 1:02X}=' + left(x)[2] for a, x in sorted(run.items()))
        riu.clear()
        run.clear()

    def frame_write_on(key, val, mask):
        was = now.get(key, known.get((key >> 8, (key & 0xFF) >> 1)) or 0)
        now[key] = was & ~mask | val & mask
        return key == 0x115802 and now[key] & ~was & 0x8000

    for e in ev:
        if e['k'] == 'w':
            val, mask = (e['val'] << 8 * e['byte'], 0xFF << 8 * e['byte']) if e['size'] == 1 else (e['val'], 0xFFFF)
            riu.setdefault(e['reg'], []).append((val, mask))
            if frame_write_on(int(e['reg'][:4], 16) << 8 | int(e['reg'][5:], 16) << 1, val, mask):
                cut()
        elif e['k'] == 'cmdq' and 'batch' in e:
            for a, v, m in e['batch']:
                run.setdefault(a, []).append((v, m))
                if frame_write_on(a, v, m):
                    cut()
        elif e['k'] == 'cmdq' and e['slot'] != 'check_avail':     # the room a batch asks for follows its length
            cut()
            seq.append(f"{e['slot']} {e['ch']} {e.get('args')}")
        elif e['k'] in ('irq_ctl', 'irq_req'):
            cut()
            seq.append(str({k: x for k, x in e.items() if k not in ('step', 'lr', 't')}))
    cut()
    for e in ev:        # the next step's "before": the registers as they are now
        for key in ([(int(e['reg'][:4], 16), int(e['reg'][5:], 16))] if e['k'] == 'w' else
                    [(a >> 8, (a & 0xFF) >> 1) for a, _, _ in e.get('batch', ())] if e['k'] == 'cmdq' else []):
            known[key] = w.riu_rd16(*key)
    return seq


def run(ko, mode, *, ours=False):
    w = world(ko)
    res, known = [], {}
    for name, what, args in scenario(w, mode, ours):
        if isinstance(what, tuple):
            ret = what[1]()
            if what[0] == 'read':
                res.append({'name': name, 'ret': ret, 'ev': [], 'prints': []})
            continue
        args = [a() if callable(a) else a for a in args]
        n0 = len(w.events)
        ret, _ = w.step(name, what, args)
        ev = w.events[n0:]
        prints = [p for p in (re.sub(r'\x1b\[[0-9;]*m', '', e['text']).strip() for e in ev if e['k'] == 'print')
                  if p and (p.lstrip('\x01234567').startswith((RP_PRINT, DMA_PRINT)) and not p.startswith('\x017')
                            or not p.lstrip('\x01234567').startswith(OTHER_PRINTS))]
        res.append({'name': name, 'ret': ret, 'ev': collect(w, ev, known), 'prints': prints})
    return res


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('--vendor', default=os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'miservice/modules/4.9.227/mhal.ko'))
    ap.add_argument('--ours', default=os.path.join(REPO, 'kmods/microcam-mhal/mhal.ko'))
    ap.add_argument('-k', help='report only the steps whose name holds this')
    ap.add_argument('-v', action='store_true')
    a = ap.parse_args()
    ok = bad = 0

    def check(cond, what, v, o):
        nonlocal ok, bad
        ok += bool(cond)
        bad += not cond
        if (not cond or a.v) and (not a.k or a.k in what):
            print(('  ok  ' if cond else 'FAIL  ') + what)
            if not cond and isinstance(v, list):
                d = list(difflib.unified_diff([str(x) for x in v], [str(x) for x in o], 'vendor', 'ours', n=1,
                                              lineterm=''))[2:]
                print('\n'.join('      ' + x for x in d[:30]))
            elif not cond:
                print('      vendor:', str(v)[:400])
                print('      ours:  ', str(o)[:400])

    for mode in ('cpu', 'cmdq', 'vga', 'dma1', 'dma1vga'):
        rv, ro = run(a.vendor, mode), run(a.ours, mode, ours=True)
        if mode.startswith('dma1'):
            cut = next(i for i, r in enumerate(rv) if r['name'] == 'dma create')
            v, o = rv[cut], ro[cut]
            check((v['ret'], o['ret'], v['ev'], o['ev']) == (1, 0, [], []),
                  f'[{mode}] create DMA without channel', v, o)
            # the vendor's lookup and its caller each log it, ours one own line
            check(len(v['prints']) == 2 and len(o['prints']) == 1 and o['prints'][0].lstrip('\x01234567').startswith(RP_PRINT),
                  f'[{mode}] channel lookup diagnostic', v['prints'], o['prints'])
            for suffix in ('dma access cmdq', '0->1 regflip', '0->1 waitdone'):
                ret = next(r['ret'] for r in rv if r['name'] == suffix)
                check(ret == 0, f'[{mode}] vendor rejects {suffix}', 0, ret)
            expected = [('dma create output', 0), ('dma recreate', 1)]
            actual = [(r['name'], r['ret']) for r in ro[cut + 1:]]
            check(actual == expected, f'[{mode}] output and next DMA create', expected, actual)
            rv, ro = rv[:cut], ro[:cut]
        check(len(rv) == len(ro), f'[{mode}] step count', len(rv), len(ro))
        for v, o in zip(rv, ro):
            n = f"[{mode}] {v['name']}"
            check(v['ret'] == o['ret'], f'{n}: return', v['ret'], o['ret'])
            if SETUP.match(v['name']) and not JOIN:
                continue
            check(v['ev'] == o['ev'], f'{n}: writes as left and CMDQ calls', v['ev'], o['ev'])
            own = o['prints'] and all(p.lstrip('\x01234567').startswith(DMA_PRINT) for p in o['prints'])
            check(v['prints'] == o['prints'] or own and bool(v['prints']), f'{n}: prints', v['prints'], o['prints'])
    print(f'checks: {ok} passed, {bad} failed')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())

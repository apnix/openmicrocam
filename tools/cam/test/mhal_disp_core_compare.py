#!/usr/bin/env python3
"""The core part of mhal's DISP, ours against the vendor's, under the emulator on disp_world.py.

Every export, the getters, the hw counts, DeviceGetInstance, sysfs dbgmg, module init / exit and the 7 DrvDispOs*
run with the same calls on the vendor's mhal.ko and on our full mhal.ko. On ours the other six parts are stood in for:
every disp.h entry of theirs is caught, its call recorded, and it answers with the verdict the vendor's run implies
for that step (OK, or CFGERR where the vendor refused and the refusal is that part's). Compared per step: the return
value, the output bytes, the calls into the caller's {alloc, free} (two distinct recording callbacks; none expected),
the OS imports of the DrvDispOs* exports, the dbgmg text, DbgLevel's mask, whether core logs a refusal (ours in its own
words) and the prints of a dbgmg store; on ours also the part calls against the disp.h §4.3
sequences, and that ours writes no register the vendor's step did not write. Then once more with every query refused
where a part's verdict answers it (the vendor's HalDispIfQuery gives CFGERR without running; ours: the parts answer 1),
compared by the return, the refusal logged, the calls and the writes.
In the join (DISP_JOIN=1, disp_world.py) no part is stood in: the part calls core makes are recorded and run, every
step's writes, CMDQ calls and IRQ requests are compared in full, and the refused pass, which needs stand-ins, is not run.

usage: mhal_disp_core_compare.py [--vendor KO] [--ours KO] [-v]"""
import argparse
import os
import re
import struct
import sys

from unicorn import UC_HOOK_CODE
from unicorn.arm_const import UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_LR, UC_ARM_REG_PC

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from disp_world import DispWorld, REPO, panel_3840x2160_30, TIMING_3840x2160_30, INTF_HDMI, JOIN, comparable, output_image  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

DISP_H = os.path.join(REPO, 'kmods/microcam-mhal/blocks/disp/disp.h')
OS_IMPORTS = ('CamOsThreadCreate', 'CamOsThreadWakeUp', 'CamOsThreadStop', 'CamOsMemAlloc', 'CamOsMemRelease',
              'CamOsMsSleep', 'CamOsGetMonotonicTime', 'CamOsGetTimeOfDay')


def part_entries():
    """The disp.h entries of the six other parts (every one is named disp_* and core defines none of them), each with
    its return type."""
    src = open(DISP_H).read()
    return dict((n, t) for t, n in re.findall(r'^\s*(int|void|bool|u16|ssize_t|struct disp_ch \*)\s*\*?\s*(disp_\w+)\(',
                                               src, re.M))


def core_code(syms):
    """The address ranges of core's functions in a loaded module: the functions core's objects define, by name and
    size, the names no other part defines."""
    from elftools.elf.elffile import ELFFile
    import glob
    funcs = {}
    for o in glob.glob(os.path.join(os.path.dirname(DISP_H), '*/*.o')):
        if os.path.exists(o[:-2] + '.c'):
            with open(o, 'rb') as f:
                for s in ELFFile(f).get_section_by_name('.symtab').iter_symbols():
                    if s['st_info']['type'] == 'STT_FUNC' and s['st_shndx'] != 'SHN_UNDEF':
                        funcs.setdefault(s.name, []).append((os.path.basename(os.path.dirname(o)), s['st_size']))
    return [(syms[n] & ~1, (syms[n] & ~1) + d[0][1]) for n, d in funcs.items()
            if len(d) == 1 and d[0][0] == 'core' and n in syms]


class Side:
    def __init__(self, ko, ours):
        self.calls = []                 # OS imports and the caller's alloc / free
        rec = {n: self._os(n) for n in OS_IMPORTS}
        rec['strsep'] = self._strsep
        rec['mdrv_padmux_active'] = lambda m, a: 0
        rec['kstrtouint'] = self._kstrtouint
        if ours:        # ours allocates through the kernel's own call (kvzalloc), where the vendor calls CamOsMemAlloc
            rec['__kmalloc'] = self._os('CamOsMemAlloc')
        self.w = DispWorld(ko, extra_handlers=rec)
        self.ours = ours
        self.parts = []                 # ours: (step, entry, args)
        self.verdict = 0                # what a part answers in the current step
        self.mem = self.w.mem(struct.pack('<II', self.w.ko.add_stub('__caller_alloc'),
                                          self.w.ko.add_stub('__caller_free')))
        self.w.ko.h['__caller_alloc'] = lambda m, a: self.calls.append(('alloc', self.w.cur_step)) or 0
        self.w.ko.h['__caller_free'] = lambda m, a: self.calls.append(('free', self.w.cur_step)) or 0
        self.lastq = None               # the vendor: the last query of the step, its verdict at +0xC
        self.refusing = False           # the refused pass: every query of the step refused
        if not ours:
            a = self.w.ko.syms['HalDispIfQuery'] & ~1
            self.w.u.hook_add(UC_HOOK_CODE, self._query, begin=a, end=a)
        if ours and JOIN:
            self.core_code = core_code(self.w.ko.syms)
        if ours:
            for name, rtype in part_entries().items():
                if name in self.w.ko.syms:
                    a = self.w.ko.syms[name] & ~1
                    self.w.u.hook_add(UC_HOOK_CODE, self._part(name, rtype == 'ssize_t'), begin=a, end=a)
        self.counts = (0, 0, 0)
        self.fail = ()                  # the OS calls that fail in the current step
        self.open_ch = set()

    def _strsep(self, m, a):           # char *strsep(char **s, const char *delim)
        ko = self.w.ko
        p = ko.u32(a[0])
        if not p:
            return 0
        delim, i = ko.cstr(a[1]), p
        while ko.read(i, 1)[0] and ko.read(i, 1) not in [bytes([c]) for c in delim]:
            i += 1
        if ko.read(i, 1)[0]:
            ko.write(i, b'\0')
            ko.write(a[0], struct.pack('<I', i + 1))
        else:
            ko.write(a[0], struct.pack('<I', 0))
        return p

    def _kstrtouint(self, m, a):       # int kstrtouint(const char *s, unsigned base, unsigned *res)
        try:
            v = int(self.w.ko.cstr(a[0]).decode().strip(), a[1] or 0)
        except ValueError:
            return -22 & 0xFFFFFFFF
        self.w.ko.write(a[2], struct.pack('<I', v & 0xFFFFFFFF))
        return 0

    def _os(self, name):
        def h(m, a):
            if name == 'CamOsThreadCreate':     # the attributes: priority, stack, name, runtime, deadline
                at = struct.unpack('<5I', self.w.ko.read(a[1], 20))
                # a thread without a name is CamOs's "CAMOS"
                at = at[:2] + (self.w.ko.cstr(at[2]).decode() if at[2] else 'CAMOS',) + at[3:]
                self.calls.append((f'{name}{at}', self.w.cur_step))
            elif not (name == 'CamOsThreadWakeUp' and self.calls and self.calls[-1][1] == self.w.cur_step
                      and self.calls[-1][0].startswith('CamOsThreadCreate')):
                self.calls.append((name, self.w.cur_step))  # a wake right after the create: CamOs's create runs it
            if name in self.fail:
                return 1
            if name == 'CamOsThreadCreate':
                self.w.ko.write(a[0], struct.pack('<I', self.w.ko.alloc(bytes(16))))
            if name in ('CamOsGetMonotonicTime', 'CamOsGetTimeOfDay'):
                return self.w._monotonic(m, a)
            if name == 'CamOsMemAlloc':
                return self.w.ko.alloc(bytes(max(a[0], 4)))
            return 0
        return h

    def _query(self, u, addr, size, _):
        self.lastq = u.reg_read(UC_ARM_REG_R1)
        if self.refusing:               # verdict CFGERR at +0xC, the GetInfo and Set not run
            self.w.ko.write(self.lastq + 12, struct.pack('<I', 1))
            u.reg_write(UC_ARM_REG_R0, 1)
            u.reg_write(UC_ARM_REG_PC, u.reg_read(UC_ARM_REG_LR))

    def _part(self, name, sysfs):
        def h(u, addr, size, _):
            args = [u.reg_read(r) for r in (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3)]
            if JOIN:                    # the real part runs; only the calls from core's code are core's
                lr = u.reg_read(UC_ARM_REG_LR) & ~1
                if any(lo <= lr < hi for lo, hi in self.core_code):
                    self.parts.append((self.w.cur_step, name, args, None))
                return
            ret = self.verdict
            self.parts.append((self.w.cur_step, name, args, ret))
            if name == 'disp_ch':
                ret = 0x7000 + args[0] if args[0] in self.open_ch else 0
            elif name in ('disp_ch_open', 'disp_ch_close'):
                getattr(self.open_ch, 'add' if name == 'disp_ch_open' else 'discard')(args[0])
            elif name == 'disp_ch_counts':     # the vendor's device 0 shows its counts after the flip
                sync, wait, flip = self.counts if args[0] == 0 else (0, 0, 0)
                self.w.ko.write(args[1], struct.pack('<HHHB', flip, wait, sync, 1))
            elif sysfs and name.endswith('_show'):
                ret = 0
            elif sysfs:
                ret = args[1]
            u.reg_write(UC_ARM_REG_R0, ret & 0xFFFFFFFF)
            u.reg_write(UC_ARM_REG_PC, u.reg_read(UC_ARM_REG_LR))
        return h


def scenario(s):
    """(step, export, args, output (addr, size) or None, core refuses by itself) for every export; the handles
    come from the side's own earlier steps."""
    w, h = s.w, {}
    out = w.mem(bytes(4))
    buf = lambda n: w.mem(bytes(n))  # noqa: E731

    def get(key):
        return lambda: h.get(key, 0)

    def keep(key):
        return lambda: h.__setitem__(key, w.u32(out))

    def stale():                    # a place for a handle that holds an old one: a refusal must clear it
        return w.mem(struct.pack('<I', 0xDEADBEEF))

    steps = []

    def add(name, fn, args, outp=None, own=False, after=None, fail=()):
        steps.append((name, fn, args, outp, own, after, fail))

    add('module init', '_DrvDispModuleInit', [])
    add('panel table n>0x27', 'MHAL_DISP_InitPanelConfig', [w.mem(panel_3840x2160_30()), 0x28], own=True)
    rates = b''
    for dclk, vtot in ((296703297, 2250), (290000000, 2250), (297000000, 1)):     # fps up, fps down, front < 0
        p = bytearray(panel_3840x2160_30())
        struct.pack_into('<I', p, 0x38, dclk)
        struct.pack_into('<H', p, 0x30, vtot)
        rates += bytes(p)
    add('panel table rounding', 'MHAL_DISP_InitPanelConfig', [w.mem(rates), 3], 'timings')
    add('panel table', 'MHAL_DISP_InitPanelConfig', [w.mem(panel_3840x2160_30()), 1], 'timings')
    add('panel table of none keeps the table', 'MHAL_DISP_InitPanelConfig', [w.mem(panel_3840x2160_30()), 0], 'timings')
    add('panel table NULL keeps the table', 'MHAL_DISP_InitPanelConfig', [0, 1], 'timings')
    add('mmap config', 'MHAL_DISP_InitMmapConfig', [0, buf(0x20)])
    o = buf(4)
    add('dev hw count', 'MHAL_DISP_DeviceGetHwCount', [o], (o, 4))
    add('layer hw count', 'MHAL_DISP_VideoLayerGetHwCount', [o], (o, 4))
    for l in (0, 1, 4):
        add(f'port hw count l{l}', 'MHAL_DISP_InputPortGetHwCount', [l, o], (o, 4), own=l == 4)
    add('get instance dev0 (none)', 'MHAL_DISP_DeviceGetInstance', [0, out], 'nullness')
    o2 = stale()
    add('get instance dev2', 'MHAL_DISP_DeviceGetInstance', [2, o2], ('handle', o2), own=True)
    add('dev0 create', 'MHAL_DISP_DeviceCreateInstance', [s.mem, 0, out], after=keep('dev0'))
    add('get instance dev0', 'MHAL_DISP_DeviceGetInstance', [0, out], 'dev0')
    add('dev0 access cmdq', 'MHAL_DISP_SetRegAccessConfig', [get('dev0'), w.mem(struct.pack('<II', 1, w.cmdq[0]))])
    add('cmdq interface dev0', 'MHAL_DISP_SetCmdqInterface', [0, w.mem(struct.pack('<I', w.cmdq[0]))])
    add('cmdq interface dev2', 'MHAL_DISP_SetCmdqInterface', [2, w.mem(struct.pack('<I', w.cmdq[2]))])
    add('cmdq interface dev3, no table', 'MHAL_DISP_SetCmdqInterface', [3, w.mem(bytes(4))])
    for intf, own in ((0x08, True), (0x10, True), (0x03, True), (0x05, False), (INTF_HDMI, False)):
        add(f'dev0 intf {intf:#x}', 'MHAL_DISP_DeviceAddOutInterface', [get('dev0'), intf], own=own)
    for tid in [i for i in range(0x28) if i not in (0x1C, 0x26)] + [0x30]:     # every id the table lacks
        add(f'dev0 timing unknown id {tid:#x}', 'MHAL_DISP_DeviceSetOutputTiming',
            [get('dev0'), INTF_HDMI, w.mem(struct.pack('<II', tid, 0))], own=True)
    add('dev0 timing USER NULL', 'MHAL_DISP_DeviceSetOutputTiming',
        [get('dev0'), INTF_HDMI, w.mem(struct.pack('<II', 0x26, 0))], own=True)
    sync = w.mem(struct.pack('<BBBB14HBBBBI', 0, 0, 0, 0, 20, 720, 15, 5, 80, 1280, 160, 0, 0, 0, 0, 0, 80, 5,
                             0, 0, 0, 0, 60))
    ttl = 0x10000
    add('dev0 TTL for USER timing', 'MHAL_DISP_DeviceAddOutInterface', [get('dev0'), ttl])
    add('dev0 timing USER', 'MHAL_DISP_DeviceSetOutputTiming',
        [get('dev0'), ttl, w.mem(struct.pack('<II', 0x26, sync))])
    di = buf(0x10)
    add('dev0 display info USER', 'MHAL_DISP_DeviceGetDisplayInfo', [get('dev0'), di], (di, 0xE))
    add('dev0 HDMI for 2160p30 timing', 'MHAL_DISP_DeviceAddOutInterface', [get('dev0'), INTF_HDMI])
    add('dev0 timing 2160p30', 'MHAL_DISP_DeviceSetOutputTiming',
        [get('dev0'), INTF_HDMI, w.mem(struct.pack('<II', TIMING_3840x2160_30, 0))])
    add('dev0 display info', 'MHAL_DISP_DeviceGetDisplayInfo', [get('dev0'), di], (di, 0xE))
    add('dev0 timing NULL', 'MHAL_DISP_DeviceSetOutputTiming', [get('dev0'), INTF_HDMI, 0], own=True)
    add('dev0 enable', 'MHAL_DISP_DeviceEnable', [get('dev0'), 1])
    add('dev0 bgcolor', 'MHAL_DISP_DeviceSetBackGroundColor', [get('dev0'), 0x00102030])
    csc = struct.pack('<5I', 3, 50, 50, 50, 50)
    add('dev0 hdmi param', 'MHAL_DISP_DeviceSetHdmiParam', [get('dev0'), w.mem(csc + struct.pack('<I', 7))])
    add('dev0 hdmi param get', 'MHAL_DISP_DeviceGetHdmiParam', [get('dev0'), buf(0x18)])
    add('dev0 vga param', 'MHAL_DISP_DeviceSetVgaParam', [get('dev0'), w.mem(csc + struct.pack('<II', 1, 2))])
    add('dev0 vga param bad', 'MHAL_DISP_DeviceSetVgaParam', [get('dev0'), w.mem(struct.pack('<5III', 1, 50, 50, 50,
                                                                                                 50, 1, 2))])
    add('dev0 vga param get', 'MHAL_DISP_DeviceGetVgaParam', [get('dev0'), buf(0x1c)])
    add('dev0 lcd param', 'MHAL_DISP_DeviceSetLcdParam', [get('dev0'), w.mem(csc + struct.pack('<I', 7))])
    add('dev0 lcd param get', 'MHAL_DISP_DeviceGetLcdParam', [get('dev0'), buf(0x18)])
    add('dev0 cvbs param', 'MHAL_DISP_DeviceSetCvbsParam', [get('dev0'), w.mem(b'\x01')])
    add('dev0 colortemp', 'MHAL_DISP_DeviceSetColorTempeture', [get('dev0'), w.mem(struct.pack('<6H', 1, 2, 3, 4, 5,
                                                                                                 6))])
    tbl = w.mem(bytes(range(0x21)))
    add('dev0 gamma', 'MHAL_DISP_DeviceSetGammaParam', [get('dev0'), w.mem(struct.pack('<BxHIII', 1, 0x21, tbl, tbl,
                                                                                         tbl))])
    add('dev0 timezone cfg', 'MHAL_DISP_DeviceSetTimeZoneConfig', [get('dev0'), buf(10)])
    add('dev0 timezone', 'MHAL_DISP_DeviceGetTimeZone', [get('dev0'), buf(4)])
    add('pq NULL device', 'MHAL_DISP_DeviceSetPqConfig', [0, w.mem(struct.pack('<III', 2, 0, 0))])
    add('pq NULL device flag 3', 'MHAL_DISP_DeviceSetPqConfig', [0, w.mem(struct.pack('<III', 3, 0, 0))], own=True)
    cfg = buf(0x10)
    add('dev1 get config (start)', 'MHAL_DISP_DeviceGetConfig', [1, cfg], (cfg, 0x10))
    add('dev1 set config colorid 5', 'MHAL_DISP_DeviceSetConfig', [1, w.mem(struct.pack('<I12B', 2, 0, 5, *[0] * 10))])
    add('dev1 get config', 'MHAL_DISP_DeviceGetConfig', [1, cfg], (cfg, 0x10))
    add('dev1 set config gop + pattern', 'MHAL_DISP_DeviceSetConfig',
        [1, w.mem(struct.pack('<I12B', 0x0C, 0, 0, 7, 1, *[0] * 8))], own=True)
    add('dev1 get config after gop', 'MHAL_DISP_DeviceGetConfig', [1, cfg], (cfg, 0x10))
    add('dev1 set config resets', 'MHAL_DISP_DeviceSetConfig',
        [1, w.mem(struct.pack('<I12B', 0xFF9, 1, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1))])
    add('dev1 get config after resets', 'MHAL_DISP_DeviceGetConfig', [1, cfg], (cfg, 0x10))

    for l in range(4):
        add(f'layer{l} create', 'MHAL_DISP_VideoLayerCreateInstance', [s.mem, l, out], after=keep(f'l{l}'))
    o4 = stale()
    add('layer4 create', 'MHAL_DISP_VideoLayerCreateInstance', [s.mem, 4, o4], ('handle', o4), own=True)
    add('layer0 bind dev0', 'MHAL_DISP_VideoLayerBind', [get('l0'), get('dev0')])
    add('layer0 bind dev0 again', 'MHAL_DISP_VideoLayerBind', [get('l0'), get('dev0')], own=True)
    add('layer1 unbind dev0, not bound', 'MHAL_DISP_VideoLayerUnBind', [get('l1'), get('dev0')], own=True)
    add('layer2 bind dev0', 'MHAL_DISP_VideoLayerBind', [get('l2'), get('dev0')], own=True)
    add('layer0 attr', 'MHAL_DISP_VideoLayerSetAttr', [get('l0'), w.mem(struct.pack('<HHHHIII', 0, 0, 3840, 2160,
                                                                                     3840, 2160, 11))])
    add('layer0 enable', 'MHAL_DISP_VideoLayerEnable', [get('l0'), 1])
    add('layer0 fired', 'MHAL_DISP_VideoLayerCheckBufferFired', [get('l0')])
    add('port0 create', 'MHAL_DISP_InputPortCreateInstance', [s.mem, get('l0'), 0, out], after=keep('p0'))
    p = get('p0')
    o5 = stale()
    add('port 0x40 create', 'MHAL_DISP_InputPortCreateInstance', [s.mem, get('l0'), 0x40, o5], ('handle', o5),
        own=True)
    add('port0 attr', 'MHAL_DISP_InputPortSetAttr', [p, w.mem(struct.pack('<6H', 0, 0, 3840, 2160, 3840, 2160))])
    add('port0 enable', 'MHAL_DISP_InputPortEnable', [p, 1])
    add('port0 show', 'MHAL_DISP_InputPortShow', [p])
    add('port0 hide', 'MHAL_DISP_InputPortHide', [p])
    add('layer0 attr begin', 'MHAL_DISP_InputPortAttrBegin', [get('l0')])
    add('layer0 attr end', 'MHAL_DISP_InputPortAttrEnd', [get('l0')])
    add('port0 flip', 'MHAL_DISP_InputPortFlip', [p, w.mem(struct.pack('<IIII3Q3II', 11, 0, 0, 0, 0x21000000,
                                                                      0x217E9000, 0, 3840, 3840, 0, 0))])
    add('port0 rotate', 'MHAL_DISP_InputPortRotate', [p, w.mem(struct.pack('<I', 0))])
    add('port0 crop', 'MHAL_DISP_InputPortSetCropAttr', [p, w.mem(struct.pack('<4H', 0, 0, 1920, 1080))])
    add('port0 ring', 'MHAL_DISP_InputPortSetRingBuffAttr', [p, w.mem(struct.pack('<BxHHxxI', 0, 0, 0, 0))])
    add('port0 imi', 'MHAL_DISP_InputPortSetImiAddr', [p, 0x1000])
    add('dev0 regflip', 'MHAL_DISP_SetRegFlipConfig', [get('dev0'), w.mem(struct.pack('<BxxxI', 1, w.cmdq[0]))])
    add('dev0 waitdone', 'MHAL_DISP_SetRegWaitDoneConfig', [get('dev0'), w.mem(struct.pack('<II', 0, w.cmdq[0]))])
    add('layer0 regflip', 'MHAL_DISP_SetRegFlipConfig', [get('l0'), w.mem(struct.pack('<BxxxI', 1, w.cmdq[0]))])
    add('port0 waitdone', 'MHAL_DISP_SetRegWaitDoneConfig', [p, w.mem(struct.pack('<II', 0, w.cmdq[0]))])
    add('dbgmg after flip', 'sysfs:dbgmg', [])
    add('dbglevel NULL', 'MHAL_DISP_DbgLevel', [0], own=True)
    add('dbglevel 0x200', 'MHAL_DISP_DbgLevel', [w.mem(struct.pack('<I', 0x200))])
    add('dbgmg after dbglevel', 'sysfs:dbgmg', [])
    for val, nm in (('0\n', '0'), ('1a\n', '1a'), ('3 4\n', 'two words')):
        add(f'dbgmg store {nm}', 'sysfs:dbgmg=' + val, [])
        add(f'dbgmg after store {nm}', 'sysfs:dbgmg', [])
        add(f'dbglevel mask after store {nm}', 'mask', [])
    for nm, fn in (('dev irq', 'MHAL_DISP_GetDevIrq'), ('lcd irq', 'MHAL_DISP_GetLcdIrq')):
        add(nm, fn, [get('dev0'), buf(4)])
    add('dev irq by id', 'MHAL_DISP_GetDevIrqById', [0, buf(4)])
    add('dev irq by id 2', 'MHAL_DISP_GetDevIrqById', [2, buf(4)], own=True)
    for nm, fn in (('dev irq enable', 'MHAL_DISP_EnableDevIrq'), ('lcd irq enable', 'MHAL_DISP_EnableLcdIrq')):
        add(nm, fn, [get('dev0'), 0, 1])
    for nm, fn in (('dev irq flag', 'MHAL_DISP_GetDevIrqFlag'), ('dev irq clear', 'MHAL_DISP_ClearDevInterrupt'),
                   ('lcd irq flag', 'MHAL_DISP_GetLcdIrqFlag'), ('lcd irq clear', 'MHAL_DISP_ClearLcdInterrupt')):
        add(nm, fn, [get('dev0'), buf(8)])

    add('dev1 create', 'MHAL_DISP_DeviceCreateInstance', [s.mem, 1, out], after=keep('dev1'))
    add('layer0 unbind dev0', 'MHAL_DISP_VideoLayerUnBind', [get('l0'), get('dev0')])
    for l in range(4):
        add(f'layer{l} bind dev1', 'MHAL_DISP_VideoLayerBind', [get(f'l{l}'), get('dev1')])
    add('dma create', 'MHAL_DISP_DmaCreateInstance', [s.mem, 0, out], after=keep('dma'))
    add('dma buffer unbound', 'MHAL_DISP_DmaSetBufferAttr', [get('dma'), buf(0x38)])
    ends = lambda a, b: lambda: w.mem(struct.pack('<II', h.get(a, 0), h.get(b, 0)))  # noqa: E731
    add('dma bind same', 'MHAL_DISP_DmaBind', [get('dma'), lambda: w.mem(struct.pack('<II', h.get('dev0', 0), h.get('dev0', 0)))],
        own=True)
    add('dma bind', 'MHAL_DISP_DmaBind', [get('dma'), lambda: w.mem(struct.pack('<II', h.get('dev0', 0), h.get('dev1', 0)))])
    add('dma bind again', 'MHAL_DISP_DmaBind', [get('dma'), ends('dev0', 'dev1')], own=True)
    add('dma attr', 'MHAL_DISP_DmaSetAttr', [get('dma'), w.mem(struct.pack('<IIIHHIIIIHH', 0, 11, 0, 3840, 2160, 0, 0,
                                                                            11, 0, 720, 576))])
    add('dma buffer', 'MHAL_DISP_DmaSetBufferAttr', [get('dma'), w.mem(struct.pack('<B7x3Q3IHHH6x', 1, 0x22000000,
                                                                                    0x22065400, 0, 720, 720, 0, 576,
                                                                                    0, 3))])
    add('dma access cmdq', 'MHAL_DISP_SetRegAccessConfig', [get('dma'), w.mem(struct.pack('<II', 1, w.cmdq[2]))])
    add('dma regflip', 'MHAL_DISP_SetRegFlipConfig', [get('dma'), w.mem(struct.pack('<BxxxI', 1, w.cmdq[2]))])
    add('dma irq', 'MHAL_DISP_GetDmaIrq', [get('dma'), buf(4)])
    add('dma irq flag', 'MHAL_DISP_GetDmaIrqFlag', [get('dma'), buf(8)])
    add('dma irq clear', 'MHAL_DISP_ClearDmaInterrupt', [get('dma'), buf(8)])
    add('dbgmg with the dma', 'sysfs:dbgmg', [])
    add('dma unbind, wrong ends', 'MHAL_DISP_DmaUnBind', [get('dma'), ends('dev1', 'dev0')], own=True)
    add('dma unbind first', 'MHAL_DISP_DmaUnBind', [get('dma'), ends('dev0', 'dev1')])
    add('dma attr unbound', 'MHAL_DISP_DmaSetAttr', [get('dma'), w.mem(struct.pack('<IIIHHIIIIHH', 0, 11, 0, 3840, 2160,
                                                                                    0, 0, 11, 0, 360, 288))])
    add('dma bind after unbind', 'MHAL_DISP_DmaBind', [get('dma'), ends('dev0', 'dev1')])
    add('dma regflip after a refused attr', 'MHAL_DISP_SetRegFlipConfig',
        [get('dma'), w.mem(struct.pack('<BxxxI', 1, w.cmdq[2]))])
    add('attach', 'MHAL_DISP_DeviceAttach', [get('dev0'), get('dev1')])
    add('detach', 'MHAL_DISP_DeviceDetach', [get('dev0'), get('dev1')])
    add('dma unbind', 'MHAL_DISP_DmaUnBind', [get('dma'), lambda: w.mem(struct.pack('<II', h.get('dev0', 0), h.get('dev1', 0)))])
    add('dma destroy', 'MHAL_DISP_DmaDestoryInstance', [get('dma')])
    add('dma create, no mem', 'MHAL_DISP_DmaCreateInstance', [0, 0, out], after=keep('dma'))
    add('dma destroy again', 'MHAL_DISP_DmaDestoryInstance', [get('dma')])
    add('null handle enable', 'MHAL_DISP_DeviceEnable', [0, 1], own=True)
    # every export's NULL handle; not the ones the vendor reads through (SetReg*, DmaSetAttr / BufferAttr)
    for fn, args in (('DeviceDestroyInstance', [0]), ('DeviceSetBackGroundColor', [0, 0]),
                     ('DeviceAddOutInterface', [0, 1]), ('DeviceSetOutputTiming', [0, 1, buf(8)]),
                     ('DeviceGetDisplayInfo', [0, buf(0x20)]), ('DeviceSetHdmiParam', [0, buf(0x40)]),
                     ('DeviceGetHdmiParam', [0, buf(0x40)]), ('DeviceSetVgaParam', [0, buf(0x40)]),
                     ('DeviceGetVgaParam', [0, buf(0x40)]), ('DeviceSetLcdParam', [0, buf(0x40)]),
                     ('DeviceGetLcdParam', [0, buf(0x40)]), ('DeviceSetCvbsParam', [0, buf(0x40)]),
                     ('DeviceSetColorTempeture', [0, buf(0x40)]), ('DeviceSetGammaParam', [0, buf(0x40)]),
                     ('DeviceSetTimeZoneConfig', [0, buf(0x40)]), ('DeviceGetTimeZone', [0, buf(8)]),
                     ('DeviceAttach', [0, 0]), ('DeviceDetach', [0, 0]),
                     ('VideoLayerDestoryInstance', [0]), ('VideoLayerEnable', [0, 1]), ('VideoLayerBind', [0, 0]),
                     ('VideoLayerUnBind', [0, 0]), ('VideoLayerSetAttr', [0, buf(0x40)]),
                     ('VideoLayerCheckBufferFired', [0]), ('InputPortCreateInstance', [s.mem, 0, 0, buf(4)]),
                     ('InputPortDestroyInstance', [0]), ('InputPortEnable', [0, 1]), ('InputPortSetAttr', [0, buf(0x40)]),
                     ('InputPortShow', [0]), ('InputPortHide', [0]), ('InputPortAttrBegin', [0]),
                     ('InputPortAttrEnd', [0]), ('InputPortFlip', [0, buf(0x40)]), ('InputPortRotate', [0, buf(8)]),
                     ('InputPortSetCropAttr', [0, buf(8)]), ('InputPortSetRingBuffAttr', [0, buf(0x40)]),
                     ('InputPortSetImiAddr', [0, 0]), ('DmaBind', [0, buf(8)]), ('DmaUnBind', [0, buf(8)]),
                     ('DmaDestoryInstance', [0]), ('GetDevIrq', [0, buf(4)]), ('EnableDevIrq', [0, 99, 1]),
                     ('GetDevIrqFlag', [0, buf(8)]), ('ClearDevInterrupt', [0, buf(8)]), ('GetLcdIrq', [0, buf(4)]),
                     ('EnableLcdIrq', [0, 99, 1]), ('GetLcdIrqFlag', [0, buf(8)]), ('ClearLcdInterrupt', [0, buf(8)]),
                     ('GetDmaIrq', [0, buf(4)]), ('EnableDmaIrq', [0, 99, 1]), ('GetDmaIrqFlag', [0, buf(8)]),
                     ('ClearDmaInterrupt', [0, buf(8)])):
        add(f'null handle {fn}', f'MHAL_DISP_{fn}', args, own=True)
    add('port0 destroy', 'MHAL_DISP_InputPortDestroyInstance', [p])
    for l in range(4):
        add(f'layer{l} unbind dev1', 'MHAL_DISP_VideoLayerUnBind', [get(f'l{l}'), get('dev1')])
        add(f'layer{l} destroy', 'MHAL_DISP_VideoLayerDestoryInstance', [get(f'l{l}')])
    add('dev1 destroy', 'MHAL_DISP_DeviceDestroyInstance', [get('dev1')])
    add('dev0 destroy', 'MHAL_DISP_DeviceDestroyInstance', [get('dev0')])
    add('get instance dev0 (gone)', 'MHAL_DISP_DeviceGetInstance', [0, out], 'nullness')
    tz = w.mem(struct.pack('<I', 0xDEADBEEF))
    add('timezone of a closed device', 'MHAL_DISP_DeviceGetTimeZone', [get('dev0'), tz], (tz, 4), own=True)
    add('display info of a closed device', 'MHAL_DISP_DeviceGetDisplayInfo', [get('dev0'), di], (di, 0xE), own=True)
    t = buf(8)
    add('os mem alloc', 'DrvDispOsMemAlloc', [0x40], 'nullness-ret')
    add('os mem release', 'DrvDispOsMemRelease', [buf(0x40)])
    add('os ms sleep', 'DrvDispOsMsSleep', [5])
    add('os system time', 'DrvDispOsGetSystemTime', [])
    add('os time stamp', 'DrvDispOsGetSystemTimeStamp', [])
    task = w.mem(b'disptask\0')
    add('os create task', 'DrvDispOsCreateTask', [t, 0x1000, 0x2000, task, 1], ('task', t))
    add('os destroy task', 'DrvDispOsDestroyTask', [t], ('task', t))
    add('os destroy task fails', 'DrvDispOsDestroyTask', [t], ('task', t), fail=('CamOsThreadStop',))
    t2 = w.mem(struct.pack('<II', 7, 0))
    add('os create task asleep', 'DrvDispOsCreateTask', [t2, 0x1000, 0x2000, 0, 0], ('task', t2))
    add('os create task start 2', 'DrvDispOsCreateTask', [t2, 0x1000, 0x2000, task, 2], ('task', t2))
    # CamOsThreadWakeUp fails only for a null thread, which a created one never is: its failure is not a case
    t3 = w.mem(struct.pack('<II', 7, 0))
    add('os create task, CamOsThreadCreate fails', 'DrvDispOsCreateTask', [t3, 0x1000, 0x2000, task, 1], ('task', t3),
        fail=('CamOsThreadCreate',))
    add('module exit', '_DrvDispModuleDeInit', [])
    return steps


# the §4.3 sequences ours must call, per step (the part calls in order; disp_ch lookups left out)
SEQ = {
    'dev0 create': ['disp_out_clk_on', 'disp_ch_open', 'disp_ch_unmask', 'disp_out_dev_open', 'disp_pic_dev_open',
                    'disp_irq_dev_open'],
    'dev0 destroy': ['disp_irq_dev_close', 'disp_out_dev_close', 'disp_out_clk_off', 'disp_ch_close'],
    'dev0 timing 2160p30': ['disp_pic_pk_sram', 'disp_out_timing', 'disp_pic_timing'],
    'dev0 intf 0x1': ['disp_out_intf'],
    'dev1 set config resets': ['disp_out_cfg'],
    'layer0 bind dev0': ['disp_mop_bind'],
    'layer2 bind dev1': ['disp_mop_bind', 'disp_out_merge_odclk'],
    'port0 create': ['disp_mop_port_open'],
    'port0 destroy': ['disp_mop_port_close'],
    'dev0 vga param': ['disp_pic_param_set', 'disp_out_dac_trim'],
    'module init': ['disp_irq_probe', 'disp_out_module_clk_on'],
    'module exit': ['disp_out_module_clk_off'],
}


# the vendor's prints of core's layers: the exports, the query dispatch, the contexts, and the GetInfo checks core
# makes itself; ours' lines all start with OUR_PRINT
# struct disp_timing's u16 fields (1 + index) in the vendor's order: hsw, hbp, hst, hact, htot, vsw, vbp, vst, vact,
# vtot, fps, ssc_step, ssc_span
OUR_TIMING = (6, 7, 5, 4, 3, 11, 12, 10, 9, 8, 2, 14, 13)
OUR_PRINT = 'disp: '
CORE_PRINTS = ('MHAL_DISP_', '_DrvDispIf', 'DrvDispIf', '_DrvDispCtx', 'HalDispIfQuery', '_HalDispIfGetInfoDeviceInterface',
               '_HalDispIfGetInfoVidLayerBind', '_HalDispIfGetInfoInterCfgSet', '_HalDispIfGetInfoHwInfoConfig',
               '_HalDispIfGetInfoDmaBind')


def latched(events):
    """A step's events without a write of the frame-lock latch (1172:3F) that repeats its last value: the device
    sees no change."""
    last, out = None, []
    for e in events:
        if e[0] == 'w' and e[1] == '1172:3F':
            if e == last:
                continue
            last = e
        out.append(e)
    return out


def run(side, steps_of, vendor_rets=None, refuse=()):
    w = side.w
    steps = steps_of(side)
    res = []
    for i, (name, fn, args, outp, own, after, fail) in enumerate(steps):
        w.cur_step = name
        side.fail = fail
        args = [a() if callable(a) else a for a in args]
        side.refusing = name in refuse
        if side.ours and side.refusing:
            side.verdict = 1
        elif side.ours:
            vr, vq = vendor_rets[i] if vendor_rets else (1, None)
            side.verdict = 0 if (own or vr == 1 or not isinstance(vr, int)) else 1
            if vq in (1, 2, 3) and not own:
                side.verdict = vq           # the vendor's GetInfo verdict: CFGERR, NOT_SUPPORT, or 3 taken as success
        n0, c0 = len(w.events), len(side.calls)
        side.lastq = None
        if fn == 'mask':                # DbgLevel's mask, apart from what sysfs dbgmg shows
            ret = w.u32(w.ko.syms['disp_dbgmg' if side.ours else '_gu32DispDbgLevel'])
        elif fn.startswith('sysfs:'):
            attr, _, val = fn[6:].partition('=')
            try:
                ret = w.sysfs(attr, val if '=' in fn else None)
            except (RuntimeError, KeyError) as ex:
                ret = f'stopped: {str(ex)[-60:]}'
        else:
            ret, _ = w.step(name, fn, args)
        if after and ret == 1:
            after()
        if name == 'module init':
            side.attrs = sorted(w.ko.cstr(w.ko.u32(attr)).decode() for _, attr in w.dev_files)
        outb = None
        if outp == 'nullness':
            outb = w.u32(args[1]) != 0
        elif outp == 'nullness-ret':
            outb, ret = ret != 0, None
        elif outp == 'timings':         # the table's entries: valid, id, the 13 u16 fields, the 4 zones in µs
            if side.ours:
                n, base = w.ko.read(w.ko.syms['ntimings'], 1)[0], w.u32(w.ko.syms['timings'])
            else:
                n, base = w.u32(w.ko.syms['gstDispDevTimingCfg']), w.u32(w.ko.syms['gstDispDevTimingCfg'] + 4)
            outb = [struct.unpack('<B3xI13H2x4I', w.ko.read(base + i * 0x34, 0x34)) for i in range(n)]
            if side.ours:   # ours: fps, then htot … hbp, vtot … vbp, the spread; compared in the vendor's order
                outb = [e[:2] + tuple(e[k] for k in OUR_TIMING) + e[15:] for e in outb]
        elif isinstance(outp, tuple) and outp[0] == 'handle':
            outb = w.u32(outp[1]) != 0
        elif isinstance(outp, tuple) and outp[0] == 'task':      # the task's state, and whether it holds a thread
            outb = struct.unpack('<i', w.ko.read(outp[1], 4))[0], w.u32(outp[1] + 4) != 0
        elif isinstance(outp, str):
            outb = w.u32(args[1]) != 0
        elif outp:
            outb = w.ko.read(outp[0], outp[1]).hex()
        writes = {(e['reg'], e['byte'], e['size'], e['val']) for e in w.events[n0:] if e['k'] == 'w'}
        prints = ''.join(e['text'] for e in w.events[n0:] if e['k'] == 'print') if name.startswith('dbgmg store') \
            else None
        core_prints = [e['text'] for e in w.events[n0:] if e['k'] == 'print' and not e['text'].startswith('\x017')
                       and re.sub(r'^\x01.|\x1b\[[0-9;]*m', '', e['text']).startswith(
                           OUR_PRINT if side.ours else CORE_PRINTS)]
        qv = w.u32(side.lastq + 12) if side.lastq else None
        res.append({'name': name, 'ret': ret, 'out': outb, 'calls': side.calls[c0:], 'writes': writes,
                    'prints': prints, 'core prints': core_prints, 'verdict': qv,
                    'all': comparable(w.events[n0:]) if JOIN else None})
        if name == 'dbgmg after flip' and not side.ours and isinstance(ret, str):
            m = re.search(r'SynCnt:(\d+), WaitCnt:(\d+), FlipCnt:(\d+)', ret)
            side.counts = tuple(int(x) for x in m.groups()) if m else (0, 0, 0)
    return res


def check_decided(vendor, ours, check):
    def sides():
        return Side(vendor, False), Side(ours, True)

    for s in sides():
        w = s.w
        w.call('_DrvDispModuleInit')
        first, retry = (w.mem(bytes(4)) for _ in range(2))
        create = 'MHAL_DISP_DeviceCreateInstance'
        check(w.call(create, [s.mem, 0, first]) == 1, 'core 1: open device 0')
        check(w.call(create, [s.mem, 0, retry]) == (0 if s.ours else 1)
              and (w.u32(retry) == 0 if s.ours else w.u32(retry) not in (0, w.u32(first))),
              f'core 1: duplicate device 0, ours={s.ours}')
        check(w.call(create, [s.mem, 1, retry]) == (1 if s.ours else 0),
              f'core 1: device 1 after duplicate, ours={s.ours}')
    for s in sides():
        w = s.w
        w.call('_DrvDispModuleInit')
        out = w.mem(bytes(4))
        check(w.call('MHAL_DISP_DeviceCreateInstance', [s.mem, 2, out]) == (0 if s.ours else 1)
              and bool(w.u32(out)) != s.ours, f'core 1: device ID 2, ours={s.ours}')
    for s in sides():
        w = s.w
        w.call('_DrvDispModuleInit')
        table = w.ko.syms['disp_cfg' if s.ours else 'gstInterCfg']
        before = w.ko.read(table, 0x30)
        cfg = w.mem(struct.pack('<I12B', 1, 1, *([0] * 11)))
        ret = w.call('MHAL_DISP_DeviceSetConfig', [2, cfg])
        after = w.ko.read(table, 0x30)
        check(ret == (0 if s.ours else 1) and after[:0x20] == before[:0x20]
              and (after == before if s.ours else after[0x24] == 1 and after != before),
              f'core 2: device config ID 2, ours={s.ours}')
    for s in sides():
        w = s.w
        w.call('_DrvDispModuleInit')
        mask = w.ko.syms['disp_dbgmg' if s.ours else '_gu32DispDbgLevel']
        w.sysfs('dbgmg', '1a\n')
        level = w.sysfs('dbgmg')
        w.call('MHAL_DISP_DbgLevel', [w.mem(struct.pack('<I', 0x200))])
        n0 = len(w.events)
        ret = w.sysfs('dbgmg', 'invalid\n')
        stored = any(e['k'] == 'print' and 'DbgLevel:' in e['text'] for e in w.events[n0:])
        check(ret == len('invalid\n') and stored != s.ours, f'core 3: dbgmg invalid parse, ours={s.ours}')
        if s.ours:
            check(w.sysfs('dbgmg') == level and w.u32(mask) == 0x200, 'core 3: keep level and mask')
        else:
            check(int(w.sysfs('dbgmg').split()[1], 16) == w.u32(mask) != 0x200,
                  'core 3: vendor applies the failed parse to both fields')
    for s in sides():
        w = s.w
        # csi0, made earlier in mhal's load with the same class and dev_t 0 (mhal-csi-snr.md)
        csi0 = w.ko.alloc(bytes(256))
        w.devices[csi0] = {'ptr': csi0, 'cls': w.msys_class_ptr, 'devt': 0, 'name': 'csi0'}
        w.call('_DrvDispModuleInit')
        attrs = list(w.dev_files)
        check(len(attrs) == 4 and any(d['name'] == 'mdisp' for d in w.devices.values()),
              f'core 4: mdisp and its files are registered, ours={s.ours}')
        w.call('_DrvDispModuleDeInit')
        check(w.dev_files == ([] if s.ours else attrs)
              and any(d['name'] == 'mdisp' for d in w.devices.values()) != s.ours,
              f'core 4: mdisp and its files after exit, ours={s.ours}')
        # the 7.3 unload oops: mdisp taken by dev_t 0 took csi0, which CSI's remove then unregistered again
        check(csi0 in w.devices and not w.stale_unregisters, f'core 4: csi0 left by the exit, ours={s.ours}')
        w.devices.pop(csi0, None)

    if not JOIN:                        # the parts stood in: the clocks or the channel refuse the device
        for s in sides():
            w = s.w
            w.call('_DrvDispModuleInit')
            out = w.mem(bytes(4))
            s.refusing, s.verdict = True, 1
            n0 = len(w.events)
            ret = w.call('MHAL_DISP_DeviceCreateInstance', [s.mem, 0, out])
            s.refusing, s.verdict = False, 0
            logged = any(e['k'] == 'print' for e in w.events[n0:])
            check(ret == 0 and w.u32(out) != 0 and logged,
                  f'device create refused by its clocks or channel: 0, the handle given, logged, ours={s.ours}')
    for s in sides():
        w = s.w
        w.call('_DrvDispModuleInit')
        out, next_out = (w.mem(bytes(4)) for _ in range(2))
        create = 'MHAL_DISP_DmaCreateInstance'
        if s.ours and not JOIN:
            s.verdict = 1
        check(w.call(create, [s.mem, 1, out]) == (0 if s.ours else 1)
              and bool(w.u32(out)) != s.ours, f'core 5: DMA ID 1, ours={s.ours}')
        s.verdict = 0
        check(w.call(create, [s.mem, 0, next_out]) == (1 if s.ours else 0),
              f'core 5: DMA ID 0 after DMA ID 1, ours={s.ours}')
        if not s.ours:
            for suffix, cfg in (('Access', struct.pack('<II', 1, w.cmdq[2])),
                                ('Flip', struct.pack('<BxxxI', 1, w.cmdq[2])),
                                ('WaitDone', struct.pack('<II', 0, w.cmdq[2]))):
                check(w.call(f'MHAL_DISP_SetReg{suffix}Config', [w.u32(out), w.mem(cfg)]) == 0,
                      f'core 5: vendor DMA ID 1 refuses {suffix}')


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('--vendor', default=os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'miservice/modules/4.9.227/mhal.ko'))
    ap.add_argument('--ours', default=os.path.join(REPO, 'kmods/microcam-mhal/mhal.ko'))
    ap.add_argument('-v', action='store_true')
    a = ap.parse_args()

    ok = bad = 0

    def check(cond, what):
        nonlocal ok, bad
        ok += bool(cond)
        bad += not cond
        if not cond or a.v:
            print(('  ok  ' if cond else 'FAIL  ') + what)

    def compare(rv, ro, ours, tag, seq):
        for v, o in zip(rv, ro):
            n, step = tag + v['name'], v['name']
            if v['ret'] is not None:
                check(v['ret'] == o['ret'], f'{n}: return {v["ret"]!r} / ours {o["ret"]!r}')
            if v['out'] is not None and seq:   # refused: the vendor's skipped GetInfo also skips its stores
                check(v['out'] == o['out'], f'{n}: output {v["out"]} / ours {o["out"]}')
            check(bool(v['core prints']) == bool(o['core prints']),
                  f"{n}: core logs a refusal {v['core prints']!r} / ours {o['core prints']!r}")
            if v['prints'] is not None:
                check(v['prints'] == o['prints'], f'{n}: prints {v["prints"]!r} / ours {o["prints"]!r}')
            calls = lambda r: [c[0] for c in r['calls'] if step.startswith('os ') or c[0] in ('alloc', 'free')]  # noqa
            check(calls(v) == calls(o), f'{n}: OS and caller calls {calls(v)} / ours {calls(o)}')
            if JOIN:
                v['all'], o['all'] = latched(output_image(v['all'])), latched(output_image(o['all']))
                check(v['all'] == o['all'], f'{n}: every write, CMDQ call and IRQ request '
                      f'{[x for x in v["all"] if x not in o["all"]][:3]} / ours {[x for x in o["all"] if x not in v["all"]][:3]}')
            extra = o['writes'] - v['writes']
            if JOIN:                    # output's clock gates as the value each register is left at
                extra = {x[1:] for x in o['all'] if x[0] == 'w'} - {x[1:] for x in v['all'] if x[0] == 'w'}
            check(not extra, f'{n}: ours writes nothing the vendor did not ({sorted(extra)[:3]})')
            if seq and step in SEQ:
                got = [p[1] for p in ours.parts if p[0] == step and p[1] != 'disp_ch']
                check(got == SEQ[step], f'{n}: part calls {got}')
            if a.v and step.startswith('port0 show'):
                print('   parts:', [p[1:] for p in ours.parts if p[0] == step])
        check(not any(c[0] in ('alloc', 'free') for c in ven.calls + ours.calls),
              f"{tag}the caller's alloc / free: never called")

    # the scenario as it runs, then once more with every query refused where a part's verdict answers it (the vendor
    # ran a query, ours called a part entry that returns one); not core's own refusals, nor the creations, destructions
    # and module init / exit whose refusal would change every later step: the exports' refusal lines
    refuse = ()
    for tag in ('',) if JOIN else ('', '[refused] '):
        ven = Side(a.vendor, False)
        rv = run(ven, scenario, refuse=refuse)
        ours = Side(a.ours, True)
        ours.counts = ven.counts
        ro = run(ours, scenario, [(r['ret'], r['verdict']) for r in rv], refuse=refuse)
        compare(rv, ro, ours, tag, not refuse)
        if not refuse:
            rtype = part_entries()
            asked = {p[0] for p in ours.parts if rtype.get(p[1]) == 'int' and p[1] != 'disp_ch_counts'}
            own = {st[0] for st in scenario(Side(a.vendor, False)) if st[4]}
            refuse = {v['name'] for v in rv if v['verdict'] is not None and v['name'] in asked and v['name'] not in own
                      and not re.search(r'create|destroy|module ', v['name'])}
            check(ven.attrs == ours.attrs, f'mdisp attributes after init {ven.attrs} / ours {ours.attrs}')
            probe = [p for p in ours.parts if p[1] == 'disp_irq_probe']
            check(probe and probe[0][2][0] != 0, 'module init hands the sstar,disp node to the irq part')
    check_decided(a.vendor, a.ours, check)
    print(f'checks: {ok} passed, {bad} failed')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())

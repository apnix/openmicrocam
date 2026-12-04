#!/usr/bin/env python3
"""Compare microcam-mhal's SNR block (the sensor interface, mhal-csi-snr.md §2–§3) against the vendor's mhal.ko.

Both modules run under Unicorn in the same world (hdmitx_world.World: threads, timers, semaphores and waits on one
virtual clock) with the same stand-in sensor driver (snr_fakedrv.c, linked at a fixed address and mapped beside the
module). A case gives both the same calls, inputs and start state and compares what each did: return values, output
structures, the driver's callback log (which callback, with which values), the calls the block made into VIF, CSI and
ISRCB, the RIU writes, the I2C messages on the bus, the pad mutex's lock pattern, threads and timers, logs left aside.
The vendor's VIF / CSI / ISRCB code runs in the vendor module, ours in our full module.
Where ours answers otherwise on purpose (on the full module also our CSI's)
a check marked «decided» holds both sides: what the vendor's run gave and what ours gave, each against its own expected
answer.

usage: mhal_snr_compare.py [--vendor KO] [--ours KO] [-k CASE] [-v]
  needs: uv run --with-requirements tools/cam/test/requirements.txt (the pinned unicorn, pyelftools),
  arm-linux-gnueabihf-gcc for the stand-in driver. Exits 0 when all checks pass, 1 on any mismatch."""
import argparse
import hashlib
import os
import re
import struct
import subprocess
import sys
import tempfile
import time

from elftools.elf.elffile import ELFFile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
from hdmitx_world import World  # noqa: E402
from mhal_emu import RIU_SIZE, RIU_VA, s32  # noqa: E402
import klayout  # noqa: E402
import vif_world  # noqa: E402
from vif_world import hardware_view  # noqa: E402
from mhal_csi_compare import ANA, MAC, stopped  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

SYSROOT = hostconf.get('MICROCAM_SYSROOT')
DEF_VENDOR = os.path.join(SYSROOT, 'miservice/modules/4.9.227/mhal.ko')
DEF_OURS = os.path.join(REPO, 'kmods/microcam-mhal/mhal.ko')

FAKE_SRC = os.path.join(HERE, 'snr_fakedrv.c')
FAKE_BASE = 0x60000000
FAKE_SIZE = 0x40000


# ---- the stand-in sensor driver ----

def build_fake():
    """Compile snr_fakedrv.c once per source content; returns (segments, symbols)."""
    src = open(FAKE_SRC, 'rb').read()
    tag = hashlib.sha256(src).hexdigest()[:16]
    out = os.path.join(tempfile.gettempdir(), f'snr_fakedrv-{tag}.elf')
    if not os.path.exists(out):
        subprocess.run(['arm-linux-gnueabihf-gcc', '-mthumb', '-march=armv7-a', '-mfloat-abi=soft', '-O1',
                        '-ffreestanding', '-fno-builtin', '-nostdlib', '-static', f'-Wl,-Ttext={FAKE_BASE:#x}',
                        '-Wl,-e,fake_init', '-o', out + '.tmp', FAKE_SRC], check=True)
        os.replace(out + '.tmp', out)
    elf = ELFFile(open(out, 'rb'))
    segs = [(s['p_vaddr'], s.data(), s['p_memsz']) for s in elf.iter_segments()
            if s['p_type'] == 'PT_LOAD' and s['p_vaddr'] >= FAKE_BASE]
    syms = {s.name: s['st_value'] for s in elf.get_section_by_name('.symtab').iter_symbols() if s.name}
    return segs, syms


FAKE = None

# struct fake (snr_fakedrv.c), word offsets
CB_COUNT, VCM_CB = 36, 6
NCB = CB_COUNT + VCM_CB
FK_CB_MASK = 0
FK_VCM_MASK = 8
FK_RET = 12
FK_OUT = FK_RET + 4 * NCB
FK_OUTPTR = FK_OUT + 12 * NCB
FK_FIELDS = FK_OUTPTR + 4 * NCB
FK_FIELDS_MASK = FK_FIELDS + 0xa1c
FK_VCM_FIELDS = FK_FIELDS_MASK + 4 * (0xa1c // 4 // 32 + 1)
NSTEP = 24
FK_SCRIPT = FK_VCM_FIELDS + 0x54
FK_BUF = FK_SCRIPT + 4 * NSTEP * 24
FK_HANDLE = FK_BUF + 4 * 64
FK_NLOG = FK_HANDLE + 8
FK_LOG = FK_NLOG + 4
NLOG = 512
FK_INIT_RET = FK_LOG + NLOG * 28

# handle callback offsets (mhal-csi-snr.md §2.2) → callback id = (off - 0x98c) / 4
CB = {name: i for i, name in enumerate((
    'poweron', 'poweroff', 'init', 'post_init', 'release', 'suspend', 'resume', 'SetPatternMode', 'GetSensorID',
    'GetVideoRes', 'GetCurVideoRes', 'SetVideoRes', 'GetOrien', 'SetOrien', 'GetSensorCap', 'AEStatusNotify',
    'GetAEUSecs', 'SetAEUSecs', 'GetAEGain', 'SetAEGain', 'GetAEMinMaxUSecs', 'GetAEMinMaxGain', 'GetFPS', 'SetFPS',
    'SetAEGain_cal', 'setCaliData', 'GetShutterInfo', 'GetVideoResNum', 'CustDefineFunction', 'GetSrcType',
    'GetSrcAttr', 'SetSrcAttr', 'TryAEGain', 'TryAEShutter', 'SwitchSensorId', 'GetCurSwitchSensorId',
    'vcm_PowerOn', 'vcm_PowerOff', 'vcm_Init', 'vcm_SetPos', 'vcm_GetCurPos', 'vcm_GetMinMaxPos'))}
# what each callback's arguments are: v a value compared as is, p a pointer (compared as NULL / not NULL),
# the handle (r0) is compared as the handle's slot.
ARGS = {
    'poweron': 'v', 'poweroff': 'v', 'init': '', 'post_init': 'v', 'release': '', 'suspend': '', 'resume': '',
    'SetPatternMode': 'v', 'GetSensorID': 'p', 'GetVideoRes': 'vp', 'GetCurVideoRes': 'pp', 'SetVideoRes': 'v',
    'GetOrien': 'p', 'SetOrien': 'v', 'GetSensorCap': 'p', 'AEStatusNotify': 'v', 'GetAEUSecs': 'p',
    'SetAEUSecs': 'v', 'GetAEGain': 'p', 'SetAEGain': 'v', 'GetAEMinMaxUSecs': 'pp', 'GetAEMinMaxGain': 'pp',
    'GetFPS': '', 'SetFPS': 'v', 'SetAEGain_cal': 'v', 'setCaliData': 'pv', 'GetShutterInfo': 'p',
    'GetVideoResNum': 'p', 'CustDefineFunction': 'vp', 'GetSrcType': 'vp', 'GetSrcAttr': 'vp',
    'SetSrcAttr': 'vpvvv', 'TryAEGain': 'v', 'TryAEShutter': 'v', 'SwitchSensorId': 'v', 'GetCurSwitchSensorId': 'p',
    'vcm_PowerOn': 'v', 'vcm_PowerOff': 'v', 'vcm_Init': '', 'vcm_SetPos': 'v', 'vcm_GetCurPos': 'p',
    'vcm_GetMinMaxPos': 'pp',
}
CB_NAME = {v: k for k, v in CB.items()}

# The calls SNR makes out of its block (mhal-csi-snr.md §2.3, §3.4–§3.10): recorded with their arguments on every module.
# OUTS: (argument, bytes) the callee writes.
BORDER = (
    'DrvVif_SetIOPad', 'DrvVif_SensorPdwn', 'DrvVif_SensorReset', 'DrvVif_SetMclk', 'DrvVif_QueryMCLK',
    'DrvVif_GetDev2SNRPadID', 'DrvVif_ChnID2DevID', 'DrvVif_Dev2ChnID', 'DrvVif_Dev2GroupID',
    'DrvVif_GetDevIDBySNRPadID', 'DrvVif_GetStreamMask', 'DrvVif_InputMask', 'DrvVif_InputMaskFrameSync',
    'DrvVif_IntGet', 'DrvVif_SNRPad2GroupID', 'DrvVif_SetDev2SNRPadMap', 'DrvVif_TriggerMaskChange',
    'Drv_CSISetClk', 'Drv_CSISetHDRMode', 'Drv_CSIQueryLaneNum', 'Drv_CSISetLane', 'Drv_CSISetLongPacket',
    'Drv_CSISetClkDataSkip', 'Drv_CSISetYUVOrderSwap', 'ISRCB_RegisterCallback', 'ISRCB_UnRegisterCallback',
)
OUTS = {
    'DrvVif_GetDev2SNRPadID': ((2, 1), (3, 1)), 'DrvVif_SNRPad2GroupID': ((1, 1), (2, 1)),
    'DrvVif_Dev2ChnID': ((1, 1),), 'DrvVif_Dev2GroupID': ((1, 1),),
    'Drv_CSIQueryLaneNum': ((1, 4),), 'DrvVif_IntGet': ((1, 20),),
}
# How many arguments each takes (the rest are left-over registers, not compared). SNRPad2GroupID's third, where the
# group's first plane goes, is NULL from a caller that does not want it.
# Calls left out of the comparison: Dev2ChnID is a pure read (the group's first channel), so whether and when a
# block asks it is the block's choice; what follows from its answer is compared.
UNCOMPARED = ('DrvVif_Dev2ChnID',)
ARITY = {
    'DrvVif_SetIOPad': 3, 'DrvVif_SensorPdwn': 2, 'DrvVif_SensorReset': 2, 'DrvVif_SetMclk': 3,
    'DrvVif_QueryMCLK': 2, 'DrvVif_GetDev2SNRPadID': 4, 'DrvVif_ChnID2DevID': 1, 'DrvVif_Dev2ChnID': 2,
    'DrvVif_Dev2GroupID': 2, 'DrvVif_GetDevIDBySNRPadID': 2, 'DrvVif_GetStreamMask': 1, 'DrvVif_InputMask': 3,
    'DrvVif_InputMaskFrameSync': 3, 'DrvVif_IntGet': 2, 'DrvVif_SNRPad2GroupID': 2, 'DrvVif_SetDev2SNRPadMap': 4,
    'DrvVif_TriggerMaskChange': 1, 'Drv_CSISetClk': 2, 'Drv_CSISetHDRMode': 3, 'Drv_CSIQueryLaneNum': 2,
    'Drv_CSISetLane': 3, 'Drv_CSISetLongPacket': 4, 'Drv_CSISetClkDataSkip': 3, 'Drv_CSISetYUVOrderSwap': 2,
    'ISRCB_RegisterCallback': 3, 'ISRCB_UnRegisterCallback': 1,
}


class SnrWorld(World):
    """hdmitx_world.World with what SNR's two sides add: CamOs timed semaphores and timer modify, CamOs and kernel
    I2C on a register model per (bus, slave), the scheduler class of a created thread, and the stand-in driver."""

    def __init__(self, ko_path, *, dt=None):
        self.i2c_log = []		# [(bus, [(addr, flags, bytes written | n read)])]
        self.i2c_regs = {}		# (bus, addr7) -> bytearray(65536) of register bytes
        self.i2c_fail = False
        self.sched_log = []		# [(policy, priority)]
        self.timer_fn = {}		# CamOs timer -> (fn, data), kept for CamOsTimerModify
        self.border_log = []		# [(name, args)]
        self.wait_error = False		# a thread's next blocking wait fails (a signal)
        self.int_counts = None		# VIF's frame counts as DrvVif_IntGet answers them, when set
        h = {
            'CamOsTsemTimedDown': self._h_sem_timed_down, 'CamOsTsemUp': self._h_sem_up,
            'CamOsTimerAdd': self._h_camos_timer_add, 'CamOsTimerModify': self._h_camos_timer_modify,
            'CamI2cOpen': self._h_cam_i2c_open, 'CamI2cTransfer': self._h_cam_i2c_transfer,
            'CamI2cClose': lambda m, a: 0,
            'i2c_transfer': self._h_i2c_transfer, '__put_task_struct': lambda m, a: 0,
            'prepare_to_wait_event': self._h_prepare_snr,
            'sched_setscheduler': self._h_sched, 'sched_setscheduler_nocheck': self._h_sched,
            'CamOsThreadCreate': self._h_camos_thread_create,
            # VIF's and CSI's start (the frame's steps before SNR's) and their bit helpers
            '_set_bit': lambda m, a: m.write(a[1] + 4 * (a[0] // 32), struct.pack(
                '<I', m.u32(a[1] + 4 * (a[0] // 32)) | (1 << (a[0] % 32)))) or 0,
            '_clear_bit': lambda m, a: m.write(a[1] + 4 * (a[0] // 32), struct.pack(
                '<I', m.u32(a[1] + 4 * (a[0] // 32)) & ~(1 << (a[0] % 32)))) or 0,
            'CamOsIrqSetAffinityHint': lambda m, a: 0, 'sscanf': self._h_sscanf,
            'arm_copy_from_user': self._h_copy, 'arm_copy_to_user': self._h_copy, 'irq_set_affinity_hint': lambda m, a: 0,
        }
        super().__init__(ko_path, dt=dt, extra_handlers=h)
        segs, self.fake_syms = FAKE
        self.u.mem_map(FAKE_BASE, FAKE_SIZE)
        for va, data, memsz in segs:
            self.u.mem_write(va, data + bytes(memsz - len(data)))
        self.fk = self.fake_syms['fk']
        self._hook_border()

    # ---- the border, recorded where the callee is code of the module ----

    def _hook_border(self):
        from unicorn import UC_HOOK_CODE
        from unicorn.arm_const import (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_LR,
                                       UC_ARM_REG_PC)
        regs = (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3)
        self.border_rets = []		# this step's calls with what they answered

        self.border_open = None		# the border call running: what it calls is the callee block's own work
        self.riu_log = []		# [(va, size, value, the register's old value, written by VIF or CSI)]

        def riu_write(env, va, size, value):
            if vif_world.PADS_BY_PINCTRL and (va - RIU_VA) >> 9 in vif_world.PAD_BANKS + (vif_world.CLOCK_BANK,):
                # on 7.3 the pads are pinctrl's and the clock generator the clock framework's: the stock's writes
                # there are not ours to make (the clocks VIF and CSI set: mhal_vif_bus_compare, mhal_csi_compare)
                return
            old = self.rd16(va & ~3)
            self.riu_log.append((va, size, value, old, (self.border_open or '').startswith(('DrvVif_', 'Drv_CSI'))))
        self.on_mmio_write_range(RIU_VA, RIU_VA + RIU_SIZE, riu_write)

        def entry(u, addr, size, name):
            if self.border_open:
                return
            self.border_open = name
            args = [u.reg_read(r) for r in regs]
            rec = [name, args, None, None]
            self.border_log.append((name, args))
            self.border_rets.append(rec)
            lr = u.reg_read(UC_ARM_REG_LR) & ~1
            box = []
            if name == 'DrvVif_IntGet' and self.int_counts is not None:
                u.mem_write(args[1], struct.pack('<5I', *self.int_counts))
                u.reg_write(UC_ARM_REG_R0, 0)
                u.reg_write(UC_ARM_REG_PC, u.reg_read(UC_ARM_REG_LR))

            def back(u2, a2, s2, _):
                self.border_open = None
                rec[2] = u2.reg_read(UC_ARM_REG_R0)
                rec[3] = [bytes(u2.mem_read(args[i], n)) if args[i] else None for i, n in OUTS.get(name, ())]
                u2.hook_del(box[0])
            box.append(u.hook_add(UC_HOOK_CODE, back, begin=lr, end=lr))

        for name in BORDER:
            a = self.ko.syms.get(name)
            if a is not None:
                self.u.hook_add(UC_HOOK_CODE, entry, begin=a & ~1, end=a & ~1, user_data=name)

    # ---- CamOs and kernel pieces SNR adds ----

    BAD_USER = 0x0BAD0000

    def _h_copy(self, m, a):
        if a[0] == self.BAD_USER or a[1] == self.BAD_USER:
            return a[2]
        m.write(a[0], m.read(a[1], a[2]))
        return 0

    def _h_sscanf(self, m, a):
        """The kernel's vsscanf for the conversions the text commands use: %u %d %x %s (with a width) and %n."""
        import re
        text = m.cstr(a[0]).decode('latin1')
        fmt = m.cstr(a[1]).decode('latin1')
        args = [a[2], a[3]] + [m.stack_arg(i) for i in range(8)]
        pos, n, k = 0, 0, 0
        for tok in re.finditer(r'%(\d*)([udxsn])|(\s+)|([^%\s]+)', fmt):
            width, conv, space, lit = tok.groups()
            if space:
                while pos < len(text) and text[pos].isspace():
                    pos += 1
                continue
            if lit:
                if not text.startswith(lit, pos):
                    break
                pos += len(lit)
                continue
            if conv == 'n':
                m.write(args[k], struct.pack('<i', pos))
                k += 1
                continue
            while pos < len(text) and text[pos].isspace():
                pos += 1
            if conv == 's':
                mo = re.match(r'\S+', text[pos:])
                if not mo:
                    break
                word = mo.group(0)[:int(width)] if width else mo.group(0)
                m.write(args[k], word.encode('latin1') + b'\0')
                pos += len(word)
            else:
                pat = {'u': r'[+-]?\d+', 'd': r'[+-]?\d+', 'x': r'[+-]?(0[xX])?[0-9a-fA-F]+'}[conv]
                mo = re.match(pat, text[pos:])
                if not mo:
                    break
                v = int(mo.group(0), 16 if conv == 'x' else 10)
                m.write(args[k], struct.pack('<I', v & 0xFFFFFFFF))
                pos += len(mo.group(0))
            k += 1
            n += 1
        return n

    def _h_camos_thread_create(self, m, a):
        """CamOs turns a priority of 71 … 99 into SCHED_RR (the kernel side of cam_os_wrapper.c); logged as that."""
        attr_p = a[1]
        if attr_p:
            p = m.u32(attr_p)
            if 70 < p < 95:
                self.sched_log.append((2, (p - 71) * 93 // 23 + 1))
            elif 95 <= p <= 100:
                self.sched_log.append((2, min(p, 99)))
            else:
                self.sched_log.append(('nice', p))
        return self._h_thread_create(m, a)

    def _h_sched(self, m, a):
        self.sched_log.append((a[1], m.u32(a[2]) if a[2] else None))
        return 0

    def _h_sem_timed_down(self, m, a):
        if self.sems.get(a[0], 0) > 0:
            self.sems[a[0]] -= 1
            return 0
        if self.wait_error:
            return 0xFFFFFFFF	# CAM_OS_FAIL
        self.cur.sem_given = False
        self._block(('semt', a[0]), self.now_us + a[1] * 1000)

    def _h_sem_up(self, m, a):
        for t in self.threads + [self._main]:
            if t is not None and t.state == 'blocked' and t.wait in (('sem', a[0]), ('semt', a[0])):
                t.sem_given = True
                self._wake(t, 0)
                return 0
        self.sems[a[0]] = self.sems.get(a[0], 0) + 1
        return 0

    def _h_prepare_snr(self, m, a):
        self._h_prepare(m, a)
        return (-512 & 0xFFFFFFFF) if self.wait_error else 0	# -ERESTARTSYS: a signal is pending

    def _wake(self, t, retval):
        if t.wait and t.wait[0] == 'semt' and not getattr(t, 'sem_given', True):
            retval = -4		# CAM_OS_TIMEOUT
        super()._wake(t, retval)

    # Timers in jiffies (HZ 100) whichever API armed them: CamOs rounds milliseconds up to jiffies too; and a
    # delete is logged only when it stops an armed timer (deleting an expired one does nothing).
    def _h_timer_add(self, m, a):
        ms = -(-a[1] // 10) * 10
        self.timers[a[0]] = [self.now_us + ms * 1000, a[3], a[2]]
        self.timer_log.append(('add', ms))
        return 0

    def _h_timer_del(self, m, a):
        was = 1 if self.timers.get(a[0]) else 0
        if was:
            self.timer_log.append(('del',))
        self.timers[a[0]] = None
        return was

    def _h_camos_timer_add(self, m, a):
        self.timer_fn[a[0]] = (a[3], a[2])
        return self._h_timer_add(m, a)

    def _h_camos_timer_modify(self, m, a):
        fn, data = self.timer_fn[a[0]]
        ms = -(-a[1] // 10) * 10
        self.timers[a[0]] = [self.now_us + ms * 1000, fn, data]
        self.timer_log.append(('add', ms))
        return 0

    def _h_cam_i2c_open(self, m, a):
        m.write(a[0], struct.pack('<iI', a[1], m.alloc(struct.pack('<I', a[1]) + bytes(60))))
        return 0

    def _h_cam_i2c_transfer(self, m, a):
        return self._h_i2c_transfer(m, [m.u32(a[0] + 4), a[1], a[2]])

    def _h_i2c_transfer(self, m, a):
        adap, msgs, num = a[0], a[1], a[2]
        bus = m.u32(adap)
        rec = []
        ptr = None
        for i in range(num):
            addr, flags, ln, buf = struct.unpack('<HHHxxI', m.read(msgs + 12 * i, 12))
            regs = self.i2c_regs.setdefault((bus, addr), bytearray(range(256)) * 256)
            if flags & 1:
                if not self.i2c_fail:
                    p = ptr or 0
                    m.write(buf, bytes(regs[(p + k) & 0xFFFF] for k in range(ln)))
                rec.append((addr, flags, ln))
            else:
                data = m.read(buf, ln)
                rec.append((addr, flags, data))
                if not self.i2c_fail and data:
                    # the register address is the first one or two bytes; a write past them stores the data
                    ptr = int.from_bytes(data[:2], 'big') if len(data) >= 2 and num == 2 else data[0]
        self.i2c_log.append((bus, rec))
        return (-5 & 0xFFFFFFFF) if self.i2c_fail else num

    # ---- the stand-in driver ----

    def fk_w32(self, off, v):
        self.ko.write(self.fk + off, struct.pack('<I', v & 0xFFFFFFFF))

    def fk_r32(self, off):
        return self.ko.u32(self.fk + off)

    def fk_log(self):
        n = self.fk_r32(FK_NLOG)
        raw = self.ko.read(self.fk + FK_LOG, 28 * n)
        return [struct.unpack_from('<7I', raw, 28 * i) for i in range(n)]

    def fk_clear_log(self):
        self.fk_w32(FK_NLOG, 0)


# ---- one module, booted as the frame boots it, observed step by step ----

from koload import STACK, STACK_SZ, HEAP, HEAP_SZ  # noqa: E402

GC8613_ON = [  # the vendor GC8613 driver's power-on through ISensorIfAPI (sensor-gc8613.md §5.1), pad 0, 24 MHz
    (0, 0x1c, (0, 1, 4)), (0, 0x20, (0, 4)), (0, 0x24, (0, 4, 1)), (0, 0x28, (0, 0, 0x1c00, 0)),
    (0, 0x08, (0, 1)), (0, 0x0c, (0, 1)), (0, 0x08, (0, 0)), (0, 0x0c, (0, 0)), (0, 0x10, (0, 1, 10)),
]
GC8613_OFF = [(0, 0x08, (0, 1)), (0, 0x0c, (0, 1)), (0, 0x20, (0, 0xffffffff)), (0, 0x10, (0, 0, 10))]
GC8613_INIT = [  # a register list, a read, a burst: what an init function sends over the I2C table
    (1, 0x1c, (0xfeed0000, 3)), (1, 0x18, (0x03f0, 0xfeed0010)), (1, 0x14, (0x0100, 0x01)),
    (1, 0x20, (0xfeed0020, 2)), (1, 0x24, (0xfeed0020, 2)), (1, 0x28, (0xfeed0000, 2)),
]


class Run:
    """One module (kind 'vendor' or 'full') in its own SnrWorld; every step leaves one observation."""

    def __init__(self, kind, ko, dt=None, probe=True, *, vendor=None):
        self.kind = kind
        self.w = SnrWorld(ko, dt=dt)
        self.obs = []
        self.vendor = vendor		# the vendor's run of the same case, done first
        self.riu_after = {}		# vendor: the registers after a decided step, {label: the RIU image}
        self.syms = self.w.ko.syms
        self.hb = self.syms.get('snr_sensors') or self.syms.get('g_SensorHandle')
        self.vb = self.syms.get('snr_vcms') or self.syms.get('g_VcmHandle')
        self.w.call('ISRCB_EarlyInit')
        self.w.call('mstar_csi_init')
        self.w.call(self.w.ko.u32(self.w.platform_drivers[-1]), [self.w.make_dt_pdev('sstar,csi')])
        self.w.call('DrvVif_Init')
        self.pdev = None
        if probe:
            self.w.call('mstar_sensorif_init_driver')
            self.drv = self.w.platform_drivers[-1]
            self.pdev = self.w.make_dt_pdev('sstar,sensorif')
            self.w.call(self.w.ko.u32(self.drv), [self.pdev])
        self.reset_trace()

    # -- what a step saw --

    def reset_trace(self):
        w = self.w
        w.fk_clear_log()
        w.border_log.clear()
        if hasattr(w, 'border_rets'):
            w.border_rets.clear()
            w.border_open = None	# a tail call from the last step never came back through its hook
            w.riu_log.clear()
        w.i2c_log.clear()
        w.mmio_writes.clear()
        w.mutex_ops.clear()
        w.timer_log.clear()
        w.thread_log.clear()
        w.sched_log.clear()
        w.logs.clear()

    def tag(self, v):
        """A value as both modules can agree on it: small values as they are, addresses by what they point into."""
        if FAKE_BASE <= v < FAKE_BASE + FAKE_SIZE:
            return ('fake', v - FAKE_BASE)
        for base, n, what in ((self.hb, 20 * 0xa1c, 'sensor'), (self.vb, 4 * 0x54, 'vcm')):
            if base and base <= v < base + n:
                size = 0xa1c if what == 'sensor' else 0x54
                i, off = divmod(v - base, size)
                return (what, i // 4, i % 4, off) if what == 'sensor' else (what, i, off)
        if STACK <= v < STACK + STACK_SZ:
            return 'stack'
        if HEAP <= v < HEAP + HEAP_SZ:
            return 'heap'
        if 0x100000 <= v < 0x1000000:
            return 'module'
        return v

    def fake_log(self):
        out = []
        for e in self.w.fk_log():
            cid = e[0]
            if cid in CB_NAME:
                name = CB_NAME[cid]
                kinds = ARGS[name]
                args = [self.tag(e[1])]
                regs = list(e[2:5]) + list(e[5:7])
                for k, v in zip(kinds, regs):
                    if k != 'x':		# x: a register the callee does not take
                        args.append(self.tag(v) if k == 'p' else v)
                out.append((name, tuple(args)))
            elif cid in (0x80, 0x81):
                out.append(('init_fn' if cid == 0x80 else 'vcm_init_fn',) + tuple(self.tag(x) for x in e[1:6]))
            else:
                out.append(('script', hex(cid)) + tuple(e[1:4]))
        return out

    def border(self):
        return [(n, tuple(self.tag(x) for x in a[:ARITY.get(n, 4)])) for n, a in self.w.border_log
                if n not in UNCOMPARED]

    def mutexes(self):
        w = self.w
        locks = {}
        if 'snr_pad' not in self.syms:
            for p in range(4):
                locks[self.syms['gDrvSensorCtx'] + 0x3c + 0x74 * p] = p
        else:
            base, size = self.syms['snr_pad'], self.pad_state_size()
            for p in range(4):
                locks[base + size * p + self.lock_off()] = p
        return [(op, locks.get(a, 'other')) for op, a in w.mutex_ops if op in ('lock', 'unlock') and a in locks]

    _ps = None

    def pad_state_size(self):
        if self._ps is None:
            e = ELFFile(open(self.w.ko_path, 'rb'))
            sym = [s for s in e.get_section_by_name('.symtab').iter_symbols() if s.name == 'snr_pad'][0]
            Run._ps = (sym['st_size'] // 4, None)
        return self._ps[0]

    def lock_off(self):
        return 0	# struct snr_pad_state opens with its mutex

    def step(self, label, fn, args=(), outs=(), riu=True):
        """Calls fn(args) (a name or an address) and records what happened; outs: (address, length) read after."""
        w = self.w
        self.reset_trace()
        err = None
        try:
            raw = w.call(fn, list(args))
            ret = s32(raw)
        except RuntimeError as e:
            # Keep the fault reason across modules with different code addresses.
            msg = str(e).split(' at pc=', 1)[0]
            if ': stopped at ' in msg:
                msg = msg.split(': stopped at ', 1)[1].split(': ', 1)[1]
            raw, ret, err = None, None, msg
            for a_, t in list(w.mutexes.items()):	# a lock the faulted call held would stop every later step
                if t is not None and t not in w.threads:
                    w.mutexes[a_] = None
        for rec in getattr(w, 'border_rets', ()):
            if rec[2] is None and raw is not None:	# a tail call from the stepped function: its answer is the step's
                rec[2] = raw
                rec[3] = [w.ko.read(rec[1][i], n) if rec[1][i] else None for i, n in OUTS.get(rec[0], ())]
        o = {
            'ret': ret, 'fault': err,
            'outs': [w.ko.read(a, n).hex() for a, n in outs],
            'drv': self.fake_log(), 'border': self.border(), 'i2c': list(w.i2c_log),
            'locks': self.mutexes(), 'timers': list(w.timer_log),
            'threads': [x[:1] + x[2:] for x in w.thread_log], 'sched': list(w.sched_log),	# not the name
        }
        if riu:
            o['riu'] = riu_view(w)
        self.obs.append((label, o))
        return ret

    def advance(self, label, ms):
        self.reset_trace()
        self.w.advance(ms)
        o = {'drv': self.fake_log(), 'border': self.border(), 'i2c': list(self.w.i2c_log),
             'locks': self.mutexes(), 'timers': list(self.w.timer_log)}
        o['riu'] = riu_view(self.w)
        self.obs.append((label, o))

    def frame_event(self, label, isr_id):
        """The VIF raises ISRCB id: the registry calls what is registered for it."""
        self.step(label, 'ISRCB_Proc', [isr_id])
        del self.obs[-1][1]['ret']  # ISRCB_Proc returns void.

    def decide(self, why, kinds=None, **wants):
        """The last observation answers otherwise on purpose: wants[key] = (the vendor's answer,
        ours). Ours may be a function of the vendor's value, so it stays held to the vendor's where the decision is
        silent; the other keys of the observation are compared as usual. kinds: the runs the decision holds for
        (all when None); the others are held to the vendor's."""
        self.obs[-1][1]['decided'] = (why, wants, kinds)

    def riu(self):
        return bytes(self.w.u.mem_read(RIU_VA, RIU_SIZE))

    def csi_stop(self, label, fn, pad, lanes):
        """Fn, ISensorIfAPI's CSI lanes, with on = 0. Our CSI stops the receiver, the vendor's routes
        the lanes as for on = 1. Ours' want: mhal_csi_compare.stopped() of the vendor's registers before the step,
        with the vendor's SetLane(pad, 0, 1) tried on them as its reference (that call writes only registers, so
        putting them back undoes it). Our full module then takes the vendor's registers, so the next steps start
        the same on both."""
        if self.kind == 'vendor':
            start = self.riu()
            self.w.call(self.syms['Drv_CSISetLane'], [pad, 0, 1])
            ref = self.riu()
            self.w.u.mem_write(RIU_VA, start)
            self.step(label, fn, [pad, lanes, 0])
            self.riu_after[label] = self.riu()
            self.decide('on = 0 stops the receiver', kinds=('full',),
                        riu=(lambda v: v, stopped_view(start, ref, pad)))
            return
        self.step(label, fn, [pad, lanes, 0])
        if self.kind == 'full':
            self.w.u.mem_write(RIU_VA, self.vendor.riu_after[label])

    # -- the stand-in driver --

    def drv_setup(self, fields=None, cbs='all', rets=None, outs=None, scripts=None, init_ret=0, vcm_cbs=0):
        w = self.w
        mask = (1 << CB_COUNT) - 1 if cbs == 'all' else sum(1 << CB[c] for c in cbs)
        w.fk_w32(FK_CB_MASK, mask & 0xffffffff)
        w.fk_w32(FK_CB_MASK + 4, mask >> 32)
        w.fk_w32(FK_VCM_MASK, vcm_cbs)
        w.ko.write(w.fk + FK_RET, bytes(4 * NCB))
        w.ko.write(w.fk + FK_OUTPTR, bytes(4 * NCB))
        for name, v in (rets or {}).items():
            w.fk_w32(FK_RET + 4 * CB[name], v)
        for name, vals in (outs or {}).items():
            w.fk_w32(FK_OUTPTR + 4 * CB[name], sum(2 << k for k, v in enumerate(vals) if v is not None))
            for k, v in enumerate(vals):
                w.fk_w32(FK_OUT + 12 * CB[name] + 4 * k, v or 0)
        w.ko.write(w.fk + FK_FIELDS, bytes(0xa1c))
        w.ko.write(w.fk + FK_FIELDS_MASK, bytes(4 * 21))
        for off, v in (fields or {}).items():
            if isinstance(v, (bytes, bytearray)):
                for k in range(0, len(v), 4):
                    self._field(off + k, int.from_bytes(bytes(v[k:k + 4]).ljust(4, b'\0'), 'little'))
            else:
                self._field(off, v)
        w.ko.write(w.fk + FK_SCRIPT, bytes(4 * NSTEP * 24))
        for which, steps in (scripts or {}).items():
            for i, (table, off, a) in enumerate(steps):
                base = FK_SCRIPT + (which * NSTEP + i) * 24
                w.fk_w32(base, table)
                w.fk_w32(base + 4, off)
                for k, v in enumerate(a):
                    w.fk_w32(base + 8 + 4 * k, v)
            if len(steps) < NSTEP:
                w.fk_w32(FK_SCRIPT + (which * NSTEP + len(steps)) * 24, 2)
        w.fk_w32(FK_INIT_RET, init_ret)
        words = [0x0100 + i * 0x00010001 for i in range(64)]
        words[0x20], words[0x21] = 0x0abc, w.fk + FK_BUF + 4 * 0x30	# a burst: {reg, values at word 0x30}
        w.ko.write(w.fk + FK_BUF, struct.pack('<64I', *words))

    def _field(self, off, v):
        w = self.w
        i = off // 4
        w.fk_w32(FK_FIELDS + off, v)
        m = w.fk_r32(FK_FIELDS_MASK + 4 * (i // 32))
        w.fk_w32(FK_FIELDS_MASK + 4 * (i // 32), m | (1 << (i % 32)))

    def fn_name(self, a):
        """The name of the module's function or import at a, if it is one of the border's."""
        a &= ~1
        name = self.w.ko.imports.get(a & ~3)
        if name:
            return name
        for n in BORDER:
            if (self.syms.get(n, 1) & ~1) == a:
                return n
        return 'other'

    def handle(self, slot, pad):
        return self.hb + 0xa1c * (4 * slot + pad)

    def table(self, slot, pad, which):
        """The address of ISensorIfAPI (0x44) or the I2C table (0x40) handed to the driver of (slot, pad)."""
        return self.w.ko.u32(self.handle(slot, pad) + which)

    def buf(self, n, fill=0xcc):
        return self.w.ko.alloc(bytes([fill]) * n)


def riu_view(w):
    """The step's register writes: SNR's and the other blocks' in their order, VIF's and CSI's as the hardware sees them
    (vif_world.hardware_view, the view of VIF's own tests: the order and width of writes the hardware does not act on
    is the block's choice)."""
    events = []
    for va, size, value, old, vif in w.riu_log:
        bank, offset = divmod(va - RIU_VA, 0x200)
        reg, byte = divmod(offset, 4)
        events.append(('write', bank, reg, byte, size, value, old) if vif else ('raw', va, size, value))
    return [tuple(e) for e in hardware_view(events)]


def stopped_view(start, ref, pad):
    """A step that stops pad's receiver as the hardware sees it (riu_view), from the RIU images before it and of
    the reference run: the registers mhal_csi_compare.stopped() changes, with their values."""
    def image(riu):
        return {RIU_VA + b * 0x200 + i: riu[b * 0x200 + i] for b in (ANA[pad], MAC[pad]) for i in range(0x200)}
    before = image(start)
    after = stopped(before, image(ref), pad)
    words = sorted({va & ~3 for va in after if after[va] != before[va]})
    return [('state', [((divmod(va - RIU_VA, 0x200)[0], (va - RIU_VA) % 0x200 // 4), after[va] | after[va + 1] << 8)
                       for va in words])]


def compare(res, case, a, b):
    """Every observation of b against a's, field by field."""
    if len(a.obs) != len(b.obs):
        res.fail(case, f'{len(a.obs)} steps against {len(b.obs)}')
        return
    for (la, oa), (lb, ob) in zip(a.obs, b.obs):
        why, wants, kinds = oa.get('decided', (None, {}, None))
        if kinds and b.kind not in kinds:
            wants = {}
        for k in wants:
            if k not in oa or k not in ob:
                res.fail(f'{case}/{la}/{k}', f'missing decided observation: {why}')
        for k in oa:
            if k == 'decided' or k not in ob:
                continue
            if k in wants:
                stock, ours = wants[k]
                stock = stock(oa[k]) if callable(stock) else stock
                ours = ours(oa[k]) if callable(ours) else ours
                res.eq(f'{case}/{la}/{k} [decided: {why}]', (oa[k], ob[k]), (stock, ours))
                continue
            res.eq(f'{case}/{la}/{k}', ob[k], oa[k])


class Result:
    def __init__(self, verbose):
        self.passed = self.failed = 0
        self.verbose = verbose
        self.fails = []

    def eq(self, what, got, want):
        if got == want:
            self.passed += 1
            if self.verbose:
                print('  ok', what)
        else:
            self.failed += 1
            self.fails.append(what)
            print(f'FAIL {what}\n   ours  : {str(got)[:600]}\n   vendor: {str(want)[:600]}')

    def fail(self, what, why):
        self.failed += 1
        self.fails.append(what)
        print(f'FAIL {what}: {why}')


# ---- the cases ----

def mode_fields(n=3, cur=1, base=1000):
    f = {0x90: n, 0x94: cur}
    for i in range(n):
        f[0x98 + 72 * i] = struct.pack('<8I', base + i, 2 * base + i, 30000 - i, 1000 + i, 16 + i, 8 + i,
                                       base + 100 + i, 2 * base + 100 + i) + (b'mode %d' % i).ljust(32, b'\0') + \
            struct.pack('<II', 2250 + i, 7400 + i)
    return f


def sensor_fields(bus=1, prec=1, bayer=1, rgbir=0, mipi_fmt=1, yuv=0, **kw):
    f = {0x04: b'GC8613-STANDIN\0\0', 0x30: 0, 0x34: 1, 0x38: 200000, 0x3c: 0x20,
         0x48: 2, 0x4c: 2, 0x50: 1, 0x54: 1, 0x58: 1, 0x5c: 0, 0x60: 1, 0x64: 0, 0x68: 1, 0x6c: 2,
         0x70: bayer, 0x74: rgbir, 0x78: bus, 0x7c: prec, 0x80: 0, 0x84: 0,
         0x950: 4, 0x954: mipi_fmt, 0x958: yuv, 0x95c: 0, 0x960: 3, 0x964: 0, 0x968: 1, 0x978: 0x55,
         0x97c: 10, 0x988: 0x988}
    f.update(mode_fields())
    f.update(kw.get('extra', {}))
    return f


# what the stand-in answers through its pointer arguments, first pointer first
STD_OUTS = {'GetAEUSecs': (33000,), 'GetAEGain': (4096,), 'GetSensorID': (0x8613,), 'GetOrien': (2,),
            'GetVideoResNum': (3,), 'GetCurSwitchSensorId': (1,), 'GetAEMinMaxGain': (1024, 65536),
            'GetShutterInfo': (200000000, 14800, 14800), 'vcm_GetCurPos': (300,), 'vcm_GetMinMaxPos': (10, 1000)}


def register(r, pad=0, priv=0x1234, scripts=None, fields=None, cbs='all', rets=None, ex=True, init_ret=0):
    r.drv_setup(fields=fields if fields is not None else sensor_fields(), cbs=cbs, rets=rets or {'GetFPS': 29970},
                outs=STD_OUTS, scripts=scripts or {0: GC8613_ON, 1: GC8613_OFF, 2: GC8613_INIT}, init_ret=init_ret)
    fi = r.w.fake_syms['fake_init'] | 1
    if ex:
        return r.step(f'register pad {pad}', 'DrvRegisterSensorDriverEx', [pad, fi, priv])
    return r.step(f'register pad {pad}', 'DrvRegisterSensorDriver', [pad, fi])


def handle_view(r, slot, pad):
    """The handle's fields SNR writes, as a step observation."""
    h = r.handle(slot, pad)
    w = r.w
    o = {'pad': w.ko.u32(h + 0x88), 'priv': w.ko.u32(h + 0x28), 'slave': w.ko.read(h + 0x3c, 2).hex(),
         'i2c': r.tag(w.ko.u32(h + 0x40)), 'pins': r.tag(w.ko.u32(h + 0x44))}
    ifp, i2p = w.ko.u32(h + 0x44), w.ko.u32(h + 0x40)
    if ifp:
        # which slots are filled, and the CSI / VIF functions handed over as they are
        o['if'] = [r.tag(w.ko.u32(ifp + 4 * i)) != 0 for i in range(17)]
        o['if_direct'] = [r.fn_name(w.ko.u32(ifp + 4 * i)) for i in (7, 9, 10, 12, 14)]
    if i2p:
        o['i2c_tbl'] = [w.ko.u32(i2p + 4 * i) != 0 for i in range(12)] + [w.ko.u32(i2p + 8)]
    r.obs.append((f'handle {slot}/{pad}', o))


def case_versions(r):
    for fn in ('DrvSensorHandleVer', 'DrvSensorIFVer', 'DrvSensorI2CVer'):
        for maj, mn in ((2, 2), (2, 1), (1, 1), (3, 0), (2, 9), (0, 0), (1, 5), (0xffffffff, 1)):
            r.step(f'{fn} {maj}.{mn}', fn, [maj, mn])


def case_register(r):
    register(r, 0)
    handle_view(r, 0, 0)
    register(r, 0)						# taken
    register(r, 1, ex=False)
    handle_view(r, 0, 1)
    register(r, 4)
    register(r, 0xffffffff)
    for pad, sid in ((0, 0x6e), (0, 0), (1, 0x30), (2, 0x30), (5, 0x30), (5, 0)):
        r.step(f'slave id {pad} {sid:#x}', 'DrvRegisterSensorI2CSlaveID', [pad, sid])
        if pad < 2:
            handle_view(r, 0, pad)
    fi = r.w.fake_syms['fake_init'] | 1
    for pad, plane in ((0, 0), (0, 1), (0, 1), (0, 3), (0, 4), (4, 0), (2, 2)):
        r.step(f'plane {pad}/{plane}', 'DrvRegisterPlaneDriverEx', [pad, plane, fi, 0x55 + plane])
    r.step('plane no ex', 'DrvRegisterPlaneDriver', [1, 0, fi])
    handle_view(r, 1, 0)
    handle_view(r, 2, 0)
    for pad, plane, sid in ((0, 0, 0x22), (0, 1, 0), (0, 2, 0x22), (3, 0, 0x22), (4, 0, 1), (0, 4, 1), (4, 0, 0),
                           (0, 4, 0)):
        r.step(f'plane slave {pad}/{plane}', 'DrvRegisterPlaneI2CSlaveID', [pad, plane, sid])
    handle_view(r, 1, 0)
    for pad in (0, 1, 3, 4):
        r.step(f'exist {pad}', 'DrvSensorExist', [pad])
    for pad in (1, 0, 0, 7):
        r.step(f'release {pad}', 'DrvSensorRelease', [pad])
        if pad < 2:
            handle_view(r, 0, pad)
    handle_view(r, 1, 0)			# a plane's handle keeps no I2C table after the release either
    r.step('exist after release', 'DrvSensorExist', [0])
    register(r, 0, priv=0x99)
    handle_view(r, 0, 0)
    r.step('exist again', 'DrvSensorExist', [0])
    # the lens motor
    fv = r.w.fake_syms['fake_vcm_init'] | 1
    r.w.fk_w32(FK_VCM_MASK, 0x3f)
    for pad in (0, 0, 2, 4):
        r.step(f'vcm {pad}', 'DrvRegisterVcmDriver', [pad, fv])
    v = r.vb
    r.obs.append(('vcm handle', {'i2c': r.tag(r.w.ko.u32(v + 0x34)), 'pins': r.tag(r.w.ko.u32(v + 0x38)),
                                 'pins_tbl': r.w.ko.read(r.w.ko.u32(v + 0x38), 8).hex() if r.w.ko.u32(v + 0x38) else ''}))
    for pad in (0, 9):
        r.step(f'vcm release {pad}', 'DrvReleaseVcmDriver', [pad])


def case_pins(r):
    """Every ISensorIfAPI slot the driver may call, with values in and out of range."""
    register(r, 0, scripts={})
    register(r, 2, scripts={})
    ifp = r.table(0, 0, 0x44)
    lanes = r.buf(4)
    for pad in (0, 2, 4):
        for v in (0, 1, 2):
            r.step(f'pwdn {pad} {v}', r.w.ko.u32(ifp + 0x08), [pad, v])
            r.step(f'reset {pad} {v}', r.w.ko.u32(ifp + 0x0c), [pad, v])
    for f in list(range(0, 14)) + [0xffffffff]:
        r.step(f'mclk {f}', r.w.ko.u32(ifp + 0x10), [0, f & 1, f])
        r.step(f'query mclk {f}', r.w.ko.u32(ifp + 0x14), [2, f])
    r.step('mclk pad 4', r.w.ko.u32(ifp + 0x10), [4, 1, 10])
    for pad in (0, 2, 3):
        r.step(f'lanes {pad}', r.w.ko.u32(ifp + 0x18), [pad, lanes], outs=[(lanes, 4)])
    for pad, bus in ((0, 1), (0, 0), (2, 1), (1, 3)):
        r.step(f'io pad {pad} {bus}', r.w.ko.u32(ifp + 0x1c), [pad, bus, 4])
    for c in list(range(-2, 12)) + [0x7fffffff]:
        r.step(f'csi clk {c}', r.w.ko.u32(ifp + 0x20), [0, c & 0xffffffff])
    r.step('csi clk pad 2', r.w.ko.u32(ifp + 0x20), [2, 4])
    for n in (4, 2):
        r.step(f'csi lanes {n} 1', r.w.ko.u32(ifp + 0x24), [0, n, 1])
    r.csi_stop('csi lanes 4 0', r.w.ko.u32(ifp + 0x24), 0, 4)
    r.step('long packet', r.w.ko.u32(ifp + 0x28), [0, 0, 0x1c00, 0])
    r.step('clk data skip', r.w.ko.u32(ifp + 0x30), [0, 3, 2])
    for m in range(0, 12):
        r.step(f'hdr {m}', r.w.ko.u32(ifp + 0x34), [0, m, 1])
    r.step('yuv swap', r.w.ko.u32(ifp + 0x38), [0, 1])


def case_i2c(r):
    register(r, 0, scripts={})
    register(r, 1, scripts={})
    w = r.w
    buf = r.buf(64)
    for bus, fmt in ((1, 0), (0x101, 1), (2, 2), (1, 3), (1, 4)):
        r.step(f'wpair {bus} {fmt}', 'WriteRegisterPair', [bus, 0x20, 0x31234, 0x15678, fmt])
        r.step(f'rpair {bus} {fmt}', 'ReadRegisterPair', [bus, 0x20, 0x1234, buf, fmt], outs=[(buf, 4)])
        r.step(f'rburst {bus} {fmt}', 'ReadRegisterBurst', [bus, 0x21, 0x1234, buf, 5, fmt], outs=[(buf, 8)])
    w.i2c_fail = True
    r.step('wpair fail', 'WriteRegisterPair', [1, 0x20, 1, 2, 1])
    r.step('rpair fail', 'ReadRegisterPair', [1, 0x20, 1, buf, 1], outs=[(buf, 4)])
    r.step('rburst fail', 'ReadRegisterBurst', [1, 0x20, 1, buf, 2, 1], outs=[(buf, 4)])
    w.i2c_fail = False
    for pad, ab, db in ((0, 1, 1), (0, 2, 1), (1, 1, 2), (0, 2, 2), (0, 0, 0), (0, 3, 1), (1, 1, 3)):
        req = w.ko.alloc(struct.pack('<6I', 0x6e, ab, db, 100000, 0x3f02, 0xa55a) + b'\xcc' * 8)
        r.step(f'i2cRead {pad} {ab}{db}', 'DrvSensorI2cRead', [pad, req], outs=[(req, 32)])
        req = w.ko.alloc(struct.pack('<6I', 0x6e, ab, db, 100000, 0x3f02, 0xa55a) + b'\xcc' * 8)
        r.step(f'i2cWrite {pad} {ab}{db}', 'DrvSensorI2cWrite', [pad, req], outs=[(req, 32)])
    w.i2c_fail = True
    req = w.ko.alloc(struct.pack('<6I', 0x6e, 2, 1, 100000, 0x3f02, 0xa55a))
    r.step('i2cRead fail', 'DrvSensorI2cRead', [0, req], outs=[(req, 24)])
    r.decide('report a failed bus read', ret=(0, -1))
    r.step('i2cWrite fail', 'DrvSensorI2cWrite', [0, req], outs=[(req, 24)])
    r.decide('report a failed bus write', ret=(0, -1))
    w.i2c_fail = False
    for op in ('Read', 'Write'):
        fn = 'DrvSensorI2c' + op
        r.step(f'{fn} pad 4', fn, [4, req], outs=[(req, 24)])
        r.decide('reject an invalid pad before touching the bus',
                 ret=(None, -1), fault=(f'main:{fn}: Invalid memory fetch (UC_ERR_FETCH_UNMAPPED)', None))
    # the table a driver gets, every slot, every format
    tbl = r.table(0, 0, 0x40)
    cfg = r.handle(0, 0) + 0x30
    lst = w.ko.alloc(struct.pack('<8H', 0x100, 0x11, 0x101, 0x22, 0x0102, 0x33, 0x0103, 0x44))
    vals = w.ko.alloc(struct.pack('<20H', *[0x1122 + 0x1111 * i & 0xffff for i in range(20)]))
    burst = w.ko.alloc(struct.pack('<HHI', 0x0abc, 0xeeee, vals))
    for fmt in range(5):
        w.ko.write(cfg + 4, struct.pack('<I', fmt))
        r.step(f'tbl open {fmt}', w.ko.u32(tbl + 0x0c), [tbl, cfg])
        r.step(f'tbl write {fmt}', w.ko.u32(tbl + 0x14), [tbl, cfg, 0x10123, 0x14567])
        r.step(f'tbl read {fmt}', w.ko.u32(tbl + 0x18), [tbl, cfg, 0x10123, buf], outs=[(buf, 4)])
        r.step(f'tbl list {fmt}', w.ko.u32(tbl + 0x1c), [tbl, cfg, lst, 4])
        r.step(f'tbl rlist {fmt}', w.ko.u32(tbl + 0x28), [tbl, cfg, lst, 3], outs=[(lst, 16)])
        for n in (1, 3, 16, 17, 0):
            r.step(f'tbl burst {fmt} {n}', w.ko.u32(tbl + 0x20), [tbl, cfg, burst, n])
        r.step(f'tbl rburst {fmt}', w.ko.u32(tbl + 0x24), [tbl, cfg, burst, 3], outs=[(vals, 16)])
        r.step(f'tbl close {fmt}', w.ko.u32(tbl + 0x10), [tbl, cfg])
    w.ko.write(cfg + 4, struct.pack('<I', 1))
    w.i2c_fail = True
    r.step('tbl list fail', w.ko.u32(tbl + 0x1c), [tbl, cfg, lst, 4])
    r.step('tbl rlist fail', w.ko.u32(tbl + 0x28), [tbl, cfg, lst, 3], outs=[(lst, 16)])
    w.i2c_fail = False
    # pad 1's table runs on its own bus
    tbl1, cfg1 = r.table(0, 1, 0x40), r.handle(0, 1) + 0x30
    r.step('tbl pad1 write', w.ko.u32(tbl1 + 0x14), [tbl1, cfg1, 0x10, 0x20])


def case_bringup(r):
    """MI's enable and disable: the frame callbacks, power-on through VIF and CSI, init over I2C, the watch."""
    register(r, 0)
    r.step('enable 0', 'MHal_SNR_SensorEnable', [0])
    r.step('disable 0', 'MHal_SNR_SensorDisable', [0])
    r.step('enable again', 'MHal_SNR_SensorEnable', [0])
    r.step('enable 4', 'MHal_SNR_SensorEnable', [4])
    r.step('enable 1 empty', 'MHal_SNR_SensorEnable', [1])
    r.step('disable 1 empty', 'MHal_SNR_SensorDisable', [1])
    r.step('disable 4', 'MHal_SNR_SensorDisable', [4])
    r.step('disable 0', 'MHal_SNR_SensorDisable', [0])


def case_bringup_buses(r):
    for pad, bus in ((1, 0), (2, 3), (3, 4), (2, 2)):
        if pad == 2 and bus == 2:
            r.step('release 2', 'DrvSensorRelease', [2])
        register(r, pad, fields=sensor_fields(bus=bus), scripts={0: [(0, 0x1c, (pad, bus, 0))]})
        r.step(f'enable {pad} bus {bus}', 'DrvSensorInit', [pad])
        r.step(f'deinit {pad} bus {bus}', 'DrvSensorDeInit', [pad])


def case_bringup_fail(r):
    register(r, 0, rets={'init': 0xffffffff, 'poweron': 5, 'post_init': 7, 'GetFPS': 1})
    r.step('init fails', 'DrvSensorInit', [0])
    r.step('deinit', 'DrvSensorDeInit', [0])
    register(r, 1, cbs=('GetFPS',), fields=sensor_fields(bus=1))
    r.step('no callbacks', 'DrvSensorInit', [1])
    r.step('no callbacks off', 'DrvSensorDeInit', [1])
    register(r, 2, rets={'init': 1})
    r.step('init positive', 'DrvSensorInit', [2])


def case_vcm_bringup(r):
    register(r, 0, scripts={})
    fv = r.w.fake_syms['fake_vcm_init'] | 1
    r.w.fk_w32(FK_VCM_MASK, 0x3f)
    r.step('vcm', 'DrvRegisterVcmDriver', [0, fv])
    r.step('enable with vcm', 'DrvSensorInit', [0])
    out = r.buf(8)
    r.step('pm', 'MHal_SNR_SetPlaneMode', [0, 0])
    for ch in (0, 1, 4):
        r.step(f'vcm pos {ch}', 'DrvVcmSetPos', [ch, 500])
        r.step(f'vcm cur {ch}', 'DrvVcmGetCurPos', [ch, out], outs=[(out, 4)])
        r.step(f'vcm range {ch}', 'DrvVcmGetMinMaxPos', [ch, out, out + 4], outs=[(out, 8)])
    r.w.fk_w32(FK_VCM_MASK, 0)
    r.step('vcm 1 no callbacks', 'DrvRegisterVcmDriver', [1, fv])
    register(r, 1, scripts={})
    r.step('pm1', 'MHal_SNR_SetPlaneMode', [1, 0])
    r.step('vcm pos none', 'DrvVcmSetPos', [4, 1])
    r.step('vcm cur none', 'DrvVcmGetCurPos', [4, out], outs=[(out, 4)])
    r.step('vcm range none', 'DrvVcmGetMinMaxPos', [4, out, out + 4], outs=[(out, 8)])


def case_getset(r, rets=None, cbs='all', plane_mode=None):
    """Every by-pad getter and setter, MI's and the driver-level ones."""
    register(r, 0, scripts={}, rets=rets, cbs=cbs)
    if plane_mode is not None:
        fi = r.w.fake_syms['fake_init'] | 1
        r.step('plane 0', 'DrvRegisterPlaneDriverEx', [0, 0, fi, 0x70])
        r.step('plane 1', 'DrvRegisterPlaneDriverEx', [0, 1, fi, 0x71])
        r.step('plane mode', 'MHal_SNR_SetPlaneMode', [0, plane_mode])
    out = r.buf(0x60)
    for pad in (0, 1, 4):
        r.step(f'getfps {pad}', 'MHal_SNR_GetFPS', [pad, out], outs=[(out, 4)])
        r.step(f'getfps1000 {pad}', 'MHal_SNR_GetFPS_x1000', [pad, out], outs=[(out, 4)])
        r.step(f'drv getfps {pad}', 'DrvSensorGetFPS', [pad, out], outs=[(out, 4)])
        for fps in (25000, 999, 1000, 0):
            r.step(f'setfps {pad} {fps}', 'MHal_SNR_SetFPS', [pad, fps])
            r.step(f'setfps1000 {pad} {fps}', 'MHal_SNR_SetFPS_x1000', [pad, fps])
        r.step(f'drv setfps {pad}', 'DrvSensorSetFPS', [pad, 15000])
        r.step(f'rescount {pad}', 'MHal_SNR_QueryResCount', [pad, out], outs=[(out, 4)])
        # pad 4: the vendor copies its uninitialised local out, so only the return is compared
        mo = [(out, 0x48)] if pad < 4 else []
        for idx in (0, 2, 3, 0x105):
            r.step(f'getres {pad} {idx}', 'MHal_SNR_GetRes', [pad, idx, out], outs=mo)
            r.step(f'setres {pad} {idx}', 'MHal_SNR_SetRes', [pad, idx])
            r.step(f'getcurres {pad} {idx}', 'MHal_SNR_GetCurRes', [pad, out, out + 4], outs=mo)
        r.step(f'getorien {pad}', 'MHal_SNR_GetOrien', [pad, out, out + 1], outs=[(out, 2)])
        r.step(f'drv getorien {pad}', 'DrvSensorGetOrien', [pad, out], outs=[(out, 4)])
        for m, f in ((0, 0), (1, 0), (0, 1), (1, 1), (2, 3)):
            r.step(f'setorien {pad} {m}{f}', 'MHal_SNR_SetOrien', [pad, m, f])
        r.step(f'drv setorien {pad}', 'DrvSensorSetOrien', [pad, 3])
        r.step(f'cust {pad}', 'MHal_SNR_CustFunction', [pad, 7, out])
        r.step(f'id {pad}', 'DrvSensorGetID', [pad, out], outs=[(out, 4)])
        r.step(f'planemode get {pad}', 'DrvSensorGetPlaneMode', [pad, out], outs=[(out, 4)])
        r.step(f'switch get {pad}', 'MHal_SNR_GetSwitchSensorId', [pad, out], outs=[(out, 4)])
        for sid in (0, 1, 3):
            r.step(f'switch {pad} {sid}', 'MHal_SNR_SwitchSensor', [pad, sid])
        for plane in (0, 1):
            for st, xf, fm in ((0, 0, 0), (2, 3, 1), (3, 4, 2), (9, 9, 9)):
                attr = r.w.ko.alloc(struct.pack('<6I', st, xf, fm, 0x11, 0x22, 0x33))
                r.step(f'anadec get {pad}/{plane} {st}{xf}{fm}', 'MHal_SNR_GetAnadecSrcAttr', [pad, plane, attr],
                       outs=[(attr, 24)])
                attr = r.w.ko.alloc(struct.pack('<6I', st, xf, fm, 0x11, 0x22, 0x33))
                r.step(f'anadec set {pad}/{plane} {st}{xf}{fm}', 'MHal_SNR_SetAnadecSrcAttr', [pad, plane, attr],
                       outs=[(attr, 24)])
        r.step(f'exist {pad}', 'DrvSensorExist', [pad])


def case_getset_fail(r):
    case_getset(r, rets={n: 0xffffffff for n in CB if not n.startswith('vcm') and n not in ('poweron', 'init')})


def case_getset_none(r):
    case_getset(r, cbs=())


def case_getset_planes(r):
    case_getset(r, plane_mode=1)


def case_getset_planes2(r):
    case_getset(r, plane_mode=2, rets={'GetFPS': 25000, 'SetFPS': 3, 'GetVideoResNum': 0xffffffff})


def mipi_pad_reply(r, handle, *, offset=0, fill=0xcc):
    """Compare the MIPI words from the selected handle and keep the rest of the stock reply."""
    if r.kind != 'vendor':
        return
    obs = r.obs[-1][1]
    if obs['ret'] != 0 or struct.unpack_from('<I', bytes.fromhex(obs['outs'][0]), offset)[0] != 4:
        return
    lanes, fmt, _, hsync, delay, _, vc = struct.unpack('<7I', r.w.ko.read(handle + 0x950, 28))
    word = int.from_bytes(bytes([fill]) * 4, 'little')

    def reply(original, first, channels):
        data = bytearray.fromhex(original[0])
        struct.pack_into('<4I', data, offset + 0xc, *first)
        struct.pack_into('<I', data, offset + 0x20, channels)
        return [data.hex()]

    r.decide('MIPI fields from the sensor',
             outs=(lambda initial: reply(initial, (word,) * 4, 0),
                   lambda initial: reply(initial, (lanes, fmt, hsync, delay), vc)))


def sysfs_fps_reply(r):
    """Keep each reported rate and check what the two modules print for an empty pad."""
    if r.kind != 'vendor':
        return
    obs = r.obs[-1][1]
    raw = bytes.fromhex(obs['outs'][0])
    text = raw.split(b'\0', 1)[0]
    with_fps = {entry[1][0][2] for entry in obs['drv'] if entry[0] == 'GetFPS'}
    sections = re.split(rb'(?m)(^== SENSOR PAD [0-3] ==\n[^\n]*\n)', text)
    if len(sections) != 9:
        raise AssertionError('expected four pad sections in sysfs info')

    stock, ours = bytearray(), bytearray()
    fps = b'Fps x1000:\t 0\n'
    for pad, (header, body) in enumerate(zip(sections[1::2], sections[2::2])):
        line, sep, rest = body.partition(b'\n')
        if pad in with_fps:
            fps = line + sep
            ours.extend(header + fps + rest)
        else:
            ours.extend(header + rest)
        stock.extend(header + fps + rest)

    r.decide('show only a rate read from this pad',
             ret=(len(stock), len(ours)),
             outs=([stock.ljust(len(raw), b'\0').hex()], [ours.ljust(len(raw), b'\0').hex()]))


def info_steps(r, label, pad=0, planes=(0, 1, 2, 4), slot=0):
    out = r.buf(0x80)
    r.step(f'{label} drv info', 'DrvSensorGetInfo', [pad, out], outs=[(out, 0x50)])
    out = r.buf(0x80)
    r.step(f'{label} info', 'MHal_SNR_GetInfo', [pad, out], outs=[(out, 0x50)])
    mipi_pad_reply(r, r.handle(slot, pad))
    for plane in planes:
        out = r.buf(0x80)
        r.step(f'{label} drv plane {plane}', 'DrvSensorGetPlaneInfo', [pad, plane, out], outs=[(out, 0x70)])
        out = r.buf(0x80)
        r.step(f'{label} plane {plane}', 'MHal_SNR_GetPlaneInfo', [pad, plane, out], outs=[(out, 0x48)])
    out = r.buf(4200, 0)
    r.step(f'{label} show', 'DrvSensorShowInfo', [out, 4096], outs=[(out, 4096)])
    sysfs_fps_reply(r)


def case_info(r):
    for bus in (0, 1, 2, 3, 4, 5):
        for fmt, yuv in ((1, 0), (0, 0), (2, 1), (3, 3)):
            if bus != 1 and (fmt, yuv) != (1, 0):
                continue
            fields = sensor_fields(bus=bus, mipi_fmt=fmt, yuv=yuv, extra={0x95c: 1, 0x968: 2})
            register(r, 0, scripts={}, fields=fields)
            info_steps(r, f'bus {bus} {fmt}{yuv}')
            r.step('release', 'DrvSensorRelease', [0])
    for prec in range(0, 5):
        for bayer, rgbir in ((0, 0), (3, 0), (1, 1), (2, 8)):
            register(r, 0, scripts={}, fields=sensor_fields(prec=prec, bayer=bayer, rgbir=rgbir))
            info_steps(r, f'prec {prec} {bayer}{rgbir}', planes=(0,))
            r.step('release', 'DrvSensorRelease', [0])
    register(r, 0, scripts={}, fields=sensor_fields(prec=7, bayer=6, rgbir=9))
    out = r.buf(0x80)
    r.step('out of range drv plane', 'DrvSensorGetPlaneInfo', [0, 0, out], outs=[(out, 0x70)])
    r.step('release', 'DrvSensorRelease', [0])
    register(r, 0, scripts={}, cbs=('GetFPS',))
    info_steps(r, 'no callbacks', planes=(0,))
    info_steps(r, 'no sensor pad 2', pad=2, planes=(0,))
    out = r.buf(0x80)
    r.step('info pad 4', 'MHal_SNR_GetInfo', [4, out], outs=[(out, 0x50)])
    r.step('plane pad 4', 'MHal_SNR_GetPlaneInfo', [4, 0, out], outs=[(out, 0x48)])
    r.step('drv info pad 4', 'DrvSensorGetInfo', [4, out], outs=[(out, 0x50)])


def case_info_planes(r):
    register(r, 0, scripts={})
    fi = r.w.fake_syms['fake_init'] | 1
    for p in range(3):
        r.drv_setup(fields=sensor_fields(prec=p, bayer=p, extra={0x968: 2 + p, 0x48: 4 + p}), outs=STD_OUTS,
                    rets={'GetFPS': 20000 + p})
        r.step(f'plane {p}', 'DrvRegisterPlaneDriverEx', [0, p, fi, 0x70 + p])
    for mode in (1, 0, 3):
        r.step(f'plane mode {mode}', 'MHal_SNR_SetPlaneMode', [0, mode])
        info_steps(r, f'planes {mode}', planes=(0, 1, 2, 3))
    register(r, 2, scripts={})
    info_steps(r, 'two pads', pad=2, planes=(0,))


def answer_steps(r, tag):
    """The getters MI and the ISP read, each into a fresh buffer, and the frame notice."""
    for label, fn, args, n in (('orien', 'DrvSensorGetOrien', 1, 4), ('mi orien', 'MHal_SNR_GetOrien', 2, 2),
                               ('shutter info', 'DrvSensorGetShutterInfo', 1, 16),
                               ('gain range', 'DrvSensorGetAEMinMaxGain', 2, 8),
                               ('vcm pos', 'DrvVcmGetCurPos', 1, 4), ('vcm range', 'DrvVcmGetMinMaxPos', 2, 8)):
        out = r.buf(16)
        step = 4 if n >= 8 else 1
        r.step(f'{tag} {label}', fn, [0] + [out + step * k for k in range(args)], outs=[(out, n)])
    r.step(f'{tag} vcm set', 'DrvVcmSetPos', [0, 500])
    r.step(f'{tag} notice', 'DrvSensorAeNotify', [0, 0x10])
    out = r.buf(0x80)
    r.step(f'{tag} mi info', 'MHal_SNR_GetInfo', [0, out], outs=[(out, 0x50)])
    mipi_pad_reply(r, r.handle(0, 0))


def case_no_answer(r):
    """A sensor and a lens motor without the getters: the outputs read 0, as stock writes them."""
    register(r, 0, scripts={}, cbs=('GetFPS', 'GetCurVideoRes'))
    r.step('vcm', 'DrvRegisterVcmDriver', [0, r.w.fake_syms['fake_vcm_init'] | 1])
    r.step('pm', 'MHal_SNR_SetPlaneMode', [0, 0])
    answer_steps(r, 'none')


def case_refusals(r):
    """Drivers that refuse: -1 with the outputs kept; a positive frame-notice answer is no refusal."""
    register(r, 0, scripts={}, rets={'GetFPS': 29970, 'GetOrien': 0xffffffff, 'GetShutterInfo': 1,
                                     'GetAEMinMaxGain': 1, 'GetCurVideoRes': 1, 'AEStatusNotify': 1,
                                     'vcm_SetPos': 5, 'vcm_GetCurPos': 5, 'vcm_GetMinMaxPos': 0xffffffff})
    r.w.fk_w32(FK_VCM_MASK, 0x3f)
    r.step('vcm', 'DrvRegisterVcmDriver', [0, r.w.fake_syms['fake_vcm_init'] | 1])
    r.step('pm', 'MHal_SNR_SetPlaneMode', [0, 0])
    answer_steps(r, 'refused')


def case_pad_source(r):
    """What describes a pad: its first registered slot; the planes to the first gap; HDR mode from plane 0, as MI
    numbers it; a rate below 1000 × 1000; the ID asked plane by plane until one gives it; VIF's map by bus."""
    fi = r.w.fake_syms['fake_init'] | 1
    r.drv_setup(fields=sensor_fields(bus=0), outs=STD_OUTS, rets={'GetFPS': 30, 'GetSensorID': 1})
    for plane in (0, 2):
        r.step(f'plane {plane}', 'DrvRegisterPlaneDriverEx', [0, plane, fi, 0x70 + plane])
    h = r.handle(1, 0)
    for hdr in range(10):
        r.w.ko.write(h + 0x964, struct.pack('<I', hdr))
        out = r.buf(0x80)
        r.step(f'hdr {hdr} drv info', 'DrvSensorGetInfo', [0, out], outs=[(out, 0x50)])
        out = r.buf(0x80)
        r.step(f'hdr {hdr} mi info', 'MHal_SNR_GetInfo', [0, out], outs=[(out, 0x50)])
    out = r.buf(4)
    r.step('id pad mode', 'DrvSensorGetID', [0, out], outs=[(out, 4)])
    r.step('plane mode', 'MHal_SNR_SetPlaneMode', [0, 1])
    out = r.buf(4)
    r.step('id planes', 'DrvSensorGetID', [0, out], outs=[(out, 4)])
    for pad, bus in ((1, 2), (2, 5), (3, 0)):
        register(r, pad, scripts={}, fields=sensor_fields(bus=bus))
        for on in (1, 0):
            r.step(f'bus {bus} plane mode {on}', 'MHal_SNR_SetPlaneMode', [pad, on])
            out = r.buf(4)
            r.step(f'bus {bus} mode {on}', 'DrvSensorGetPlaneMode', [pad, out], outs=[(out, 4)])


def case_chn(r):
    """The ISP's calls by VIF channel, through VIF's device map, in and out of plane mode."""
    register(r, 0, scripts={})
    out = r.buf(0x80)

    def round_(tag, chans=(0, 1, 2, 3, 4, 8)):
        for ch in chans:
            r.step(f'{tag} us {ch}', 'DrvSensorSetUs', [ch, 10000 + ch])
            r.step(f'{tag} gain {ch}', 'DrvSensorSetGain', [ch, 2048 + ch])
            r.step(f'{tag} try us {ch}', 'DrvSensorTryShutter', [ch, 333])
            r.step(f'{tag} try gain {ch}', 'DrvSensorTryGain', [ch, 4444])
            r.step(f'{tag} shutter info {ch}', 'DrvSensorGetShutterInfo', [ch, out], outs=[(out, 16)])
            r.step(f'{tag} gain range {ch}', 'DrvSensorGetAEMinMaxGain', [ch, out, out + 4], outs=[(out, 8)])
            o2 = r.buf(0x80)
            r.step(f'{tag} plane by chn {ch}', 'DrvSensorGetPlaneInfoByChn', [ch, o2], outs=[(o2, 0x70)])
            if ch in (0, 1, 2, 3):
                r.step(f'{tag} notify {ch}', 'DrvSensorAeNotify', [ch, ch & 1])
    round_('unmapped')
    r.step('pm 0', 'MHal_SNR_SetPlaneMode', [0, 0])
    round_('linear')
    # the frame event writes the pad into the handle again (spec §3.1, handle+0x88): a stale word shows it
    h = r.w.fk_r32(FK_HANDLE)
    r.w.ko.write(h + 0x88, struct.pack('<I', 9))
    r.step('notify rewrites the pad', 'DrvSensorAeNotify', [0, 0], outs=[(h + 0x88, 4)])
    fi = r.w.fake_syms['fake_init'] | 1
    r.drv_setup(fields=sensor_fields(), outs=STD_OUTS, rets={'TryAEGain': 77, 'TryAEShutter': 66})
    r.step('plane 0', 'DrvRegisterPlaneDriverEx', [0, 0, fi, 0x70])
    r.step('plane 1', 'DrvRegisterPlaneDriverEx', [0, 1, fi, 0x71])
    r.step('pm 1', 'MHal_SNR_SetPlaneMode', [0, 1])
    round_('planes', chans=(0, 1, 4))
    r.drv_setup(fields=sensor_fields(), outs=STD_OUTS, rets={n: 0xffffffff for n in CB if not n.startswith('vcm')})
    r.step('pm 0 again', 'MHal_SNR_SetPlaneMode', [0, 0])
    round_('failing', chans=(0,))
    # the map changed by VIF's own export, plane mode off
    r.step('map plane 1', 'DrvVif_SetDev2SNRPadMap', [0, 0, 0, 1])
    r.step('us after map', 'DrvSensorSetUs', [0, 5])


def case_chn_no_try(r):
    """A driver without the two tries (gc8613's): the ISP gets back the shutter and gain it asked for."""
    register(r, 0, scripts={}, cbs=[c for c in CB if c not in ('TryAEGain', 'TryAEShutter')])
    r.step('pm 0', 'MHal_SNR_SetPlaneMode', [0, 0])
    for v in (14800, 33000, 1):
        r.step(f'try us {v}', 'DrvSensorTryShutter', [0, v])
        r.step(f'try gain {v}', 'DrvSensorTryGain', [0, v * 3])


def case_notify_no_plane(r):
    """Plane mode with plane 0 alone: channel 1 reaches plane 0's sensor, channel 0 a plane that has none."""
    register(r, 0, scripts={})
    fi = r.w.fake_syms['fake_init'] | 1
    r.step('plane 0', 'DrvRegisterPlaneDriverEx', [0, 0, fi, 0x70])
    r.step('pm 1', 'MHal_SNR_SetPlaneMode', [0, 1])
    r.step('notify plane 0', 'DrvSensorAeNotify', [1, 0])
    r.step('notify no plane', 'DrvSensorAeNotify', [0, 0])
    r.decide('a plane without a sensor is not notified',
             ret=(None, 0), fault=('main:DrvSensorAeNotify: Invalid memory write (UC_ERR_WRITE_UNMAPPED)', None))
    r.step('notify plane 0 after', 'DrvSensorAeNotify', [1, 1])


def case_events(r):
    """The frame event, the thread that carries it, a full ring, the watch and its restart."""
    register(r, 0, scripts={0: [(0, 0x08, (0, 1))], 2: [(1, 0x14, (0x0100, 1))]})
    r.step('pm', 'MHal_SNR_SetPlaneMode', [0, 0])
    r.step('enable', 'MHal_SNR_SensorEnable', [0])
    for i in (0x18, 0x19, 0x1b, 0x20):
        r.frame_event(f'frame {i:#x}', i)
        r.advance(f'after frame {i:#x}', 1)
    for k in range(18):
        r.frame_event(f'burst {k}', 0x18)
    r.advance('burst drained', 1)
    r.advance('idle 6 s', 6000)
    r.advance('watch 1', 1500)
    r.advance('watch 2', 1500)
    r.advance('watch 3', 1600)
    r.step('disable', 'MHal_SNR_SensorDisable', [0])
    r.advance('after disable', 4000)
    r.frame_event('frame after disable', 0x18)
    r.advance('after late frame', 1)


def case_parallel_events(r):
    register(r, 1, fields=sensor_fields(bus=0), scripts={})
    r.step('pm', 'MHal_SNR_SetPlaneMode', [1, 0])
    r.step('enable', 'DrvSensorInit', [1])
    r.frame_event('frame 0x20', 0x20)
    r.advance('after', 1)
    r.advance('watch', 3100)
    register(r, 0, fields=sensor_fields(bus=1), scripts={})
    r.step('enable 0', 'DrvSensorInit', [0])
    r.advance('watch two', 1500)
    r.step('off 1', 'DrvSensorDeInit', [1])
    r.advance('watch one', 1500)
    r.step('off 0', 'DrvSensorDeInit', [0])
    r.advance('no watch', 3000)


def case_watch_restart(r):
    """Leave frame counters idle with VIF streaming so the watch restarts the sensor."""
    register(r, 0, scripts={0: [], 1: [], 2: []})
    r.step('pm', 'MHal_SNR_SetPlaneMode', [0, 0])
    r.w.call('DrvVif_InputMask', [0, 0, 0])	# the stream on: user 0's unmask sets the stream mask in both VIFs
    r.step('enable', 'MHal_SNR_SensorEnable', [0])
    notify = [('AEStatusNotify', (('sensor', 0, 0, 0), 0))]
    r.frame_event('frame before restart', 0x18)
    r.decide('forward frame status 0', drv=(notify, notify))

    r.advance('watch restarts pad', 1501)
    watch = [('DrvVif_SNRPad2GroupID', (0, 'heap')), ('DrvVif_GetStreamMask', (0,)), ('DrvVif_IntGet', (0, 'heap'))]
    registrations = [('ISRCB_RegisterCallback', (0x18 + ch, 'module', ch)) for ch in range(4)]
    r.decide('restart with the original callbacks', border=(watch + registrations, watch))

    route = [('DrvVif_ChnID2DevID', (0,)), ('DrvVif_GetDev2SNRPadID', (0, 0, 'heap', 'heap'))]
    lock = [('lock', 0), ('unlock', 0)]
    r.frame_event('frame after restart', 0x18)
    r.decide('one notification after restart',
             drv=(notify * 2, notify), border=(route * 2, route), locks=(lock * 2, lock))
    r.step('disable', 'MHal_SNR_SensorDisable', [0])
    r.frame_event('frame after disable', 0x18)
    r.decide('disable removes the callback',
             drv=(notify, []), border=(route, []), locks=(lock, []))


def case_watch_channel(r):
    """The monitor reads the channel written by VIF for a pad outside group zero."""
    register(r, 2, scripts={})
    r.step('map sensor pad 2', 'MHal_SNR_SetPlaneMode', [2, 0])
    r.w.call('MHal_VIF_InputMask', [4, 0])
    r.step('enable sensor pad 2', 'MHal_SNR_SensorEnable', [2])
    r.advance('watch reads channel 4', 1501)
    if r.kind == 'vendor':
        calls = r.obs[-1][1]['border']
        r.decide('restart with the original callbacks',
                 border=(calls, [call for call in calls if call[0] != 'ISRCB_RegisterCallback']))
    r.step('disable sensor pad 2', 'MHal_SNR_SensorDisable', [2])


def case_skip(r):
    register(r, 0, scripts={})
    ifp = r.table(0, 0, 0x44)
    sk = r.w.ko.u32(ifp + 0x3c)
    r.step('skip unmapped', sk, [2, 30000, 2])
    lookup = r.obs[-1][1]['border']
    r.step('skip unmapped again', sk, [2, 30000, 2])
    r.decide('retry the VIF lookup after failure',
             ret=(-1, -1), border=([], lookup))
    r.step('pm 0', 'MHal_SNR_SetPlaneMode', [0, 0])
    r.step('skip 30fps x2', sk, [0, 30000, 2])
    r.step('skip busy', sk, [0, 30000, 2])
    r.advance('skip 30 ms', 30)
    r.advance('skip 70 ms', 70)
    r.step('skip 25 x3', sk, [0, 25, 3])
    r.advance('skip end', 200)
    # pad 4 is left out: the vendor writes past its four skip records
    fi = r.w.fake_syms['fake_init'] | 1
    r.step('plane 0', 'DrvRegisterPlaneDriverEx', [0, 0, fi, 0x70])
    r.step('plane 1', 'DrvRegisterPlaneDriverEx', [0, 1, fi, 0x71])
    r.step('pm 1', 'MHal_SNR_SetPlaneMode', [0, 1])
    r.step('skip synced', sk, [0, 60000, 1])
    r.advance('skip synced end', 50)


# Our logarithms are exact to their last bit; the vendor's interpolate a table with 16-bit steps and are off by up to
# 134 (log2) and 41 (log10) units of 2^-24. An answer within 2^-16 of the vendor's counts as the vendor's.
LOG_TOL = 256


def near_vendor(r, tol):
    """The last step's answer, held to the vendor's within tol."""
    if r.kind == 'vendor':
        return
    o, want = r.obs[-1][1], r.vendor.obs[len(r.obs) - 1][1]['ret']
    if o['ret'] is not None and want is not None and abs(o['ret'] - want) <= tol:
        o['ret'] = want


def case_math(r):
    for x in (0, 1, 2, 3, 7, 10, 100, 255, 256, 257, 1000, 4999, 65535, 65536, 0x12345678, 0x7fffffff,
              0x80000000, 0xfffffffe, 0xffffffff, 1 << 20, (1 << 20) + 12345):
        r.step(f'log2 {x:#x}', 'EXT_log_2', [x])
        near_vendor(r, LOG_TOL)
        if OURS_LOG10:
            r.step(f'log10 {x:#x}', 'intlog10', [x])
            near_vendor(r, LOG_TOL)


def self_test_view(r):
    """What the ioctl's self test printed, 10·log10(i)·20/3 for i = 1 … 4999 with a 64-bit product: ours within 1 of
    the vendor's (LOG_TOL)."""
    vals = [int(m.group(1)) for m in (re.search(r'(\d+)\s*$', line) for line in r.w.logs) if m]
    if r.kind == 'vendor':
        r.self_test = vals
    elif len(vals) == len(r.vendor.self_test) and all(abs(a - b) <= 1 for a, b in zip(vals, r.vendor.self_test)):
        vals = r.vendor.self_test
    r.obs.append(('self test', {'values': vals}))


def case_early(r):
    out = r.buf(0x40)
    # pad 4: the vendor reads past its four early-init status words, so only pads 0 … 3 are compared
    for fn, args in (('rtk_sensor_early_init_check_ready', []), ('DrvEarlyInitGetStatus', [0]),
                     ('DrvSensorEarlyInitSync', [0]), ('DrvSensorEarlyInitSync', [3])):
        r.step(fn + str(args), fn, args)
    for pad in (0, 3, 4):
        r.step(f'early info {pad}', 'MHal_SNR_GetEarlyInitSnrInfo', [pad, out], outs=[(out, 0x30)])
    register(r, 0, scripts={})
    r.step('early sync with sensor', 'DrvSensorEarlyInitSync', [0])
    r.step('early info with sensor', 'MHal_SNR_GetEarlyInitSnrInfo', [0, out], outs=[(out, 0x30)])




def dev_view(r, label):
    """What the probe registered: the platform driver, /dev/sensorif, sensorif0 and its attribute."""
    w = r.w
    ko = w.ko
    o = {}
    drv = r.drv
    o['driver'] = (ko.cstr(ko.u32(drv + w.layout['PDRV_NAME'])).decode(),
                   ko.cstr(ko.u32(drv + w.layout['PDRV_OF_MATCH']) + w.layout['OFID_COMPATIBLE']).decode())
    o['misc'] = {n: (ko.u32(v['ptr']), r.tag(v['parent'])) for n, v in w.misc_devs.items() if n == 'sensorif'}
    o['regions'] = sorted((c, n) for c, n in w.chr_regions.values() if n == 'sensorif0')
    o['devices'] = sorted((v['name'], v.get('class_name'), v['parent'], v['drvdata']) for v in w.devices.values()
                          if v['name'] == 'sensorif0')
    o['files'] = [(ko.cstr(ko.u32(a)).decode(), ko.read(a + 4, 2).hex()) for d, a in info_files(r)]
    f = w.misc_devs['sensorif']['fops'] if 'sensorif' in w.misc_devs else 0
    o['fops'] = {k: ko.u32(f + w.layout[k]) != 0 for k in sorted(w.layout) if k.startswith('FOPS_')} if f else {}
    o['threads'] = [t.state for t in w.threads]	# a thread's name is the block's own
    r.obs.append((label, o))


def fops(r):
    return r.w.misc_devs['sensorif']['fops']


def info_files(r):
    """(device, attribute) of sensorif0's sysfs files."""
    devs = [v['ptr'] for v in r.w.devices.values() if v['name'] == 'sensorif0']
    return [(d, a) for d, a in r.w.dev_files if d in devs]


def ioctl(r, label, nr, payload, typ=ord('S'), user=None, cmd=None):
    w = r.w
    p = user if user is not None else w.ko.alloc(payload.ljust(84, b'\0'))
    f = w.ko.u32(fops(r) + r.w.layout['FOPS_IOCTL'])
    file_ = w.ko.alloc(bytes(128))
    if cmd is None:
        cmd = (1 << 30) | (84 << 16) | (typ << 8) | nr
    r.step(label, f, [file_, cmd, p], outs=[(p, 84)] if user is None else [])


def write_cmd(r, label, text, user=None):
    w = r.w
    b = user if user is not None else w.ko.alloc(text.encode() + b'\0')
    f = w.ko.u32(fops(r) + r.w.layout['FOPS_WRITE'])
    pos = w.ko.alloc(bytes(8))
    r.step(label, f, [w.ko.alloc(bytes(128)), b, len(text), pos])


def printed(r, label):
    """What the last text command printed of what it read (not its echo of the command), without the log level."""
    lines = [re.sub(r'^\x01.', '', line) for line in r.w.logs]
    r.obs.append((label, {'printed': [line for line in lines if line.startswith(('Data=0x', 'ImgW='))
                                      or 'CurPos=' in line or 'min Pos=' in line]}))


def case_dev(r):
    dev_view(r, 'probed')
    register(r, 0, scripts={})
    register(r, 1, scripts={}, fields=sensor_fields(bus=0))
    P = lambda *ws: struct.pack(f'<{len(ws)}I', *ws)
    f = fops(r)
    for k, name in (('FOPS_OPEN', 'open'), ('FOPS_RELEASE', 'release')):
        r.step(name, r.w.ko.u32(f + r.w.layout[k]), [r.w.ko.alloc(bytes(64)), r.w.ko.alloc(bytes(128))])
    buf = r.w.ko.alloc(bytes(16))
    r.step('read', r.w.ko.u32(f + r.w.layout['FOPS_READ']), [r.w.ko.alloc(bytes(128)), buf, 16, r.w.ko.alloc(bytes(8))])
    for pad in (0, 1, 4):
        ioctl(r, f'get info {pad}', 0x01, P(pad))
        mipi_pad_reply(r, r.handle(0, pad), offset=4, fill=0)
        ioctl(r, f'get plane {pad}', 0x02, P(pad, 0))
    ioctl(r, 'plane mode', 0x30, P(0, 0))
    ioctl(r, 'plane mode bad', 0x30, P(4, 0))
    ioctl(r, 'gain', 0x70, P(0, 3000))
    ioctl(r, 'gain unmapped', 0x70, P(8, 3000))
    ioctl(r, 'notify', 0x71, P(0, 1))
    ioctl(r, 'notify unmapped', 0x71, P(8, 1))
    for pad in (0, 4):
        ioctl(r, f'set fps {pad}', 0x72, P(pad, 30000))
        ioctl(r, f'get fps {pad}', 0x73, P(pad, 7))
        ioctl(r, f'get id {pad}', 0x74, P(pad))
        ioctl(r, f'res num {pad}', 0x75, P(pad))
        ioctl(r, f'set res {pad}', 0x76, P(pad, 0x102))
        ioctl(r, f'get res {pad}', 0x77, P(pad, 0x101))
        ioctl(r, f'get cur res {pad}', 0x78, P(pad, 0x55))
        ioctl(r, f'mirror flip {pad}', 0x79, P(pad, 1, 0x101))
    ioctl(r, 'id none', 0x74, P(2))
    ioctl(r, 'log test', 0x90, P(0))
    self_test_view(r)
    ioctl(r, 'i2c write', 0x91, struct.pack('<HHHHI', 1, 0x20, 0x3f00, 0x55, 1))
    ioctl(r, 'i2c write fmt 9', 0x91, struct.pack('<HHHHI', 1, 0x20, 0x3f00, 0x55, 9))
    ioctl(r, 'i2c read', 0x92, struct.pack('<HHHHI', 2, 0x6e, 0x0102, 0xeeee, 3))
    r.w.i2c_fail = True
    ioctl(r, 'i2c write fail', 0x91, struct.pack('<HHHHI', 1, 0x20, 0x3f00, 0x55, 1))
    ioctl(r, 'i2c read fail', 0x92, struct.pack('<HHHHI', 2, 0x6e, 0x0102, 0xeeee, 3))
    r.w.i2c_fail = False
    for nr in (0x00, 0x03, 0x31, 0x61, 0x7a, 0x8f, 0x93, 0xff):
        ioctl(r, f'unknown {nr:#x}', nr, P(0))
    ioctl(r, 'other type', 0x01, P(0), typ=ord('V'))
    ioctl(r, 'bad pointer', 0x01, b'', user=SnrWorld.BAD_USER)
    ioctl(r, 'bad pointer setter', 0x72, b'', user=SnrWorld.BAD_USER)
    # text commands
    for text in ('planemode 0 0', 'enable 0', 'set_res 0 2', 'fps 0 25000', 'early_info 0', 'shutter 0 20000',
                 'gain 0 4096', 'notify 0 1', 'i2c_read 0 6e 2 1 3f00', 'i2c_write 1 20 1 2 10 abcd', 'mf 0 1 1',
                 'setpos 0 100', 'getcurpos 0', 'getposrange 0', 'disable 0', 'bogus 1 2', '', 'planemode',
                 'enable 7', 'i2c_read 0 6e', 'mf 0 0 1'):	# a short 'mf' reads the vendor's unset flip
        write_cmd(r, f'write {text!r}', text)
    # sysfs
    for d, a in info_files(r):
        show, store = r.w.ko.u32(a + 8), r.w.ko.u32(a + 12)
        page = r.w.ko.alloc(bytes(4096))
        r.step('info show', show, [d, a, page], outs=[(page, 4096)])
        sysfs_fps_reply(r)
        r.step('info store', store, [d, a, page, 17])
    # the platform driver's remove
    r.step('remove', r.w.ko.u32(r.drv + 4), [r.pdev])
    dev_view(r, 'removed')
    r.step('exit driver', 'mstar_sensorif_exit_driver')


def case_dev_commands(r):
    """/dev/sensorif's commands as the vendor's : matched whole, one not known answered 0 with its
    record left unread, and what a command answered given back as it is."""
    register(r, 0, scripts={})
    P = lambda *ws: struct.pack(f'<{len(ws)}I', *ws)
    S = ord('S') << 8
    for label, cmd in (('read only', (2 << 30) | (84 << 16) | S | 0x01), ('no direction', (84 << 16) | S | 0x01),
                       ('64 bytes', (1 << 30) | (64 << 16) | S | 0x01),
                       ('both ways', (3 << 30) | (84 << 16) | S | 0x73)):
        ioctl(r, label, 0, P(0), cmd=cmd)
    for nr in (0x03, 0x7a):
        ioctl(r, f'unknown {nr:#x} bad pointer', nr, b'', user=SnrWorld.BAD_USER)
    for v in (3, -2, -5):
        for name in CB:
            r.w.fk_w32(FK_RET + 4 * CB[name], v)
        for nr, args in ((0x01, (0,)), (0x02, (0, 0)), (0x30, (0, 0)), (0x70, (0, 3000)), (0x71, (0, 1)),
                         (0x72, (0, 30000)), (0x73, (0,)), (0x74, (0,)), (0x75, (0,)), (0x76, (0, 1)), (0x77, (0, 1)),
                         (0x78, (0,)), (0x79, (0, 1, 1))):
            ioctl(r, f'{nr:#x} answers {v}', nr, P(*args))
        if v == 3:	# once: a second enable registers the frame events again on the vendor's
            ioctl(r, f'0x60 answers {v}', 0x60, P(0))
    register(r, 1, scripts={}, cbs=('GetFPS',))
    ioctl(r, 'id without its callback (-2)', 0x74, P(1))


def case_dev_text(r):
    """Text commands as the vendor's : what a read found is printed (the lens motor's place and range,
    the early-init record, an I2C value with no line end); a command of any length; a write that cannot be read is
    taken whole."""
    register(r, 0, scripts={})
    r.w.fk_w32(FK_VCM_MASK, 0x3f)
    r.step('vcm', 'DrvRegisterVcmDriver', [0, r.w.fake_syms['fake_vcm_init'] | 1])
    r.step('pm', 'MHal_SNR_SetPlaneMode', [0, 0])
    for text in ('getcurpos 0', 'getposrange 0', 'early_info 0', 'i2c_read 0 6e 2 1 3f00', 'i2c_read 0 1006e 1 1 12',
                 'i2c_write 0 1006e 2 1 3f00 5a'):
        write_cmd(r, f'write {text!r}', text)
        printed(r, f'printed {text!r}')
    write_cmd(r, 'write a long fps', 'fps 0' + ' ' * 200 + '25000')
    write_cmd(r, 'write unreadable', 'enable 0', user=SnrWorld.BAD_USER)


def case_reprobe(r):
    """A second probe starts with no sensor: what was registered before it is forgotten."""
    register(r, 0, scripts={})
    out = r.buf(0x60)
    r.step('remove', r.w.ko.u32(r.drv + 4), [r.pdev])
    r.step('probe again', r.w.ko.u32(r.drv), [r.pdev])
    r.step('info after', 'MHal_SNR_GetInfo', [0, out], outs=[(out, 0x50)])
    register(r, 0, scripts={})


def case_wait_error(r):
    """A failed wait ends the event thread: the event queued before it is carried, the next one not."""
    register(r, 0, scripts={})
    r.step('pm', 'MHal_SNR_SetPlaneMode', [0, 0])
    r.step('enable', 'MHal_SNR_SensorEnable', [0])
    r.w.wait_error = True
    r.frame_event('frame', 0x18)
    r.advance('after frame', 1)
    r.frame_event('frame after the thread ended', 0x18)
    r.advance('after the second frame', 1)
    r.obs.append(('threads', {'states': [t.state for t in r.w.threads]}))


def case_watch_counts(r):
    """The watch keeps a pad's counts only while both move : lines standing restart the pad and
    keep the old counts, so the next tick, both moved from those, restarts nothing."""
    register(r, 0, scripts={0: [], 1: [], 2: []})
    r.step('pm', 'MHal_SNR_SetPlaneMode', [0, 0])
    r.w.call('DrvVif_InputMask', [0, 0, 0])
    r.step('enable', 'MHal_SNR_SensorEnable', [0])
    for k, (frames, lines) in enumerate(((10, 10), (20, 10), (20, 20), (30, 30))):
        r.w.int_counts = (0, frames, 0, lines, 0)
        r.advance(f'tick {k}: frames {frames}, lines {lines}', 1501 if k == 0 else 1500)
        if r.kind == 'vendor':
            calls = r.obs[-1][1]['border']
            r.decide('restart with the original callbacks',
                     border=(calls, [call for call in calls if call[0] != 'ISRCB_RegisterCallback']))
    r.w.int_counts = None
    r.step('disable', 'MHal_SNR_SensorDisable', [0])


def case_i2c_attach(r):
    """A driver's I2C table keeps the bus its pad had when the table was attached; the slave's 8-bit form is shifted
    before it is cut to 16 bits; a pad with no bus gets a table with no functions."""
    register(r, 0, scripts={})
    tbl, cfg = r.table(0, 0, 0x40), r.handle(0, 0) + 0x30
    r.w.ko.write(cfg + 4, struct.pack('<I', 1))
    buses = r.syms.get('snr_bus_of_pad') or r.syms['gSensorI2CMaster']
    r.w.ko.write(buses, bytes([3, 3, 3, 3]))
    r.step('table write after the bus changed', r.w.ko.u32(tbl + 0x14), [tbl, cfg, 0x10, 0x20])
    req = r.w.ko.alloc(struct.pack('<6I', 0x6e, 2, 1, 100000, 0x3f02, 0xa55a))
    r.step('pad write after the bus changed', 'DrvSensorI2cWrite', [0, req])
    r.step('pair write, slave above 16 bits', 'WriteRegisterPair', [1, 0x1006e, 0x10, 0x20, 0])
    r.w.ko.write(buses, bytes([5, 5, 5, 5]))
    register(r, 1, scripts={})
    handle_view(r, 0, 1)


def case_dt(r):
    """Buses from the device tree; a missing property keeps the built-in one."""
    for pad in range(4):
        register(r, pad, scripts={2: [(1, 0x14, (0x10, pad))]})
        r.step(f'init {pad}', 'DrvSensorInit', [pad])


def case_dt_missing(r):
    case_dt(r)


def case_fuzz(r, seed):
    import random
    rnd = random.Random(seed)
    for k in range(6):
        f = sensor_fields(bus=rnd.choice((0, 1, 1, 3, 4)), prec=rnd.randrange(5), bayer=rnd.randrange(4),
                          rgbir=rnd.choice((0, 0, rnd.randrange(1, 9))), mipi_fmt=rnd.randrange(4),
                          yuv=rnd.randrange(3))
        for off in list(range(0x48, 0x70, 4)) + list(range(0x950, 0x98c, 4)):
            if off not in (0x78,) and rnd.random() < 0.5:
                f[off] = rnd.getrandbits(32)
        f.update(mode_fields(rnd.randrange(1, 31), 0, rnd.randrange(100, 4000)))
        f[0x94] = rnd.randrange(f[0x90])
        register(r, 0, scripts={}, fields=f, rets={'GetFPS': rnd.getrandbits(32)})
        info_steps(r, f'fuzz {k}', planes=(0,))
        r.step('release', 'DrvSensorRelease', [0])


CASES = {
    'versions': case_versions, 'register': case_register, 'pins': case_pins, 'i2c': case_i2c,
    'bringup': case_bringup, 'bringup_buses': case_bringup_buses, 'bringup_fail': case_bringup_fail,
    'vcm': case_vcm_bringup, 'getset': case_getset, 'getset_fail': case_getset_fail,
    'getset_none': case_getset_none, 'getset_planes': case_getset_planes, 'getset_planes2': case_getset_planes2,
    'info': case_info, 'info_planes': case_info_planes, 'no_answer': case_no_answer, 'refusals': case_refusals,
    'pad_source': case_pad_source, 'chn': case_chn, 'chn_no_try': case_chn_no_try,
    'notify_no_plane': case_notify_no_plane, 'events': case_events,
    'parallel_events': case_parallel_events, 'watch_restart': case_watch_restart,
    'watch_channel': case_watch_channel, 'skip': case_skip,
    'math': case_math, 'early': case_early,
    'dev': case_dev, 'dev_commands': case_dev_commands, 'dev_text': case_dev_text, 'reprobe': case_reprobe,
    'wait_error': case_wait_error, 'watch_counts': case_watch_counts, 'i2c_attach': case_i2c_attach, 'dt': case_dt, 'fuzz1': lambda r: case_fuzz(r, 1), 'fuzz2': lambda r: case_fuzz(r, 2),
}
CASE_DT = {'dt_missing': {'sstar,sensorif': {'status': 'ok'}}}
CASES['dt_missing'] = case_dt_missing


def run_case(res, name, fn, vendor_ko, ours_ko):
    dt = CASE_DT.get(name)
    v = Run('vendor', vendor_ko, dt=dt)
    fn(v)
    faults = [l for l, o in v.obs if o.get('fault')]
    if faults:
        print(f'note {name}: the vendor faults at {faults}')
    o = Run('full', ours_ko, dt=dt, vendor=v)
    fn(o)
    compare(res, f'full:{name}', v, o)


def main():
    ap = argparse.ArgumentParser(description='Compare microcam-mhal SNR against vendor mhal.ko')
    ap.add_argument('--vendor', default=DEF_VENDOR)
    ap.add_argument('--ours', default=DEF_OURS, help='our full mhal.ko')
    ap.add_argument('-k', action='append', help='only these cases')
    ap.add_argument('-v', action='store_true')
    a = ap.parse_args()
    global FAKE, OURS_LOG10
    FAKE = build_fake()
    with open(a.ours, 'rb') as f:		# on 7.3 intlog10 is the kernel's, and ours has none of its own
        sym = ELFFile(f).get_section_by_name('.symtab').get_symbol_by_name('intlog10')
    OURS_LOG10 = bool(sym) and sym[0]['st_shndx'] != 'SHN_UNDEF'
    vif_world.PADS_BY_PINCTRL = klayout.release(a.ours) != '4.9.227'
    res = Result(a.v)
    for name, fn in CASES.items():
        if a.k and name not in a.k:
            continue
        t0 = time.time()
        run_case(res, name, fn, a.vendor, a.ours)
        print(f'case {name}: {time.time() - t0:.1f} s, {res.failed} failed so far', flush=True)
    print(f'{res.passed} passed, {res.failed} failed')
    return 1 if res.failed else 0


if __name__ == '__main__':
    sys.exit(main())

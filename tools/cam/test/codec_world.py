#!/usr/bin/env python3
"""The world around mhal's codec group (VCODEC, VENC, VDEC) under Unicorn, and the vendor's run of it.

The Wave5 VPU runs its own firmware, which cannot run here (the VCPU is EISC). The world answers for it at the host
register window: a command sets busy for some polls, then success or a scripted fail reason, and fills the scripted
return registers. Around it: the interrupt with its reason and packed instance slots, bridge 1629, the OTP words of
the throughput cap, the consumer (mi_venc / mi_vdec: MMA callbacks, event and reset callbacks), the firmware file,
one virtual clock. Every module (the vendor's mhal.ko, our full mhal.ko) gets the same world.

The log is one ordered list of what crossed a border: calls between our parts
(codec_parts.tsv: each function of the vendor's group and the part of ours that does its work) and from outside, with their returns; firmware commands with a snapshot of the
command window; interrupts; consumer callbacks; MMA, flush, lock and sleep calls. Addresses inside MMA buffers are
written as name#n+offset, so two modules that allocate in a different order give the same log.

usage:
  codec_world.py [--ko mhal.ko] [--log out.jsonl]   the proof: the encoder flow (H.264, H.265), the decoder flow (H.264
                                                    in both output modes, H.265), the pre- and post-reset from either
                                                    side, answered and not, the decoder's reason 0x1000, and (the
                                                    vendor's module) an interrupt with an instance pending on the
                                                    window, each in a fresh world; fails on any stop, on a mutex /
                                                    sleep in hard-IRQ, on an error line of the module or on a reset
                                                    record other than the vendor's; prints one line per flow
  needs: uv run --with-requirements tools/cam/test/requirements.txt (the pinned unicorn, pyelftools)
  (as a library) w = World(ko); probe(w); enc_flow(w, frames, codec=0); dec_flow(w, codec=0, out_mode=0) ..."""
import argparse
import bisect
import json
import os
import re
import struct
import sys
import zlib

from elftools.elf.elffile import ELFFile

from unicorn import UC_HOOK_CODE
from unicorn.arm_const import UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, \
    UC_ARM_REG_R3, UC_ARM_REG_SP

from koload import RET, STACK, STACK_SZ
from mhal_emu import MhalEmu, elf_section_bounds, fmt_c
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
STOCK_KO = os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'miservice/modules/4.9.227/mhal.ko')
FW_FILE = os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'miservice/venc_fw/chagall.bin')
PARTS_TSV = os.path.join(HERE, 'codec_parts.tsv')

VPU_VA = 0xFD345200		# host register window (banks 1A29-1A2C)
BRIDGE = 0x1629
OTP_BANK = 0x101F
CODEC_IRQ = 0x35
FW_PATHS = ('/config/venc_fw/chagall.bin', '/data/ut/chagall.bin')

# Host window registers the model acts on (mainline wave5-regdefine names).
R_PC, R_HOST_INT, R_REASON_CLR, R_VINT_CLEAR, R_INT_STS, R_VINT_EN, R_REASON, R_REMAP_START, R_BUSY = \
    0x04, 0x38, 0x34, 0x3c, 0x44, 0x48, 0x4c, 0x6c, 0x70
R_FIO_CTRL, R_FIO_DATA = 0x20, 0x24
R_CMD, R_QUERY_OPT, R_SUCCESS, R_FAIL = 0x100, 0x104, 0x108, 0x10c
INST_REGS = {0x8000: 0x1e4, 0x800: 0x1f0, 0x1000: 0x1e8, 0x40: 0x1e8, 0x100: 0x1e8, 0x200: 0x1e8, 0x2000: 0x1fc}

# VCPU-side registers read through FIO, as an idle core answers them [I].
# The bus status words codec3_wait_bus_busy polls (GDI 0x88f4, the backbone 0x8e14 / 0x9e14 / 0xfe14 of Wave5VpuReset):
# all idle, the 0x3f it waits for (no timeout).
FIO_DEFAULTS = {0x88f4: 0x3f, 0x8e14: 0x3f, 0x9e14: 0x3f, 0xfe14: 0x3f}
STACK_PAINT = 0xa5a5a5a5
CALLER_R2 = 0xbf29effd		# the third register mi_venc's two-argument CreateInstance leaves [R camera]
SRAM_SIZE = 0x40000		# the IMI SRAM window mi_sys puts into each encoder task [I size]
# MMA: each buffer name has its own 16 MB region (a 4K name holds two reconstruction buffers or one input picture), in
# the order the names first come: between the heap and the stack, then in the DRAM range below the heap (from
# 0x22000000, so no buffer has MIU address 0); the buffers of one name follow each other there at 1 MB alignment.
# All below 0x80000000, as on the camera.
MMA_REGION, MMA_ALIGN = 0x1000000, 0x100000
MMA_SPANS = ((0x60000000, 0x7f000000), (0x22000000, 0x40000000))
MMA_BASES = [b for lo, hi in MMA_SPANS for b in range(lo, hi, MMA_REGION)]
# The codec clocks' parents (mhal-vcodec.md §2.2), MHz; 'ven_pll' is the programmable PLL, shared by the three.
CLK_PARENTS = {'CLK_vhe': ('ven_pll', 480, 432, 384, 320, 288, 192, 123), 'CLK_mfe': (216, 384, 320, 'ven_pll'),
               'CLK_ven_axi': (384, 320, 216, 'ven_pll', None, None, None, None)}
# The firmware's standing answers (return registers), keyed by the side and the command, or for QUERY by the side, the
# option and the instance's last INIT_SEQ or DEC_PIC (the decoder's GET_RESULT answers INIT_SEQ or DEC_PIC); a w.script
# entry for the command or (QUERY, option) comes first, once. The values are what an idle firmware with one instance
# would report [I], chosen so each host check passes; the registers are the ones the host reads (mhal Wave5VpuEnc* /
# Wave5VpuDec*). The side is the codec standard in CMD_INSTANCE_INFO's high half: 0 / 2 decoder, 1 / 3 encoder.
FW_ANSWERS = {
    ('enc', 0x4000, 0x40): {0x1dc: 1, 0x11c: 2, 0x120: 1},	# encoder INIT_SEQ result: 2 recon / 1 source buffer
    ('enc', 0x4000, 2): {0x1dc: 1, 0x1d4: 0, 0x124: 0, 0x12c: 0, 0x130: 1, 0x14c: 0x8000, 0x190: 0},	# I, 1 slice, 32 KiB, no warning
    # decoder INIT_SEQ result (Wave5VpuDecGetSeqInfo): 1920x1088 cropped to 1080, 30/1 fps, level 40, 8-bit 4:2:0,
    # 5 frame buffers, display delay 2
    ('dec', 0x4000, 2, 0x40): {0x1dc: 1, 0x14c: 1920 << 16 | 1088, 0x150: 8, 0x154: 0, 0x130: 30, 0x134: 1,
                               0x120: 40, 0x124: 0x10188, 0x138: 5, 0x13c: 2, 0x148: 0},
    ('dec', 0x40): {0x1f8: 1920 << 16 | 1088},	# the INIT_SEQ interrupt's picture size
    # decoder DEC_PIC result (Wave5VpuDecGetResult): an I picture decoded into and displayed from frame buffer 0, with
    # the VLC buffer the host handed over last (0x1ac; UPDATE_VLC's 0x11c); the firmware's ticks (0x1b8–0x1d0: host
    # command, seek, parse, decode starts and ends) and the stage counts packed in 0x1a8 above its CTU-size bits
    ('dec', 0x4000, 2, 0x100): {0x1dc: 1, 0x148: 0, 0x160: 1, 0x170: 0, 0x174: 0, 0x144: 0,
                                0x14c: 1920 << 16 | 1088, 0x180: 1920 << 16 | 1088, 0x158: 0, 0x15c: 0, 0x168: 0,
                                0x1ac: lambda w: w.vlc.get(w.vpu(0x110), 0),
                                **dict(zip(range(0x1b8, 0x1d4, 4), (1000, 1003, 1010, 1012, 1050, 1055, 1400))),
                                0x1a8: 5 << 14 | 0x1230},
    # GET_VLC_INFO: the firmware asks for a VLC buffer of 1 MiB in the place of the first of mhal's three (vde_tmp_N)
    ('dec', 0x4000, 9): {0x11c: lambda w: w.mma_addr('vde_tmp_0'), 0x120: 0x100000},
}


def load_parts(ko_path=STOCK_KO):
    """[(section, start offset in it, size, name, part)] of the codec group's named functions, placed by the vendor's
    module's symbol table."""
    with open(PARTS_TSV) as f:
        next(f)
        part = dict(ln.rstrip('\n').split('\t') for ln in f)
    out = []
    with open(ko_path, 'rb') as f:
        elf = ELFFile(f)
        for sym in elf.get_section_by_name('.symtab').iter_symbols():
            if sym['st_info']['type'] == 'STT_FUNC' and sym.name in part and isinstance(sym['st_shndx'], int):
                sec = elf.get_section(sym['st_shndx']).name
                out.append((sec, sym['st_value'] & ~1, sym['st_size'], sym.name, part[sym.name]))
    return out


def stand_in(env, handlers):
    """A part inside the full module: its neighbours' functions the module defines answer as the given handlers,
    entered and returned from without running their code."""
    for name, fn in handlers.items():
        address = env.ko.syms.get(name, 0) & ~1
        if not address:
            continue

        def entry(u, addr, size, _, fn=fn):
            r = fn(env.ko, [u.reg_read(x) for x in (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3)])
            if r is not None:
                u.reg_write(UC_ARM_REG_R0, r & 0xFFFFFFFF)
            u.reg_write(UC_ARM_REG_PC, u.reg_read(UC_ARM_REG_LR))
        env.u.hook_add(UC_HOOK_CODE, entry, begin=address, end=address)


class World:
    def __init__(self, ko_path=STOCK_KO, *, otp_cap=False, fw=None, busy_polls=2, extra_handlers=None):
        self.ko_path = ko_path
        self.log = []
        self.in_irq = False
        self.fw = {p: open(FW_FILE, 'rb').read() for p in FW_PATHS[:1]} if fw is None else dict(fw)
        self.busy_polls = busy_polls
        self.read_us = 1		# what one read of the VPU window adds to the clock
        self.script = {}		# command -> [dict of return registers, ...] consumed one per command
        self.fail = {}			# command -> [fail reason, ...]
        self.cmds = []
        self.vlc = {}			# CMD_INSTANCE_INFO -> the VLC buffer the host handed over last
        self.held = {}			# CMD_INSTANCE_INFO -> the frames held for display (0x17c)
        self.caller_out = {}		# CMD_INSTANCE_INFO -> the last DEC_PIC wrote to the caller's buffers
        self.caller_planes = {}		# CMD_INSTANCE_INFO -> that DEC_PIC's caller planes Y, Cb, Cr (0x158 …)
        self._last_cmd = {}		# CMD_INSTANCE_INFO -> the instance's last INIT_SEQ or DEC_PIC
        self.fio = dict(FIO_DEFAULTS)
        self._fio_last, self._fio_same, self._fio_done = None, 0, False
        self.mma = {}			# addr -> [name, n, size, live]
        self._mma_n = {}
        self._busy = 0
        self._files = {}
        self.proc = {}
        self._hws = {}
        self._parent_clks = {}
        self.seq_text = {}
        handlers = self._handlers()
        handlers.update(extra_handlers or {})
        self.env = env = MhalEmu(ko_path, extra_handlers=handlers)
        self.layout = env.layout
        self.ko = env.ko
        self.u = env.u
        for lo, hi in MMA_SPANS:
            self.u.mem_map(lo, hi - lo)
        self._otp(otp_cap)
        env.on_mmio_write_range(VPU_VA, VPU_VA + 0x800, self._vpu_write)
        env.on_mmio_read_range(VPU_VA, VPU_VA + 0x800, self._vpu_read)
        env.riu_wr16(BRIDGE, 0x23, 0)
        self._seams()
        self.consumer = {'enc': self._consumer('enc'), 'dec': self._consumer('dec')}

    # ---- the log ----
    def rec(self, kind, *rest):
        self.log.append((kind, 'irq' if self.in_irq else 'task') + rest)

    def norm(self, a):
        """An address as name#n+off when it lies in an MMA buffer (CPU address = physical address here)."""
        for base, (name, n, size, live) in self.mma.items():
            if base <= a < base + size:
                return f'{name}#{n}+{a - base:#x}'
        return a

    # ---- seams: entry and return of every codec function, kept when the call crosses a part border ----
    def _seams(self):
        bounds = elf_section_bounds(self.ko_path)
        fns = []
        for sec, off, size, name, part in load_parts():
            if sec in bounds and name in self.ko.syms:
                fns.append((self.ko.syms[name] & ~1, size, name, part))
        fns.sort()
        self._fstart = [f[0] for f in fns]
        self._fns = fns
        self._by_addr = {f[0]: f for f in fns}
        self._frames = []
        self.ko.h['__seam_ret'] = self._seam_ret
        self._tramp = self.ko.add_stub('__seam_ret')
        for a, size, name, part in fns:
            self.u.hook_add(UC_HOOK_CODE, self._seam_entry, begin=a, end=a)

    def part_of(self, addr):
        i = bisect.bisect_right(self._fstart, addr) - 1
        if i >= 0:
            a, size, name, part = self._fns[i]
            if a <= addr < a + size:
                return part, name
        return 'ext', None

    def _seam_entry(self, u, addr, size, _):
        a, fsize, name, part = self._by_addr[addr]
        lr = u.reg_read(UC_ARM_REG_LR)
        caller = self._frames[-1][3] if lr & ~1 == self._tramp & ~1 and self._frames else self.part_of(lr & ~1)[0]
        cross = caller != part
        args = [u.reg_read(r) for r in (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3)]
        if cross:
            self.rec('call', name, part, caller, [self.norm(x) for x in args])
        self._frames.append((name, lr, cross, part))
        u.reg_write(UC_ARM_REG_LR, self._tramp)

    def _seam_ret(self, m, a):
        name, lr, cross, part = self._frames.pop()
        if cross:
            self.rec('ret', name, self.norm(a[0]), a[1])
        m.u.reg_write(UC_ARM_REG_LR, lr)
        return None

    def call(self, fn, args=(), limit=40_000_000):
        self._frames = []
        try:
            return self.env.call(fn, args, limit=limit)
        except RuntimeError as e:
            raise RuntimeError(f'{e}; in {[f[0] for f in self._frames]}') from None

    # ---- the VPU host window and the firmware's scripted answers ----
    def vpu(self, off):
        return self.env.rd32(VPU_VA + off)

    def vpu_set(self, off, v):
        self.env.wr32(VPU_VA + off, v)

    def _vpu_read(self, env, addr, size):
        off = addr - VPU_VA
        self.env.now_us += self.read_us		# a poll of the window costs a microsecond of the one clock
        if off == R_FIO_CTRL and self._fio_done:
            self.vpu_set(R_FIO_CTRL, self.vpu(R_FIO_CTRL) | 0x80000000)
        if off == R_BUSY and self._busy:
            self._busy -= 1
            if not self._busy:
                self._finish()

    def _vpu_write(self, env, addr, size, val):
        off = addr - VPU_VA
        if off == R_FIO_CTRL:
            # the FIO window: bit 16 = write of DATA to the address, else a read into DATA; bit 31 = done
            fa = val & 0xffff
            if val & 0x10000:
                self.fio[fa] = self.vpu(R_FIO_DATA)
                self.rec('fio_wr', fa, self.fio[fa])
            else:
                self.vpu_set(R_FIO_DATA, self.fio.get(fa, 0))
                self._fio_same = self._fio_same + 1 if fa == self._fio_last else 0
                self._fio_last = fa
                if self._fio_same > 2000:
                    self.ko.stop = f'FIO {fa:#x} polled 2000 times'
                    self.u.emu_stop()
            self._fio_done = True		# the write hook runs before the store: bit 31 is set on the next read
        elif off in (R_HOST_INT, R_REMAP_START) and val & 1:
            self._issue(off)
        elif off == R_REASON_CLR:
            self.vpu_set(R_REASON, self.vpu(R_REASON) & ~val)
        elif off == R_VINT_CLEAR and val & 1:
            self.vpu_set(R_INT_STS, 0)

    def _issue(self, start_reg):
        cmd = self.vpu(R_CMD)
        snap = struct.unpack('<64I', self.u.mem_read(VPU_VA + 0x100, 0x100))
        opt = snap[1]
        self.cmds.append((cmd, opt, start_reg))
        info = self.vpu(0x110)
        self._pending_after = self._last_cmd.get(info)
        if cmd in (0x40, 0x100):		# the commands whose result GET_RESULT reports
            self._last_cmd[info] = cmd
        if cmd == 0x800:			# UPDATE_VLC: the VLC buffer the host hands over (0x11c)
            self.vlc[info] = self.vpu(0x11c)
        if cmd == 0x100:			# DEC_PIC: the output goes to the caller's buffers (0x134)
            self.caller_out[info] = self.vpu(0x134) & 1
            self.caller_planes[info] = tuple(self.vpu(r) for r in (0x158, 0x15c, 0x160))
        self.rec('cmd', cmd, opt, start_reg, self.vpu(0x110), [self.norm(v) for v in snap])
        self._pending = cmd, opt
        self.vpu_set(R_BUSY, 1)
        self._busy = self.busy_polls

    def _finish(self):
        cmd, opt = self._pending
        self.vpu_set(R_BUSY, 0)
        key = (cmd, opt) if cmd == 0x4000 else cmd
        fails = self.fail.get(key)
        if fails:
            self.vpu_set(R_SUCCESS, 0)
            self.vpu_set(R_FAIL, fails.pop(0))
            return
        self.vpu_set(R_SUCCESS, 1)
        self.vpu_set(R_FAIL, 0)
        if cmd == 1:
            self.vpu_set(R_PC, 0x1000)		# the VCPU runs
        side = 'dec' if self.vpu(0x110) >> 16 in (0, 2) else 'enc'
        if side == 'dec' and key == (0x4000, 2):
            # GET_RESULT copies the report over the window from 0x114 on (chagall-fw.md §6.2): what the host
            # wrote there is gone; the answers name the words the host reads past 0x11c
            for reg in (0x114, 0x118, 0x11c):
                self.vpu_set(reg, 0)
        if self.script.get(key):
            regs = self.script[key].pop(0)
        elif cmd == 0x4000:
            regs = FW_ANSWERS.get((side, cmd, opt, self._pending_after)) or FW_ANSWERS.get((side, cmd, opt))
        else:
            regs = FW_ANSWERS.get((side, cmd))
        for reg, v in (regs or {}).items():
            self.vpu_set(reg, v(self) if callable(v) else v)
        info = self.vpu(0x110)
        if side == 'dec' and key == (0x4000, 2) and self._pending_after == 0x100 and self.caller_out.get(info):
            # a picture written to the caller's buffers: its report names the planes it went to (0x188 …), the
            # caller's of that DEC_PIC [R camera, 2026-12-03: microcam_vdec takes each picture as its own buffer's]
            for reg, v in zip((0x188, 0x18c, 0x190), self.caller_planes[info]):
                self.vpu_set(reg, v)
        if side == 'dec' and cmd == 0x4000 and opt in (2, 3) and 0x17c not in (regs or {}):
            self._display_flags(opt)

    def _display_flags(self, opt):
        """The frames the firmware holds for display, a bit each (0x17c after a report or UPDATE_DISP_FLAG): a picture
        report adds the frame it shows, unless the picture went to the caller's buffers (an inference: stock refuses
        ClearDispFlag there, so a held frame would stop every sequence change), UPDATE_DISP_FLAG sets 0x118's bits and
        takes 0x11c's away."""
        info = self.vpu(0x110)
        held = self.held.get(info, 0)
        if opt == 3:
            held = (held | self.vpu(0x118)) & ~self.vpu(0x11c)
        elif self._pending_after == 0x100 and not self.caller_out.get(info) and self.vpu(0x174) < 32:
            held |= 1 << self.vpu(0x174)
        self.held[info] = held & 0xffffffff
        self.vpu_set(0x17c, self.held[info])

    def inst_index(self):
        """The instance index of the last firmware command (CMD_INSTANCE_INFO 0x110, low 16 bits)."""
        return next(e[5] for e in reversed(self.log) if e[0] == 'cmd') & 0xffff

    def raise_irq(self, reason, slots=(0,), inst_reg=None, fire=True, nested=False):
        """The firmware's interrupt: reason, the instance register with the given slots valid, then codec_isr
        (fire=False: left pending for GetEngStatus's polling form; nested=True: from a hook inside a running call, as
        another CPU would take it, on the stack below the call's and with the call's registers kept)."""
        reg = inst_reg if inst_reg is not None else INST_REGS.get(reason, 0x1fc)
        v = 0
        for slot, idx in enumerate(slots):
            if idx is not None:
                v |= (idx & 0xff) << (8 * slot) | 1 << (24 + slot)
        self.vpu_set(reg, v)
        self.vpu_set(R_REASON, self.vpu(R_REASON) | reason)
        self.vpu_set(R_INT_STS, 1)
        self.rec('irq', reason, reg, v)
        if not fire:
            return None
        if nested:
            r = self._nested_irq()
        else:
            # the stack painted, so a record word the handler leaves unwritten reads STACK_PAINT, not a leftover
            self.u.mem_write(STACK + STACK_SZ - 0x10000, struct.pack('<I', STACK_PAINT) * 0x4000)
            self.in_irq = True
            try:
                r = self.env.fire_irq(CODEC_IRQ)
            finally:
                self.in_irq = False
        self.rec('irq_end', r, self.vpu(reg), self.vpu(R_REASON), self.vpu(R_INT_STS))
        return r

    def _nested_irq(self):
        u = self.u
        ctx = u.context_save()
        sp = (u.reg_read(UC_ARM_REG_SP) - 0x200) & ~7
        u.mem_write(sp - 0x4000, struct.pack('<I', STACK_PAINT) * 0x1000)
        info = self.env.irqs[CODEC_IRQ]
        u.reg_write(UC_ARM_REG_R0, CODEC_IRQ)
        u.reg_write(UC_ARM_REG_R1, info['dev_id'])
        u.reg_write(UC_ARM_REG_SP, sp)
        u.reg_write(UC_ARM_REG_LR, RET | 1)
        self.in_irq = True
        try:
            u.emu_start(info['handler'] | 1, RET, count=4_000_000)
            r = u.reg_read(UC_ARM_REG_R0)
        finally:
            self.in_irq = False
            u.context_restore(ctx)
        return r

    def _otp(self, cap):
        # OTP2 words 101f.26 / 2c / 2e / 2f (mhal-vcodec.md §2.3, the rule in ipl.md §7.3): zero = no cap.
        for reg in (0x26, 0x2c, 0x2e, 0x2f):
            self.env.riu_wr16(OTP_BANK, reg, 0)
        if cap:
            for reg, v in cap.items():
                self.env.riu_wr16(OTP_BANK, reg, v)

    # ---- MMA ----
    def mma_alloc(self, name, size):
        if name not in self._mma_n:
            if len(self._mma_n) == len(MMA_BASES):
                raise RuntimeError(f'MMA: more than {len(MMA_BASES)} buffer names')
            self._mma_n[name] = [len(self._mma_n), 0, 0]		# region, count, next free offset
        region, n, off = self._mma_n[name]
        if off + size > MMA_REGION:
            raise RuntimeError(f'MMA {name}#{n} {size:#x} does not fit its region')
        base = MMA_BASES[region] + off
        self._mma_n[name][1:] = [n + 1, off + (size + MMA_ALIGN - 1) // MMA_ALIGN * MMA_ALIGN]
        self.mma[base] = [name, n, size, True]
        self.u.mem_write(base, bytes(size))
        return base

    def mma_addr(self, name):
        """The address of the last live buffer of that name, 0 if none."""
        return max((b for b, e in self.mma.items() if e[0] == name and e[3]), key=lambda b: self.mma[b][1], default=0)

    def mma_free(self, addr):
        ent = self.mma.get(addr)
        if ent:
            ent[3] = False
        return ent

    # ---- the consumer (mi_venc / mi_vdec) ----
    def _consumer(self, side):
        w = self
        c = {'events': [], 'resets': [], 'reset_answer': 4}

        def cb(name, fn):
            sym = f'__{side}_{name}'
            w.ko.h[sym] = fn
            return w.ko.add_stub(sym)

        def alloc(m, a):
            # alloc(-, heap name, buffer name, size, u64 *phys) -> 0
            heap = m.cstr(a[1]).decode('latin1') if a[1] else None
            name = m.cstr(a[2]).decode('latin1') if a[2] else ''
            base = w.mma_alloc(name, a[3])
            w.rec('mma_alloc', side, heap, name, a[0], a[3], w.norm(base))
            m.write(m.stack_arg(0), struct.pack('<Q', base))
            return 0

        def free(m, a):
            # free(owner, -, u64 phys)
            phys = a[2] | a[3] << 32
            ent = w.mma_free(phys)
            w.rec('mma_free', side, a[0], a[1], f'{ent[0]}#{ent[1]}' if ent else phys)
            return 0

        def map_(m, a):
            # map(u64 phys, size, cached) -> CPU address
            phys = a[0] | a[1] << 32
            w.rec('mma_map', side, w.norm(phys), a[2], a[3])
            return phys

        def unmap(m, a):
            w.rec('mma_unmap', side, w.norm(a[0]), a[1], a[2])
            return 0

        def flush(m, a):
            data = m.read(a[0], a[1]) if a[1] and a[1] < 0x2000000 else b''
            w.rec('flush', side, w.norm(a[0]), a[1], zlib.crc32(data))
            return 0

        def heap_name(m, a):
            w.rec('heap_name', side, a[1], a[2], a[3])
            if a[0]:
                m.write(a[0], b'mma_heap_codec\0')
            return 0

        def miu_protect(m, a):
            name = m.cstr(a[0]).decode('latin1') if a[0] else ''
            ids = list(struct.unpack(f'<{a[2]}I', m.read(a[1], 4 * a[2]))) if a[1] and a[2] < 64 else []
            w.rec('miu_protect', side, name, ids, m.stack_arg(0) if False else a[3])
            return 0

        def event(m, a):
            rec = struct.unpack('<12I', m.read(a[1], 48)) if a[1] else ()
            w.rec('event', side, a[0], w.norm(a[1]) if False else None, [w.norm(x) for x in rec])
            c['events'].append((a[0], rec))
            return 0

        def reset(m, a):
            rec = list(struct.unpack('<4I', m.read(a[1], 16))) if a[1] else []
            w.rec('reset_cb', side, a[0], rec)
            c['resets'].append((a[0], rec))
            if a[1] and rec and rec[2] == 3 and c['reset_answer'] is not None:
                m.write(a[1] + 8, struct.pack('<I', c['reset_answer']))
            return 0

        c['mma'] = [cb(n, f) for n, f in (('alloc', alloc), ('free', free), ('map', map_), ('unmap', unmap),
                                         ('flush', flush), ('heap_name', heap_name), ('miu_protect', miu_protect))]
        c['event'] = cb('event', event)
        c['reset'] = cb('reset', reset)
        return c

    # ---- kernel / CamOs imports of the codec group that mhal_emu.py does not give ----
    def _handlers(self):
        w = self

        def logged(name, ret=0):
            def h(m, a):
                w.rec('k', name, list(a))
                return ret
            return h

        def lock(name):
            def h(m, a):
                w.rec('lock', name, a[0])
                return 0
            return h

        def sleep(name, us_per):
            def h(m, a):
                w.env.now_us += a[0] * us_per
                w.rec('sleep', name, a[0])
                return 0
            return h

        def mono(m, a):
            if a[0]:
                m.write(a[0], struct.pack('<II', w.env.now_us // 1000000, (w.env.now_us % 1000000) * 1000))
            return 0

        def fs_open(m, a):
            # CamFsOpen(CamFsFd *fd, path, flags, mode) -> 0 ok, -1 fail
            path = m.cstr(a[1]).decode('latin1')
            w.rec('fs_open', path)
            if path not in w.fw:
                return 0xFFFFFFFF
            fp = m.alloc(bytes(16))
            w._files[fp] = [path, 0]
            m.write(a[0], struct.pack('<I', fp))
            return 0

        def fs_read(m, a):
            path, pos = w._files[a[0]]
            data = w.fw[path][pos:pos + a[2]]
            m.write(a[1], data)
            w._files[a[0]][1] = pos + len(data)
            w.rec('fs_read', path, pos, a[2], len(data))
            return len(data)

        def fs_seek(m, a):
            path, pos = w._files[a[0]]
            whence = a[2]
            off = a[1] - (1 << 32) if a[1] >> 31 else a[1]
            new = off if whence == 0 else pos + off if whence == 1 else len(w.fw[path]) + off
            w._files[a[0]][1] = new
            return new

        def fs_close(m, a):
            w._files.pop(a[0], None)
            return 0

        def irq_by_name(m, a):
            return CODEC_IRQ

        def get_resource(m, a):
            # the venc DT node's reg (mhal-vcodec.md §2.1): vpu-bit, venc-brige, hw-uart0, hw-uart1, venc-gp
            regs = ((0x1f345200, 0x800), (0x1f2c5200, 0x100), (0x1f203c00, 0x100), (0x1f207800, 0x100),
                    (0x1f2c5200, 0x100))
            if a[1] != 0x200 or a[2] >= len(regs):
                return 0
            start, size = regs[a[2]]
            return m.alloc(struct.pack('<QQIIIIII', start, start + size - 1, 0, 0x200, 0, 0, 0, 0))

        def clk_hw(m, a):
            if not a[0]:
                return 0
            if a[0] not in w._hws:
                w._hws[a[0]] = m.alloc(struct.pack('<IIII', 0, a[0], 0, 0))
            return w._hws[a[0]]

        def clk_parent(m, a):
            clk = m.u32(a[0] + 4)
            parents = CLK_PARENTS.get(w.env._clks.get(clk, {}).get('name'), ())
            if a[1] >= len(parents) or parents[a[1]] is None:
                return 0
            pname = parents[a[1]]
            key = pname if pname == 'ven_pll' else f'{pname}m'
            if key not in w._parent_clks:
                pc = w.env._alloc_clk(key)
                w.env._clks[pc]['rate'] = 0 if pname == 'ven_pll' else pname * 1000000
                w._parent_clks[key] = m.alloc(struct.pack('<IIII', 0, pc, 0, 0))
            return w._parent_clks[key]

        def divu64(m, a):
            n, d = a[0] | (a[1] << 32), a[2] | (a[3] << 32)
            q, r = (n // d, n % d) if d else (0, 0)
            if m.stack_arg(0):
                m.write(m.stack_arg(0), struct.pack('<Q', r))
            return (q & 0xFFFFFFFF, q >> 32)

        def proc_mkdir(m, a):
            name = m.cstr(a[0]).decode('latin1')
            p = m.alloc(name.encode() + bytes(64))
            w.proc[p] = {'name': name, 'parent': a[1]}
            w.rec('proc_mkdir', name, w.proc.get(a[1], {}).get('name'))
            return p

        def proc_create(m, a):
            name = m.cstr(a[0]).decode('latin1')
            p = m.alloc(name.encode() + bytes(64))
            w.proc[p] = {'name': name, 'parent': a[2], 'fops': a[3], 'data': m.stack_arg(0)}
            w.rec('proc_create', name, w.proc.get(a[2], {}).get('name'), a[1])
            return p

        def remove_proc_entry(m, a):
            # the entry goes: a later open of it cannot reach its show (procfs answers -EIO / -ENOENT)
            name = m.cstr(a[0]).decode('latin1')
            w.rec('k', 'remove_proc_entry', list(a))
            for p, v in list(w.proc.items()):
                if v['name'] == name and v['parent'] == a[1]:
                    del w.proc[p]
            return 0

        def seq_printf(m, a):
            w.seq_text.setdefault(a[0], []).append(fmt_c(m, a[1], a[2:]))
            return 0

        def sscanf(m, a):
            text = m.cstr(a[0]).decode('latin1')
            fmt = m.cstr(a[1]).decode('latin1')
            outs = list(a[2:4]) + [m.stack_arg(i) for i in range(8)]
            n = 0
            for conv in re.finditer(r'%l*([dixus])|([^%\s]+)|\s+', fmt):
                text = text.lstrip() if conv.group(0).isspace() or conv.group(1) else text
                if conv.group(2):
                    if not text.startswith(conv.group(2)):
                        break
                    text = text[len(conv.group(2)):]
                    continue
                if not conv.group(1):
                    continue
                kind = conv.group(1)
                mt = re.match(r'\S+' if kind == 's' else r'[-+]?(0x)?[0-9a-fA-F]+' if kind in 'xi' else r'[-+]?\d+',
                              text)
                if not mt:
                    break
                tok = mt.group(0)
                text = text[len(tok):]
                if kind == 's':
                    m.write(outs[n], tok.encode() + b'\0')
                else:
                    v = int(tok, 16 if kind == 'x' else 0 if kind == 'i' else 10)
                    m.write(outs[n], struct.pack('<I', v & 0xFFFFFFFF))
                n += 1
            return n

        return {
            'CamPlatformGetIrqByname': irq_by_name,
            'CamOsMathDivU64': divu64,
            '__CamClkGetHw': clk_hw,
            'CamClkGetParentByIndex': clk_parent,
            'proc_mkdir': proc_mkdir,
            'proc_create_data': proc_create,
            'remove_proc_entry': remove_proc_entry,
            'seq_printf': seq_printf,
            'seq_puts': seq_printf,
            'single_open': logged('single_open'),
            'sscanf': sscanf,
            'CamSysfsCreateLink': logged('CamSysfsCreateLink'),
            'mdrv_padmux_getmode': lambda m, a: 0,
            'mdrv_padmux_getpad': lambda m, a: 0,
            'kernel_neon_begin': lambda m, a: 0,
            'kernel_neon_end': lambda m, a: 0,
            'CamOsHexdump': lambda m, a: 0,
            'CamOsSmpMemoryBarrier': lambda m, a: 0,
            '__stack_chk_fail': lambda m, a: 0,
            'CamOsMemFlush': lambda m, a: w.rec('memflush', w.norm(a[0]), a[1]) or 0,
            'CamOsMemMap': lambda m, a: a[0] if a[2] else 0,        # no bytes: NULL, as the vendor's
            'CamOsMemUnmap': lambda m, a: 0,
            'CamOsCopyFromUpperLayer': lambda m, a: m.write(a[0], m.read(a[1], a[2])) or 0,
            'CamFsWrite': lambda m, a: w.rec('fs_write', a[2]) or a[2],
            'platform_get_irq_byname': irq_by_name,
            'CamPlatformGetResource': get_resource,
            'platform_get_resource': get_resource,
            'CamOsGetMonotonicTime': mono,
            'CamOsMsSleep': sleep('CamOsMsSleep', 1000),
            'CamOsUsSleep': sleep('CamOsUsSleep', 1),
            'CamOsMsDelay': sleep('CamOsMsDelay', 1000),
            'CamOsUsDelay': sleep('CamOsUsDelay', 1),
            'msleep': sleep('msleep', 1000),
            'CamOsMutexLock': lock('CamOsMutexLock'),
            'CamOsMutexUnlock': lock('CamOsMutexUnlock'),
            'CamOsSpinLockIrqSave': lock('CamOsSpinLockIrqSave'),
            'CamOsSpinUnlockIrqRestore': lock('CamOsSpinUnlockIrqRestore'),
            'CamOsSpinLock': lock('CamOsSpinLock'),
            'CamOsSpinUnlock': lock('CamOsSpinUnlock'),
            'CamOsTsemDown': lock('CamOsTsemDown'),
            'CamOsTsemUp': lock('CamOsTsemUp'),
            'CamFsOpen': fs_open,
            'CamFsRead': fs_read,
            'CamFsSeek': fs_seek,
            'CamFsClose': fs_close,
        }


# ---- the flows: the consumer's calls in mi_venc's / mi_vdec's order ----
def vstruct(size, ver, *words):
    """An MHAL parameter: {u32 size, u16 version}, then u32 words, zero-padded to size."""
    b = struct.pack('<IH2x', size, ver) + b''.join(struct.pack('<I', x & 0xFFFFFFFF) for x in words)
    return b + bytes(max(0, size - len(b)))


def probe(w):
    pdev = w.env.make_dt_pdev('sstar,venc')
    w.ko.write(pdev, struct.pack('<I', w.ko.alloc(b'1f345200.venc\0')))
    w.pdev = pdev
    return w.call('codec_probe', [pdev])


class Step:
    """One export call of a flow: its return and the out-structure it filled."""
    def __init__(self, w):
        self.w = w
        self.results = []

    def __call__(self, fn, *args, out=None, expect=0):
        w = self.w
        conv = []
        bufs = {}
        for i, a in enumerate(args):
            if isinstance(a, (bytes, bytearray)):
                p = w.ko.alloc(a)
                bufs[i] = (p, len(a))
                conv.append(p)
            else:
                conv.append(a)
        r = w.call(fn, conv)
        outs = {i: w.ko.read(p, n) for i, (p, n) in bufs.items()}
        self.results.append((fn, r, outs))
        w.rec('export_ret', fn, r)
        if expect is not None and r != expect:
            raise RuntimeError(f'{fn} returned {r:#x}, expected {expect:#x}; last log: {w.log[-6:]}')
        return r, outs


def enc_flow(w, frames=3, width=1920, height=1088, codec=0):
    """H.264 (codec 0) or H.265: device, one instance, STREAM_ON, frames with their interrupts, stream off, destroy."""
    s = Step(w)
    pre = 'MHAL_MFE_' if codec == 0 else 'MHAL_MHE_'
    dev, inst = enc_open(w, s, pre, codec, width, height)
    s(pre + 'SetParam', inst, 0x80030004, vstruct(0x100, 1))
    idx = w.inst_index()
    bufs = (w.mma_alloc('mi_in', width * height * 3 // 2), w.mma_alloc('mi_bs', 0x100000),
            w.mma_alloc('imi_sram', SRAM_SIZE))
    for n in range(frames):
        enc_frame(w, s, pre, inst, idx, enc_input(bufs, n, width, height))
    # one frame with every other reason the encoder side takes, each in its own interrupt (§3.2)
    s(pre + 'EncodeOneFrame', inst, enc_input(bufs, frames, width, height))
    for reason in (0x8000, 0x800, 0x2000, 0x100):
        w.raise_irq(reason, (idx,))
    s(pre + 'EncodeFrameDone', inst, bytes(0x58))
    # the polling form: the picture-done reason pending, no interrupt line raised; GetEngStatus serves it
    s(pre + 'EncodeOneFrame', inst, enc_input(bufs, frames + 1, width, height))
    w.raise_irq(0x100, (idx,), fire=False)
    s(pre + 'GetEngStatus', dev, bytes(0x40))
    s(pre + 'EncodeFrameDone', inst, bytes(0x58))
    # reason 0x1000 goes to the reset channel of both devices
    w.raise_irq(0x1000, (idx,))
    s(pre + 'SetParam', inst, 0x80030005, vstruct(0x100, 1))
    s(pre + 'DestroyInstance', inst)
    s(pre + 'DestroyDevice', dev)
    return s, dev, inst


def enc_open(w, s, pre, codec, width, height):
    """Device, one instance and its parameters up to STREAM_ON (§7.4)."""
    dev = enc_dev(w, s, pre)
    instp = w.ko.alloc(bytes(4))
    s(pre + 'CreateInstance', dev, instp, CALLER_R2)	# (dev, &inst): the codec is the prefix's
    inst = w.ko.u32(instp)
    base = 0x80000000 if codec == 0 else 0x80010000
    s(pre + 'SetParam', inst, base, vstruct(0x14, 1, width, height, 0))
    if codec == 0:
        s(pre + 'SetParam', inst, 0x8000000a, vstruct(0xc, 1, 77))
    # RC: CBR (1 / 6), GOP 30, StatTime, 30/1 fps, 4 Mbit/s (§7.4); the frame rate is a must of the open check
    s(pre + 'SetParam', inst, base + (0xc if codec == 0 else 0xa), vstruct(0xb0, 2, 1 if codec == 0 else 6, 30, 0, 30, 1,
                                                                          4000000))
    s(pre + 'SetParam', inst, 0x8003000f, vstruct(0xc, 1, 0))
    s(pre + 'QueryBufSize', inst, vstruct(0xd0, 1))
    return dev, inst


def enc_pending_irq(w):
    """The vendor's other branch of the write-pointer query (VPU_BitstreamBufGet): an instance pending on the window.
    The vendor names an instance there only inside VPU_EncIssueSeqInit, between PendInstance(core, inst) and
    PendInstance(core, 0), with codec3_lock held (the core attribute +0x54 is 1); only another CPU can take the
    interrupt then. Reason 0x8000 is raised there, nested. Not the vendor's module: None."""
    if 'VPU_EncIssueSeqInit' not in w.ko.syms:
        return None
    s = Step(w)
    dev, inst = enc_open(w, s, 'MHAL_MFE_', 0, 1920, 1088)
    pend = w.ko.syms['PendInstance'] & ~1
    fired = []

    def at_pend(u, addr, size, _):
        lr = u.reg_read(UC_ARM_REG_LR)
        if lr & ~1 == w._tramp & ~1:			# the seam hook has put its trampoline there
            lr = w._frames[-1][1]
        if u.reg_read(UC_ARM_REG_R1) and not fired and w.part_of(lr & ~1)[1] == 'VPU_EncIssueSeqInit':
            fired.append(lr & ~1)
            u.hook_add(UC_HOOK_CODE, after_pend, begin=lr & ~1, end=lr & ~1)

    def after_pend(u, addr, size, _):
        if len(fired) == 1:
            fired.append(w.raise_irq(0x8000, (w.inst_index(),), nested=True))
    w.u.hook_add(UC_HOOK_CODE, at_pend, begin=pend, end=pend)
    s('MHAL_MFE_SetParam', inst, 0x80030004, vstruct(0x100, 1))
    if len(fired) != 2:
        raise RuntimeError(f'the pending window was not reached: {fired}')
    s('MHAL_MFE_SetParam', inst, 0x80030005, vstruct(0x100, 1))
    s('MHAL_MFE_DestroyInstance', inst)
    s('MHAL_MFE_DestroyDevice', dev)
    return s


def enc_dev(w, s, pre):
    """mi_venc's device bring-up: the device configuration, CreateDevice, the event and reset callbacks."""
    c = w.consumer['enc']
    s(pre + 'GetDevConfig', 0, 0x80030024, vstruct(0xc, 1))
    s(pre + 'GetDevConfig', 0, 0x80030003, vstruct(100, 2))
    s(pre + 'GetDevConfig', 0, 0x8003000e, vstruct(0x18, 1))
    s(pre + 'SetDevConfig', 0, 0x80030014, struct.pack('<7I', *c['mma']))	# a bare table, no header
    s(pre + 'SetDevConfig', 0, 0x80030016, vstruct(0x14, 1, 3840, 2160, 0))
    devp = w.ko.alloc(bytes(4))
    s(pre + 'CreateDevice', 0, devp)
    dev = w.ko.u32(devp)
    s(pre + 'GetDevConfig', dev, 0x80030023, vstruct(0xc, 1))
    s(pre + 'GetDevConfig', dev, 0x8003001a, vstruct(0x18, 2))
    s(pre + 'GetDevConfig', dev, 0x8003001e, vstruct(0x18, 1))
    s(pre + 'SetDevConfig', dev, 0x8003001c, vstruct(0xc, 1, c['event']))
    s(pre + 'SetDevConfig', dev, 0x80030021, vstruct(0xc, 1, c['reset']))
    return dev


def enc_input(bufs, n, width, height):
    """mi_venc's 0xd0 input descriptor, NORMAL frame mode, with the SRAM window (mi_venc.md §7.4)."""
    yuv, bs, sram = bufs
    ysize = width * height
    d = bytearray(0xd0)
    struct.pack_into('<II', d, 0, 0xd0, 6)
    struct.pack_into('<H', d, 0x1e, 1 << (n % 3))
    struct.pack_into('<Q', d, 0x28, yuv)
    struct.pack_into('<II', d, 0x38, ysize, width)
    struct.pack_into('<Q', d, 0x40, yuv + ysize)
    struct.pack_into('<Q', d, 0x68, bs)
    struct.pack_into('<I', d, 0x78, 0x100000)
    struct.pack_into('<I', d, 0x9c, 0x40000)
    struct.pack_into('<QxxxxIIxxxxI', d, 0xb0, sram, SRAM_SIZE, 0x100, 1)
    return bytes(d)


def enc_frame(w, s, pre, inst, idx, desc):
    """One frame: EncodeOneFrame, the firmware's picture-done interrupt (the consumer's event callback), EncodeFrameDone."""
    s(pre + 'EncodeOneFrame', inst, desc)
    w.raise_irq(0x100, (idx,))
    s(pre + 'EncodeFrameDone', inst, bytes(0x58))


def dec_flow(w, frames=3, width=1920, height=1088, codec=0, out_mode=0):
    """mi_vdec's order (mi_jpd-mi_vdec.md §2.5–§2.11): device, one instance, StreamOn in the given output mode, the
    sequence header, frames with their interrupts, stream off, destroy."""
    s = Step(w)
    c = w.consumer['dec']
    dev = dec_dev(w, s)
    instp = w.ko.alloc(bytes(4))
    s('MHAL_VDEC_CreateInstance', dev, codec, instp)		# (dev, codec, &inst): the out pointer is third
    inst = w.ko.u32(instp)
    es = w.mma_alloc('vdec_es', 0x200000)
    s('MHAL_VDEC_StreamOn', inst, vstruct(0x40, 2, 0, 0, es, 0, 0x200000, 0, 0, 0, 0, 0, out_mode, 4, 3, 0))
    s('MHAL_VDEC_SetParam', inst, 0x80020001, vstruct(0x10, 1, 0, 0))
    s('MHAL_VDEC_SetParam', inst, 0x80020004, vstruct(0xc, 1, 1))
    idx = w.inst_index()
    s('MHAL_VDEC_SetBSRdPtr', inst, es, 1)
    s('MHAL_VDEC_UpdateBSBuffer', inst, 0x1000)
    s('MHAL_VDEC_SeqInit', inst, vstruct(0x68, 2))
    w.raise_irq(0x40, (idx,))
    s('MHAL_VDEC_CompletSeqInit', inst, vstruct(0x68, 2))
    sram = w.mma_alloc('imi_sram', SRAM_SIZE)
    yuv = w.mma_alloc('vdec_out', width * height * 3 // 2 * 2)	# two output frames, used in turn
    for n in range(frames):
        s('MHAL_VDEC_SetBSRdPtr', inst, es + 0x1000 * (n + 1), 1)
        s('MHAL_VDEC_UpdateBSBuffer', inst, 0x1000)
        s('MHAL_VDEC_DecodeOneFrame', inst, dec_input(yuv + n % 2 * width * height * 3 // 2, width, height, sram))
        if n == 0:
            # the firmware asks for a VLC buffer (reason 0x800); mi_vdec answers with AddVlcBuffer (§2.11.3)
            w.raise_irq(0x800, (idx,))
            s('MHAL_VDEC_AddVlcBuffer', inst)
        w.raise_irq(0x100, (idx,))
        s('MHAL_VDEC_DecodeFrameDone', inst, vstruct(0xb0, 1))
    s('MHAL_VDEC_StreamOff', inst)
    s('MHAL_VDEC_SeqDeinit', inst)
    s('MHAL_VDEC_DestroyInstance', inst)
    s('MHAL_VDEC_DestroyDevice', dev)
    return s, dev, inst


def dec_dev(w, s):
    """mi_vdec's InitDev (mi_jpd-mi_vdec.md §2.5): the MMA callbacks, CreateDevice, the event and reset callbacks."""
    c = w.consumer['dec']
    devp = w.ko.alloc(bytes(4))
    s('MHAL_VDEC_SetDevConfig', 0, 0x80020003, vstruct(0x24, 2, *c['mma']))
    s('MHAL_VDEC_CreateDevice', 0, devp)
    dev = w.ko.u32(devp)
    s('MHAL_VDEC_GetDevConfig', dev, 0x8002000d, vstruct(0xc, 1))
    s('MHAL_VDEC_SetDevConfig', dev, 0x80020008, vstruct(0xc, 1, c['event']))
    s('MHAL_VDEC_SetDevConfig', dev, 0x8002000c, vstruct(0xc, 1, c['reset']))
    return dev


def reset_flow(w, side='dec', answer=4):
    """Both devices up, an instance open on the other side; the side's pre-reset, then its post-reset (mhal-vcodec.md
    §9: VDEC 0x8002000b / 0x80020009, VENC 0x8003001f / 0x8003001d). The vendor asks the other device's +0x188 with
    phase 3 only while that device has an instance; it answers `answer` (None: no answer). Returns the two out words."""
    s = Step(w)
    edev = enc_dev(w, s, 'MHAL_MFE_')
    ddev = dec_dev(w, s)
    instp = w.ko.alloc(bytes(4))
    if side == 'dec':
        s('MHAL_MFE_CreateInstance', edev, instp, 0)
        dev, other = ddev, 'enc'
        pre, post = 'MHAL_VDEC_SetDevConfig', (0x8002000b, 0x80020009)
    else:
        s('MHAL_VDEC_CreateInstance', ddev, 0, instp)
        dev, other = edev, 'dec'
        pre, post = 'MHAL_MFE_SetDevConfig', (0x8003001f, 0x8003001d)
    w.consumer[other]['reset_answer'] = answer
    outs = []
    for key in post:
        _, o = s(pre, dev, key, vstruct(0xc, 1))
        outs.append(struct.unpack_from('<I', o[2], 8)[0])
    # the vendor's answer: the other device gets 3, then 4 after the VPU is down and 5 after it is up again, and both
    # out words say done (1); with no answer only 3 comes and both say retry (2) [R run]
    got = [r[2] for _, r in w.consumer[other]['resets']], outs
    want = ([3, 4, 5], [1, 1]) if answer == 4 else ([3], [2, 2])
    if got != want or w.consumer[side]['resets']:
        raise RuntimeError(f'{side} reset: phases / out words {got}, want {want}; own records '
                           f'{w.consumer[side]["resets"]}')
    return s, outs


def dec_reset_reason(w, s=None):
    """Both devices up, a decoder instance streaming: the firmware's reason 0x1000 on the decoder's index goes to the
    +0x188 of both devices (§3.1)."""
    s = s or Step(w)
    enc_dev(w, s, 'MHAL_MFE_')
    ddev = dec_dev(w, s)
    instp = w.ko.alloc(bytes(4))
    s('MHAL_VDEC_CreateInstance', ddev, 0, instp)
    inst = w.ko.u32(instp)
    es = w.mma_alloc('vdec_es', 0x200000)
    s('MHAL_VDEC_StreamOn', inst, vstruct(0x40, 2, 0, 0, es, 0, 0x200000, 0, 0, 0, 0, 0, 0, 4, 3, 0))
    s('MHAL_VDEC_SetParam', inst, 0x80020004, vstruct(0xc, 1, 1))
    w.raise_irq(0x1000, (w.inst_index(),))
    # the owner's device gets sub-kind 2, the other device sub-kind 1, both with the instance handle [R run]
    got = {k: [(r[2], r[3]) for _, r in w.consumer[k]['resets']] for k in ('enc', 'dec')}
    if got != {'enc': [(1, inst)], 'dec': [(2, inst)]}:
        raise RuntimeError(f'reason 0x1000 on the decoder: records {got}, instance {inst:#x}')
    return s


def dec_input(y, width, height, sram):
    """DecodeOneFrame's {0xd0, 2} descriptor, linear NV12 in the caller's buffer (mhal-vcodec.md §8.2)."""
    d = bytearray(vstruct(0xd0, 2))
    ysize = width * height
    struct.pack_into('<QxxxxII', d, 0x40, y, ysize, width)
    struct.pack_into('<QxxxxII', d, 0x58, y + ysize, ysize // 2, width)
    struct.pack_into('<II', d, 0x90, width, height)	# the output size: the picture's, no scaling
    struct.pack_into('<I', d, 0xb0, sram)
    struct.pack_into('<I', d, 0xbc, SRAM_SIZE)
    struct.pack_into('<I', d, 0xc8, 1)
    return bytes(d)


def irq_faults(w):
    """What hard-IRQ context must never do: take a mutex or a semaphore, or sleep."""
    return [e for e in w.log if e[1] == 'irq' and (e[0] == 'sleep' or e[0] == 'lock' and 'Spin' not in e[2])]


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--ko', default=STOCK_KO)
    ap.add_argument('--log')
    args = ap.parse_args()
    bad = 0
    logs = []
    flows = (('encoder H.264', lambda w: enc_flow(w, codec=0)), ('encoder H.265', lambda w: enc_flow(w, codec=1)),
             ('decoder H.264, caller buffers', lambda w: dec_flow(w, codec=0, out_mode=0)),
             ('decoder H.264, mhal buffers', lambda w: dec_flow(w, codec=0, out_mode=1)),
             ('decoder H.265, caller buffers', lambda w: dec_flow(w, codec=1, out_mode=0)),
             ('reset from the decoder side', reset_flow),
             ('reset from the encoder side', lambda w: reset_flow(w, 'enc')),
             ('reset from the decoder side, no answer', lambda w: reset_flow(w, 'dec', None)),
             ('reset from the encoder side, no answer', lambda w: reset_flow(w, 'enc', None)),
             ('reason 0x1000 on the decoder', dec_reset_reason),
             ('encoder, interrupt with an instance pending on the window', enc_pending_irq))
    for name, flow in flows:
        w = World(args.ko)
        try:
            probe(w)
            if flow(w) is None:
                print(f"{name}: skipped, not the vendor's module")
                continue
            faults = irq_faults(w) + [ln.strip() for ln in w.env.logs if '[ven-e]' in ln]
        except RuntimeError as e:
            faults = [str(e)]
        kinds = sorted({(e[2], e[5][0]) for e in w.log if e[0] == 'event'})
        resets = [(e[2], e[4][2]) for e in w.log if e[0] == 'reset_cb']
        print(f'{name}: {len(w.log)} log entries, {len(w.cmds)} firmware commands, '
              f'{sum(e[0] == "irq" for e in w.log)} interrupts, event kinds {kinds}, reset records {resets}, '
              f'{"FAIL " + str(faults[:3]) if faults else "ok"}')
        bad += bool(faults)
        logs += [('flow', 'task', name)] + w.log
    if args.log:
        with open(args.log, 'w') as f:
            for e in logs:
                f.write(json.dumps(e) + '\n')
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()

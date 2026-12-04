#!/usr/bin/env python3
"""Compare microcam_sdmmc.ko against the vendor kdrv_sdmmc.ko under Unicorn emulation.

Loads both compiled ARM Thumb-2 .ko modules through the Linux 4.9.227 kernel ABI
(init_module -> platform_driver -> probe -> mmc_host_ops / IRQs / hotplug / sysfs / PM / remove),
drives identical scenarios with a stateful RIU hardware model, and compares:
  - return values and output structs (mmc_host, mmc_command, mmc_data, ADMA descriptors, sysfs text)
  - GPIO, padmux, clock, IRQ, DMA, and mmc_core call traces
  - final RIU register state and hardware-trigger snapshots (reset, MIU flush, JOB_START, BUSY_DET,
    VDD switch, tuning steps).

usage: sdmmccompare.py [--vendor PATH] [--ours PATH] [--only CASE] [-v]
  needs: uv run --with-requirements tools/cam/test/requirements.txt (the pinned unicorn, pyelftools);
  the vendor's kdrv_sdmmc.ko (the dump, tools/hostconf.py MICROCAM_SYSROOT:
  file miservice/modules/4.9.227/kdrv_sdmmc.ko) and built microcam_sdmmc.ko.
  Prints PASS/FAIL per scenario and a summary; exits 1 if any scenario differs.
"""
import argparse
from collections import Counter
import errno
import os
import re
import struct
import sys

import klayout
import sdmmc_pads
import koload  # noqa: F401  (stops the run on any other unicorn than requirements.txt pins)
from elftools.elf.elffile import ELFFile
from elftools.elf.relocation import RelocationSection
from unicorn import (
    UC_ARCH_ARM,
    UC_HOOK_CODE,
    UC_HOOK_MEM_READ,
    UC_HOOK_MEM_WRITE,
    UC_MODE_THUMB,
    Uc,
    UcError,
)
from unicorn.arm_const import (
    UC_ARM_REG_C1_C0_2,
    UC_ARM_REG_CPSR,
    UC_ARM_REG_FPEXC,
    UC_ARM_REG_LR,
    UC_ARM_REG_PC,
    UC_ARM_REG_R0,
    UC_ARM_REG_R1,
    UC_ARM_REG_R2,
    UC_ARM_REG_R3,
    UC_ARM_REG_R4,
    UC_ARM_REG_R5,
    UC_ARM_REG_R6,
    UC_ARM_REG_R7,
    UC_ARM_REG_R8,
    UC_ARM_REG_R9,
    UC_ARM_REG_R10,
    UC_ARM_REG_R11,
    UC_ARM_REG_R12,
    UC_ARM_REG_SP,
)
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
SYSROOT = hostconf.get('MICROCAM_SYSROOT')
DEFAULT_VENDOR_KO = os.path.join(SYSROOT, "miservice/modules/4.9.227/kdrv_sdmmc.ko")
DEFAULT_OURS_KO = os.path.join(REPO, "kmods/microcam-sdmmc/microcam_sdmmc.ko")

# Memory layout
IMAGE = 0x00100000
STUBS_SZ = 0x10000
HEAP, HEAP_SZ = 0x40000000, 0x08000000
DMA_VA, DMA_SZ = 0x50000000, 0x04000000
DMA_PA_BASE = 0x20000000
STACK, STACK_SZ = 0x7F000000, 0x00200000
IRQ_STACK_TOP = STACK + 0x00080000
MAIN_STACK_TOP = STACK + STACK_SZ - 0x1000
NESTED_STACK_TOP = STACK + 0x00140000  # a request the kernel sends from inside a host op
WORKER_STACK_TOP = STACK + 0x001C0000
RET = 0x7FF00000
RIU_BASE, RIU_SZ = 0xFD200000, 0x00100000
# The SD IPs' banks and their PLL banks (0x1402..0x141E): device registers, played by SimEnv's
# model on every access (write-1-to-clear events, reset handshakes, status the job sets)
MMIO_LO, MMIO_HI = 0xFD280000, 0xFD284000

ARGS = (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3)
SAVE_REGS = (
    UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3,
    UC_ARM_REG_R4, UC_ARM_REG_R5, UC_ARM_REG_R6, UC_ARM_REG_R7,
    UC_ARM_REG_R8, UC_ARM_REG_R9, UC_ARM_REG_R10, UC_ARM_REG_R11,
    UC_ARM_REG_R12, UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_CPSR,
)










# Linux MMC constants
MMC_RSP_PRESENT = 1 << 0
MMC_RSP_136 = 1 << 1
MMC_RSP_CRC = 1 << 2
MMC_RSP_BUSY = 1 << 3
MMC_RSP_OPCODE = 1 << 4
MMC_RSP_NONE = 0
MMC_RSP_R1 = MMC_RSP_PRESENT | MMC_RSP_CRC | MMC_RSP_OPCODE
MMC_RSP_R1B = MMC_RSP_R1 | MMC_RSP_BUSY
MMC_RSP_R2 = MMC_RSP_PRESENT | MMC_RSP_136 | MMC_RSP_CRC
MMC_RSP_R3 = MMC_RSP_PRESENT

MMC_DATA_WRITE = 1 << 8
MMC_DATA_READ = 1 << 9

MMC_POWER_OFF = 0
MMC_POWER_UP = 1
MMC_POWER_ON = 2

MMC_BUS_WIDTH_1 = 0
MMC_BUS_WIDTH_4 = 2
MMC_BUS_WIDTH_8 = 3

MMC_TIMING_LEGACY = 0
MMC_TIMING_MMC_HS = 1
MMC_TIMING_SD_HS = 2
MMC_TIMING_UHS_SDR12 = 3
MMC_TIMING_UHS_SDR25 = 4
MMC_TIMING_UHS_SDR50 = 5
MMC_TIMING_UHS_SDR104 = 6
MMC_TIMING_UHS_DDR50 = 7
MMC_TIMING_MMC_DDR52 = 8
MMC_TIMING_MMC_HS200 = 9

MMC_SIGNAL_VOLTAGE_330 = 0
MMC_SIGNAL_VOLTAGE_180 = 1

# Hardware RIU register addresses (VA)
IP_BASES = {
    0: (0xFD282600, 0xFD282800, 0xFD282A00, 0xFD283200, 0xFD283400, 0xFD283600),
    1: (0xFD282000, 0xFD282200, 0xFD282400, 0xFD283800, 0xFD283A00, 0xFD283C00),
    2: (0xFD280400, 0xFD280600, 0xFD280800, 0xFD283800, 0xFD283A00, 0xFD283C00),
}
IP_REG_OFFS = {
    "MIE_EVENT": 0x00,
    "MIE_INT_EN": 0x04,
    "DMA_ADDR_L": 0x0C,
    "DMA_ADDR_H": 0x10,
    "DMA_LEN_L": 0x14,
    "DMA_LEN_H": 0x18,
    "MIE_FUNC_CTL": 0x1C,
    "JOB_BL_CNT": 0x20,
    "BLK_SIZE": 0x24,
    "CMD_RSP_SIZE": 0x28,
    "SD_MODE": 0x2C,
    "SD_CTL": 0x30,
    "SD_STS": 0x34,
    "BOOT_MOD": 0x38,
    "DDR_MOD": 0x3C,
    "SDIO_MOD": 0x44,
    "RSP_SHIFT": 0x4C,
    "RX_SHIFT": 0x50,
    "TX_SHIFT": 0x54,
    "RX_FIFO_SIZE": 0x5C,
    "SDIO_DET_INTSRC": 0xFC,
    "FCIE_RST": 0xFC,
}
# The stock device tree's /soc/sdmmc values (the kernel's built-in tree)
BOARD_DT = {
    "slotnum": [2],
    "revcdz": [0],
    "slot-ip-orders": [0, 1, 2],
    "slot-pad-orders": [0, 0, 1],
    "slot-removable": [1, 1, 1],
    "slot-intcdzs": [1, 1, 1],
    "slot-fakecdzs": [0, 0, 0],
    "slot-en-pwr-high-valid": [0, 0, 0],
    "slot-sdio-use": [0, 0, 0],
    "slot-sdio-use-1bit": [0, 0, 0],
    "slot-sdio-dis-intr": [0, 0, 0],
    "slot-support-sd30": [1, 0, 0],
    "slot-max-clks": [200000000, 48000000, 48000000],
    "slot-cdzs-gpios": [0x19, 0x94, 0],
    "slot-pwr-gpios": [0x91, 0x92, 0],
    "slot-pwr-on-delay": [1, 1, 1],
    "slot-pwr-off-delay": [30, 30, 30],
    "slot-en-clk-phase": [0, 0, 0],
    "slot-tx-clk-phase": [0, 0, 0],
    "slot-rx-clk-phase": [0, 0, 0],
    "slot-clk-driving": [3, 0, 0],
    "slot-cmd-driving": [3, 0, 0],
    "slot-data-driving": [3, 0, 0],
}

DATA_IMPORTS = {
    "__stack_chk_guard": 4,
    "arm_delay_ops": 16,
    "arm_dma_ops": 64,
    "kmalloc_caches": 1024,
    "param_ops_uint": 16,
    "system_wq": 4,
    "system_percpu_wq": 4,
}

KMALLOC_SIZES = [0, 96, 192, 8, 16, 32, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768]


def s32(v):
    v &= 0xFFFFFFFF
    return v - (1 << 32) if v & 0x80000000 else v


def _thm_branch(at, to, link):
    off = to - (at + 4)
    s = (off >> 24) & 1
    j1 = (1 - ((off >> 23) & 1)) ^ s
    j2 = (1 - ((off >> 22) & 1)) ^ s
    hi = 0xF000 | (s << 10) | ((off >> 12) & 0x3FF)
    lo = (0xD000 if link else 0x9000) | (j1 << 13) | (j2 << 11) | ((off >> 1) & 0x7FF)
    return struct.pack("<HH", hi, lo)


def _thm_mov(word, v):
    hi, lo = struct.unpack("<HH", word)
    hi = (hi & 0xFBF0) | ((v >> 12) & 0xF) | (((v >> 11) & 1) << 10)
    lo = (lo & 0x8F00) | (((v >> 8) & 7) << 12) | (v & 0xFF)
    return struct.pack("<HH", hi, lo)


class ArmKo:
    """Thumb-2 .ko loader with dedicated heap cells for imported data symbols and callable stubs."""

    def __init__(self, path, handlers):
        self.h = handlers
        self.u = u = Uc(UC_ARCH_ARM, UC_MODE_THUMB)
        u.mem_map(HEAP, HEAP_SZ)
        u.mem_map(DMA_VA, DMA_SZ)
        u.mem_map(STACK, STACK_SZ)
        u.mem_map(RET, 0x1000)
        u.mem_map(RIU_BASE, MMIO_LO - RIU_BASE)
        u.mem_map(MMIO_HI, RIU_BASE + RIU_SZ - MMIO_HI)
        self.mmio_read = self.mmio_write = None
        u.mmio_map(MMIO_LO, MMIO_HI - MMIO_LO,
                   lambda uc, off, size, _: self.mmio_read(MMIO_LO + off, size), None,
                   lambda uc, off, size, value, _: self.mmio_write(MMIO_LO + off, size, value), None)
        self.hp = HEAP
        self.dma_hp = DMA_VA
        self.data_addrs = {}
        self.deferred_isr = None

        with open(path, "rb") as f:
            elf = ELFFile(f)
            base, at = {}, IMAGE
            for i, s in enumerate(elf.iter_sections()):
                if s["sh_flags"] & 2 and s["sh_size"]:
                    a = max(s["sh_addralign"], 4)
                    at = (at + a - 1) & ~(a - 1)
                    base[i] = at
                    at += s["sh_size"]
            self.stubs = STUBS = (at + 0xFFF) & ~0xFFF
            u.mem_map(IMAGE, STUBS - IMAGE)
            for i, a in base.items():
                s = elf.get_section(i)
                if s["sh_type"] != "SHT_NOBITS":
                    u.mem_write(a, s.data())

            symtab = elf.get_section_by_name(".symtab")
            self.syms, self.imports, addr = {}, {}, []
            self.next_stub = STUBS
            for sym in symtab.iter_symbols():
                sh = sym["st_shndx"]
                if sh == "SHN_UNDEF":
                    if not sym.name:
                        v = 0
                    elif sym.name in DATA_IMPORTS:
                        v = self.data_addrs.get(sym.name)
                        if v is None:
                            v = self.alloc(bytes(DATA_IMPORTS[sym.name]), align=8)
                            self.data_addrs[sym.name] = v
                            self.syms[sym.name] = v
                    else:
                        v = self.next_stub
                        self.next_stub += 4
                        self.imports[v] = sym.name
                elif isinstance(sh, int) and sh in base:
                    v = base[sh] + sym["st_value"]
                    if sym.name and sym["st_info"]["type"] in ("STT_FUNC", "STT_OBJECT"):
                        self.syms.setdefault(sym.name, v)
                else:
                    v = 0
                addr.append(v)

            for s in elf.iter_sections():
                if not isinstance(s, RelocationSection) or s["sh_info"] not in base:
                    continue
                tgt = base[s["sh_info"]]
                for r in s.iter_relocations():
                    p = tgt + r["r_offset"]
                    sv = addr[r["r_info_sym"]]
                    t = r["r_info_type"]
                    if t in (10, 30):  # R_ARM_THM_CALL, R_ARM_THM_JUMP24
                        u.mem_write(p, _thm_branch(p, sv & ~1, t == 10))
                    elif t in (2, 38):  # R_ARM_ABS32, R_ARM_TARGET1
                        a = struct.unpack("<I", u.mem_read(p, 4))[0]
                        u.mem_write(p, struct.pack("<I", (a + sv) & 0xFFFFFFFF))
                    elif t in (47, 48):  # R_ARM_THM_MOVW_ABS_NC, R_ARM_THM_MOVT_ABS
                        w = bytes(u.mem_read(p, 4))
                        hi, lo = struct.unpack("<HH", w)
                        add = (
                            ((hi & 0xF) << 12)
                            | (((hi >> 10) & 1) << 11)
                            | (((lo >> 12) & 7) << 8)
                            | (lo & 0xFF)
                        )
                        if add & 0x8000:
                            add -= 0x10000
                        v = (sv + add) & 0xFFFFFFFF
                        u.mem_write(p, _thm_mov(w, v & 0xFFFF if t == 47 else v >> 16))

        u.mem_map(STUBS, STUBS_SZ)
        u.mem_write(STUBS, b"\x70\x47\x00\xbf" * (STUBS_SZ // 4))  # bx lr; nop
        u.reg_write(UC_ARM_REG_C1_C0_2, u.reg_read(UC_ARM_REG_C1_C0_2) | (0xF << 20))
        u.reg_write(UC_ARM_REG_FPEXC, 0x40000000)
        # The kernel calls probe and remove in process context with local IRQs enabled.
        u.reg_write(UC_ARM_REG_CPSR, u.reg_read(UC_ARM_REG_CPSR) & ~0x80)
        self.stop = None
        u.hook_add(UC_HOOK_CODE, self._import, begin=STUBS, end=STUBS + STUBS_SZ - 1)

    def make_stub(self, name, fn):
        addr = self.next_stub
        self.next_stub += 4
        self.imports[addr] = name
        self.h[name] = fn
        return addr | 1

    def _import(self, u, a, size, _):
        name = self.imports.get(a & ~3)
        fn = self.h.get(name)
        if fn is None:
            self.stop = f"unhandled import {name}"
            u.emu_stop()
            return
        r = fn(self, [u.reg_read(x) for x in ARGS])
        if self.deferred_isr is not None:
            u.emu_stop()
            return
        if isinstance(r, tuple):
            for reg, v in zip(ARGS, r):
                u.reg_write(reg, v & 0xFFFFFFFF)
        elif r is not None:
            u.reg_write(UC_ARM_REG_R0, r & 0xFFFFFFFF)

    def alloc(self, data, align=8):
        a = (self.hp + align - 1) & ~(align - 1)
        self.u.mem_write(a, bytes(data))
        self.hp = a + max(len(data), 1)
        return a

    def alloc_dma(self, size, align=4096):
        va = (self.dma_hp + align - 1) & ~(align - 1)
        self.u.mem_write(va, bytes(size))
        self.dma_hp = va + max(size, align)
        pa = DMA_PA_BASE + (va - DMA_VA)
        return va, pa

    def read(self, a, n):
        return bytes(self.u.mem_read(a, n))

    def write(self, a, data):
        self.u.mem_write(a, bytes(data))

    def u8(self, a):
        return self.read(a, 1)[0]

    def u16(self, a):
        return struct.unpack("<H", self.read(a, 2))[0]

    def u32(self, a):
        return struct.unpack("<I", self.read(a, 4))[0]

    def w32(self, a, v):
        self.write(a, struct.pack("<I", v & 0xFFFFFFFF))

    def w16(self, a, v):
        self.write(a, struct.pack("<H", v & 0xFFFF))

    def stack_arg(self, i):
        sp = self.u.reg_read(UC_ARM_REG_SP)
        return self.u32(sp + 4 * i)

    def cstr(self, a, n=4096):
        if a == 0:
            return b""
        b = self.read(a, n)
        return b[: b.index(0)] if 0 in b else b

    def _run_addr(self, fn_addr, args, stack_top, limit=50_000_000, label="fn"):
        u = self.u
        extra = args[4:]
        sp = (stack_top - 4 * len(extra)) & ~7
        for i, v in enumerate(extra):
            u.mem_write(sp + 4 * i, struct.pack("<I", v & 0xFFFFFFFF))
        for reg, v in zip(ARGS, args[:4]):
            u.reg_write(reg, v & 0xFFFFFFFF)
        u.reg_write(UC_ARM_REG_SP, sp)
        u.reg_write(UC_ARM_REG_LR, RET | 1)
        pc = fn_addr & ~1
        self.stop = None
        while True:
            try:
                u.emu_start(pc | 1, RET, count=limit)
            except UcError as e:
                raise RuntimeError(f"{label}: {e} at pc={u.reg_read(UC_ARM_REG_PC):#x} lr={u.reg_read(UC_ARM_REG_LR):#x}")
            if self.deferred_isr is not None:
                cb, cb_args, resume_ret = self.deferred_isr
                self.deferred_isr = None
                saved = [u.reg_read(r) for r in SAVE_REGS]
                ret_pc = u.reg_read(UC_ARM_REG_LR) & ~1
                got = cb(cb_args)
                for r, val in zip(SAVE_REGS, saved):
                    u.reg_write(r, val)
                u.reg_write(UC_ARM_REG_R0, (resume_ret if got is None else got) & 0xFFFFFFFF)
                pc = ret_pc
                continue
            break
        if (u.reg_read(UC_ARM_REG_PC) & ~1) != RET:
            raise RuntimeError(f"{label}: stopped at {u.reg_read(UC_ARM_REG_PC):#x}: {self.stop}")
        return u.reg_read(UC_ARM_REG_R0)

    def call_addr(self, fn_addr, args=(), label="fn", stack=MAIN_STACK_TOP):
        return self._run_addr(fn_addr, list(args), stack, label=label)

    def call_irq(self, fn_addr, args=(), label="irq"):
        return self._run_addr(fn_addr, list(args), IRQ_STACK_TOP, label=label)

    def call(self, name, args=()):
        return self.call_addr(self.syms[name], args, label=name)


class SimEnv:
    """Simulated Linux 4.9.227 + SigmaStar Mercury6 RIU/GPIO/padmux/MMC environment."""

    def __init__(self, ko_path, dt_props=None, padmux_active=1, ours=False):
        self.ours = ours
        self.L = klayout.load(ko_path, "sdmmc")
        self.dt = dict(BOARD_DT)
        if dt_props:
            self.dt.update(dt_props)
        self.padmux_active = padmux_active
        self.padmux_modes = {  # board.dts, padmux schematic
            0x20000: (145, 0),
            0x20001: (25, 0x7C),
            0x20002: (28, 0x7A),
            0x20003: (29, 0x7A),
            0x20004: (27, 0x7A),
            0x20005: (26, 0x7A),
            0x20006: (31, 0x7A),
            0x20007: (30, 0x7A),
            0x20100: (146, 0),
            0x20101: (148, 0x82),
            0x20102: (151, 0x7D),
            0x20103: (152, 0x7D),
            0x20104: (150, 0x7D),
            0x20105: (149, 0x7D),
            0x20106: (154, 0x7D),
            0x20107: (153, 0x7D),
        }
        self.gpio_in = {0x19: 0, 0x94: 1, 85: 0, 90: 1}  # 0 = card present (low active)
        self.gpio_seq = {}  # pin -> list of values to pop on MDrv_GPIO_Pad_Read
        self.irq_fail = set()
        self.dma_map_fail_idx = None
        self.dma_map_count = 0

        # Hardware simulation controls
        self.hw_rsp_bytes = bytes([0x00, 0x00, 0x09, 0x00, 0x00])  # default R1 response in CIFC
        self.hw_sd_sts = 0x0000
        self.hw_busy_d0_low = False
        self.hw_job_event = None  # a forced completion event; None: the job's own (CMD_END, DMA_END)
        self.hw_job_timeout = False
        self.hw_abort_on_wait = False
        self.hw_vdd_timeout = False
        self.hw_tuning_pass_mask = 0x3FFFF  # bitmask of passing phases
        self.hw_tuning_seen_phases = []
        self.tuning_kind = None  # "SDR" / "DDR" while a tuning case runs
        self.hw_rst_delay_reads = 0
        self.hw_rst_counter = {}

        # Captured kernel registrations & logs
        self.pdrv = None
        self.mmc_hosts = []
        self.irqs = {}  # irq -> dict(handler, dev_id, flags, name)
        self.irq_chips = {}  # irq -> irq_data_addr
        self.tasklets = {}  # addr -> (func, data)
        self.hotplug_pending = {}
        self.hotplug_sleeps = []
        self.in_worker = False
        self.sysfs_groups = []  # list of dict(name -> {mode, show, store})
        self.adma_bufs = []  # list of (va, pa, size)
        self.events = []  # ordered trace of kernel/GPIO/padmux/trigger events
        self.riu = {}  # addr -> u16 (live hardware state)
        self.riu_written = set()
        self.active_ip = 0
        self.pending_job_ip = None

        handlers = self._make_handlers()
        self.ko = ArmKo(ko_path, handlers)
        self._init_data_tables()
        self._install_riu_hooks()
        self.v73 = self.L["RELEASE"] != "4.9.227"
        self.miu_drained = False
        self.miu = DMA_PA_BASE if self.v73 else 0	# 7.3: dma-ranges make a DMA handle the MIU address
        for k, v in sdmmc_pads.stock_regs().items():
            self.riu[k] = v
            if RIU_BASE <= k < MMIO_LO:
                self.ko.w16(k, v)
        self.pads_before = sdmmc_pads.stock_regs()
        self.pad_run = None
        self.pad_states, self.pad_lines = {}, {}
        if self.v73:
            self.pads = sdmmc_pads.OurPads(self.riu, self._pad_write, self.dt)
        else:
            self.pads = sdmmc_pads.StockPads(self.riu, self._pad_write)

    def _init_data_tables(self):
        ko = self.ko
        if "__stack_chk_guard" in ko.data_addrs:
            ko.w32(ko.data_addrs["__stack_chk_guard"], 0xDEADBEEF)
        for wq in ("system_wq", "system_percpu_wq"):
            if wq in ko.data_addrs:
                ko.w32(ko.data_addrs[wq], 1)
        if "kmalloc_caches" in ko.data_addrs:
            base = ko.data_addrs["kmalloc_caches"]
            for i, sz in enumerate(KMALLOC_SIZES):
                ko.w32(base + 4 * i, 0x10000000 + sz)
        if "arm_delay_ops" in ko.data_addrs:
            # Pure native Thumb bx lr (zero Python callback overhead in udelay busy-wait loops)
            nop_fn = RET + 0x100
            ko.write(nop_fn, b"\x70\x47\x00\xbf")
            base = ko.data_addrs["arm_delay_ops"]
            ko.w32(base + 0, nop_fn | 1)
            ko.w32(base + 4, nop_fn | 1)
            ko.w32(base + 8, nop_fn | 1)
        if "arm_dma_ops" in ko.data_addrs:
            base = ko.data_addrs["arm_dma_ops"]
            ko.w32(base + 0, ko.make_stub("dma_ops.alloc", self._dma_alloc))
            ko.w32(base + 4, ko.make_stub("dma_ops.free", self._dma_free))
            ko.w32(base + 16, ko.make_stub("dma_ops.map_page", self._dma_map_page))
            ko.w32(base + 20, ko.make_stub("dma_ops.unmap_page", self._dma_unmap_page))
            ko.w32(base + 56, ko.make_stub("dma_ops.mapping_error", self._dma_mapping_error))

    def _install_riu_hooks(self):
        u = self.ko.u
        u.hook_add(UC_HOOK_MEM_WRITE, self._ram_write, begin=RIU_BASE, end=MMIO_LO - 1)
        u.hook_add(UC_HOOK_MEM_WRITE, self._ram_write, begin=MMIO_HI, end=RIU_BASE + RIU_SZ - 1)
        self.ko.mmio_read = self._mmio_read
        self.ko.mmio_write = self._mmio_write
        self.sd_err = {0: 0, 1: 0, 2: 0}
        self.pending_ev = {0: 0, 1: 0, 2: 0}

    def _ram_write(self, u, access, addr, size, value, _):
        a = addr & ~1
        old = self.riu.get(a, 0)
        if size == 1:
            v = (old & ~(0xFF << (8 * (addr & 1)))) | ((value & 0xFF) << (8 * (addr & 1)))
        else:
            v = value & 0xFFFF
        self.riu[a] = v
        self.riu_written.add(a)

    def _mmio_read(self, addr, size):
        key, byte = addr & ~3, addr & 3
        ip, bi, off = self._ip_of_reg(key)
        if ip is not None and bi == 0 and off in (0x34, 0xFC):
            self._riu_read(None, None, key, 2, 0, None)
        v = self.riu.get(key, 0)
        if size == 1:
            return (v >> 8) & 0xFF if byte == 1 else (v & 0xFF if byte == 0 else 0)
        return v

    def _mmio_write(self, addr, size, value):
        key, byte = addr & ~3, addr & 3
        if byte >= 2:
            return
        old = self.riu.get(key, 0)
        if size == 1:
            v = (old & ~(0xFF << (8 * byte))) | ((value & 0xFF) << (8 * byte))
        else:
            v = value & 0xFFFF
        self._riu_write(None, None, key, 2, v, None)

    def _ip_of_reg(self, addr):
        for ip, banks in IP_BASES.items():
            for bi, b in enumerate(banks):
                if b <= addr < b + 0x200:
                    return ip, bi, addr - b
        return None, None, None

    def _snapshot_ip(self, ip):
        b0, b1, b2, p0, _, _ = IP_BASES[ip]
        snap = {}
        for name, off in IP_REG_OFFS.items():
            if name == "SDIO_DET_INTSRC":
                continue
            snap[name] = self.riu.get(b0 + off, 0)
        # CIFC bytes (b0 + 0x80..0xA0, 16-bit per 4-byte slot)
        cifc = bytearray()
        for w in range(9):
            v = self.riu.get(b0 + 0x80 + w * 4, 0)
            cifc.append(v & 0xFF)
            cifc.append((v >> 8) & 0xFF)
        snap["CIFC"] = bytes(cifc[:18]).hex()
        snap["CLKGEN"] = self.riu.get(0xFD20710C if ip == 0 else 0xFD207114, 0)
        if ip == 0:
            snap["CLKGEN_UHS"] = self.riu.get(0xFD207110, 0)
        snap["PLL_1A"] = self.riu.get(0xFD283268, 0)
        snap["PLL_6F"] = self.riu.get(p0 + 0x1BC, 0)
        # the bus timing set every command loads into its PLL bank
        for r in (0x03, 0x1A, 0x1C, 0x68, 0x69, 0x6A, 0x6B, 0x6C, 0x6D, 0x70, 0x71, 0x73, 0x74):
            snap[f"PLL_{r:02X}"] = self.riu.get(p0 + 4 * r, 0)
        snap["PHASE_0C"] = self.riu.get(0xFD207230, 0)
        snap["PHASE_0D"] = self.riu.get(0xFD207234, 0)
        # ADMA descriptors if ADMA enabled in SD_CTL (bit 5)
        if snap["SD_CTL"] & 0x20:
            dma_pa = (snap["DMA_ADDR_L"] | (snap["DMA_ADDR_H"] << 16)) + DMA_PA_BASE
            for va, pa, sz in self.adma_bufs:
                if pa <= dma_pa < pa + sz:
                    # Capture first 64 bytes (up to 4 descriptors) of ADMA table
                    raw = self.ko.read(va + (dma_pa - pa), 64)
                    snap["ADMA"] = raw.hex()
                    break
        return snap

    def _write_cifc_rsp(self, ip, rsp_bytes):
        b0 = IP_BASES[ip][0]
        padded = rsp_bytes + bytes(max(0, 18 - len(rsp_bytes)))
        for w in range(9):
            v = padded[2 * w] | (padded[2 * w + 1] << 8)
            addr = b0 + 0x80 + w * 4
            self.riu[addr] = v

    def raise_event(self, ip, ev):
        """The controller's MIE event: at once when its interrupt is masked, else held for the
        interrupt the next wait lets in. A job that times out raises nothing."""
        if self.hw_job_timeout or not ev:
            return
        b0 = IP_BASES[ip][0]
        if self.riu.get(b0 + 0x04, 0) & ev:
            self.pending_ev[ip] |= ev
        else:
            self.riu[b0 + 0x00] = self.riu.get(b0 + 0x00, 0) | ev

    def _riu_read(self, u, access, addr, size, value, _):
        ip, bi, off = self._ip_of_reg(addr)
        if ip is not None and bi == 0 and off == 0xFC:  # FCIE_RST
            cnt = self.hw_rst_counter.get(ip, 0)
            if cnt > 0:
                self.hw_rst_counter[ip] = cnt - 1
                if cnt - 1 == 0:
                    cur = self.riu.get(addr, 0)
                    v = (cur & ~0xE) | (0xE if (cur & 1) == 0 else 0)
                    self.riu[addr] = v
        elif ip is not None and bi == 0 and off == 0x34:  # SD_STS: the job's error bits (W1C) + D0
            v = (self.hw_sd_sts & ~0x013F & 0xFFFF) | self.sd_err[ip]
            if not self.hw_busy_d0_low:
                v |= 0x0100  # D0 high (ready)
            self.riu[addr] = v

    def _riu_write(self, u, access, addr, size, value, _):
        prev = self.riu.get(addr, 0)
        v = value & 0xFFFF
        self.riu[addr] = v
        self.riu_written.add(addr)
        ip, bi, off = self._ip_of_reg(addr)

        if ip is not None and bi == 0:
            b0 = IP_BASES[ip][0]
            if off == 0xFC:  # FCIE_RST
                if (v & 1) == 0:
                    self.events.append(("TRIG_RST", ip, "assert"))
                    if self.hw_rst_delay_reads > 0:
                        self.hw_rst_counter[ip] = self.hw_rst_delay_reads
                        res = v & ~0xE
                    else:
                        res = (v & ~0xE) | 0xE
                else:
                    self.events.append(("TRIG_RST", ip, "release"))
                    res = v & ~0xE
                self.riu[addr] = res
            elif off == 0x00:  # MIE_EVENT: writing 1 bits clears them
                self.riu[addr] = prev & ~v
            elif off == 0x34:  # SD_STS: error bits 5:0 write-1-to-clear
                self.sd_err[ip] &= ~v & 0x3F
                self.riu[addr] = prev
            elif off == 0x30:  # SD_CTL
                if v & 0x40:  # JOB_START
                    self.active_ip = ip
                    self.pending_job_ip = ip
                    if self.miu_drained and self._mapped_since_drain():
                        self.events.append(("Chip_Flush_MIU_Pipe",))
                    self.miu_drained = False
                    self.events.append(("TRIG_JOB_START", ip, self._snapshot_ip(ip)))
                    self.sd_err[ip] = self.hw_sd_sts & 0x3F
                    if self.tuning_kind and self.riu.get(b0 + 0x00, 0) == 0:
                        ph = self.tuning_phase(ip)
                        self.hw_tuning_seen_phases.append(ph)
                        if not (self.hw_tuning_pass_mask >> ph) & 1:
                            self.sd_err[ip] = 0x01  # read CRC: this phase fails
                    # Prepare response in CIFC and SD_STS
                    self._write_cifc_rsp(ip, self.hw_rsp_bytes)
                    # Determine completion event bits
                    if self.hw_job_event is not None:
                        ev = self.hw_job_event
                    else:  # CMD_END for a command (CMD_EN), DMA_END for data (DTRX_EN)
                        ev = (0x0002 if v & 0x04 else 0) | (0x0001 if v & 0x08 else 0)
                    self.raise_event(ip, ev)
                    self.riu[addr] = v & ~0x40  # JOB_START clears itself
                elif v & 0x100 and not prev & 0x100:  # BUSY_DET on: BUSY_END once D0 is high
                    self.active_ip = ip
                    self.pending_job_ip = ip
                    self.events.append(("TRIG_BUSY_DET", ip, self._snapshot_ip(ip)))
                    if not self.hw_busy_d0_low:
                        self.raise_event(ip, 0x0010)
        elif ip is not None and bi == 3:
            p0 = IP_BASES[ip][3]
            if off == 0x1BC:  # PLL reg 0x6F
                self.events.append(("TRIG_PLL_RST", ip, v & 0x3))
            elif off == 0xDC:  # PLL_PAD_VDD_CTL (reg 0x37): BIT(5) init pulse, BIT(4)|BIT(2) 1.8V/3.3V
                if (v & 0x34) != (prev & 0x34):
                    self.events.append(("TRIG_VDD_CTL", ip, v & 0x34))
                sts_addr = p0 + 0x40  # reg 0x10
                if self.hw_vdd_timeout:
                    sts = 0x0000
                elif (v & 0x14) == 0x14:  # 1.8V
                    sts = 0x2000  # BIT(13)
                else:  # 3.3V
                    sts = 0x1000  # BIT(12)
                self.riu[sts_addr] = sts

    # ---- Kernel / subsystem handlers ----

    def _dma_alloc(self, m, a):
        size, dma_handle = a[1], a[2]
        va, pa = m.alloc_dma(size)
        m.w32(dma_handle, pa)
        self.adma_bufs.append((va, pa, size))
        self.events.append(("dma_alloc", size))
        return va

    def _dma_free(self, m, a):
        _, size, va, pa = a
        self.adma_bufs.remove((va, pa, size))
        self.events.append(("dma_free", size))
        return 0

    def _dma_map_page(self, m, a):
        page, offset, size, direction = a[1], a[2], a[3], m.stack_arg(0)
        idx = self.dma_map_count
        self.dma_map_count += 1
        if self.dma_map_fail_idx is not None and idx == self.dma_map_fail_idx:
            self.events.append(("dma_map_page_fail", offset, size, direction))
            return 0xFFFFFFFF
        pa = DMA_PA_BASE + ((page - DMA_VA) & 0x0FFFFFFF) + offset
        self.events.append(("dma_map_page", pa, size, direction))
        return pa

    def _dma_unmap_page(self, m, a):
        dma_addr, size, direction = a[1], a[2], a[3]
        self.events.append(("dma_unmap_page", dma_addr, size, direction))
        return 0

    def _dma_mapping_error(self, m, a):
        return 1 if a[1] == 0xFFFFFFFF else 0

    def _pad_write(self, k, old, new):
        self.pad_run.setdefault(k, old)
        self.riu[k] = new
        self.riu_written.add(k)
        if RIU_BASE <= k < MMIO_LO:
            self.ko.w16(k, new)

    def _pad_op(self, fn):
        """One pad operation; consecutive ones are one event: the pad registers they changed, with their values."""
        going_on = bool(self.events) and self.events[-1][0] == "pads"
        if not going_on:
            self.pad_run = {}
        r = fn()
        changed = tuple((f"{k:#010x}", self.riu[k]) for k, o in sorted(self.pad_run.items()) if self.riu[k] != o)
        if going_on:
            self.events.pop()
        if changed:
            self.events.append(("pads", changed))
        return r

    def _gpio(self, name):
        return lambda m, a: self._pad_op(lambda: self.pads.call("MDrv_GPIO_" + name, a[:2]))

    def _input(self, line):
        seq = self.gpio_seq.get(line)
        if seq:
            self.gpio_in[line] = seq.pop(0)
        return self.gpio_in.get(line, 1)

    def _h_gpio_read(self, m, a):
        return self.pads.read_input(self._input(a[0]), lambda: self.pads.call("MDrv_GPIO_Pad_Read", a[:1]))

    def _h_lookup_state(self, m, a):
        st = self.pads.lookup(m.cstr(a[1]).decode())
        if st is None:
            return -errno.ENODEV
        tok = m.alloc(bytes(4))
        self.pad_states[tok] = st
        return tok

    def _h_gpiod_get(self, m, a):
        r, line = self._pad_op(lambda: self.pads.get_line(m.cstr(a[1]).decode(), a[2], a[3]))
        if r:
            return r
        tok = m.alloc(bytes(4))
        self.pad_lines[tok] = line
        return tok

    # 7.3's DMA API by its dma_addr_t: 64 bits (LPAE) are returned in r0:r1, passed in r2:r3 or in an aligned
    # pair of stack words, stored in two words

    def _h_dma_alloc_attrs(self, m, a):
        va = self._dma_alloc(m, a)
        m.w32(a[2], m.u32(a[2]) - self.miu)
        if self.L['SZ_DMA_ADDR'] == 8:
            m.w32(a[2] + 4, 0)
        return va

    def _h_dma_map_page_attrs(self, m, a):
        pa = self._dma_map_page(m, a)
        pa = pa if pa == 0xFFFFFFFF else pa - self.miu	# 7.3: DMA_MAPPING_ERROR is ~0
        return (pa, 0xFFFFFFFF if pa == 0xFFFFFFFF else 0) if self.L['SZ_DMA_ADDR'] == 8 else pa

    def _h_dma_free_attrs(self, m, a):	# (dev, size, cpu_addr, handle, attrs)
        handle = m.stack_arg(0) if self.L['SZ_DMA_ADDR'] == 8 else a[3]
        return self._dma_free(m, [a[0], a[1], a[2], handle + self.miu])

    def _h_dma_unmap_page_attrs(self, m, a):	# (dev, handle, size, dir, attrs)
        if self.L['SZ_DMA_ADDR'] == 8:
            a = [a[0], a[2], m.stack_arg(0), m.stack_arg(1)]
        return self._dma_unmap_page(m, [a[0], a[1] + self.miu, a[2], a[3]])

    def _make_handlers(self):
        return {
            "__platform_driver_register": self._h_pdrv_reg,
            "platform_driver_unregister": self._h_pdrv_unreg,
            "of_property_read_variable_u32_array": self._h_of_prop_u32,
            "of_irq_get_byname": self._h_of_irq_byname,
            "of_clk_get": self._h_of_clk_get,
            "clk_prepare": lambda m, a: (self.events.append(("clk_prepare", a[0])), 0)[1],
            "clk_enable": lambda m, a: (self.events.append(("clk_enable", a[0])), 0)[1],
            "clk_disable": lambda m, a: (self.events.append(("clk_disable", a[0])), 0)[1],
            "clk_unprepare": lambda m, a: (self.events.append(("clk_unprepare", a[0])), 0)[1],
            "clk_put": lambda m, a: (self.events.append(("clk_put", a[0])), 0)[1],
            "mdrv_padmux_active": lambda m, a: self.padmux_active,
            "mdrv_padmux_getpad": lambda m, a: self.padmux_modes.get(a[0], (0xFF, 0))[0],
            "mdrv_padmux_getmode": lambda m, a: self.padmux_modes.get(a[0], (0xFF, 0))[1],
            **{"MDrv_GPIO_" + n: self._gpio(n) for n in (
                "PadVal_Set", "PadGroupMode_Set", "Pad_Set", "Pad_Odn", "Set_High", "Set_Low", "Pull_Up", "Pull_Down",
                "Drv_Set")},
            "MDrv_GPIO_Pad_Read": self._h_gpio_read,
            "devm_pinctrl_get": lambda m, a: 0x5EED0000,
            "pinctrl_lookup_state": self._h_lookup_state,
            "pinctrl_select_state": lambda m, a: self._pad_op(lambda: self.pads.select(self.pad_states[a[1]])),
            "devm_gpiod_get_index": self._h_gpiod_get,
            "gpiod_direction_output": lambda m, a: self._pad_op(
                lambda: self.pads.direction_output(self.pad_lines[a[0]], a[1])),
            "gpiod_get_raw_value": lambda m, a: self.pads.get_raw(
                self.pad_lines[a[0]], self._input(self.pad_lines[a[0]][0])),
            "dma_alloc_attrs": self._h_dma_alloc_attrs,
            "dma_free_attrs": self._h_dma_free_attrs,
            "dma_map_page_attrs": self._h_dma_map_page_attrs,
            "dma_unmap_page_attrs": self._h_dma_unmap_page_attrs,
            "device_set_wakeup_capable": lambda m, a: 0,
            "device_wakeup_enable": lambda m, a: (self.events.append(("device_init_wakeup", 1)), 0)[1],
            "device_wakeup_disable": lambda m, a: (self.events.append(("device_init_wakeup", 0)), 0)[1],
            "__kmalloc_cache_noprof": lambda m, a: m.alloc(bytes(max(a[2], 64)), align=8),
            "mutex_init_generic": lambda m, a: 0,
            "usleep_range_state": self._h_usleep_range,
            "_printk": lambda m, a: 0,
            "dev_err_probe": lambda m, a: a[1],
            # 7.3: the heavy barrier is the platform's MIU drain (soc_mb, mach-mstar), and every writew runs it
            # before its store; the job start's write sees the pipe drained, as the stock's explicit flush leaves it
            "arm_heavy_mb": lambda m, a: (setattr(self, "miu_drained", self.v73), 0)[1],
            "Chip_Flush_MIU_Pipe": lambda m, a: (self.events.append(("Chip_Flush_MIU_Pipe",)), 0)[1],
            "device_init_wakeup": lambda m, a: (self.events.append(("device_init_wakeup", a[1])), 0)[1],
            "dma_alloc_from_coherent": lambda m, a: 0,
            "dma_release_from_coherent": lambda m, a: 0,
            "page_address": lambda m, a: a[0],
            "kmem_cache_alloc": self._h_kmem_cache_alloc,
            "kfree": lambda m, a: (self.events.append(("kfree",)), 0)[1],
            "mmc_alloc_host": self._h_mmc_alloc_host,
            "mmc_add_host": self._h_mmc_add_host,
            "mmc_remove_host": lambda m, a: (self.events.append(("mmc_remove_host", self._mmc_idx(a[0]))), 0)[1],
            "mmc_free_host": lambda m, a: (self.events.append(("mmc_free_host", self._mmc_idx(a[0]))), 0)[1],
            "mmc_request_done": self._h_mmc_request_done,
            "mmc_detect_change": lambda m, a: (self.events.append(("mmc_detect_change", self._mmc_idx(a[0]), a[1])), 0)[1],
            "__mmc_claim_host": lambda m, a: (self.events.append(("mmc_claim_host", self._mmc_idx(a[0]))), 0)[1],
            "mmc_release_host": lambda m, a: (self.events.append(("mmc_release_host", self._mmc_idx(a[0]))), 0)[1],
            "mmc_hw_reset": lambda m, a: (self.events.append(("mmc_hw_reset", self._mmc_idx(a[0]))), 0)[1],
            "mmc_send_tuning": self._h_mmc_send_tuning,
            "request_threaded_irq": self._h_request_irq,
            "free_irq": self._h_free_irq,
            "enable_irq": lambda m, a: (self.events.append(("enable_irq", a[0])), 0)[1],
            "disable_irq_nosync": lambda m, a: (self.events.append(("disable_irq_nosync", a[0])), 0)[1],
            "disable_irq": lambda m, a: (self.events.append(("disable_irq", a[0])), 0)[1],
            "irq_get_irq_data": self._h_irq_get_data,
            "irq_set_irq_type": lambda m, a: (self.events.append(("irq_set_irq_type", a[0], a[1])), 0)[1],
            "irq_dispose_mapping": lambda m, a: (self.events.append(("irq_dispose_mapping", a[0])), 0)[1],
            "tasklet_init": self._h_tasklet_init,
            "tasklet_kill": self._h_cancel_hotplug,
            "__tasklet_schedule": lambda m, a: self._queue_hotplug(a[0], self.tasklets[a[0]]),
            "queue_work_on": self._h_queue_work,
            "cancel_work_sync": self._h_cancel_hotplug,
            "sysfs_create_group": self._h_sysfs_create_group,
            "sysfs_remove_group": lambda m, a: (self.events.append(("sysfs_remove_group",)), 0)[1],
            "__mutex_init": lambda m, a: 0,
            "mutex_lock": lambda m, a: 0,
            "mutex_unlock": lambda m, a: 0,
            "__raw_spin_lock_init": lambda m, a: 0,
            "__init_waitqueue_head": lambda m, a: 0,
            "init_wait_entry": lambda m, a: 0,
            "prepare_to_wait_event": lambda m, a: 0,
            "finish_wait": lambda m, a: 0,
            "__wake_up": lambda m, a: (self.events.append(("wake_up",)), 0)[1],
            "wake_up_process": lambda m, a: (self.events.append(("wake_up_process", a[0])), 1)[1],
            "schedule_timeout": self._h_schedule_timeout,
            "__msecs_to_jiffies": lambda m, a: max(1, (a[0] + 9) // 10),
            "msleep": lambda m, a: 0,
            "usleep_range": self._h_usleep_range,
            "_test_and_set_bit": self._h_test_and_set_bit,
            "warn_slowpath_null": lambda m, a: (self.events.append(("warn_slowpath_null",)), 0)[1],
            "printk": lambda m, a: 0,
            "__stack_chk_fail": self._h_stack_chk_fail,
            "__aeabi_uidiv": lambda m, a: a[0] // a[1] if a[1] else 0,
            "memset": self._h_memset,
            "memcpy": self._h_memcpy,
            "strcmp": self._h_strcmp,
            "strcpy": self._h_strcpy,
            "sprintf": self._h_sprintf,
            "snprintf": self._h_snprintf,
            "scnprintf": lambda m, a: self._h_snprintf(m, a, clip=True),
            "sg_next": lambda m, a: 0 if m.u32(a[0] + self.L['SG_PAGE_LINK']) & 2 else a[0] + self.L['SZ_SG'],
            "__aeabi_uidivmod": lambda m, a: (a[0] // a[1], a[0] % a[1]) if a[1] else (0, 0),
            "sscanf": self._h_sscanf,
            "kstrtoint": self._h_kstrtoint,
            "_kstrtoul": self._h_kstrtoul,
        }

    def _h_stack_chk_fail(self, m, a):
        m.stop = "STACK_CHK_FAIL"
        m.u.emu_stop()
        return 0

    def _h_pdrv_reg(self, m, a):
        self.pdrv = a[0]
        return 0

    def _h_pdrv_unreg(self, m, a):
        self.events.append(("platform_driver_unregister",))
        return 0

    def _h_of_prop_u32(self, m, a):
        name = m.cstr(a[1]).decode("latin1")
        out_ptr, sz_min = a[2], a[3]
        sz_max = m.stack_arg(0)
        vals = self.dt.get(name)
        if vals is None:
            return (-22) & 0xFFFFFFFF  # -EINVAL
        if len(vals) < sz_min:
            return (-75) & 0xFFFFFFFF  # -EOVERFLOW
        n = min(len(vals), sz_max if sz_max else sz_min)
        for i in range(n):
            m.w32(out_ptr + 4 * i, vals[i])
        return n

    def _h_of_irq_byname(self, m, a):
        name = m.cstr(a[1]).decode("latin1")
        mapping = {
            "mie0_irq": 100,
            "mie1_irq": 101,
            "mie2_irq": 102,
            "cdz_slot0_irq": 200,
            "cdz_slot1_irq": 201,
            "cdz_slot2_irq": 202,
        }
        return mapping.get(name, (-22) & 0xFFFFFFFF)

    def _h_of_clk_get(self, m, a):
        idx = a[1]
        return 0xC100 + idx

    def _h_kmem_cache_alloc(self, m, a):
        cache = a[0]
        sz = (cache - 0x10000000) if cache >= 0x10000000 else 256
        return m.alloc(bytes(max(sz, 64)), align=8)

    def _h_mmc_alloc_host(self, m, a):
        extra = a[0]
        addr = m.alloc(bytes(self.L['SZ_MMC_HOST'] + extra), align=8)
        self.mmc_hosts.append(addr)
        return addr

    def _mmc_idx(self, addr):
        """The host's index, by the host or (7.3's mmc_hw_reset) by its card."""
        for i, h in enumerate(self.mmc_hosts):
            if addr in (h, self.ko.u32(h + self.L["MMC_CARD"]) or None):
                return i
        return -1

    def _h_mmc_add_host(self, m, a):
        self.events.append(("mmc_add_host", self._mmc_idx(a[0])))
        return 0

    def _h_mmc_request_done(self, m, a):
        self.events.append(("mmc_request_done", self._mmc_idx(a[0])))
        return 0

    def tuning_phase(self, ip):
        """The phase the PLL bank holds at the job's start: SDR skew 0x03 bits 15:12 (+9 with SKEW_SUM
        bit 11), DDR DQS_SUM 0x6C = (phase + 1) & 7."""
        p0 = IP_BASES[ip][3]
        if self.tuning_kind == "DDR":
            return (self.riu.get(p0 + 0x6C * 4, 0) - 1) & 7
        skew = (self.riu.get(p0 + 0x03 * 4, 0) >> 12) & 0xF
        return skew + (9 if self.riu.get(p0 + 0x69 * 4, 0) & 0x0800 else 0)

    def _h_mmc_send_tuning(self, m, a):
        """4.9.227 mmc_send_tuning: CMD19 (CMD21 for HS200) with one 64-byte block read through the
        host's request; its answer is the command's error, else the data's."""
        h, opcode = a[0], a[1]
        idx = self._mmc_idx(h)

        def _send(_):
            r = self.request(idx, opcode, 0, MMC_RSP_R1,
                             data_spec={"blksz": 64, "blocks": 1, "flags": MMC_DATA_READ, "sg_lens": [64]},
                             stack=NESTED_STACK_TOP)
            self.events.append(("mmc_send_tuning", opcode, r["cmd_error"], r.get("data_error")))
            return r["cmd_error"] or r.get("data_error", 0)
        m.deferred_isr = (_send, None, 0)
        return 0

    def _h_request_irq(self, m, a):
        irq, handler, thread_fn, flags = a[0], a[1], a[2], a[3]
        name = m.cstr(m.stack_arg(0)).decode("latin1")
        dev_id = m.stack_arg(1)
        flags &= ~self.L["IRQF_COND_ONESHOT"]	# 7.3's request_irq adds it for every caller
        self.events.append(("request_irq", irq, flags, name))
        if irq in self.irq_fail:
            return (-16) & 0xFFFFFFFF  # -EBUSY
        self.irqs[irq] = {"handler": handler, "dev_id": dev_id, "flags": flags, "name": name}
        return 0

    def _h_free_irq(self, m, a):
        irq, dev_id = a[:2]
        assert self.irqs.pop(irq)["dev_id"] == dev_id
        self.events.append(("free_irq", irq))
        return 0

    def _h_irq_get_data(self, m, a):
        irq = a[0]
        if irq not in self.irq_chips:
            chip = m.alloc(bytes(self.L["SZ_IRQ_CHIP"]), align=8)
            ack_stub = m.make_stub(f"irq_ack_{irq}", lambda mm, aa, q=irq: (self.events.append(("irq_ack", q)), 0)[1])
            m.w32(chip + self.L["IRQ_CHIP_ACK"], ack_stub)
            data = m.alloc(bytes(self.L["SZ_IRQ_DATA"]), align=8)
            m.w32(data + self.L["IRQ_DATA_CHIP"], chip)
            self.irq_chips[irq] = data
        return self.irq_chips[irq]

    def _h_tasklet_init(self, m, a):
        t, func, data = a[0], a[1], a[2]
        self.tasklets[t] = (func, data)
        m.w32(t + 12, func)
        m.w32(t + 16, data)
        return 0

    def _queue_hotplug(self, item, callback):
        assert item not in self.hotplug_pending
        self.hotplug_pending[item] = callback
        self.events.append(("hotplug_queue",))
        return 1

    def _h_queue_work(self, m, a):
        assert a[1] == 1, "CDZ uses the system workqueue"
        work = a[2]
        return self._queue_hotplug(work, (m.u32(work + 12), work))  # work_struct.func

    def _h_cancel_hotplug(self, m, a):
        self.events.append(("hotplug_cancel",))
        return int(self.hotplug_pending.pop(a[0], None) is not None)

    def _h_usleep_range(self, m, a):
        assert self.in_worker, "debounce sleep must run in worker context"
        self.hotplug_sleeps.append(tuple(a[:2]))
        return 0

    def fire_cdz(self, irq):
        info = self.irqs[irq]
        return self.ko.call_irq(info["handler"], [irq, info["dev_id"]], label="cdz_irq")

    def run_hotplug(self):
        assert len(self.hotplug_pending) == 1
        item, (fn, data) = self.hotplug_pending.popitem()
        self.hotplug_sleeps.clear()
        if self.ours:
            self.in_worker = True
            try:
                self.ko.call_addr(fn, [data], label="cdz_worker", stack=WORKER_STACK_TOP)
            finally:
                self.in_worker = False
        else:
            self.ko.w32(item + 4, self.ko.u32(item + 4) & ~1)  # TASKLET_STATE_SCHED
            self.ko.call_irq(fn, [data], label="cdz_tasklet")

    def _h_sysfs_create_group(self, m, a):
        grp = a[1]
        attrs_pp = m.u32(grp + self.L['ATTR_GRP_ATTRS'])
        attrs = {}
        i = 0
        while True:
            ap = m.u32(attrs_pp + 4 * i)
            if ap == 0:
                break
            name = m.cstr(m.u32(ap + self.L['DEV_ATTR_NAME'])).decode("latin1")
            mode = m.u16(ap + self.L['DEV_ATTR_MODE'])
            show = m.u32(ap + self.L['DEV_ATTR_SHOW'])
            store = m.u32(ap + self.L['DEV_ATTR_STORE'])
            attrs[name] = {"mode": mode, "show": show, "store": store, "ptr": ap}
            i += 1
        self.sysfs_groups.append(attrs)
        self.events.append(("sysfs_create_group", sorted((k, v["mode"]) for k, v in attrs.items())))
        return 0

    def _h_schedule_timeout(self, m, a):
        timeout = a[0]
        ip = self.pending_job_ip if self.pending_job_ip is not None else self.active_ip
        if self.hw_abort_on_wait:
            # Simulate the GPIO IRQ and deferred hotplug while the command waits.
            self.hw_abort_on_wait = False
            self.gpio_in[self.padmux_modes[0x20001 | (ip << 8)][0]] = 1
            if 200 + ip in self.irqs:
                def _run_hotplug(_):
                    self.fire_cdz(200 + ip)
                    self.run_hotplug()
                m.deferred_isr = (_run_hotplug, None, max(1, timeout - 1))
                return 0
            return 0
        b0 = IP_BASES[ip][0]
        ev = self.pending_ev[ip]
        mie_irq = 100 + ip
        if ev and mie_irq in self.irqs:
            self.pending_ev[ip] = 0
            info = self.irqs[mie_irq]
            def _fire_mie(_):
                self.riu[b0 + 0x00] = self.riu.get(b0 + 0x00, 0) | ev
                self.ko.call_irq(info["handler"], [mie_irq, info["dev_id"]], label=f"mie_isr_{ip}")
            m.deferred_isr = (_fire_mie, None, max(1, timeout - 1))
            return 0
        return max(0, timeout - 1)

    def _h_test_and_set_bit(self, m, a):
        nr, addr = a[0], a[1]
        word_addr = addr + (nr // 32) * 4
        bit = 1 << (nr % 32)
        val = m.u32(word_addr)
        m.w32(word_addr, val | bit)
        return 1 if (val & bit) else 0

    def _h_memset(self, m, a):
        dst, c, n = a[0], a[1] & 0xFF, a[2]
        if n:
            m.write(dst, bytes([c]) * n)
        return dst

    def _h_memcpy(self, m, a):
        dst, src, n = a[0], a[1], a[2]
        if n:
            m.write(dst, m.read(src, n))
        return dst

    def _h_strcmp(self, m, a):
        s1, s2 = m.cstr(a[0]), m.cstr(a[1])
        return 0 if s1 == s2 else (-1 if s1 < s2 else 1)

    def _h_strcpy(self, m, a):
        s = m.cstr(a[1]) + b"\x00"
        m.write(a[0], s)
        return a[0]

    def _h_sprintf(self, m, a):
        return self._format(m, a[0], m.cstr(a[1]).decode("latin1"),
                            [a[2], a[3], m.stack_arg(0), m.stack_arg(1), m.stack_arg(2)])

    def _h_snprintf(self, m, a, clip=False):
        fmt = m.cstr(a[2]).decode("latin1")
        n = self._format(m, a[0], fmt, [a[3]] + [m.stack_arg(i) for i in range(6)], a[1])
        return min(n, a[1] - 1) if clip and a[1] else n

    def _format(self, m, dst, fmt, vargs, size=None):
        ai = 0
        out = []
        i = 0
        while i < len(fmt):
            if fmt[i] == "%" and i + 1 < len(fmt):
                i += 1
                while i < len(fmt) and fmt[i] in "0123456789.-+ l":
                    i += 1
                sp = fmt[i]
                if sp == "%":
                    out.append("%")
                elif sp == "s":
                    out.append(m.cstr(vargs[ai]).decode("latin1"))
                    ai += 1
                elif sp == "d":
                    out.append(str(s32(vargs[ai])))
                    ai += 1
                elif sp == "u":
                    out.append(str(vargs[ai] & 0xFFFFFFFF))
                    ai += 1
                elif sp in ("x", "X"):
                    out.append(format(vargs[ai] & 0xFFFFFFFF, sp))
                    ai += 1
                i += 1
            else:
                out.append(fmt[i])
                i += 1
        res = "".join(out).encode("latin1")
        if size is None:
            m.write(dst, res + b"\x00")
        elif size:
            m.write(dst, res[: size - 1] + b"\x00")
        return len(res)

    def _h_sscanf(self, m, a):
        src = m.cstr(a[0]).decode("latin1")
        fmt = m.cstr(a[1]).decode("latin1")
        ptrs = [a[2], a[3], m.stack_arg(0), m.stack_arg(1)]
        specs = re.findall(r"%[a-zA-Z0-9]+", fmt)
        tokens = src.strip().split()
        matched = 0
        for idx, sp in enumerate(specs):
            if idx >= len(tokens):
                break
            tok = tokens[idx]
            ptr = ptrs[idx]
            if sp in ("%u", "%d", "%i"):
                m_int = re.match(r"^[+-]?\d+", tok)
                if not m_int:
                    break
                val = int(m_int.group(0), 10)
                if sp == "%u" and val < 0:
                    val &= 0xFFFFFFFF
                m.w32(ptr, val)
                matched += 1
            elif re.fullmatch(r"%\d*s", sp):
                m.write(ptr, tok.encode("latin1") + b"\x00")
                matched += 1
            else:
                break
        return matched

    def _h_kstrtoul(self, m, a):
        s = m.cstr(a[0]).decode("latin1").strip()
        base = a[1]
        res_ptr = a[2]
        if not s:
            return (-22) & 0xFFFFFFFF
        try:
            v = int(s, base)
        except ValueError:
            return (-22) & 0xFFFFFFFF
        if v < 0:
            return (-22) & 0xFFFFFFFF
        m.w32(res_ptr, v)
        return 0

    def _h_kstrtoint(self, m, a):
        text = m.cstr(a[0]).decode("ascii")
        if a[1] != 10 or not re.fullmatch(r"[+-]?[0-9]+", text):
            return -errno.EINVAL
        value = int(text)
        if not -(1 << 31) <= value < 1 << 31:
            return -errno.ERANGE
        m.w32(a[2], value & 0xFFFFFFFF)
        return 0

    # ---- High-level driver helpers ----

    def init_and_probe(self):
        rc = s32(self.ko.call("init_module"))
        assert rc == 0, f"init_module failed: {rc}"
        assert self.pdrv, "platform_driver not registered"
        self.pdev = self.ko.alloc(bytes(self.L['SZ_PLATFORM_DEV']), align=8)
        self.of_node = self.ko.alloc(bytes(64), align=8)
        self.ko.w32(self.pdev + self.L['PDEV_DEV'] + self.L['DEV_OF_NODE'], self.of_node)
        probe_fn = self.ko.u32(self.pdrv + self.L['PDRV_PROBE'])
        prc = s32(self.ko.call_addr(probe_fn, [self.pdev], label="probe"))
        self.cdz_probe_order()
        return prc

    def cdz_probe_order(self):
        """Decided: at probe ours clears a latched card-detect edge before it sets the edge type (as both do
        in the hotplug work), stock after; ours's pairs are put in stock's order for the comparison.
        Defect of stock, fixed: with revcdz stock's probe arms the edge toward the pin's level, ours away from it
        (as both do in the hotplug work), so every probe edge is the other one; the raw types stay in
        probe_edges for the case that checks them, ours's are put as stock's."""
        ev = self.events
        self.probe_edges = [e[2] for e in ev if e[0] == "irq_set_irq_type"]
        if self.ours and self.dt["revcdz"] == [1]:
            for i, e in enumerate(ev):
                if e[0] == "irq_set_irq_type":
                    ev[i] = (e[0], e[1], 3 - e[2])
        for i in range(len(ev) - 1):
            a, b = ev[i], ev[i + 1]
            if a[0] == "irq_set_irq_type" and b == ("irq_ack", a[1]) and self.ours:
                raise AssertionError(f"probe (ours): edge type before the ack of irq {a[1]}")
            if a[0] == "irq_ack" and b[0] == "irq_set_irq_type" and b[1] == a[1] and self.ours:
                ev[i], ev[i + 1] = b, a

    def driver_meta(self):
        drv = self.pdrv + self.L['PDRV_DRIVER']
        name = self.ko.cstr(self.ko.u32(drv + self.L['DRV_NAME'])).decode("latin1")
        of_tbl = self.ko.u32(drv + self.L['DRV_OF_MATCH'])
        compat = self.ko.cstr(of_tbl + self.L['OF_COMPAT']).decode("latin1") if of_tbl else ""
        pm = self.ko.u32(drv + self.L['DRV_PM'])
        pm_present = [
            bool(self.ko.u32(pm + off))
            # prepare, complete and the runtime pair are empty in the stock driver: an absent one
            # is the same to the PM core (and runtime PM is never enabled for this device)
            for off in (self.L['PM_SUSPEND'], self.L['PM_RESUME'])
        ] if pm else []
        return {"name": name, "compatible": compat, "pm_ops": pm_present}

    def mmc_info(self, idx=0):
        h = self.mmc_hosts[idx]
        ko = self.ko
        return {
            "f_min": ko.u32(h + self.L['MMC_F_MIN']),
            "f_max": ko.u32(h + self.L['MMC_F_MAX']),
            "ocr_avail": ko.u32(h + self.L['MMC_OCR']),
            "caps": self.cap_names(ko.u32(h + self.L['MMC_CAPS']), "MMC_CAP_"),
            "caps2": self.cap_names(ko.u32(h + self.L['MMC_CAPS2']), "MMC_CAP2_"),
            "max_seg_size": ko.u32(h + self.L['MMC_MAX_SEG_SIZE']),
            "max_segs": ko.u16(h + self.L['MMC_MAX_SEGS']),
            "max_req_size": ko.u32(h + self.L['MMC_MAX_REQ_SIZE']),
            "max_blk_size": ko.u32(h + self.L['MMC_MAX_BLK_SIZE']),
            "max_blk_count": ko.u32(h + self.L['MMC_MAX_BLK_COUNT']),
        }

    def _mapped_since_drain(self):
        """A buffer was given to the device since the last drain: the first job after it reads what the CPU wrote."""
        for e in reversed(self.events):
            if e[0] == "Chip_Flush_MIU_Pipe":
                return False
            if e[0] == "dma_map_page":
                return True
        return False

    def cap_names(self, value, prefix):
        """A capability word as the names of its bits (their positions differ between the kernels); a bit with no
        name in layouts/sdmmc.c stays a number."""
        names = []
        for name, bit in self.L.items():
            if name.startswith(prefix) and bit and value & bit == bit:
                names.append(name)
                value &= ~bit
        return sorted(names) + ([hex(value)] if value else [])

    def mmc_op(self, idx, op_off):
        h = self.mmc_hosts[idx]
        ops = self.ko.u32(h + self.L['MMC_OPS'])
        return self.ko.u32(ops + op_off)

    def set_ios(self, idx, clock, power_mode, bus_width, timing, sig_volt=0):
        h = self.mmc_hosts[idx]
        ios = h + self.L['MMC_IOS']
        self.ko.w32(ios + self.L['IOS_CLOCK'], clock)
        for field, value in (('IOS_POWER_MODE', power_mode), ('IOS_BUS_WIDTH', bus_width), ('IOS_TIMING', timing),
                             ('IOS_SIGNAL_VOLTAGE', sig_volt)):
            self.ko.write(ios + self.L[field], bytes([value]))
        fn = self.mmc_op(idx, self.L['OPS_SET_IOS'])
        self.ko.call_addr(fn, [h, ios], label="set_ios")

    def request(self, idx, opcode, arg, flags, data_spec=None, stop_spec=None, stack=MAIN_STACK_TOP):
        """data_spec = dict(blksz, blocks, flags, sg_lens=[...])"""
        ko = self.ko
        h = self.mmc_hosts[idx]
        mrq = ko.alloc(bytes(32), align=8)
        cmd = ko.alloc(bytes(64), align=8)
        ko.w32(cmd + self.L['CMD_OPCODE'], opcode)
        ko.w32(cmd + self.L['CMD_ARG'], arg)
        ko.w32(cmd + self.L['CMD_FLAGS'], flags)
        ko.w32(mrq + self.L['MRQ_CMD'], cmd)

        data_addr = 0
        if data_spec is not None:
            data_addr = ko.alloc(bytes(64), align=8)
            ko.w32(data_addr + self.L['DATA_BLKSZ'], data_spec["blksz"])
            ko.w32(data_addr + self.L['DATA_BLOCKS'], data_spec["blocks"])
            ko.w32(data_addr + self.L['DATA_FLAGS'], data_spec["flags"])
            sg_lens = data_spec["sg_lens"]
            ko.w32(data_addr + self.L['DATA_SG_LEN'], len(sg_lens))
            sgs = ko.alloc(bytes(self.L['SZ_SG'] * len(sg_lens)), align=8)
            for i, slen in enumerate(sg_lens):
                buf_va, _ = ko.alloc_dma(max(slen, 64), align=4096)
                ko.write(buf_va, bytes((j & 0xFF) for j in range(min(slen, 64))))
                sg = sgs + i * self.L['SZ_SG']
                link = buf_va | (2 if i == len(sg_lens) - 1 else 0)
                ko.w32(sg + self.L['SG_PAGE_LINK'], link)
                ko.w32(sg + self.L['SG_OFFSET'], data_spec.get("sg_off", 0))
                ko.w32(sg + self.L['SG_LENGTH'], slen)
            ko.w32(data_addr + self.L['DATA_SG'], sgs)
            ko.w32(mrq + self.L['MRQ_DATA'], data_addr)

        stop_addr = 0
        if stop_spec is not None:
            stop_addr = ko.alloc(bytes(64), align=8)
            ko.w32(stop_addr + self.L['CMD_OPCODE'], stop_spec["opcode"])
            ko.w32(stop_addr + self.L['CMD_ARG'], stop_spec.get("arg", 0))
            ko.w32(stop_addr + self.L['CMD_FLAGS'], stop_spec["flags"])
            ko.w32(mrq + self.L['MRQ_STOP'], stop_addr)

        fn = self.mmc_op(idx, self.L['OPS_REQUEST'])
        ko.call_addr(fn, [h, mrq], label=f"request_cmd{opcode}", stack=stack)

        out = {
            "cmd_error": s32(ko.u32(cmd + self.L['CMD_ERROR'])),
            "resp": [ko.u32(cmd + self.L['CMD_RESP'] + 4 * i) for i in range(4)],
        }
        if data_addr:
            out["data_error"] = s32(ko.u32(data_addr + self.L['DATA_ERROR']))
            out["bytes_xfered"] = ko.u32(data_addr + self.L['DATA_XFERED'])
        if stop_addr:
            out["stop_error"] = s32(ko.u32(stop_addr + self.L['CMD_ERROR']))
            out["stop_resp"] = [ko.u32(stop_addr + self.L['CMD_RESP'] + 4 * i) for i in range(4)]
        return out

    def sysfs_attr(self, name):
        for g in self.sysfs_groups:
            if name in g:
                return g[name]
        raise KeyError(f"sysfs attr {name} not found")

    def sysfs_show(self, name):
        attr = self.sysfs_attr(name)
        buf = self.ko.alloc(bytes(256), align=8)
        n = s32(self.ko.call_addr(attr["show"], [self.pdev + self.L['PDEV_DEV'], attr["ptr"], buf], label=f"show_{name}"))
        txt = self.ko.read(buf, max(0, n)).decode("latin1") if n >= 0 else ""
        return n, txt

    def sysfs_store(self, name, text):
        attr = self.sysfs_attr(name)
        b = text.encode("latin1")
        buf = self.ko.alloc(b + b"\x00", align=8)
        n = s32(self.ko.call_addr(attr["store"], [self.pdev + self.L['PDEV_DEV'], attr["ptr"], buf, len(b)], label=f"store_{name}"))
        return n

    def align_pads(self, regs):
        """After a decided difference our side takes the stock side's pad registers, so the next steps start alike;
        the registers then, as riu_state."""
        if self.ours:
            for addr, v in regs:
                k = int(addr, 16)
                self.riu[k] = v
                self.riu_written.add(k)
                self.ko.w16(k, v)
        return self.riu_state()

    def riu_state(self):
        """The registers written since the last clear_trace; a pad written with the value it had is left out: the pad
        gets nothing from it (7.3's pinctrl core sets a state's every pin again)."""
        return {f"{a:#010x}": self.riu[a] for a in sorted(self.riu_written)
                if a not in self.pads_before or self.riu[a] != self.pads_before[a]}

    def clear_trace(self):
        self.events.clear()
        self.riu_written.clear()
        self.pads_before = {k: self.riu[k] for k in self.pads_before}


# ---- Comparison scenarios ----

def run_both(vendor_ko, ours_ko, fn, **env_kw):
    ev = SimEnv(vendor_ko, **env_kw)
    eo = SimEnv(ours_ko, ours=True, **env_kw)
    rv = fn(ev)
    ro = fn(eo)
    return rv, ro


def decided(env, label, actual, vendor, ours):
    """Check both outcomes before normalizing the decided difference for comparison."""
    expected = ours if env.ours else vendor
    side = "ours" if env.ours else "vendor"
    assert actual == expected, f"{label} ({side}): {actual!r}, expected {expected!r}"
    return vendor


def diff_objs(a, b, path="$"):
    diffs = []
    if type(a) is not type(b):
        return [f"{path}: type {type(a).__name__} != {type(b).__name__} ({a!r} vs {b!r})"]
    if isinstance(a, dict):
        keys = sorted(set(a) | set(b))
        for k in keys:
            if k not in a:
                diffs.append(f"{path}.{k}: missing in vendor (ours={b[k]!r})")
            elif k not in b:
                diffs.append(f"{path}.{k}: missing in ours (vendor={a[k]!r})")
            else:
                diffs.extend(diff_objs(a[k], b[k], f"{path}.{k}"))
    elif isinstance(a, (list, tuple)):
        if len(a) != len(b):
            diffs.append(f"{path}: len {len(a)} != {len(b)}")
            for i in range(min(len(a), len(b))):
                diffs.extend(diff_objs(a[i], b[i], f"{path}[{i}]"))
            if len(a) > len(b):
                diffs.append(f"{path}[{len(b)}:]: extra in vendor: {a[len(b):len(b)+3]!r}")
            else:
                diffs.append(f"{path}[{len(a)}:]: extra in ours: {b[len(a):len(a)+3]!r}")
        else:
            for i, (x, y) in enumerate(zip(a, b)):
                diffs.extend(diff_objs(x, y, f"{path}[{i}]"))
    else:
        if a != b:
            diffs.append(f"{path}: vendor={a!r} != ours={b!r}")
    return diffs


def case_probe_board_padmux_on(env):
    rc = env.init_and_probe()
    assert rc == 0, f"probe failed: {rc}"
    return {
        "rc": rc,
        "meta": env.driver_meta(),
        "mmc": [env.mmc_info(i) for i in range(len(env.mmc_hosts))],
        "events": env.events,
        "riu": env.riu_state(),
    }


def case_probe_padmux_off_2slots_sd30(env):
    rc = env.init_and_probe()
    assert rc == 0, f"probe failed: {rc}"
    return {
        "rc": rc,
        "mmc": [env.mmc_info(i) for i in range(len(env.mmc_hosts))],
        "events": env.events,
        "riu": env.riu_state(),
    }


def case_probe_sdio_and_errors(env):
    rc = env.init_and_probe()
    assert rc == 0, f"probe failed: {rc}"
    return {"rc": rc, "mmc": [env.mmc_info(i) for i in range(len(env.mmc_hosts))], "events": env.events}


def case_probe_missing_dt(env):
    rc = env.init_and_probe()
    return {"rc": rc, "hosts": len(env.mmc_hosts)}


def case_probe_irq_fail(env):
    return probe_irq_failure(env, 0, cdz=False)


def probe_irq_failure(env, slot, cdz):
    nslots = env.dt["slotnum"][0]
    irq = (200 if cdz else 100) + slot
    env.irq_fail.add(irq)
    assert env.init_and_probe() == -errno.EBUSY
    drv = env.ko.u32(env.pdev + env.L['PDEV_DEV'] + env.L['DEV_DRVDATA'])
    decided(env, "driver data cleared", bool(drv), True, False)
    decided(env, "ADMA buffers left", len(env.adma_bufs), slot, 0)
    decided(env, "IRQs left", sorted(env.irqs), [100 + i for i in range(slot)]
            + [200 + i for i in range(slot)], [])

    release_types = {"clk_disable", "clk_unprepare", "clk_put", "dma_free",
                     "mmc_remove_host", "mmc_free_host", "sysfs_remove_group", "free_irq",
                     "hotplug_cancel", "irq_dispose_mapping", "disable_irq", "kfree"}
    def is_release(event):
        return event[0] in release_types or event == ("device_init_wakeup", 0)

    releases = Counter(event for event in env.events if is_release(event))
    vendor = [("dma_free", 2048), ("kfree",)]
    if cdz:
        vendor.extend([("free_irq", 100 + slot), ("mmc_remove_host", slot),
                       ("mmc_free_host", slot), ("hotplug_cancel",)])
    ours = [("dma_free", 2048), ("kfree",), ("mmc_free_host", slot), ("device_init_wakeup", 0)]
    if cdz:
        ours.extend([("free_irq", 100 + slot), ("mmc_remove_host", slot)])
    for idx in range(nslots):
        ours.extend((action, 0xC100 + idx) for action in ("clk_disable", "clk_unprepare", "clk_put"))
    for idx in range(slot):
        ours.extend([("sysfs_remove_group",), ("disable_irq", 200 + idx), ("hotplug_cancel",),
                     ("free_irq", 200 + idx), ("irq_dispose_mapping", 200 + idx),
                     ("mmc_remove_host", idx), ("free_irq", 100 + idx), ("dma_free", 2048),
                     ("mmc_free_host", idx)])
    decided(env, "probe release calls", releases, Counter(vendor), Counter(ours))
    return [event for event in env.events if not is_release(event)]


def case_probe_second_slot_fail(env):
    return probe_irq_failure(env, 1, cdz=False)


def case_probe_third_slot_fail(env):
    return probe_irq_failure(env, 2, cdz=True)


def case_set_ios_clocks_timings(env):
    assert env.init_and_probe() == 0
    env.clear_trace()
    results = []
    # Sweep power modes, clocks, widths, timings on slot 0 (IP 0)
    steps = [
        (0, MMC_POWER_OFF, MMC_BUS_WIDTH_1, MMC_TIMING_LEGACY),
        (400000, MMC_POWER_UP, MMC_BUS_WIDTH_1, MMC_TIMING_LEGACY),
        (400000, MMC_POWER_ON, MMC_BUS_WIDTH_1, MMC_TIMING_LEGACY),
        (300000, MMC_POWER_ON, MMC_BUS_WIDTH_1, MMC_TIMING_LEGACY),
        (12000000, MMC_POWER_ON, MMC_BUS_WIDTH_4, MMC_TIMING_LEGACY),
        (20000000, MMC_POWER_ON, MMC_BUS_WIDTH_4, MMC_TIMING_SD_HS),
        (32000000, MMC_POWER_ON, MMC_BUS_WIDTH_4, MMC_TIMING_SD_HS),
        (36000000, MMC_POWER_ON, MMC_BUS_WIDTH_4, MMC_TIMING_SD_HS),
        (40000000, MMC_POWER_ON, MMC_BUS_WIDTH_4, MMC_TIMING_SD_HS),
        (43200000, MMC_POWER_ON, MMC_BUS_WIDTH_4, MMC_TIMING_SD_HS),
        (48000000, MMC_POWER_ON, MMC_BUS_WIDTH_4, MMC_TIMING_SD_HS),
        (25000000, MMC_POWER_ON, MMC_BUS_WIDTH_4, MMC_TIMING_UHS_SDR12),
        (50000000, MMC_POWER_ON, MMC_BUS_WIDTH_4, MMC_TIMING_UHS_SDR25),
        (100000000, MMC_POWER_ON, MMC_BUS_WIDTH_4, MMC_TIMING_UHS_SDR50),
        (200000000, MMC_POWER_ON, MMC_BUS_WIDTH_4, MMC_TIMING_UHS_SDR104),
        (50000000, MMC_POWER_ON, MMC_BUS_WIDTH_4, MMC_TIMING_UHS_DDR50),
        (50000000, MMC_POWER_ON, MMC_BUS_WIDTH_8, MMC_TIMING_MMC_DDR52),
        (0, MMC_POWER_OFF, MMC_BUS_WIDTH_1, MMC_TIMING_LEGACY),
    ]
    for clk, pwr, bw, tm in steps:
        env.clear_trace()
        env.set_ios(0, clk, pwr, bw, tm)
        results.append({
            "in": (clk, pwr, bw, tm),
            "events": list(env.events),
            "riu": env.riu_state(),
        })
    return results


def case_set_ios_ip1_and_clkphase(env):
    assert env.init_and_probe() == 0
    results = []
    for slot, clk, pwr, bw, tm in [
        (0, 48000000, MMC_POWER_UP, MMC_BUS_WIDTH_4, MMC_TIMING_SD_HS),
        (1, 400000, MMC_POWER_UP, MMC_BUS_WIDTH_1, MMC_TIMING_LEGACY),
        (1, 48000000, MMC_POWER_ON, MMC_BUS_WIDTH_4, MMC_TIMING_SD_HS),
        (1, 0, MMC_POWER_OFF, MMC_BUS_WIDTH_1, MMC_TIMING_LEGACY),
    ]:
        env.clear_trace()
        env.set_ios(slot, clk, pwr, bw, tm)
        results.append({"slot": slot, "events": list(env.events), "riu": env.riu_state()})
    return results


def case_requests_nodata_and_adma(env):
    assert env.init_and_probe() == 0
    env.set_ios(0, 48000000, MMC_POWER_UP, MMC_BUS_WIDTH_4, MMC_TIMING_SD_HS)
    env.set_ios(0, 48000000, MMC_POWER_ON, MMC_BUS_WIDTH_4, MMC_TIMING_SD_HS)
    out = []

    # 1. CMD0 (RSP_NONE)
    env.clear_trace()
    env.hw_sd_sts = 0
    r = env.request(0, 0, 0, MMC_RSP_NONE)
    out.append(("cmd0", r, list(env.events)))

    # 2. CMD2 (R2, 16-byte response)
    env.clear_trace()
    env.hw_rsp_bytes = bytes([0x3F] + [0x10 + i for i in range(16)])
    r = env.request(0, 2, 0, MMC_RSP_R2)
    out.append(("cmd2_r2", r, list(env.events)))

    # 3. CMD41 (R3, clears RSP_CRC bit 0x10)
    env.clear_trace()
    env.hw_rsp_bytes = bytes([0x3F, 0xC0, 0xFF, 0x80, 0x00])
    env.hw_sd_sts = 0x0010  # STS_RSP_CRC -> must be masked for R3!
    r = env.request(0, 41, 0x40FF8000, MMC_RSP_R3)
    out.append(("cmd41_r3", r, list(env.events)))

    # 4. CMD7 (R1B, busy wait + BUSY_END_INT)
    env.clear_trace()
    env.hw_rsp_bytes = bytes([0x07, 0x00, 0x00, 0x09, 0x00])
    env.hw_sd_sts = 0x0000
    r = env.request(0, 7, 0x12340000, MMC_RSP_R1B)
    out.append(("cmd7_r1b", r, list(env.events)))

    # 5. CMD17 single-block ADMA read
    env.clear_trace()
    env.hw_rsp_bytes = bytes([0x11, 0x00, 0x00, 0x09, 0x00])
    env.hw_sd_sts = 0x0000
    r = env.request(0, 17, 0x00000100, MMC_RSP_R1,
                    data_spec={"blksz": 512, "blocks": 1, "flags": MMC_DATA_READ, "sg_lens": [512]})
    out.append(("cmd17_adma_rd", r, list(env.events), env.sysfs_show("get_sdmmc0_status")))

    # 6. CMD25 multi-SG ADMA write + CMD12 stop
    env.clear_trace()
    env.hw_rsp_bytes = bytes([0x19, 0x00, 0x00, 0x09, 0x00])
    env.hw_sd_sts = 0x0000
    r = env.request(0, 25, 0x00000200, MMC_RSP_R1,
                    data_spec={"blksz": 512, "blocks": 4, "flags": MMC_DATA_WRITE, "sg_lens": [512, 1024, 512]},
                    stop_spec={"opcode": 12, "arg": 0, "flags": MMC_RSP_R1B})
    out.append(("cmd25_adma_wr_stop", r, list(env.events), env.sysfs_show("get_sdmmc0_status")))

    # 7. CMD52 (SDIO RW_DIRECT)
    env.clear_trace()
    env.hw_rsp_bytes = bytes([0x34, 0x00, 0x00, 0x10, 0xAA])
    r = env.request(0, 52, 0x80020055, MMC_RSP_R1)
    out.append(("cmd52", r, list(env.events)))

    return out


def case_request_errors(env):
    assert env.init_and_probe() == 0
    env.set_ios(0, 48000000, MMC_POWER_UP, MMC_BUS_WIDTH_4, MMC_TIMING_SD_HS)
    env.set_ios(0, 48000000, MMC_POWER_ON, MMC_BUS_WIDTH_4, MMC_TIMING_SD_HS)
    out = []

    # Non-data CMD error (STS_CMD_NO_RSP = 0x08 -> raw positive error in vendor)
    env.clear_trace()
    env.hw_sd_sts = 0x0008
    r = env.request(0, 55, 0, MMC_RSP_R1)
    r["cmd_error"] = decided(env, "CMD55 timeout", r["cmd_error"], 0x08, -errno.ETIMEDOUT)
    out.append(("nodata_norsp", r, env.sysfs_show("get_sdmmc0_status")))

    env.hw_sd_sts = 0x0010
    r = env.request(0, 55, 0, MMC_RSP_R1)
    r["cmd_error"] = decided(env, "CMD55 CRC", r["cmd_error"], 0x10, -errno.EILSEQ)
    out.append(("nodata_crc", r))

    # Data Read CRC (0x01 -> -EILSEQ)
    env.clear_trace()
    env.hw_sd_sts = 0x0001
    r = env.request(0, 18, 0, MMC_RSP_R1,
                    data_spec={"blksz": 512, "blocks": 1, "flags": MMC_DATA_READ, "sg_lens": [512]})
    out.append(("rd_crc", r, env.sysfs_show("get_sdmmc0_status")))

    # Data Write CRC (0x02 -> -EILSEQ)
    env.clear_trace()
    env.hw_sd_sts = 0x0002
    r = env.request(0, 24, 0, MMC_RSP_R1,
                    data_spec={"blksz": 512, "blocks": 1, "flags": MMC_DATA_WRITE, "sg_lens": [512]})
    out.append(("wr_crc", r, env.sysfs_show("get_sdmmc0_status")))

    # Data Write Timeout (0x04 -> -ETIMEDOUT)
    env.clear_trace()
    env.hw_sd_sts = 0x0004
    r = env.request(0, 24, 0, MMC_RSP_R1,
                    data_spec={"blksz": 512, "blocks": 1, "flags": MMC_DATA_WRITE, "sg_lens": [512]})
    out.append(("wr_to", r, env.sysfs_show("get_sdmmc0_status")))

    # Data Read Timeout (0x20 -> -ETIMEDOUT)
    env.clear_trace()
    env.hw_sd_sts = 0x0020
    r = env.request(0, 17, 0, MMC_RSP_R1,
                    data_spec={"blksz": 512, "blocks": 1, "flags": MMC_DATA_READ, "sg_lens": [512]})
    out.append(("rd_to", r, env.sysfs_show("get_sdmmc0_status")))

    # MIE wait timeout (0x100 -> -ETIMEDOUT on data, raw 0x100 on non-data)
    env.clear_trace()
    env.hw_sd_sts = 0x0000
    env.hw_job_timeout = True
    r = env.request(0, 17, 0, MMC_RSP_R1,
                    data_spec={"blksz": 512, "blocks": 1, "flags": MMC_DATA_READ, "sg_lens": [512]})
    out.append(("mie_timeout_data", r, env.sysfs_show("get_sdmmc0_status")))
    env.hw_job_timeout = False

    # DMA mapping failure on the second segment.
    env.clear_trace()
    env.hw_sd_sts = 0x0000
    env.dma_map_count = 0
    env.dma_map_fail_idx = 1
    r = env.request(0, 18, 0, MMC_RSP_R1,
                    data_spec={"blksz": 512, "blocks": 2, "flags": MMC_DATA_READ, "sg_lens": [512, 512]})
    for field in ("cmd_error", "data_error"):
        r[field] = decided(env, "DMA mapping", r[field], 0x8000, -errno.EIO)
    # defect of stock, fixed: the segments mapped before the failing one are unmapped (stock leaves them)
    unmaps = [e for e in env.events if e[0] == "dma_unmap_page"]
    first = next(e for e in env.events if e[0] == "dma_map_page")
    decided(env, "DMA mapping: earlier segments unmapped", unmaps, [], [("dma_unmap_page",) + first[1:]])
    out.append(("dma_map_fail", r, [e for e in env.events if e[0] != "dma_unmap_page"]))
    env.dma_map_fail_idx = None

    # Card busy timeout (D0 stuck low during write)
    env.clear_trace()
    env.hw_sd_sts = 0x0000
    env.hw_busy_d0_low = True
    r = env.request(0, 24, 0, MMC_RSP_R1,
                    data_spec={"blksz": 512, "blocks": 1, "flags": MMC_DATA_WRITE, "sg_lens": [512]})
    out.append(("busy_d0_low", r, env.sysfs_show("get_sdmmc0_status")))
    env.hw_busy_d0_low = False

    # Abort on card removal during wait_event_timeout
    env.clear_trace()
    env.hw_sd_sts = 0x0000
    env.hw_abort_on_wait = True
    r = env.request(0, 17, 0, MMC_RSP_R1,
                    data_spec={"blksz": 512, "blocks": 1, "flags": MMC_DATA_READ, "sg_lens": [512]})
    for field in ("cmd_error", "data_error"):
        r[field] = decided(env, "card removal", r[field], 0x0200, -errno.ENOMEDIUM)
    out.append(("abort_during_wait", r, env.sysfs_show("get_sdmmc0_status")))

    return out


def case_uhs_voltage_and_tuning(env):
    assert env.init_and_probe() == 0
    env.set_ios(0, 100000000, MMC_POWER_UP, MMC_BUS_WIDTH_4, MMC_TIMING_UHS_SDR50)
    env.set_ios(0, 100000000, MMC_POWER_ON, MMC_BUS_WIDTH_4, MMC_TIMING_UHS_SDR50)
    out = []

    h = env.mmc_hosts[0]
    ios = h + env.L['MMC_IOS']
    sw_fn = env.mmc_op(0, env.L['OPS_START_SIG_VOLT'])
    tune_fn = env.mmc_op(0, env.L['OPS_EXEC_TUNING'])

    # 1. Switch 3.3V -> 1.8V success
    env.clear_trace()
    env.hw_vdd_timeout = False
    env.ko.write(ios + env.L['IOS_SIGNAL_VOLTAGE'], bytes([MMC_SIGNAL_VOLTAGE_180]))
    rc = s32(env.ko.call_addr(sw_fn, [h, ios], label="sw_180"))
    assert rc == 0, f"sw_180 failed: {rc}"
    out.append(("sw_180_ok", rc, list(env.events), env.riu_state()))

    # 2. Switch 1.8V -> 3.3V success
    env.clear_trace()
    env.ko.write(ios + env.L['IOS_SIGNAL_VOLTAGE'], bytes([MMC_SIGNAL_VOLTAGE_330]))
    rc = s32(env.ko.call_addr(sw_fn, [h, ios], label="sw_330"))
    assert rc == 0, f"sw_330 failed: {rc}"
    out.append(("sw_330_ok", rc, list(env.events), env.riu_state()))

    # 3. Switch 1.8V timeout
    env.clear_trace()
    env.hw_vdd_timeout = True
    env.ko.write(ios + env.L['IOS_SIGNAL_VOLTAGE'], bytes([MMC_SIGNAL_VOLTAGE_180]))
    rc = s32(env.ko.call_addr(sw_fn, [h, ios], label="sw_180_to"))
    out.append(("sw_180_to", decided(env, "voltage switch timeout", rc, 1, -errno.EIO),
                list(env.events), env.riu_state()))
    env.hw_vdd_timeout = False

    # 4. SDR104 tuning: several phase pass masks including wrap-around, even/odd run lengths, all-fail, all-pass
    env.set_ios(0, 200000000, MMC_POWER_ON, MMC_BUS_WIDTH_4, MMC_TIMING_UHS_SDR104)
    for name, mask in [
        ("sdr_mid_odd", 0b000000011111000000),      # phases 6..10 (len 5)
        ("sdr_mid_even", 0b000000001111000000),     # phases 6..9 (len 4)
        ("sdr_two_runs", 0b011111000011100000),     # len 3 vs len 5
        ("sdr_wrap", 0b111000000000001111),         # 15..17 + 0..3 (wrapped len 7)
        ("sdr_wrap_even", 0b110000000000001111),    # 16..17 + 0..3 (wrapped len 6)
        ("sdr_all_pass", 0x3FFFF),                  # all 18 pass
        ("sdr_all_fail", 0x00000),                  # none pass
        ("sdr_tie", (0b111 << 1) | (0b111 << 10)),            # 1..3 and 10..12, as long
        ("sdr_tie_wrap", (0b11 << 16) | 1 | (0b111 << 5)),    # 16, 17, 0 (wrapped) and 5..7
    ]:
        env.clear_trace()
        env.hw_tuning_seen_phases = []
        env.hw_tuning_pass_mask = mask
        env.tuning_kind = "SDR"
        rc = s32(env.ko.call_addr(tune_fn, [h, 19], label=name))
        if not mask:
            rc = decided(env, name, rc, 1, -errno.EIO)
        else:
            assert rc == 0, (name, rc)
        env.tuning_kind = None
        tried = list(env.hw_tuning_seen_phases)
        # the phase the tuning chose reaches the PLL bank at the next command
        env.clear_trace()
        env.request(0, 13, 0x10000, MMC_RSP_R1)
        start = [e for e in env.events if e[0] == "TRIG_JOB_START"]
        out.append((name, rc, tried, start[-1][2] if start else None))

    # 5. DDR50 tuning (7 phases)
    env.set_ios(0, 50000000, MMC_POWER_ON, MMC_BUS_WIDTH_4, MMC_TIMING_UHS_DDR50)
    for name, mask in [
        ("ddr_run", 0b0011100),
        ("ddr_wrap", 0b1100011),
        ("ddr_fail", 0b0000000),
        ("ddr_tie_wrap", (1 << 6) | 1 | (0b11 << 3)),         # 6, 0 (wrapped) and 3, 4
    ]:
        env.clear_trace()
        env.hw_tuning_seen_phases = []
        env.hw_tuning_pass_mask = mask
        env.tuning_kind = "DDR"
        rc = s32(env.ko.call_addr(tune_fn, [h, 19], label=name))
        if not mask:
            rc = decided(env, name, rc, 1, -errno.EIO)
        else:
            assert rc == 0, (name, rc)
        env.tuning_kind = None
        tried = list(env.hw_tuning_seen_phases)
        # the phase the tuning chose reaches the PLL bank at the next command
        env.clear_trace()
        env.request(0, 13, 0x10000, MMC_RSP_R1)
        start = [e for e in env.events if e[0] == "TRIG_JOB_START"]
        out.append((name, rc, tried, start[-1][2] if start else None))

    return out


def case_cdz_hotplug_sdio_and_getcd(env):
    assert env.init_and_probe() == 0
    h0 = env.mmc_hosts[0]
    card0 = env.ko.alloc(bytes(512), align=8)
    env.ko.w32(h0 + env.L['MMC_CARD'], card0)
    out = []
    cdz_pin = env.dt["slot-cdzs-gpios"][0]

    # get_ro / get_cd
    get_ro = env.mmc_op(0, env.L['OPS_GET_RO'])
    get_cd = env.mmc_op(0, env.L['OPS_GET_CD'])
    env.gpio_in[cdz_pin] = 0
    ro0 = s32(env.ko.call_addr(get_ro, [h0], label="get_ro"))
    cd_in = s32(env.ko.call_addr(get_cd, [h0], label="get_cd_in"))
    env.gpio_in[cdz_pin] = 1
    cd_out = s32(env.ko.call_addr(get_cd, [h0], label="get_cd_out"))
    assert (ro0, cd_in, cd_out) == (0, 1, 0)
    out.append(("ro_cd", ro0, cd_in, cd_out))

    # A removal leaves a work item pending and does not notify MMC in the IRQ.
    env.clear_trace()
    env.gpio_in[cdz_pin] = 1
    r_isr = s32(env.fire_cdz(200))
    assert env.events == [("disable_irq_nosync", 200), ("hotplug_queue",)]
    env.run_hotplug()
    decided(env, "stable removal sleeps", env.hotplug_sleeps, [], [(1000, 1100)] * 30)
    # 7.3: the removed mark is the MMC core's own (drivers/mmc/core/card.h), set by its detect when the card no
    # longer answers; the host driver only reports the change
    card_state = decided(env, "removed mark", env.ko.u32(card0 + env.L['CARD_STATE']), 0x10, 0 if env.v73 else 0x10)
    out.append(("cdz_remove", r_isr, card_state, list(env.events), env.sysfs_show("get_sdmmc0_clock")))

    # A bounce at the end of the window restarts the full debounce.
    env.clear_trace()
    env.gpio_seq[cdz_pin] = [0] * 30 + [1, 0]
    r_isr2 = s32(env.fire_cdz(200))
    env.run_hotplug()
    assert not env.gpio_seq[cdz_pin], "debounce stopped before it saw the bounce"
    decided(env, "bouncing insertion sleeps", env.hotplug_sleeps, [], [(1000, 1100)] * 60)
    out.append(("cdz_insert", r_isr2, list(env.events)))

    # SDIO IRQ enable/disable + MIE ISR firing SDIO_INT (BIT(3)) + eMMC skip (BIT(0) of MIE_FUNC_CTL)
    h1 = env.mmc_hosts[1]
    env.ko.w32(h1 + env.L['MMC_SDIO_THREAD'], 0x77770001)
    en_sdio = env.mmc_op(1, env.L['OPS_ENABLE_SDIO_IRQ'])
    env.clear_trace()
    env.ko.call_addr(en_sdio, [h1, 1], label="sdio_en")
    b1 = IP_BASES[1][0]
    env.riu[b1 + 0x00] = 0x0008  # SDIO_INT
    env.ko.w16(b1 + 0x00, 0x0008)
    mie1 = env.irqs[101]
    r_sdio = s32(env.ko.call_irq(mie1["handler"], [101, mie1["dev_id"]], label="mie_sdio"))
    pending = env.ko.u32(h1 + env.L['MMC_SDIO_PENDING'])
    # eMMC ownership bit 0 set -> ISR returns IRQ_NONE
    env.riu[b1 + 0x1C] = 0x0001
    env.ko.w16(b1 + 0x1C, 0x0001)
    env.riu[b1 + 0x00] = 0x0002
    env.ko.w16(b1 + 0x00, 0x0002)
    r_emmc = s32(env.ko.call_irq(mie1["handler"], [101, mie1["dev_id"]], label="mie_emmc"))
    # Module param counters
    irq_cnt = env.ko.u32(env.ko.syms["gu32_sd_irq_count"])
    sdio_cnt = env.ko.u32(env.ko.syms["gu32_sdio_int_count"])
    out.append(("sdio_isr", r_sdio, pending, r_emmc, irq_cnt, sdio_cnt, list(env.events)))

    return out


def case_sysfs_driving_and_reset(env):
    assert env.init_and_probe() == 0
    env.set_ios(0, 48000000, MMC_POWER_UP, MMC_BUS_WIDTH_4, MMC_TIMING_SD_HS)
    env.set_ios(0, 48000000, MMC_POWER_ON, MMC_BUS_WIDTH_4, MMC_TIMING_SD_HS)
    out = []
    drive_reg = "0xfd2079f8"

    # Clock show
    out.append(("clk0", env.sysfs_show("get_sdmmc0_clock")))

    # The cached read/write result is initially "no card" even after the core attaches one.
    card = env.ko.alloc(bytes(512), align=8)
    card_ptr = env.mmc_hosts[0] + env.L['MMC_CARD']
    claim = ("mmc_claim_host", 0)
    release = ("mmc_release_host", 0)
    reset = ("mmc_hw_reset", 0)
    for tag, txt, attached, vendor_rc, ours_rc, ours_events in [
        ("rst_bad", "abc", False, -errno.EINVAL, -errno.EINVAL, []),
        ("rst_zero", "0", False, 1, 1, []),
        ("rst_nocard", "1", False, -errno.ENODEV, -errno.ENODEV, [claim, release]),
        ("rst_attached", "1", True, -errno.ENODEV, 1, [claim, reset, release]),
    ]:
        env.clear_trace()
        env.ko.w32(card_ptr, card if attached else 0)
        rc = env.sysfs_store("sdmmc0_reset", txt)
        out.append((tag, decided(env, tag, rc, vendor_rc, ours_rc),
                    decided(env, tag, env.events, [], ours_events)))

    env.request(0, 17, 0, MMC_RSP_R1,
                data_spec={"blksz": 512, "blocks": 1, "flags": MMC_DATA_READ, "sg_lens": [512]})
    env.ko.w32(card_ptr, 0)
    env.clear_trace()
    rc = env.sysfs_store("sdmmc0_reset", "1")
    out.append(("rst_detached", decided(env, "detached card", rc, 1, -errno.ENODEV),
                decided(env, "detached reset calls", env.events, [claim, reset, release], [claim, release])))

    # Driving control store (single-slot and multi-slot syntaxes, IP 0 and IP 1)
    for txt in [
        "0 clk 3",
        "0 CMD 5",
        "0 data 7",
        "0 all 2",
        "0 4",
        "1 clk 2",
        "1 cmd 3",
        "1 data 1",
        "1 all 0",
        "bad syntax",
    ]:
        env.clear_trace()
        rc = env.sysfs_store("sdmmc_driving_control", txt)
        events = list(env.events)
        regs = env.riu_state()
        if txt == "0 data 7":
            regs[drive_reg] = decided(env, txt, env.riu[int(drive_reg, 16)], 0x1F, 0x37)
        elif txt == "1 cmd 3":	# the stock driver also takes pad 98 (its register 0xfd207d24) to level 0
            events[0] = decided(env, txt, events[0], ("pads", (("0xfd207d24", 92), ("0xfd207d28", 220))),
                                ("pads", (("0xfd207d28", 220),)))
            regs = env.align_pads((("0xfd207d24", 92),))
        elif txt == "1 data 1":	# and pad 99 (0xfd207d28)
            data = (("0xfd207d1c", 220), ("0xfd207d20", 220))
            rest = (("0xfd207d2c", 220), ("0xfd207d30", 220))
            events[0] = decided(env, txt, events[0], ("pads", data + (("0xfd207d28", 92),) + rest),
                                ("pads", data + (("0xfd207d24", 220),) + rest))
            regs = env.align_pads((("0xfd207d24", 92), ("0xfd207d28", 92)))
        out.append(("drv_" + txt, rc, events, regs))

    env.set_ios(0, 0, MMC_POWER_OFF, MMC_BUS_WIDTH_4, MMC_TIMING_SD_HS)
    env.clear_trace()
    env.set_ios(0, 48000000, MMC_POWER_UP, MMC_BUS_WIDTH_4, MMC_TIMING_SD_HS)
    regs = env.riu_state()
    regs[drive_reg] = decided(env, "drive after power-up", env.riu[int(drive_reg, 16)], 0x0F, 0x30)
    out.append(("drive_after_power_up", list(env.events), regs))

    for txt, err, vendor_regs in [
        ("0 all 8", -errno.EINVAL, {drive_reg: 0x3F}),
        ("0 all -1", -errno.EINVAL, {}),
        ("0 all 4294967296", -errno.EINVAL, {drive_reg: 0}),
        ("9 all 2", -errno.EINVAL, {}),
        ("2 all 2", -errno.ENODEV, {}),
    ]:
        env.clear_trace()
        rc = env.sysfs_store("sdmmc_driving_control", txt)
        out.append((txt, decided(env, txt, rc, len(txt), err), list(env.events),
                    decided(env, txt, env.riu_state(), vendor_regs, {})))

    return out


def case_sysfs_driving_single_slot(env):
    assert env.init_and_probe() == 0
    out = []
    for txt in ["clk 6", "CMD 2", "data 5", "all 1", "3", "bad"]:
        env.clear_trace()
        rc = env.sysfs_store("sdmmc_driving_control", txt)
        out.append(("s1_" + txt, rc, list(env.events), env.riu_state()))
    return out


def case_ip1_drive_unset(env):
    """IP 1 powered up with its command's or data's drive level unset in the DT (on 7.3: in the slot's pinctrl state).
    With the command's unset, the stock driver leaves the data pads at the level they had (1), ours gives them the
    data's (2). The data's unset: the stock driver passes 0xFFFFFFFF, its GPIO driver refuses it."""
    assert env.init_and_probe() == 0
    env.clear_trace()
    env.set_ios(1, 48000000, MMC_POWER_UP, MMC_BUS_WIDTH_4, MMC_TIMING_SD_HS)
    events = list(env.events)
    if env.dt["slot-cmd-driving"][1] == 0xFFFFFFFF:
        data = ("0xfd207800", "0xfd207804", "0xfd207df0", "0xfd207df4")	# SD1_D3, D2, D1, D0
        i = next(i for i, e in enumerate(events) if e[0] == "pads")
        regs, final = dict(events[i][1]), env.riu_state()
        got = tuple(regs[k] for k in data)
        levels = decided(env, "data with command unset", got, (244,) * 4, (372,) * 4)
        regs.update(zip(data, levels))
        final.update(zip(data, levels))
        events[i] = ("pads", tuple(sorted(regs.items())))
        return events, final
    return events, env.riu_state()


def case_pm_and_remove(env):
    assert env.init_and_probe() == 0
    env.set_ios(0, 20000000, MMC_POWER_UP, MMC_BUS_WIDTH_4, MMC_TIMING_SD_HS)
    env.set_ios(1, 40000000, MMC_POWER_UP, MMC_BUS_WIDTH_4, MMC_TIMING_SD_HS)
    clocks = (0xFD20710C, 0xFD207114)
    saved = [env.riu[addr] for addr in clocks]
    assert all(value != 0x40 for value in saved)
    out = []

    drv = env.pdrv + env.L['PDRV_DRIVER']
    pm = env.ko.u32(drv + env.L['DRV_PM'])
    dev = env.pdev + env.L['PDEV_DEV']
    for name, off in [
        ("prepare", env.L['PM_PREPARE']),
        ("suspend", env.L['PM_SUSPEND']),
        ("resume", env.L['PM_RESUME']),
        ("complete", env.L['PM_COMPLETE']),
        ("rt_suspend", env.L['PM_RT_SUSPEND']),
        ("rt_resume", env.L['PM_RT_RESUME']),
    ]:
        fn = env.ko.u32(pm + off)
        env.clear_trace()
        if name == "resume":
            for addr in clocks:
                env.riu[addr] = 0
        rc = s32(env.ko.call_addr(fn, [dev], label=f"pm_{name}")) if fn else 0
        regs = env.riu_state()
        if name == "resume":
            ip0, ip1 = (f"{addr:#010x}" for addr in clocks)
            regs[ip0] = decided(env, "IP0 resumed clock", regs[ip0], 0x40, saved[0])
            assert regs[ip1] == saved[1]
        out.append((name, rc if name != "complete" else 0, list(env.events), regs))

    # Remove + cleanup_module
    env.clear_trace()
    assert env.fire_cdz(200) == 1
    assert len(env.hotplug_pending) == 1
    rem = env.ko.u32(env.pdrv + env.L['PDRV_REMOVE'])
    rc_rem = s32(env.ko.call_addr(rem, [env.pdev], label="remove"))
    assert not env.hotplug_pending, "remove left queued hotplug behind"
    if env.ours:
        mask = env.events.index(("disable_irq", 200))
        cancel = env.events.index(("hotplug_cancel",), mask)
        assert mask < cancel < env.events.index(("free_irq", 200)) < env.events.index(("mmc_free_host", 0))
    env.ko.call("cleanup_module")
    # what the teardown releases; its order is each driver's own
    teardown = [event for event in env.events
                if event[0] in ("clk_disable", "clk_unprepare", "disable_irq")
                or event == ("device_init_wakeup", 0)]
    expected = [("device_init_wakeup", 0)]
    for idx in range(2):
        expected.extend([("clk_disable", 0xC100 + idx), ("clk_unprepare", 0xC100 + idx),
                         ("disable_irq", 200 + idx)])
    decided(env, "remove clock, wakeup and IRQ cleanup", Counter(teardown), Counter(), Counter(expected))
    out.append(("remove_cleanup", rc_rem, sorted((e for e in env.events if e not in teardown), key=repr),
                env.riu_state()))
    return out


def case_probe_cdz_irq_fail(env):
    return probe_irq_failure(env, 0, cdz=True)


def case_probe_sdio_on_ip2_rejected(env):
    rc = env.init_and_probe()
    return {"rc": rc, "hosts": len(env.mmc_hosts)}


def case_revcdz_fakecdz_and_pwr_high(env):
    assert env.init_and_probe() == 0
    out = []
    # defect of stock, fixed: with revcdz the probe arms the edge away from the pin's level; here both pins read
    # high (no padmux), the card in: ours falling, stock rising (toward the level), so a removal is not seen
    env.probe_edges = decided(env, "revcdz probe edges", env.probe_edges, [1, 1], [2, 2])
    out.append(("probe_edges", env.probe_edges))
    # Slot 0: revcdz=1, pwr-high-valid=1 -> power up drives high, power off drives low
    env.clear_trace()
    env.set_ios(0, 400000, MMC_POWER_UP, MMC_BUS_WIDTH_1, MMC_TIMING_LEGACY)
    env.set_ios(0, 0, MMC_POWER_OFF, MMC_BUS_WIDTH_1, MMC_TIMING_LEGACY)
    out.append(("pwr_high", list(env.events)))

    # get_cd on slot 0 (revcdz=1: high=present, low=absent) and slot 1 (fakecdz=1: always 1)
    get_cd0 = env.mmc_op(0, env.L['OPS_GET_CD'])
    get_cd1 = env.mmc_op(1, env.L['OPS_GET_CD'])
    env.gpio_in[85] = 1
    cd0_hi = s32(env.ko.call_addr(get_cd0, [env.mmc_hosts[0]], label="cd0_hi"))
    env.gpio_in[85] = 0
    cd0_lo = s32(env.ko.call_addr(get_cd0, [env.mmc_hosts[0]], label="cd0_lo"))
    env.gpio_in[90] = 1
    cd1_fake = s32(env.ko.call_addr(get_cd1, [env.mmc_hosts[1]], label="cd1_fake"))
    out.append(("cd_vals", cd0_hi, cd0_lo, cd1_fake))

    # Hotplug with revcdz=1 (pin low = removed -> arm rising edge)
    env.clear_trace()
    env.gpio_in[85] = 0
    env.fire_cdz(200)
    env.run_hotplug()
    out.append(("hp_rev_rem", list(env.events)))
    return out


def case_cmd52_abort_and_delayed_reset(env):
    env.hw_rst_delay_reads = 3
    assert env.init_and_probe() == 0
    env.set_ios(0, 48000000, MMC_POWER_UP, MMC_BUS_WIDTH_4, MMC_TIMING_SD_HS)
    env.set_ios(0, 48000000, MMC_POWER_ON, MMC_BUS_WIDTH_4, MMC_TIMING_SD_HS)
    out = []

    # CMD52 I/O abort (arg 0x80000C00)
    env.clear_trace()
    env.hw_sd_sts = 0
    r1 = env.request(0, 52, 0x80000C00, MMC_RSP_R1)
    out.append(("cmd52_abort", r1, list(env.events)))

    # Multi-block read with stop command returning error (STS_CMD_NO_RSP on stop)
    env.clear_trace()
    env.hw_sd_sts = 0x0008
    r2 = env.request(0, 18, 0, MMC_RSP_R1,
                     data_spec={"blksz": 512, "blocks": 2, "flags": MMC_DATA_READ, "sg_lens": [1024]},
                     stop_spec={"opcode": 12, "arg": 0, "flags": MMC_RSP_R1B})
    r2["stop_error"] = decided(env, "CMD12 timeout", r2["stop_error"], 0x08, -errno.ETIMEDOUT)
    out.append(("stop_err", r2, env.sysfs_show("get_sdmmc0_status")))
    return out


CASES = [
    ("probe_board_padmux_on", case_probe_board_padmux_on, {"padmux_active": 1}),
    (
        "probe_padmux_off_2slots_sd30",
        case_probe_padmux_off_2slots_sd30,
        {
            "padmux_active": 0,
            "dt_props": {
                "slotnum": [2],
                "slot-support-sd30": [1, 0, 0],
                "slot-pad-orders": [1, 2, 0],
                "slot-pwr-gpios": [22, 23, 0],
                "slot-cdzs-gpios": [85, 90, 0],
            },
        },
    ),
    (
        "probe_sdio_and_nonremovable",
        case_probe_sdio_and_errors,
        {
            "padmux_active": 1,
            "dt_props": {
                "slotnum": [2],
                "slot-sdio-use": [0, 1, 0],
                "slot-sdio-use-1bit": [0, 1, 0],
                "slot-removable": [1, 0, 1],
                "slot-intcdzs": [1, 0, 1],
                "slot-fakecdzs": [0, 1, 0],
                "revcdz": [1],
                "slot-en-pwr-high-valid": [1, 0, 0],
            },
        },
    ),
    (
        "probe_missing_dt",
        case_probe_missing_dt,
        {"dt_props": {"slotnum": None}},
    ),
    (
        "probe_irq_fail",
        case_probe_irq_fail,
        {"padmux_active": 1},
    ),
    (
        "set_ios_clocks_timings",
        case_set_ios_clocks_timings,
        {"dt_props": {"slot-support-sd30": [1, 0, 0], "slot-max-clks": [200000000, 48000000, 48000000]}},
    ),
    (
        "set_ios_ip1_and_clkphase",
        case_set_ios_ip1_and_clkphase,
        {
            "padmux_active": 0,
            "dt_props": {
                "slotnum": [2],
                "slot-en-clk-phase": [1, 0, 0],
                "slot-tx-clk-phase": [2, 0, 0],
                "slot-rx-clk-phase": [3, 0, 0],
                "slot-pad-orders": [1, 3, 0],
            },
        },
    ),
    ("requests_nodata_and_adma", case_requests_nodata_and_adma, {}),
    ("request_errors", case_request_errors, {}),
    (
        "uhs_voltage_and_tuning",
        case_uhs_voltage_and_tuning,
        {"dt_props": {"slot-support-sd30": [1, 0, 0], "slot-max-clks": [200000000, 48000000, 48000000]}},
    ),
    (
        "cdz_hotplug_sdio_and_getcd",
        case_cdz_hotplug_sdio_and_getcd,
        {
            "dt_props": {
                "slot-sdio-use": [0, 1, 0],
            },
        },
    ),
    (
        "sysfs_driving_and_reset",
        case_sysfs_driving_and_reset,
        {
            "padmux_active": 0,
            "dt_props": {
                "slotnum": [2],
                "slot-support-sd30": [1, 0, 0],
                "slot-pad-orders": [1, 2, 0],
                "slot-cdzs-gpios": [85, 90, 0],
            },
        },
    ),
    (
        "sysfs_driving_single_slot",
        case_sysfs_driving_single_slot,
        {"dt_props": {"slotnum": [1], "slot-support-sd30": [1, 0, 0]}},
    ),
    (
        "ip1_drive_command_unset",
        case_ip1_drive_unset,
        {"dt_props": {"slot-cmd-driving": [3, 0xFFFFFFFF, 0], "slot-data-driving": [3, 2, 0]}},
    ),
    (
        "ip1_drive_data_unset",
        case_ip1_drive_unset,
        {"dt_props": {"slot-cmd-driving": [3, 2, 0], "slot-data-driving": [3, 0xFFFFFFFF, 0]}},
    ),
    (
        "pm_and_remove",
        case_pm_and_remove,
        {"dt_props": {"slotnum": [2], "slot-cdzs-gpios": [85, 90, 0]}},
    ),
    (
        "probe_cdz_irq_fail",
        case_probe_cdz_irq_fail,
        {"padmux_active": 1},
    ),
    ("probe_second_slot_fail", case_probe_second_slot_fail, {}),
    ("probe_third_slot_fail", case_probe_third_slot_fail, {"padmux_active": 0, "dt_props": {"slotnum": [3]}}),
    (
        "probe_sdio_on_ip2_rejected",
        case_probe_sdio_on_ip2_rejected,
        {"dt_props": {"slotnum": [3], "slot-sdio-use": [0, 0, 1]}},
    ),
    (
        "revcdz_fakecdz_and_pwr_high",
        case_revcdz_fakecdz_and_pwr_high,
        {
            "padmux_active": 0,
            "dt_props": {
                "slotnum": [2],
                "revcdz": [1],
                "slot-fakecdzs": [0, 1, 0],
                "slot-en-pwr-high-valid": [1, 0, 0],
                "slot-cdzs-gpios": [85, 90, 0],
                "slot-pwr-gpios": [22, 23, 0],
            },
        },
    ),
    (
        "cmd52_abort_and_delayed_reset",
        case_cmd52_abort_and_delayed_reset,
        {},
    ),
]


def main():
    ap = argparse.ArgumentParser(description="Compare microcam_sdmmc.ko against vendor kdrv_sdmmc.ko under Unicorn")
    ap.add_argument("--vendor", default=DEFAULT_VENDOR_KO)
    ap.add_argument("--ours", default=DEFAULT_OURS_KO)
    ap.add_argument("--only", help="run only cases matching substring")
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()

    failed = 0
    ran = 0
    v73 = klayout.release(args.ours) != "4.9.227"
    for name, fn, kw in CASES:
        if args.only and args.only not in name:
            continue
        if v73 and kw.get("padmux_active") == 0:	# the slots' pads by number: 4.9 only
            print(f"SKIP {name}: padmux off, 4.9 only")
            continue
        ran += 1
        try:
            rv, ro = run_both(args.vendor, args.ours, fn, **kw)
            diffs = diff_objs(rv, ro)
        except Exception as e:
            failed += 1
            print(f"FAIL {name}: exception: {type(e).__name__}: {e}")
            if args.verbose:
                import traceback
                traceback.print_exc()
            continue
        if diffs:
            failed += 1
            print(f"FAIL {name}: {len(diffs)} diff(s)")
            for d in diffs[:20]:
                print("  ", d)
            if len(diffs) > 20:
                print(f"  ... ({len(diffs) - 20} more)")
        else:
            print(f"PASS {name}")
    print(f"\n{ran - failed}/{ran} passed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()

"""The CMDQ hardware under Unicorn, for every world that runs a block on it (mhal-scl-jpe-cmdq.md §2.4–2.10).

One executor per engine runs commands in order: a write goes to the world, a wait holds until its trigger-bus event, a
poll until its register matches. Two things feed it: a stand-in of the CMDQ block's service table (a world that
replaces the block hands it the calls), and the engine itself, which reads its commands from memory when software kicks
it through its registers — the ring from its last stop to the write pointer, or in direct mode its buffer whole.

A world gives: riu_rd16 / riu_wr16 and on_mmio_write_range (MhalEmu), command_write(address, value, mask) for a
register write a command makes outside the CMDQ banks, now_us, rec(kind, ...), and miu_to_va(miu) for the memory the
engines read; fire_irq(irq) and irq_lines (MhalEmu) for the engines' error interrupt, which the world looks at through
expire() when its time has moved. A command addresses a register as the RIU byte address bank << 8 | reg << 1."""
import struct
from collections import deque

from mhal_emu import RIU_VA

BANKS = (0x1120, 0x1123, 0x1124, 0x1125, 0x1126, 0x1127, 0x1128, 0x1129)    # engines 0–7, §2.1
# The trigger-bus events, their API numbers by bit (§2.8); event 99 is ISP_TRIG | ISP_VSYNC.
EVENTS = {0x0001: 25, 0x0002: 30, 0x0004: 31, 0x0008: 32, 0x0010: 22, 0x0020: 21, 0x0040: 29, 0x0080: 33,
          0x0100: 34, 0x0200: 7, 0x0400: 35, 0x0800: 36, 0x1000: 37, 0x2000: 38, 0x4000: 26, 0x8000: 1, 0x0003: 99}
WRITE, WAIT, POLL_EQ, POLL_NEQ = 0x10, 0x20, 0x30, 0xb0
IDLE = 1 << 11              # reg 45
TIMEOUT = 1 << 8            # reg 44 / 47 / 48: a command ran past the engine's timeout
TYPES = {'write': 0x10, 'wait': 0x20}     # reg 3d: the type of the command that timed out; a poll gives its own
CLOCK_MHZ = 432             # the engines' clock, the DT default
IRQ = (0x31,) * 4 + (0x77,) * 4             # each engine's interrupt line (DT sstar,cmdq<id>)


def engine_of(address):
    """The engine whose bank a command's address is in, or None."""
    bank = address >> 8
    return BANKS.index(bank) if bank in BANKS else None


class Executor:
    """One engine's commands, run in order."""

    def __init__(self, world, write, read, timeout=None):
        self.world, self.write, self.read, self.timeout = world, write, read, timeout
        self.pending = deque()
        self.applied = []
        self.progress = lambda: None
        self.blocked = None             # [the head command, the time it began to hold, timed out]

    def run(self, event=None):
        while self.pending:
            kind, *args = self.pending[0]
            if kind == 'wait':
                if args[0] != event:
                    break
                event = None
            elif kind == 'poll':
                address, value, mask, eq = args
                if ((self.read(address) & mask) == (value & mask)) != bool(eq) and not (
                        self.timeout and self.timeout(address)):
                    break
            elif kind == 'write':
                self.write(*args)
            elif kind == 'delay':
                self.world.now_us += (args[0] + 999) // 1000
            else:
                raise AssertionError(f'CMDQ command {kind}')
            self.applied.append(self.pending.popleft())
        head = self.pending[0] if self.pending else None
        if head is None:
            self.blocked = None
        elif not self.blocked or self.blocked[0] is not head:
            self.blocked = [head, self.world.now_us, False]
        self.progress()


class Engines:
    """The eight engines behind their register banks."""

    def __init__(self, world):
        self.world = world
        self.queues = [Executor(world, self.command_write, self.read, self._timeout_of(i)) for i in range(8)]
        self.fetch = [0] * 8            # MIU address the ring is read from next
        self.where = [deque() for _ in range(8)]    # each pending command's MIU address
        for i, bank in enumerate(BANKS):
            self.queues[i].progress = lambda i=i: self._status(i)
            world.on_mmio_write_range(RIU_VA + (bank << 9), RIU_VA + (bank + 1 << 9), self._cpu_write)
            # Start (bit 1) and latch (bit 8) are triggers: they read back as 0.
            world.on_mmio_read(RIU_VA + (bank << 9) + (3 << 2), lambda *_, bank=bank: world.riu_wr16(
                bank, 3, world.riu_rd16(bank, 3) & ~0x102))

    # ---- registers ----

    def rd32(self, i, reg):
        return self.world.riu_rd16(BANKS[i], reg + 1) << 16 | self.world.riu_rd16(BANKS[i], reg)

    def _miu(self, i, reg):
        return self.rd32(i, reg) << 4 | (0x80000000 if self.world.riu_rd16(BANKS[i], 0x10) & 2 else 0)

    def read(self, address):
        return self.world.riu_rd16(address >> 8, (address & 0xff) >> 1)

    def command_write(self, address, value, mask):
        i = engine_of(address)
        if i is None:
            self.world.command_write(address, value, mask)
            return
        reg = (address & 0xff) >> 1
        self.world.rec('cmdq-engine', BANKS[i], reg, value, mask)
        new = self.world.riu_rd16(BANKS[i], reg) & ~mask | value & mask
        self.world.riu_wr16(BANKS[i], reg, new)
        self._register(i, reg, new)

    def _cpu_write(self, env, address, size, value):
        """A CPU store into an engine bank, seen before it lands: the value comes with it."""
        offset = address - RIU_VA
        bank, reg = offset >> 9, (offset & 0x1ff) >> 2
        if size == 2 and not offset & 3:
            self._register(BANKS.index(bank), reg, value)

    def _register(self, i, reg, value):
        if reg == 0x31 and not value & 1:           # soft reset: the ring from its start, nothing pending
            self.fetch[i] = self._miu(i, 0x04)
            self.queues[i].pending.clear()
            self._status(i)
        elif reg == 0x03:
            if value & 2:
                self.kick(i)
            if value & 0x100:                       # latch the read pointer
                self._status(i)
        elif reg == 0x48:                           # interrupt clear
            bank = BANKS[i]
            self.world.riu_wr16(bank, 0x44, self.world.riu_rd16(bank, 0x44) & ~value)

    def _status(self, i):
        """The read pointer (0a/0b) at the first command not run, and the idle bit."""
        where, pending = self.where[i], self.queues[i].pending
        while len(where) > len(pending):
            where.popleft()
        read = (where[0] if where else self.fetch[i]) & 0x7fffffff
        bank = BANKS[i]
        self.world.riu_wr16(bank, 0x0a, read >> 4 & 0xffff)
        self.world.riu_wr16(bank, 0x0b, read >> 20)
        status = self.world.riu_rd16(bank, 0x45)
        self.world.riu_wr16(bank, 0x45, status & ~IDLE if pending else status | IDLE)

    # ---- the error interrupt ----

    def expire(self):
        """The engines' timeout as the world's time has moved: a wait, or a poll of another register, held past the
        engine's timeout raises the timeout status once (reg 44 bit 8, reg 3d its type) and its interrupt when bit 8
        is unmasked in 47, and holds on until its event. On the camera a wait held by a stopped sensor raised one
        interrupt about 1 s on, and the commands after it ran only when frames came back (2026-12-02)."""
        for i, queue in enumerate(self.queues):
            blocked = queue.blocked
            if (not blocked or blocked[2] or not queue.pending or queue.pending[0] is not blocked[0]
                    or self.world.now_us - blocked[1] < self.timeout_us(i)):
                continue
            blocked[2] = True
            bank, command = BANKS[i], blocked[0]
            kind = TYPES.get(command[0]) or (0x30 if command[4] else 0xb0)
            self.world.riu_wr16(bank, 0x3d, self.world.riu_rd16(bank, 0x3d) & ~0xff | kind)
            self.world.riu_wr16(bank, 0x44, self.world.riu_rd16(bank, 0x44) | TIMEOUT)
            self.world.rec('cmdq-timeout', i, *command)
            if not self.world.riu_rd16(bank, 0x47) & TIMEOUT and self.world.irq_lines.get(IRQ[i]):
                self.world.fire_irq(IRQ[i])

    def timeout_us(self, i):
        """The engine's timeout, which the CMDQ block programs (28 the amount's low half, 29 the base and its high
        bits; four clocks a tick)."""
        reg28, reg29 = (self.world.riu_rd16(BANKS[i], r) for r in (0x28, 0x29))
        ticks = (reg29 >> 8) * ((reg29 & 0xf) << 16 | reg28)
        return (ticks * 4000 // CLOCK_MHZ + 999) // 1000

    # ---- commands ----

    def kick(self, i):
        """Read the commands the kick hands over: in ring mode from the last stop to the write pointer, in direct
        mode the buffer from its start to its end."""
        start, end = self._miu(i, 0x04), self._miu(i, 0x06)
        if self.world.riu_rd16(BANKS[i], 0x02) & 6:
            at, stop, wrap = self.fetch[i], self._miu(i, 0x08), end + 16
        else:
            at, stop, wrap = start, end, None
        commands = []
        while at != stop:
            lo, hi = struct.unpack('<II', self.world.ko.read(self.world.miu_to_va(at), 8))
            command = decode(lo, hi)
            if command:
                commands.append((at, command))
            at += 8
            if at == wrap:
                at = start
        self.fetch[i] = stop
        queue = self.queues[i]
        for at, command in commands:
            kind = 'cmdq-engine' if command[0] != 'wait' and engine_of(command[1]) is not None else 'cmdq-command'
            self.world.rec(kind, *command)
            queue.pending.append(command)
            self.where[i].append(at)
        self.world.rec('cmdq-kick', len(commands))
        queue.run()

    def _timeout_of(self, i):
        def timeout(address):
            """A poll of the engine's own register waits for nothing: it ends at the engine's timeout, which the
            CMDQ block's delay programs."""
            if engine_of(address) != i:
                return False
            self.world.now_us += self.timeout_us(i)
            return True
        return timeout


def decode(lo, hi):
    """One 8-byte command as the executor runs it; None for a null (§2.6)."""
    kind, address = hi >> 24, (hi & 0xffffff) << 1
    value, field = lo >> 16, lo & 0xffff
    if kind == WRITE:
        return ('write', address, value, 0xffff if field == 0xffff else field ^ 0xffff)
    if kind == WAIT:
        return ('wait', EVENTS[field ^ 0xffff])
    if kind in (POLL_EQ, POLL_NEQ):
        return ('poll', address, value, field ^ 0xffff, int(kind == POLL_EQ))
    if kind == 0 and hi == 0:
        return None
    raise AssertionError(f'CMDQ command type {kind:#x} at {hi:#010x}')

"""The world around mhal's HDMITX block under Unicorn: threads, timers, wait queues, semaphores, GPIOs, a DDC sink.

mhal_emu.py runs one call to its end; HDMITX needs more: its kernel thread waits on an event group, a 100 ms timer
posts hot-plug events, the attribute end polls the state machine, the EDID is read bit by bit over two GPIOs. This
module plays them on one virtual clock: a blocking call (sleep, schedule_timeout, a taken semaphore or mutex, a thread
stop) saves the caller's CPU context and the scheduler runs whatever is ready — another thread, a due timer, queued
work — until the caller may go on. Nothing ends at once: a wait lasts until its event or its timeout.

The DDC sink answers on the bus the two GPIOs make (address 0x50 EDID, 0x30 segment pointer) and records every
transaction, so the bus traffic of two modules can be compared byte by byte.

usage (as a library, from mhal_hdmitx_compare.py):
  w = World(ko_path, edid=bytes, dt=...)
  w.call('MhalHdmitxCreateInstance', [hp, 0]); w.advance(250)"""
import struct

from unicorn.arm_const import UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_SP, \
    UC_ARM_REG_LR, UC_ARM_REG_PC

from mhal_emu import MhalEmu, fmt_c
from koload import STACK, STACK_SZ, RET

ARGS = (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3)
HZ_MS = 10			# one jiffy (HZ = 100)
PIN_HPD, PIN_SDA, PIN_SCL = 131, 132, 133


class Blocked(Exception):
    pass


class Thread:
    def __init__(self, name, fn, args, stack_top, atomic=False):
        self.name, self.fn, self.args, self.stack_top, self.atomic = name, fn, list(args), stack_top, atomic
        self.ctx = None
        self.started = False
        self.state = 'ready'		# ready | blocked | done
        self.wake_at = None		# virtual µs, for a timed wait
        self.wait = None		# ('wq', addr) | ('sem', addr) | ('mutex', addr) | ('join', thread) | ('sleep',)
        self.retval = 0
        self.stop = False
        self.result = None
        self.wq = None			# wait-queue head between prepare_to_wait_event and finish_wait


class Ddc:
    """A DDC sink on the software I²C bus: EDID at 0x50 (8-bit 0xA0/0xA1), E-DDC segment pointer at 0x30 (0x60)."""

    def __init__(self, edid=b'', present=True):
        self.edid = bytes(edid)
        self.present = present
        self.drive = {PIN_SCL: None, PIN_SDA: None}	# master: None = released (input), else the driven level
        self.slave_sda = 1
        self.state = 'idle'
        self.bits = 0
        self.byte = 0
        self.addr = None
        self.seg = 0
        self.off = 0
        self.txns = []
        self.cur = None
        self.levels = (1, 1)

    def level(self, pin):
        if pin == PIN_SCL:
            return 1 if self.drive[PIN_SCL] is None else self.drive[PIN_SCL]
        m = 1 if self.drive[PIN_SDA] is None else self.drive[PIN_SDA]
        return m & self.slave_sda

    def _read_byte(self):
        i = self.seg * 256 + self.off
        self.off = (self.off + 1) & 0xFF
        return self.edid[i] if i < len(self.edid) else 0xFF

    def update(self):
        scl, sda = self.level(PIN_SCL), self.level(PIN_SDA)
        oscl, osda = self.levels
        self.levels = (scl, sda)
        if scl and oscl and osda and not sda:
            self._start()
        elif scl and oscl and not osda and sda:
            self._stop()
        elif scl and not oscl:
            self._rise(sda)
        elif oscl and not scl:
            self._fall()
        if self.levels != (self.level(PIN_SCL), self.level(PIN_SDA)):
            self.levels = (self.level(PIN_SCL), self.level(PIN_SDA))

    def _start(self):
        self.cur = {'addr': None, 'w': [], 'r': [], 'nack': False}
        self.txns.append(self.cur)
        self.state, self.bits, self.byte, self.addr = 'rx', 0, 0, None
        self.slave_sda = 1

    def _stop(self):
        self.state = 'idle'
        self.slave_sda = 1
        self.cur = None
        self.seg = 0			# E-DDC: the segment pointer lasts until the next STOP

    def _rise(self, sda):
        if self.state == 'rx':
            self.byte = ((self.byte << 1) | sda) & 0xFF
            self.bits += 1
        elif self.state == 'tx_ack':
            self.master_ack = (sda == 0)
            if self.cur is not None:
                self.cur['r'].append((self.cur.pop('pending'), self.master_ack))

    def _fall(self):
        st = self.state
        if st == 'rx' and self.bits == 8:
            b = self.byte
            ack = self.present
            if self.addr is None:
                self.addr = b
                if self.cur is not None:
                    self.cur['addr'] = b
                ack = self.present and (b >> 1) in (0x50, 0x30)
            else:
                if self.cur is not None:
                    self.cur['w'].append(b)
                if self.addr == 0x60:
                    self.seg = b
                elif self.addr == 0xA0:
                    self.off = b
            if not ack and self.cur is not None:
                self.cur['nack'] = True
            self.slave_sda = 0 if ack else 1
            self.state = 'rx_ack' if ack else 'nak'
        elif st == 'rx_ack':
            self.slave_sda = 1
            if self.addr & 1:
                self._load()
            else:
                self.state, self.bits, self.byte = 'rx', 0, 0
        elif st == 'tx':
            if self.bits < 8:
                self.slave_sda = (self.txbyte >> (7 - self.bits)) & 1
                self.bits += 1
            else:
                self.slave_sda = 1
                self.state = 'tx_ack'
        elif st == 'tx_ack':
            if getattr(self, 'master_ack', False):
                self._load()
            else:
                self.state = 'nak'
        elif st == 'nak':
            self.slave_sda = 1

    def _load(self):
        self.txbyte = self._read_byte()
        if self.cur is not None:
            self.cur['pending'] = self.txbyte
        self.slave_sda = (self.txbyte >> 7) & 1
        self.bits = 1
        self.state = 'tx'

    def summary(self):
        out = []
        for t in self.txns:
            out.append((t['addr'], tuple(t['w']), tuple(t['r']), t['nack']))
        return out


class World(MhalEmu):
    def __init__(self, ko_path, *, edid=b'', ddc_present=True, hpd=1, rx_sense=0, dt=None, extra_handlers=None):
        self.ddc = Ddc(edid, ddc_present)
        self.hpd = hpd
        self.gpio_ops = []		# [(op, pin, value)] other than the two DDC pins' bit-banging
        self.gpio_requested = {}
        self.threads = []
        self.timers = {}		# timer struct addr -> [due_us, fn, data] or None
        self.timer_log = []		# [('add', ms) | ('del',)]
        self.thread_log = []		# [('create', name) | ('stop', name)]
        self.work = []
        self.cur = None
        self.yielding = False
        self.i2c_msgs = []
        h = {
            'CamOsMsSleep': self._h_msleep, 'CamOsMsDelay': self._h_msdelay,
            'CamOsUsSleep': self._h_ussleep, 'CamOsUsDelay': self._h_usdelay,
            'msleep': self._h_msleep,
            'CamOsTsemInit': self._h_sem_init, 'CamOsTsemDeinit': lambda m, a: 0,
            'CamOsTsemDown': self._h_sem_down, 'CamOsTsemUp': self._h_sem_up,
            'CamOsMutexInit': self._h_mutex_init, 'CamOsMutexDestroy': lambda m, a: 0,
            'CamOsMutexLock': self._h_mutex_lock, 'CamOsMutexUnlock': self._h_mutex_unlock,
            '__mutex_init': self._h_mutex_init, 'mutex_destroy': lambda m, a: 0,
            'mutex_lock': self._h_mutex_lock, 'mutex_unlock': self._h_mutex_unlock,
            'CamOsThreadCreate': self._h_thread_create, 'CamOsThreadStop': self._h_thread_stop,
            'CamOsThreadShouldStop': self._h_should_stop, 'CamOsThreadWakeUp': self._h_thread_wake,
            'kthread_should_stop': self._h_kthread_should_stop,
            'kthread_create_on_node': self._h_kthread_create,
            'wake_up_process': self._h_wake_up_process,
            'kthread_stop': self._h_thread_stop,
            'init_timer_key': self._h_timer_init,
            'mod_timer': self._h_mod_timer,
            'del_timer_sync': self._h_timer_del,
            'del_timer': self._h_timer_del,
            # udelay(n) asks for n * UDELAY_MULT loops; UDELAY_MULT for HZ 100
            '__emu_const_udelay': lambda m, a: self._h_const_udelay(a[0]),
            'ktime_get_ts64': lambda m, a: m.write(a[0], struct.pack('<qi', self.now_us // 1000000,
                                                                     (self.now_us % 1000000) * 1000)) or 0,
            'ktime_get': lambda m, a: ((self.now_us * 1000) & 0xFFFFFFFF, (self.now_us * 1000) >> 32),
            'CamOsTimerInit': self._h_timer_init, 'CamOsTimerAdd': self._h_timer_add,
            'CamOsTimerDeleteSync': self._h_timer_del, 'CamOsTimerDelete': self._h_timer_del,
            'CamOsGetMonotonicTime': self._h_time, 'CamOsGetTimeOfDay': self._h_time,
            '__init_waitqueue_head': lambda m, a: 0, 'init_wait_entry': lambda m, a: 0,
            'prepare_to_wait_event': self._h_prepare, 'finish_wait': self._h_finish,
            'schedule_timeout': self._h_schedule_timeout, 'schedule': self._h_schedule,
            '__wake_up': self._h_wake_up, '__msecs_to_jiffies': lambda m, a: (a[0] + HZ_MS - 1) // HZ_MS,
            'CamCreatesiglethreadWorkqueue': lambda m, a: m.alloc(bytes(64)),
            'queue_work_on': self._h_queue_work,
            'request_threaded_irq': self._h_request_irq,
            # camdriver_gpio_*(chip, pin[, value]): the chip argument is NULL on this platform
            'camdriver_gpio_request': lambda m, a: self._h_gpio_request(m, a[1:]),
            'camdriver_gpio_direction_output': lambda m, a: self._h_gpio_out(m, a[1:]),
            'camdriver_gpio_direction_input': lambda m, a: self._h_gpio_in(m, a[1:]),
            'camdriver_gpio_get': lambda m, a: self._h_gpio_get(m, a[1:]),
            'camdriver_gpio_to_irq': lambda m, a: 0x200 + a[1],
            'i2c_get_adapter': lambda m, a: m.alloc(struct.pack('<I', a[0]) + bytes(60)),
            'i2c_put_adapter': lambda m, a: 0,
            'i2c_transfer': self._h_i2c_transfer,
            'strsep': self._h_strsep,
            'CamDeviceUnregister': lambda m, a: 0,
        }
        if extra_handlers:
            h.update(extra_handlers)
        super().__init__(ko_path, extra_handlers=h, dt=dt, extra_data={'jiffies': 4})
        self.time_marks = []        # indices into mmio_writes where the clock moved on
        self.gpio_dir = {}          # pin -> 'in' / 'out' as last set
        self.now_us = 0
        self.mutexes = {}
        self.sems = {}
        self.wr16_riu = None
        self.riu_wr16(0x145A, 0x18, rx_sense)

    # ---- the scheduler ----

    def _stack(self, size=0x8000):
        base = self.ko.alloc(bytes(size), align=16)
        return base + size - 64

    def _sync_jiffies(self):
        if 'jiffies' in self.ko.syms:
            self.ko.write(self.ko.syms['jiffies'], struct.pack('<I', (self.now_us // (HZ_MS * 1000)) & 0xFFFFFFFF))

    def _run(self, t, limit=400_000_000):
        u = self.u
        prev = self.cur
        self._sync_jiffies()
        self.cur = t
        if not t.started:
            t.started = True
            sp = t.stack_top
            extra = t.args[4:]
            sp = (sp - 4 * len(extra)) & ~7
            for i, v in enumerate(extra):
                u.mem_write(sp + 4 * i, struct.pack('<I', v & 0xFFFFFFFF))
            for reg, v in zip(ARGS, t.args[:4] + [0] * (4 - min(4, len(t.args)))):
                u.reg_write(reg, v & 0xFFFFFFFF)
            u.reg_write(UC_ARM_REG_SP, sp)
            u.reg_write(UC_ARM_REG_LR, RET | 1)
            pc = t.fn if isinstance(t.fn, int) else self.ko.syms[t.fn]
        else:
            u.context_restore(t.ctx)
            u.reg_write(UC_ARM_REG_R0, t.retval & 0xFFFFFFFF)
            pc = u.reg_read(UC_ARM_REG_LR)
        self.yielding = False
        self.ko.stop = None
        try:
            u.emu_start(pc | 1, RET, count=limit)
        except Exception as e:
            self.cur = prev
            raise RuntimeError(f'{t.name}: {e} at pc={u.reg_read(UC_ARM_REG_PC):#x}')
        self.cur = prev
        if self.yielding:
            t.ctx = u.context_save()
            t.state = 'blocked'
            if t.atomic:
                raise RuntimeError(f'{t.name}: blocked in atomic context ({t.wait})')
            return 'blocked'
        if u.reg_read(UC_ARM_REG_PC) & ~1 != RET:
            raise RuntimeError(f'{t.name}: stopped at {u.reg_read(UC_ARM_REG_PC):#x}: {self.ko.stop}')
        t.state = 'done'
        t.result = u.reg_read(UC_ARM_REG_R0)
        for o in self.threads + [self._main]:
            if o is not None and o.state == 'blocked' and o.wait == ('join', t):
                self._wake(o, 0)
        return 'done'

    def _block(self, wait, wake_at=None):
        t = self.cur
        if t is None:
            raise RuntimeError('blocking call outside a scheduled thread')
        t.wait, t.wake_at = wait, wake_at
        self.yielding = True
        self.u.emu_stop()

    def _wake(self, t, retval):
        t.state, t.retval = 'ready', retval
        t.wait_done = t.wait
        t.wait, t.wake_at = None, None

    _main = None

    def call(self, fn, args=(), limit=400_000_000, max_ms=None):
        """Run fn(args) as the main thread; blocking calls let threads, timers and work run meanwhile."""
        if self.cur is not None:
            raise RuntimeError('nested call')
        main = Thread('main:' + str(fn), fn, args, STACK + STACK_SZ - 0x1000)
        self._main = main
        deadline = None if max_ms is None else self.now_us + int(max_ms * 1000)
        try:
            while True:
                if self._run(main, limit) == 'done':
                    self._settle(lambda: False, idle_ok=True)
                    return main.result
                self._settle(lambda: main.state == 'ready', until_us=deadline)
                if main.state != 'ready':
                    raise RuntimeError(f'hung after {max_ms} ms waiting on {main.wait}')
        finally:
            self._main = None

    def advance(self, ms):
        """Let ms of virtual time pass with no main call: threads, timers and work run as they come due."""
        self._settle(lambda: False, until_us=self.now_us + int(ms * 1000))

    def _settle(self, done, until_us=None, idle_ok=False):
        while True:
            ran = False
            for t in list(self.threads):
                if t.state == 'ready':
                    self._run(t)
                    ran = True
            while self.work:
                fn, arg = self.work.pop(0)
                self._run(Thread('work', fn, [arg], self._stack(), atomic=False))
                ran = True
            if done():
                return
            if ran:
                continue
            if idle_ok:
                return
            due = [t.wake_at for t in self.threads + [self._main] if t is not None and t.state == 'blocked'
                   and t.wake_at is not None]
            due += [v[0] for v in self.timers.values() if v]
            nxt = min(due) if due else None
            if until_us is not None and (nxt is None or nxt > until_us):
                self.now_us = max(self.now_us, until_us)
                return
            if nxt is None:
                waits = [(t.name, t.wait) for t in self.threads + [self._main] if t and t.state == 'blocked']
                raise RuntimeError(f'deadlock: nothing will wake {waits}')
            self.now_us = max(self.now_us, nxt)
            for addr, v in sorted(self.timers.items(), key=lambda kv: kv[1][0] if kv[1] else 1 << 62):
                if v and v[0] <= self.now_us:
                    self.timers[addr] = None
                    self.__dict__.setdefault('timer_fns_seen', set()).add(v[1])
                    self._run(Thread('timer', v[1], [v[2]], self._stack(), atomic=True))
            for t in self.threads + [self._main]:
                if t is not None and t.state == 'blocked' and t.wake_at is not None and t.wake_at <= self.now_us:
                    self._wake(t, 0)

    # ---- the clock: a write log index is marked wherever time passes ----

    @property
    def now_us(self):
        return self._now_us

    @now_us.setter
    def now_us(self, v):
        if v != getattr(self, '_now_us', v):
            self.time_marks.append(len(self.mmio_writes))
        self._now_us = v

    # ---- blocking primitives ----

    def _h_msleep(self, m, a):
        self.sleeps.append(('ms', a[0]))
        self._block(('sleep',), self.now_us + a[0] * 1000)

    def _h_msdelay(self, m, a):
        self.sleeps.append(('msdelay', a[0]))
        self._block(('sleep',), self.now_us + a[0] * 1000)

    def _h_ussleep(self, m, a):
        self.sleeps.append(('us', a[0]))
        self._block(('sleep',), self.now_us + a[0])

    def _h_const_udelay(self, xloops):
        us = max(xloops // (2147 * (1000 // HZ_MS) + 483648 * (1000 // HZ_MS) // 1000000), 1)
        self.sleeps.append(('usdelay', us))
        self.now_us += us
        return 0

    def _h_usdelay(self, m, a):
        self.sleeps.append(('usdelay', a[0]))
        self.now_us += a[0]
        return 0

    def _h_sem_init(self, m, a):
        self.sems[a[0]] = a[1]
        return 0

    def _h_sem_down(self, m, a):
        if self.sems.get(a[0], 0) > 0:
            self.sems[a[0]] -= 1
            return 0
        self._block(('sem', a[0]))

    def _h_sem_up(self, m, a):
        for t in self.threads + [self._main]:
            if t is not None and t.state == 'blocked' and t.wait == ('sem', a[0]):
                self._wake(t, 0)
                return 0
        self.sems[a[0]] = self.sems.get(a[0], 0) + 1
        return 0

    def _h_mutex_init(self, m, a):
        self.mutexes[a[0]] = None
        self.mutex_ops.append(('init', a[0]))
        return 0

    def _h_mutex_lock(self, m, a):
        self.mutex_ops.append(('lock', a[0]))
        if self.mutexes.get(a[0]) is None:
            self.mutexes[a[0]] = self.cur
            return 0
        if self.mutexes[a[0]] is self.cur:
            raise RuntimeError(f'{self.cur.name}: recursive lock of mutex {a[0]:#x}')
        self._block(('mutex', a[0]))

    def _h_mutex_unlock(self, m, a):
        self.mutex_ops.append(('unlock', a[0]))
        for t in self.threads + [self._main]:
            if t is not None and t.state == 'blocked' and t.wait == ('mutex', a[0]):
                self.mutexes[a[0]] = t
                self._wake(t, 0)
                return 0
        self.mutexes[a[0]] = None
        return 0

    def _h_thread_create(self, m, a):
        handle_p, attr_p, fn, arg = a
        name = ''
        if attr_p:
            np = m.u32(attr_p + 8)
            name = m.cstr(np).decode('latin1') if np else ''
        t = Thread(name or 'thread', fn, [arg], self._stack(0x10000))
        h = m.alloc(bytes(16))
        t.handle = h
        self.threads.append(t)
        self.thread_log.append(('create', name))
        if handle_p:
            m.write(handle_p, struct.pack('<I', h))
        return 0

    def _h_kthread_create(self, m, a):
        fn, data, node, fmt = a
        name = m.cstr(fmt).decode('latin1') if fmt else ''
        t = Thread(name or 'kthread', fn, [data], self._stack(0x10000))
        t.state = 'new'
        h = m.alloc(bytes(64))
        t.handle = h
        self.threads.append(t)
        self.thread_log.append(('create', name))
        return h

    def _h_wake_up_process(self, m, a):
        t = self._thread_by_handle(a[0])
        if t is not None and t.state == 'new':
            t.state = 'ready'
        return 1

    def _h_mod_timer(self, m, a):
        timer, expires = a[0], a[1]
        fn = m.u32(timer + self.layout['TIMER_FUNCTION'])
        data = timer if self.layout['TIMER_DATA'] < 0 else m.u32(timer + self.layout['TIMER_DATA'])
        now_j = self.now_us // (HZ_MS * 1000)
        delta = (expires - now_j) & 0xFFFFFFFF
        if delta & 0x80000000:
            delta = 0
        was = 1 if self.timers.get(timer) else 0
        self.timers[timer] = [self.now_us + delta * HZ_MS * 1000, fn, data]
        self.timer_log.append(('add', delta * HZ_MS))
        return was

    def _thread_by_handle(self, h):
        for t in self.threads:
            if getattr(t, 'handle', None) == h:
                return t
        return None

    def _h_thread_stop(self, m, a):
        t = self._thread_by_handle(a[0])
        if t is None or t.state == 'done':
            return 0
        self.stop_saw_live_timer = any(v is not None for v in self.timers.values())
        self.thread_log.append(('stop', t.name))
        t.stop = True
        if t.state == 'blocked' and t.wait and t.wait[0] == 'wq':	# as wake_up_process: the time left
            left = 0 if t.wake_at is None else max(1, -(-(t.wake_at - self.now_us) // (HZ_MS * 1000)))
            self._wake(t, left)
        self._block(('join', t))

    def _h_should_stop(self, m, a):
        # CamOs answers CAM_OS_OK (0) when the thread is to stop, CAM_OS_FAIL (-1) when it runs on.
        return 0 if self.cur is not None and self.cur.stop else 0xFFFFFFFF

    def _h_kthread_should_stop(self, m, a):
        return 1 if self.cur is not None and self.cur.stop else 0

    def _h_thread_wake(self, m, a):
        t = self._thread_by_handle(a[0])
        if t is not None and t.state == 'blocked' and t.wait and t.wait[0] == 'wq':
            self._wake(t, 1)
        return 0

    def _h_timer_init(self, m, a):
        self.timers[a[0]] = None
        return 0

    def _h_timer_add(self, m, a):
        self.timers[a[0]] = [self.now_us + a[1] * 1000, a[3], a[2]]
        self.timer_log.append(('add', a[1]))
        return 0

    def _h_timer_del(self, m, a):
        self.timer_log.append(('del',))
        was = 1 if self.timers.get(a[0]) else 0
        self.timers[a[0]] = None
        return was

    def _h_time(self, m, a):
        if a[0]:
            m.write(a[0], struct.pack('<II', self.now_us // 1000000, (self.now_us % 1000000) * 1000))
        return 0

    def _h_prepare(self, m, a):
        self.cur.wq = a[0]
        return 0

    def _h_finish(self, m, a):
        self.cur.wq = None
        return 0

    def _h_schedule_timeout(self, m, a):
        j = a[0]
        if j >= 0x7FFFFFFF:
            self._block(('wq', self.cur.wq))
        else:
            self._block(('wq', self.cur.wq), self.now_us + j * HZ_MS * 1000)

    def _h_schedule(self, m, a):
        self._block(('wq', self.cur.wq))

    def _h_wake_up(self, m, a):
        for t in self.threads + [self._main]:
            if t is not None and t.state == 'blocked' and t.wait == ('wq', a[0]):
                left = 0
                if t.wake_at is not None:
                    left = max(1, -(-(t.wake_at - self.now_us) // (HZ_MS * 1000)))
                self._wake(t, left if t.wake_at is not None else 0)
        return 0

    def _h_queue_work(self, m, a):
        work = a[2]
        self.work.append((m.u32(work + 12), work))
        return 1

    def _h_request_irq(self, m, a):
        irq, handler, thread_fn, flags = a
        name_p = m.stack_arg(0)
        dev_id = m.stack_arg(1)
        name = m.cstr(name_p).decode('latin1') if name_p else ''
        self.irqs[irq] = {'handler': handler, 'thread_fn': thread_fn, 'flags': flags, 'name': name, 'dev_id': dev_id}
        return 0

    def fire_irq(self, irq):
        info = self.irqs[irq]
        t = Thread('irq', info['handler'], [irq, info['dev_id']], self._stack(), atomic=True)
        self._run(t)
        self._settle(lambda: False, idle_ok=True)
        return t.result

    # ---- GPIOs and the DDC bus ----

    def _h_gpio_request(self, m, a):
        self.gpio_requested[a[0]] = True
        self.gpio_ops.append(('request', a[0]))
        return 0

    def _h_gpio_out(self, m, a):
        pin, v = a[0], 1 if a[1] else 0
        if pin in (PIN_SCL, PIN_SDA) and pin in self.ddc.drive:
            self.ddc.drive[pin] = v
            self.ddc.update()
        else:
            self.gpio_ops.append(('out', pin, v))
        self.gpio_dir[pin] = 'out'
        self._ddc_pins_seen(pin, 'out', v)
        return 0

    def _h_gpio_in(self, m, a):
        pin = a[0]
        if pin in (PIN_SCL, PIN_SDA):
            self.ddc.drive[pin] = None
            self.ddc.update()
        elif self.gpio_dir.get(pin) != 'in':
            # a pin made an input while it is one is no change
            self.gpio_ops.append(('in', pin))
        self.gpio_dir[pin] = 'in'
        self._ddc_pins_seen(pin, 'in', None)
        return 0

    def _ddc_pins_seen(self, pin, op, v):
        if pin in (PIN_SCL, PIN_SDA):
            d = self.__dict__.setdefault('ddc_pin_ops', {})
            d[pin] = (op, v)

    def _h_gpio_get(self, m, a):
        pin = a[0]
        if pin == PIN_HPD:
            return self.hpd
        if pin in (PIN_SCL, PIN_SDA):
            return self.ddc.level(pin)
        return 0

    def _h_i2c_transfer(self, m, a):
        adap, msgs, num = a[0], a[1], a[2]
        out = []
        for i in range(num):
            addr, flags, ln, buf = struct.unpack('<HHHxxI', m.read(msgs + 12 * i, 12))
            data = m.read(buf, ln) if not flags & 1 else b''
            if flags & 1:
                rd = bytes(self.ddc.edid[self.ddc.seg * 256 + self.ddc.off:][:ln]).ljust(ln, b'\xff')
                m.write(buf, rd)
                self.ddc.off = (self.ddc.off + ln) & 0xFF
            elif addr == 0x50 and data:
                self.ddc.off = data[0]
            elif addr == 0x30 and data:
                self.ddc.seg = data[0]
            out.append((addr, flags, ln, data))
        if not (out and out[-1][1] & 2):	# flag 2 on the segment write: no STOP after it
            self.ddc.seg = 0
        self.i2c_msgs.append(out)
        return num

    def _h_strsep(self, m, a):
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

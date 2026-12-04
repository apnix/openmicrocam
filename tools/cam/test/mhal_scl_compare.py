#!/usr/bin/env python3
"""Compare microcam-mhal's SCL block (the VPE scaler) against the vendor's mhal.ko under Unicorn.

Both modules get the same calls, inputs, module parameters, device tree, chip revision, CMDQ table and start state in
the same world (scl_world.py). After every step it compares what each did:
  - the return value and every output buffer the caller hands in;
  - the RIU registers the CPU wrote: for every register the sequence of values it took (consecutive repeats folded,
    the fields of one register written within one instant one change, see riu_effect), for the groups whose order
    the hardware reads (a filter SRAM port's address / data / write pulse, the soft reset) the order of their
    writes, and for each encoder lock's owner word its values with the engine semaphore held;
  - the CMDQ commands, segment by segment (a segment ends at each command that is not a register write, and at a
    write that starts a DMA or resets the engine): per register the sequence of (value, mask) written (the fields
    of one register written one by one joined), and the commands between segments in order;
  - the clock framework, devices, sysfs files and their text, mi_scl's allocator callbacks, files.
A wait (a CPU poll of a done bit, the rotate engine's busy flag, the engine semaphore) is played by a register model
that answers after a number of reads, never at once.
Every exported SCL function and every sysfs file is called (the lists are checked against the vendor's tables).
The decided differences for refused attach, rotate status, tiled size and late frames check both modules' results.

usage: mhal_scl_compare.py [--vendor KO] [--ours KO] [--only NAME] [-v]
  needs: uv run --with-requirements tools/cam/test/requirements.txt (the pinned unicorn, pyelftools).
  Exits 0 when every check passes, 1 on any mismatch."""
import argparse
import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
from mhal_emu import CLOCK_BANK, RIU_VA, clock_levels, s32  # noqa: E402
import klayout  # noqa: E402
from scl_world import World  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

SYSROOT = hostconf.get('MICROCAM_SYSROOT')
DEF_VENDOR = os.path.join(SYSROOT, 'miservice/modules/4.9.227/mhal.ko')
DEF_OURS = os.path.join(REPO, 'kmods/microcam-mhal/mhal.ko')

SCL_TEXT = (0x0e2d2c, 0x0f2648)     # the vendor's SCL functions, which lie together in .text


def _fmt_v(v):
    if isinstance(v, list) and v and isinstance(v[0], tuple) and len(v[0]) == 2 and all(isinstance(x, int) for x in v[0]):
        return '[' + ' '.join(f'{a:04x}/{b:04x}' for a, b in v) + ']'
    return repr(v)


def diff_text(got, want, depth=0):
    """Only what differs: dict keys whose values differ, list items that differ."""
    pad = '  ' * (depth + 1)
    if isinstance(got, dict) and isinstance(want, dict):
        out = []
        for k in sorted(set(got) | set(want), key=str):
            if got.get(k) != want.get(k):
                if isinstance(got.get(k), (dict, list, tuple)) and isinstance(want.get(k), type(got.get(k))) \
                        and not (isinstance(got.get(k), list) and got.get(k) and isinstance(got.get(k)[0], tuple)
                                 and len(got.get(k)[0]) == 2):
                    out.append(f'{pad}{k}:\n' + diff_text(got.get(k), want.get(k), depth + 1))
                else:
                    out.append(f'{pad}{k}: ours {_fmt_v(got.get(k, "-"))} stock {_fmt_v(want.get(k, "-"))}')
        return '\n'.join(out[:40])
    if isinstance(got, (list, tuple)) and isinstance(want, (list, tuple)) and len(got) == len(want) and len(got) >= 1 and got != want and not all(isinstance(x, int) for x in got):
        out = []
        for i, (g, w) in enumerate(zip(got, want)):
            if g != w:
                out.append(f'{pad}[{i}]:\n' + diff_text(g, w, depth + 1))
        return '\n'.join(out[:20])
    g, w = repr(got), repr(want)
    return f'{pad}ours  = {g[:1200]}\n{pad}stock = {w[:1200]}'


class Runner:
    def __init__(self, verbose=False):
        self.verbose = verbose
        self.passed = 0
        self.failed = 0

    def eq(self, name, got, want):
        if got == want:
            self.passed += 1
            if self.verbose:
                print(f'PASS {name}')
            return True
        self.failed += 1
        print(f'FAIL {name}:\n' + diff_text(got, want))
        return False


def riu_name(va):
    off = va - RIU_VA
    return f'{off >> 9:04x}:{(off & 0x1ff) >> 2:02x}' + ('h' if off & 1 else '')


def cmdq_name(addr):
    return f'{addr >> 8:04x}:{(addr & 0xff) >> 1:02x}'


def ordered_group(bank, reg):
    """The register groups whose write order the hardware reads."""
    if 0x121a <= bank <= 0x121f and 0x41 <= reg <= 0x45:
        return f'sram{bank - 0x121a}'
    if (bank, reg) == (0x1210, 0x01):
        return 'reset'
    return None


SEMA = (0x1003 << 9) | (0x05 << 2)
CLEAR_WORDS = {f'1210:{r:02x}' for r in (0x49, 0x4a, 0x4b)}    # the interrupt flags' clear words: write 1 to clear
OWNER_WORDS = {(0x1221 << 9) | (0x40 << 2), (0x1222 << 9) | (0x40 << 2), (0x1223 << 9) | (0x40 << 2)}


def riu_effect(log):
    """What the RIU writes did, from the world's log of (register, value before, value after, time).
    Per register: the values it took. Within one instant (no time passed) a write that changes only bits the
    register's last change did not touch joins that change: the fields of one register written one by one are one
    change, a bit set and cleared again stays two (a pulse); a register that starts a DMA or resets the engine and an
    interrupt clear word keep every change, and a clear word's pulse repeated within the instant is one. Per ordered group: every write's value, in order.
    The engine semaphore is no register of its own: each owner word records its values with whether the semaphore
    was held at the write; a step that writes an owner word and leaves the semaphore held says so (a take and give
    around no owner write leaves no trace)."""
    hist, groups, last, times = {}, {}, {}, {}
    sema_held = None
    for key, old, new, t in log:
        bank, reg = key >> 9, (key & 0x1ff) >> 2
        name = f'{bank:04x}:{reg:02x}'
        if key == SEMA:
            sema_held = new & 1
            continue
        if key in OWNER_WORDS:
            groups.setdefault(f'owner {name}', []).append((new, sema_held == 1))
            continue
        g = ordered_group(bank, reg)
        if g:
            groups.setdefault(g, []).append((name, new))
        h = hist.setdefault(name, [])
        changed = old ^ new
        prev = last.get(name)
        if h and prev and prev[0] == t and not (prev[1] & changed) and (bank, reg) not in CMDQ_SPLIT \
                and name not in CLEAR_WORDS:
            h[-1] = new
            times[name][-1] = t
            last[name] = (t, prev[1] | changed)
            continue
        if h and h[-1] == new:
            continue
        # a clear pulse again within the same instant clears nothing more
        if name in CLEAR_WORDS and len(h) >= 3 and h[-3:-1] == [h[-1], new] and times[name][-3:] == [t] * 3:
            h.pop()
            times[name].pop()
            last[name] = (t, 0xffff)
            continue
        h.append(new)
        times.setdefault(name, []).append(t)
        last[name] = (t, changed)
    if sema_held and any(k.startswith('owner') for k in groups):
        groups['semaphore left held'] = True
    return hist, groups


CMDQ_SPLIT = {(0x1210, 0x10), (0x1210, 0x13), (0x1226, 0x00), (0x1210, 0x01)}


def cmdq_effect(ops):
    """Segments of CMDQ register writes, each {register: folded [(value, mask)]}, with the other commands between.
    A write whose mask the register's last write in the segment did not touch joins it: the fields of one register
    written one by one are one write."""
    segs, cur, others = [], {}, []

    def close(sep):
        segs.append((cur.copy(), sep))
        cur.clear()

    def wr(addr, val, mask):
        k = cmdq_name(addr)
        h = cur.setdefault(k, [])
        if h and not (h[-1][1] & mask):     # a field the register's last write did not touch joins it
            h[-1] = (h[-1][0] | (val & mask), h[-1][1] | mask)
        elif not h or h[-1] != (val & mask, mask):
            h.append((val & mask, mask))
        if ((addr >> 8), (addr & 0xff) >> 1) in CMDQ_SPLIT:
            close(('split', k))

    for op in ops:
        name = op[0]
        if name == 'write_mask_multi':
            for addr, val, mask in op[1]:
                wr(addr, val, mask)
        elif name == 'write_mask':
            wr(op[1], op[2], op[3])
        elif name == 'write':
            wr(op[1], op[2], 0xffff)
        elif name == 'write_multi':
            for addr, val in op[1]:
                wr(addr, val, 0xffff)
        elif name in ('check_avail', 'read_status', 'read_dummy', 'get_number', 'is_empty_idle'):
            continue
        else:
            close(op)
    if cur:
        close(None)
    return segs


def generator_out(log):
    """7.3: the RIU log without the clock generator's bank, which is the clock framework's."""
    return [e for e in log if not CLOCKS_BY_FRAMEWORK or e[0] >> 9 != CLOCK_BANK]


def clk_effect(w):
    """The clock calls; a set_rate to the rate the clock's new parent gives is no call: the scaler clock has no
    divider, its rate is its parent's."""
    rates = {c['name']: c['rate'] for c in w.env._clks.values()}
    parent, out = {}, []
    for op in w.env.clk_ops:
        if op[0] == 'set_parent':
            parent[op[1]] = op[2]
        elif op[0] == 'set_rate' and op[1] in parent and rates.get(parent[op[1]]) == op[2]:
            continue
        out.append(op)
    return out


def file_effect(w):
    """The file calls but the seeks: every read names its own position, so where a seek leaves a file is no one's."""
    return [op for op in w.file_ops if op[0] != 'llseek']


class Pair:
    """One scenario run on the vendor's module and on ours, step by step."""

    def __init__(self, res, tag, vendor_ko, ours_ko, **kw):
        self.res, self.tag = res, tag
        self.v = World(vendor_ko, **kw)
        self.o = World(ours_ko, **kw)
        self.both = (self.v, self.o)
        self.held = False       # fclk1 held running, as one hold of it would leave it

    def each(self, fn):
        return fn(self.v), fn(self.o)

    def call(self, label, fn, args_fn=lambda w: [], out=None, compare_ret=True, signed=True, decided_ret=None):
        """Call fn on both with args built per world; compare the return, the outputs and the effects."""
        rets, outs = [], []
        for w in self.both:
            w.clear()
            args = args_fn(w)
            r = w.call(fn(w) if callable(fn) else fn, args)
            rets.append(s32(r) if signed else r)
            outs.append(out(w, args) if out else None)
        name = f'{self.tag}:{label}'
        if decided_ret is not None:
            self.res.eq(f'{name} decided returns (vendor, ours)', tuple(rets), decided_ret)
        elif compare_ret:
            self.res.eq(f'{name} ret', rets[1], rets[0])
        if out:
            self.res.eq(f'{name} out', outs[1], outs[0])
        self.effects(name)
        return rets[0]

    def effects(self, name):
        v, o = self.v, self.o
        vh, vg = riu_effect(generator_out(v.riu_log))
        oh, og = riu_effect(generator_out(o.riu_log))
        self.res.eq(f'{name} riu', oh, vh)
        self.res.eq(f'{name} riu order', og, vg)
        self.res.eq(f'{name} cmdq', cmdq_effect(o.cmdq_ops), cmdq_effect(v.cmdq_ops))
        stock_clk = clk_effect(v)
        one = self.one_hold(stock_clk)
        if CLOCKS_BY_FRAMEWORK and len(v.env.gen_writes) > v.clock_at[0]:
            want, got = clock_levels(v.env, o.env, (v.clock_at, o.clock_at))
            if name.endswith(':deinit') and want != got:
                held = o.clock_at[1].get('fclk1', 0) > 0
                self.res.eq(f'{name} clock [decided: {OWN_HOLD}]', got,
                            dict(want, fclk1=(None, False) if held else o.env.clock_level_at('fclk1', o.clock_at)))
            else:
                self.res.eq(f'{name} clock', got, want)
        elif one != stock_clk:
            self.res.eq(f'{name} clk [decided: the scaler holds fclk1 once; stock: a count per rate it sets]',
                        (stock_clk, clk_effect(o)), (stock_clk, one))
        else:
            self.res.eq(f'{name} clk', clk_effect(o), stock_clk)
        self.res.eq(f'{name} ops', o.ops_calls, v.ops_calls)
        self.res.eq(f'{name} files', file_effect(o), file_effect(v))
        self.res.eq(f'{name} file writes', o.file_writes, v.file_writes)

    def one_hold(self, ops):
        """The stock's clock calls as one hold of fclk1 makes them: a start only while it is stopped, a stop only while
        it runs."""
        out = []
        for op in ops:
            if op[0] in ('prepare', 'enable', 'disable', 'unprepare'):
                start = op[0] in ('prepare', 'enable')
                if start == self.held:
                    continue
                out.append((op[0], op[1], int(start)))
                if op[0] in ('enable', 'unprepare'):
                    self.held = start
            else:
                out.append(op)
        return out

    def state(self, label, regs):
        """Compare the RIU registers (bank, reg) of both now."""
        self.res.eq(f'{self.tag}:{label} state', [o for o in map(lambda br: self.o.riu16(*br), regs)],
                    [v for v in map(lambda br: self.v.riu16(*br), regs)])


SCL_BANKS = [0x1003, 0x1038, 0x1a29] + list(range(0x1210, 0x1227))
# 7.3: the clock generator is the clock framework's: its bank is left out of the RIU writes, and a step in which the
# stock wrote it is compared by the clocks' levels (mhal_emu.clock_levels), not by the clock calls
CLOCKS_BY_FRAMEWORK = False
# 7.3: the deinit ends the scaler's own hold of fclk1; the stock's stop works on the count the board started it with,
# leaving it running where the stock had started it too and stopping it where the stock had not
OWN_HOLD = 'the deinit stops fclk1 only if the scaler holds it; the stock\'s stop drops the board\'s boot count'


def prefill(w, val, keep_init=None):
    """Every register of the SCL banks set to val; 121c:5b[0] (scaler set up) as keep_init says."""
    for b in SCL_BANKS:
        for r in range(0x80):
            w.env.riu_wr16(b, r, val)
    if keep_init is not None:
        v = w.riu16(0x121c, 0x5b)
        w.env.riu_wr16(0x121c, 0x5b, (v | 1) if keep_init else (v & ~1))


def world_view(w):
    """What the kernel sees of the block: devices, number regions, cdevs, sysfs files, interrupts."""
    files = []
    for dev_p, attr_p in w.env.dev_files:
        name = w.ko.cstr(w.ko.u32(attr_p)).decode('latin1')
        mode = struct.unpack('<H', w.ko.read(attr_p + 4, 2))[0]
        files.append((name, oct(mode), bool(w.ko.u32(attr_p + 8)), bool(w.ko.u32(attr_p + 12))))
    devs = sorted((d['name'], d['class_name'], d['devt'], d['parent'], d['drvdata']) for d in w.env.devices.values())
    cdevs = sorted((devt, n) for devt, (c, f, n) in w.env.cdevs.items())
    fops = [sorted(w.ko.read(f, 0x6c)) == [0] * 0x6c for (c, f, n) in w.env.cdevs.values()]
    irqs = sorted((k, v['flags'], v['name'], v['dev_id']) for k, v in w.env.irqs.items())
    return {'devices': devs, 'regions': sorted(w.env.chr_regions.items()), 'cdevs': cdevs, 'empty fops': fops,
            'sysfs': sorted(files), 'irqs': irqs}


def attrs(w):
    out = {}
    for dev_p, attr_p in w.env.dev_files:
        out[w.ko.cstr(w.ko.u32(attr_p)).decode('latin1')] = (attr_p, w.ko.u32(attr_p + 8), w.ko.u32(attr_p + 12))
    return out


def sysfs_show(w, name):
    a, show, store = attrs(w)[name]
    buf = w.alloc(bytes(4096))
    r = s32(w.call(show, [0, a, buf]))
    return r, w.ko.read(buf, max(0, min(r, 4096))).decode('latin1')


def sysfs_store(w, name, text):
    a, show, store = attrs(w)[name]
    buf = w.alloc(text + b'\0')
    return s32(w.call(store, [0, a, buf, len(text)]))


SCENARIOS = []


def scenario(fn):
    SCENARIOS.append(fn)
    return fn


def start(p):
    p.call('module init', '_DrvSclVpeModuleInit')
    p.call('init', 'MHalVpeSclInit', lambda w: [w.ops, 0])


@scenario
def sc_module(res, tag, vko, oko):
    """The mscl device, its sysfs files, the device tree's interrupts; the users count both ways."""
    for fail in ((), ('chrdev',), ('cdev',)):
        p = Pair(res, f'{tag}:{"+".join(fail) or "ok"}', vko, oko, fail=fail)
        p.call('init', '_DrvSclVpeModuleInit')
        res.eq(f'{p.tag}:view', world_view(p.o), world_view(p.v))
        p.call('init again', '_DrvSclVpeModuleInit')
        p.call('deinit 1', '_DrvSclVpeModuleDeInit', compare_ret=False)
        res.eq(f'{p.tag}:view 1', world_view(p.o), world_view(p.v))
        p.call('deinit 2', '_DrvSclVpeModuleDeInit', compare_ret=False)
        res.eq(f'{p.tag}:view 2', world_view(p.o), world_view(p.v))
        p.call('deinit 3', '_DrvSclVpeModuleDeInit', compare_ret=False)
        p.call('init 3', '_DrvSclVpeModuleInit')
        res.eq(f'{p.tag}:view 3', world_view(p.o), world_view(p.v))
    p = Pair(res, f'{tag}:no dt', vko, oko, dt={'sigmastar,vpe': None})
    p.call('init', '_DrvSclVpeModuleInit')
    res.eq(f'{p.tag}:view', world_view(p.o), world_view(p.v))
    p.call('scl init', 'MHalVpeSclInit', lambda w: [w.ops, 0])
    p.call('get clk', 'DrvSclModuleGetClk', signed=False)


@scenario
def sc_init(res, tag, vko, oko):
    """MHalVpeSclInit / DeInit: interrupt masks, the scaler's start, the clock, under every parameter."""
    cases = [({}, 2, 0), ({}, 3, 0), ({}, 2, 0x5a5a), ({}, 2, 0xffff),
             ({'drv_scl_module.m_u32IsODLevel': 1}, 2, 0),
             ({'drv_scl_module.m_s32PreSetClkIdx': 3}, 2, 0), ({'drv_scl_module.m_s32PreSetClkIdx': 8}, 2, 0),
             ({'drv_scl_module.m_s32PreSetClkIdx': 9}, 2, 0),
             ({'drv_scl_module.m_u32PreSetClkRate': 384000000}, 2, 0),
             ({'drv_scl_module.m_u32PreSetClkRate': 5}, 2, 0),
             ({'drv_scl_module.m_u32PreSetClkRate': 288000000, 'drv_scl_module.m_s32PreSetClkIdx': 1}, 2, 0)]
    for params, rev, fill in cases:
        t = f'{tag}:{params or "default"} rev{rev} fill{fill:x}'
        p = Pair(res, t, vko, oko, params=params, chip_rev=rev)
        p.call('get clk before', 'DrvSclModuleGetClk', signed=False)
        p.call('module init', '_DrvSclVpeModuleInit')
        for w in p.both:
            prefill(w, fill, keep_init=False)
        p.call('init', 'MHalVpeSclInit', lambda w: [w.ops, 0])
        p.call('get clk', 'DrvSclModuleGetClk', signed=False)
        p.call('init again', 'MHalVpeSclInit', lambda w: [w.ops, 0])
        for w in p.both:
            if fill:
                prefill(w, fill, keep_init=True)
        p.call('deinit', 'MHalVpeSclDeInit')
        p.call('get clk after', 'DrvSclModuleGetClk', signed=False)
        p.call('deinit again', 'MHalVpeSclDeInit')
        p.call('init 2', 'MHalVpeSclInit', lambda w: [w.ops, 0])
        p.call('get clk 2', 'DrvSclModuleGetClk', signed=False)


@scenario
def sc_clock(res, tag, vko, oko):
    """DrvSclModuleSetClk / GetClk before, during and after the scaler's start."""
    for params in ({}, {'drv_scl_module.m_u32PreSetClkRate': 5}, {'drv_scl_module.m_u32IsODLevel': 1}):
        p = Pair(res, f'{tag}:{params or "default"}', vko, oko, params=params)
        seq = [480000000, 5, 'init', 480000000, 1, 0, 432000000, 216000000, 'deinit', 384000000, 'init']
        for i, st in enumerate(seq):
            if st == 'init':
                start(p) if i < 3 else p.call('init again', 'MHalVpeSclInit', lambda w: [w.ops, 0])
            elif st == 'deinit':
                p.call('deinit', 'MHalVpeSclDeInit')
            else:
                p.call(f'set {st}', 'DrvSclModuleSetClk', lambda w, st=st: [st], compare_ret=False)
            p.call(f'get {i}', 'DrvSclModuleGetClk', signed=False)


@scenario
def sc_lpf(res, tag, vko, oko):
    """The low-pass level gbHvspLpfSetting asks for, in the filter tables of strong downscales."""
    for lv in (0, 1, 2, 3, 4):
        p = Pair(res, f'{tag}:level{lv}', vko, oko, params={'drv_scl_module.gbHvspLpfSetting': lv})
        start(p)
        insts = new_inst(p)
        icall(p, 'attach', 'MHalVpeSclInstanceAttach', insts, attach_cfg(1920, 1080, mask=0x3))
        for n, (w, h) in enumerate(((640, 360), (320, 180), (1920, 1080))):
            for port in (0, 1):
                icall(p, f'size{n}.{port}', 'MHalVpeSclPortSizeConfig', insts, size_cfg(port, w, h))
            run_frame(p, insts, {0: 1, 1: 1}, f'f{n}')

# ---- instances, configuration, frames ----

def attach_cfg(maxw=1280, maxh=720, inp=0, dev=0, mask=0x3f):
    return struct.pack('<HHIII', maxw, maxh, inp, dev, mask)


def crop_cfg(port, en, x, y, w, h):
    return struct.pack('<IBxHHHH', port, en, x, y, w, h)


def size_cfg(port, w, h, mode=0, arg=0):
    return struct.pack('<IIIHH', port, mode, arg, w, h)


def dma_cfg(port, fmt, compress=0, wmode=0, matchv=0):
    return struct.pack('<IIIIH2x', port, fmt, compress, wmode, matchv)


def frame_desc(ports, slot=0, base=0x21000000, stride=1280, ring_h=0, start=0, hk=None):
    """Descriptors indexed by MI port (0..11); ports: {mi port: enabled}."""
    buf = bytearray(0x68 * 12)
    for port, en in ports.items():
        o = port * 0x68
        y = base + port * 0x400000
        struct.pack_into('<QQQIII', buf, o, y, y + 0x200000, y + 0x300000, stride, stride, stride // 2)
        h0, h1 = hk or (0, 0)
        struct.pack_into('<QQQQQQ', buf, o + 0x28, h0, h0 + 0x10000, h0 + 0x20000, h1, h1 + 0x10000, h1 + 0x20000)
        struct.pack_into('<HHH', buf, o + 0x58, ring_h, slot, start)
        buf[o + 0x60] = 1 if en else 0
    return bytes(buf)


def new_inst(p, label='create'):
    """Create an instance in both modules; returns the per-world handle list (vendor, ours)."""
    hs = []
    for w in p.both:
        hs.append(w.alloc(bytes(4)))
    outs = []
    for w, h in zip(p.both, hs):
        w.clear()
        outs.append(s32(w.call('MHalVpeCreateSclInstance', [h])))
    p.res.eq(f'{p.tag}:{label} ret', outs[1], outs[0])
    p.effects(f'{p.tag}:{label}')
    insts = [w.ko.u32(h) for w, h in zip(p.both, hs)]
    p.res.eq(f'{p.tag}:{label} handle given', bool(insts[1]), bool(insts[0]))
    return insts


def icall(p, label, fn, insts, *args, decided_ret=None):
    """Call fn(inst, args...) on both; an arg that is bytes is copied into each world."""
    def arg(w, x):
        if callable(x):
            x = x(w)
        return w.alloc(x) if isinstance(x, (bytes, bytearray)) else x

    def a(w):
        i = insts[0] if w is p.v else insts[1]
        return [i] + [arg(w, x) for x in args]
    return p.call(label, fn, a, decided_ret=decided_ret)


def run_frame(p, insts, ports, label, cmdq=True, waits=3, **kw):
    d = frame_desc(ports, **kw)
    icall(p, f'{label} process', 'MHalVpeSclProcess', insts, (lambda w: w.cmdq) if cmdq else 0, d)
    if not cmdq:
        for w in p.both:
            w.set_after_reads(0x1210, 0x22, 0x0100, waits)
    icall(p, f'{label} wait', 'MHalVpeSclSetWaitDone', insts, (lambda w: w.cmdq) if cmdq else 0, 0)
    if not cmdq:
        p.res.eq(f'{p.tag}:{label} wait sleeps', p.o.env.sleeps, p.v.env.sleeps)


@scenario
def sc_frames(res, tag, vko, oko):
    """The camera's path: pipe 0 from the ISP, ports configured, frames with and without a CMDQ."""
    for fill in (0, 0x5a5a):
        for cmdq in (True, False):
            p = Pair(res, f'{tag}:fill{fill:x}:{"cmdq" if cmdq else "cpu"}', vko, oko)
            start(p)
            for w in p.both:
                if fill:
                    prefill(w, fill, keep_init=True)
            insts = new_inst(p)
            icall(p, 'attach', 'MHalVpeSclInstanceAttach', insts, attach_cfg(mask=0x3))
            icall(p, 'crop', 'MHalVpeSclPreCropConfig', insts, crop_cfg(0, 1, 16, 8, 1200, 680))
            icall(p, 'size0', 'MHalVpeSclPortSizeConfig', insts, size_cfg(0, 640, 360))
            icall(p, 'size1', 'MHalVpeSclPortSizeConfig', insts, size_cfg(1, 1280, 720, mode=2))
            icall(p, 'dma0', 'MHalVpeSclDmaPortConfig', insts, dma_cfg(0, 0xb))
            icall(p, 'dma1', 'MHalVpeSclDmaPortConfig', insts, dma_cfg(1, 0x0))
            icall(p, 'mf1', 'MHalVpeSclPortMirrorFlipConfig', insts, struct.pack('<IBB2x', 1, 1, 0))
            run_frame(p, insts, {0: 1, 1: 1}, 'f1', cmdq)
            run_frame(p, insts, {0: 1, 1: 0}, 'f2', cmdq, slot=1)
            icall(p, 'size0b', 'MHalVpeSclPortSizeConfig', insts, size_cfg(0, 320, 240))
            run_frame(p, insts, {0: 1, 1: 1}, 'f3', cmdq, slot=2, waits=10)


@scenario
def sc_frame_lock(res, tag, vko, oko):
    """The frames of two instances come from two threads, and the inquire buffer and the lists are the block's: each
    module sends a frame's commands, and its end's, to the CMDQ with its lock held (the vendor its context semaphore,
    ours the frame mutex) and lets it go after. The wait for the done is the caller's queue alone: ours adds it
    before the lock."""
    p = Pair(res, tag, vko, oko)
    start(p)
    insts = new_inst(p)
    icall(p, 'attach', 'MHalVpeSclInstanceAttach', insts, attach_cfg(mask=0x3))
    for label, fn, arg in (('process', 'MHalVpeSclProcess', frame_desc({0: 1, 1: 1})),
                           ('wait', 'MHalVpeSclSetWaitDone', 0)):
        icall(p, label, fn, insts, lambda w: w.cmdq, arg)
        for who, w in (('vendor', p.v), ('ours', p.o)):
            res.eq(f'{tag}:{label} {who} sends commands', bool(w.cmdq_ops), True)
            res.eq(f'{tag}:{label} {who} sends its lists without its lock',
                   [n for n in w.cmdq_unlocked if n != 'wait_event'], [])
            res.eq(f'{tag}:{label} {who} locks left held', len(w.held), 0)


SIZE_CASES = [
    # (source w, h, crop (en, x, y, w, h) or None, out w, h, mode)
    (1280, 720, None, 1280, 720, 0), (1280, 720, None, 1280, 720, 2), (1280, 720, None, 640, 360, 0),
    (1280, 720, None, 641 & ~1, 362, 0), (1280, 720, None, 1279, 720, 0), (1280, 720, None, 1280, 719, 0),
    (1280, 720, None, 200, 100, 0), (1280, 720, None, 320, 180, 2), (1280, 720, None, 330, 190, 0),
    (1280, 720, None, 400, 300, 0), (1280, 720, None, 1920, 1080, 0), (1280, 720, None, 2560, 1440, 2),
    (1280, 720, None, 1086, 610, 0), (1280, 720, None, 1088, 612, 0), (1280, 720, None, 768, 432, 0),
    (1280, 720, None, 766, 430, 0), (1280, 720, None, 1600, 900, 0), (1280, 720, None, 1602, 902, 0),
    (1280, 720, None, 2558, 1438, 0), (1280, 720, None, 2562, 1442, 0), (1280, 720, None, 1422, 800, 0),
    (3840, 2160, None, 1920, 1080, 0), (3840, 2160, None, 640, 480, 0), (3840, 2160, None, 960, 540, 2),
    (1920, 1080, None, 500, 280, 0), (1920, 1080, None, 1280, 720, 0), (1920, 1080, None, 4100, 720, 0),
    (1280, 720, (1, 16, 8, 1000, 600), 640, 360, 0), (1280, 720, (1, 0, 0, 640, 360), 1280, 720, 2),
    (1280, 720, (1, 100, 50, 900, 500), 300, 250, 2), (1280, 720, (0, 100, 50, 900, 500), 300, 250, 0),
    (1280, 720, (1, 0, 0, 1280, 720), 1280, 720, 0), (1280, 720, (1, 1, 1, 1277, 717), 640, 360, 0),
    (1280, 720, (1, 0, 0, 1400, 800), 640, 360, 0), (1280, 720, (1, 640, 360, 1280, 720), 640, 360, 0),
    (640, 480, None, 8, 8, 0), (640, 480, None, 2, 2, 0), (64, 64, None, 8190, 8190, 0), (8192, 8192, None, 64, 64, 0),
]


@scenario
def sc_sizes(res, tag, vko, oko):
    """Crop, DDA and HVSP for sources, crops and outputs around every boundary the scaler has."""
    for i, (sw, sh, crop, ow, oh, mode) in enumerate(SIZE_CASES):
        for port in ((0, 3) if i % 3 == 0 else (i % 6,)):
            p = Pair(res, f'{tag}:{i}:p{port}:{sw}x{sh}{crop or ""}->{ow}x{oh}m{mode}', vko, oko)
            start(p)
            insts = new_inst(p)
            icall(p, 'attach', 'MHalVpeSclInstanceAttach', insts, attach_cfg(sw, sh, mask=1 << port))
            if crop:
                icall(p, 'crop', 'MHalVpeSclPreCropConfig', insts, crop_cfg(port, *crop))
            icall(p, 'size', 'MHalVpeSclPortSizeConfig', insts, size_cfg(port, ow, oh, mode=mode))
            run_frame(p, insts, {port: 1}, 'f1')
            icall(p, 'size back', 'MHalVpeSclPortSizeConfig', insts, size_cfg(port, sw & ~1, sh & ~1))
            run_frame(p, insts, {port: 1}, 'f2')


FORMATS = [0x0, 0x1, 0x2, 0x3, 0x4, 0x5, 0x9, 0xa, 0xb, 0xc, 0xd, 0xe, 0xf, 0x10, 0x11, 0x12, 0x13, 0x36, 0x37]


@scenario
def sc_formats(res, tag, vko, oko):
    """Every MI pixel format a port takes or refuses, with mirror and flip, two strides, two sizes."""
    for fmt in FORMATS:
        p = Pair(res, f'{tag}:fmt{fmt:x}', vko, oko)
        start(p)
        insts = new_inst(p)
        icall(p, 'attach', 'MHalVpeSclInstanceAttach', insts, attach_cfg(mask=0x21))
        for port in (0, 5):
            icall(p, f'dma{port}', 'MHalVpeSclDmaPortConfig', insts, dma_cfg(port, fmt))
        n = 0
        for mf in ((0, 0), (1, 0), (0, 1), (1, 1)):
            for (ow, oh), stride in (((640, 360), 1280), ((1280, 720), 640), ((640, 360), 640)):
                for port in (0, 5):
                    icall(p, f'mf{n}.{port}', 'MHalVpeSclPortMirrorFlipConfig', insts, struct.pack('<IBB2x', port, *mf))
                    label = f'size{n}.{port}'
                    call = 'MHalVpeSclPortSizeConfig'
                    if fmt == 0x36:
                        same = (ow, oh) == (1280, 720)
                        icall(p, label, call, insts, size_cfg(port, ow, oh), decided_ret=(int(same), 0))
                        if not same:
                            # Stock kept the request. Restore the common buffer geometry before comparing the frame.
                            icall(p, f'{label} restore', call, insts, size_cfg(port, 1280, 720), decided_ret=(0, 0))
                    else:
                        icall(p, label, call, insts, size_cfg(port, ow, oh))
                run_frame(p, insts, {0: 1, 5: 1}, f'f{n}', stride=stride)
                n += 1


@scenario
def sc_tile_size(res, tag, vko, oko):
    """SCL 4: tiled 4:2:0 refuses even a repeated size and leaves our buffer geometry intact."""
    p = Pair(res, tag, vko, oko)
    start(p)
    insts = new_inst(p)
    icall(p, 'attach port 5', 'MHalVpeSclInstanceAttach', insts, attach_cfg(mask=0x20))
    icall(p, 'tile on port 5', 'MHalVpeSclDmaPortConfig', insts, dma_cfg(5, 0x36))
    icall(p, 'mirror and flip', 'MHalVpeSclPortMirrorFlipConfig', insts, struct.pack('<IBB2x', 5, 1, 1))
    desc = frame_desc({5: 1})

    def dma_y(w):
        return (w.riu16(0x1225, 0x08), w.riu16(0x1225, 0x09))

    icall(p, 'baseline frame', 'MHalVpeSclProcess', insts, 0, desc)
    vendor_y = dma_y(p.v)
    for w, h, vendor_ok in ((1280, 720, 1), (640, 360, 0), (640, 360, 1)):
        icall(p, f'tile size {w}x{h}', 'MHalVpeSclPortSizeConfig', insts, size_cfg(5, w, h),
              decided_ret=(vendor_ok, 0))
    rets = tuple(w.call('MHalVpeSclProcess', [handle, 0, w.alloc(desc)]) for w, handle in zip(p.both, insts))
    res.eq(f'{tag}:both process the next frame', rets, (1, 1))
    res.eq(f'{tag}:vendor changes the mirrored and flipped DMA address', dma_y(p.v) != vendor_y, True)
    res.eq(f'{tag}:ours keeps the original DMA address', dma_y(p.o), vendor_y)


def irq_cfg(mode, pipe, sub, m0=0x3f, m1=0x3f, on=1):
    return struct.pack('<IIIIIIB3x', 0, mode, pipe, sub, m0, m1, on)


def check_irq(p, label, pipe, sub, top, words):
    for w in p.both:
        for i, f in zip((0, 2), words):
            w.env.riu_wr16(0x1210, 0x46 + 0x10 * top + i, f)
    p.call(label, 'MHalVpeSclCheckIrq', lambda w: [w.alloc(struct.pack('<IIII', 0, 0, pipe, sub))], signed=False)


@scenario
def sc_irq(res, tag, vko, oko):
    """GetIrqNum for every pipe and sub, EnableIrq in every mode and mask, CheckIrq on every flag, off again."""
    p = Pair(res, f'{tag}:num', vko, oko)
    start(p)
    for pipe in range(6):
        for sub in range(3):
            p.call(f'num {pipe}.{sub}', 'MHalVpeSclGetIrqNum', lambda w, pipe=pipe, sub=sub:
                   [w.alloc(b'\xee' * 4), w.alloc(struct.pack('<IIII', 0, 0, pipe, sub))],
                   out=lambda w, a: w.ko.u32(a[0]))
    lines = ((0, 0, 0), (2, 0, 1), (1, 0, 2), (1, 1, 3), (3, 0, 3), (1, 2, 0), (4, 0, 0), (5, 0, 0))
    for pipe, sub, top in lines:
        for mode in (0, 0x20, 0x33, 0x700, 0x720):
            for m1 in (0x3f, 0x5, 0):
                p = Pair(res, f'{tag}:{pipe}.{sub} mode{mode:x} m{m1:x}', vko, oko)
                start(p)
                check_irq(p, 'check before on', pipe, sub, top, (0xffff, 0xffff))
                p.call('on', 'MHalVpeSclEnableIrq', lambda w: [w.alloc(irq_cfg(mode, pipe, sub, m1=m1))])
                p.call('on again', 'MHalVpeSclEnableIrq', lambda w: [w.alloc(irq_cfg(mode, pipe, sub, m1=m1))])
                for word, bit in [(0, b) for b in range(16)] + [(1, b) for b in range(16)]:
                    fl = [0, 0]
                    fl[word] = 1 << bit
                    check_irq(p, f'check w{word}b{bit}', pipe, sub, top, fl)
                check_irq(p, 'check all', pipe, sub, top, (0xffff, 0xffff))
                p.call('clear', 'MHalVpeSclClearIrq')
                p.call('off', 'MHalVpeSclEnableIrq', lambda w: [w.alloc(irq_cfg(mode, pipe, sub, m1=m1, on=0))])
                p.call('off again', 'MHalVpeSclEnableIrq', lambda w: [w.alloc(irq_cfg(mode, pipe, sub, m1=m1, on=0))])
                check_irq(p, 'check after off', pipe, sub, top, (0xffff, 0xffff))


@scenario
def sc_misc(res, tag, vko, oko):
    """Reset per pipe, the software mailbox, the QP histogram, DbgLevel, GetActiveBuf around a frame."""
    for inp, dev in ((0, 0), (2, 0), (1, 0), (1, 1), (3, 0), (4, 0), (5, 2)):
        p = Pair(res, f'{tag}:reset {inp}.{dev}', vko, oko)
        start(p)
        insts = new_inst(p)
        icall(p, 'attach', 'MHalVpeSclInstanceAttach', insts, attach_cfg(inp=inp, dev=dev, mask=0x3))
        icall(p, 'reset', 'MHalVpeSclReset', insts)
    p = Pair(res, f'{tag}:mail', vko, oko)
    start(p)
    insts = new_inst(p)
    icall(p, 'attach', 'MHalVpeSclInstanceAttach', insts, attach_cfg())
    for t, cnt, val, mask in ((0, 1, 0x1234, 0xff00), (0, 1, 0x5678, 0), (1, 1, 1, 0xffff), (0, 2, 9, 0xffff),
                              (0, 0, 9, 0xffff), (2, 0, 7, 7)):
        def msg(w, t=t, cnt=cnt, val=val, mask=mask):
            return struct.pack('<IIHxxII', 0, t, cnt, w.alloc(struct.pack('<H', val)), w.alloc(struct.pack('<H', mask)))
        icall(p, f'send {t}.{cnt}', 'MHalVpeSclSendSwMessage', insts, msg)
        for w in p.both:
            w.rx = w.alloc(b'\xee\xee')
            w.msg = w.alloc(struct.pack('<IIHxxII', 0, t, 7, w.rx, 0))
        p.call(f'recv {t}', 'MHalVpeSclReceiveSwMessage', lambda w: [insts[0] if w is p.v else insts[1], w.msg],
               out=lambda w, a: (w.ko.read(w.msg, 12), w.ko.read(w.rx, 2)))
    for port in range(12):
        for w in p.both:
            q = min(port, 5)
            w.env.riu_wr16(0x121a + q, 0x52, (0x1111 * (port + 1)) & 0xffff)
            w.env.riu_wr16(0x121a + q, 0x53, port)
        p.call(f'qp {port}', 'MHalVpeSclGetQpHistogram',
               lambda w, port=port: [insts[0] if w is p.v else insts[1], port, w.alloc(b'\xee' * 8)],
               out=lambda w, a: w.ko.read(a[2], 8))
    for lv in (0, 1, 0xff):
        p.call(f'dbglevel {lv}', 'MHalVpeSclDbgLevel', lambda w, lv=lv: [w.alloc(struct.pack('<I', lv))])
    # per port the Y and C planes its DMA holds and whether a frame is armed on it, for the ports the ISP line names
    act = lambda w, a: [w.ko.read(a[0] + 0x68 * i, 16) + w.ko.read(a[0] + 0x68 * i + 0x60, 1) for i in range(12)]
    p.call('active before', 'MHalVpeSclGetActiveBuf', lambda w: [w.alloc(frame_desc({0: 1, 1: 1}))], out=act)
    p.call('irq on', 'MHalVpeSclEnableIrq', lambda w: [w.alloc(irq_cfg(0, 0, 0, m0=0x03, m1=0))])
    for cmdq in (False, True):
        icall(p, f'process {cmdq}', 'MHalVpeSclProcess', insts, (lambda w: w.cmdq) if cmdq else 0,
              frame_desc({0: 1, 1: 0, 2: 1}))
        p.call(f'active {cmdq}', 'MHalVpeSclGetActiveBuf', lambda w: [w.alloc(frame_desc({0: 1, 1: 1}))], out=act)
        for w in p.both:
            w.set_after_reads(0x1210, 0x22, 0x0100, 2)
        icall(p, f'wait {cmdq}', 'MHalVpeSclSetWaitDone', insts, (lambda w: w.cmdq) if cmdq else 0, 0)
        p.call(f'active after {cmdq}', 'MHalVpeSclGetActiveBuf', lambda w: [w.alloc(frame_desc({0: 1, 1: 1}))],
               out=act)


@scenario
def sc_input_stride(res, tag, vko, oko):
    """The memory-to-memory scaler reading a line shorter than its stride (a crop of a wider buffer, as the menu's bake
    reads its band): the read DMA's strides in each format's pixels, as the write DMA's."""
    for fmt in (0x0, 0x1, 0x3, 0xb):
        p = Pair(res, f'{tag}:in{fmt:x}', vko, oko)
        start(p)
        insts = new_inst(p)
        icall(p, 'attach', 'MHalVpeSclInstanceAttach', insts, attach_cfg(maxw=1120, maxh=136, inp=1, dev=0, mask=0x4))
        icall(p, 'dma in', 'MHalVpeSclDmaPortConfig', insts, dma_cfg(10, fmt))
        icall(p, 'size in', 'MHalVpeSclPortSizeConfig', insts, size_cfg(10, 1120, 136))
        icall(p, 'dma2', 'MHalVpeSclDmaPortConfig', insts, dma_cfg(2, 0xb))
        icall(p, 'size2', 'MHalVpeSclPortSizeConfig', insts, size_cfg(2, 1120, 136))
        run_frame(p, insts, {2: 1, 10: 1}, 'f1', stride=7680)


@scenario
def sc_instances(res, tag, vko, oko):
    """Instances up to the table's end, attach in every input and device, detach, destroy, the scaler's stop."""
    p = Pair(res, f'{tag}:table', vko, oko)
    p.call('module init', '_DrvSclVpeModuleInit')
    insts = new_inst(p, 'create before init')
    p.call('init', 'MHalVpeSclInit', lambda w: [w.ops, 0])
    all_insts = [new_inst(p, f'create {i}') for i in range(51)]
    for i in (0, 7, 49):
        icall(p, f'destroy {i}', 'MHalVpeDestroySclInstance', all_insts[i])
    icall(p, 'destroy again', 'MHalVpeDestroySclInstance', all_insts[7])
    p.call('destroy null', 'MHalVpeDestroySclInstance', lambda w: [0])
    again = new_inst(p, 'create after destroy')
    for fn in ('MHalVpeSclInstanceAttach', 'MHalVpeSclInstanceDetach', 'MHalVpeSclPreCropConfig',
               'MHalVpeSclPortSizeConfig', 'MHalVpeSclDmaPortConfig', 'MHalVpeSclPortMirrorFlipConfig',
               'MHalVpeSclRotationConfig', 'MHalVpeSclProcess', 'MHalVpeSclSetWaitDone', 'MHalVpeSclReset',
               'MHalVpeSclSendSwMessage', 'MHalVpeSclReceiveSwMessage', 'MHalVpeSclGetQpHistogram'):
        p.call(f'{fn} null', fn, lambda w: [0, w.alloc(bytes(0x400)), w.alloc(bytes(0x400))])
    for i, (inp, dev, mask, mw, mh) in enumerate(((0, 0, 0x3f, 1280, 720), (1, 0, 0x3, 1920, 1080), (1, 1, 0x3, 640, 480),
                                                   (2, 0, 0x5, 1280, 720), (3, 0, 0x1, 1280, 720), (4, 0, 0x3, 1280, 720),
                                                   (5, 0, 0x3, 1280, 720), (5, 1, 0x3, 1280, 720), (5, 2, 0x3, 1280, 720),
                                                   (6, 0, 0x1, 1280, 720), (0, 3, 0x21, 1280, 720), (0, 0, 0x1ff, 9000, 9000),
                                                   (0, 0, 0, 1280, 720))):
        p = Pair(res, f'{tag}:attach {inp}.{dev} {mask:x} {mw}x{mh}', vko, oko)
        start(p)
        insts = new_inst(p)
        cfg = attach_cfg(mw, mh, inp, dev, mask)
        icall(p, 'attach', 'MHalVpeSclInstanceAttach', insts, cfg)
        if mask != 0x1ff:
            icall(p, 'attach again', 'MHalVpeSclInstanceAttach', insts, cfg)
        ports = {q: 1 for q in range(6)}
        run_frame(p, insts, ports, 'f1')
        run_frame(p, insts, ports, 'f2', cmdq=False)
        if mask == 0x1ff:
            # This mask bound only the output ports. The repeated request overlaps that binding and fails.
            # SCL 1: our working binding keeps its buffer format, while stock changes the DMA stride.
            before = p.v.riu16(0x1220, 0x30)
            ret = icall(p, 'refuse repeat attach', 'MHalVpeSclInstanceAttach', insts, cfg)
            res.eq(f'{p.tag}:vendor refuses the repeat attach', ret, 0)
            desc = frame_desc(ports)
            rets = tuple(w.call('MHalVpeSclProcess', [h, 0, w.alloc(desc)]) for w, h in zip(p.both, insts))
            res.eq(f'{p.tag}:both still process the bound frame', rets, (1, 1))
            res.eq(f'{p.tag}:vendor changes the DMA stride', p.v.riu16(0x1220, 0x30) != before, True)
            res.eq(f'{p.tag}:ours keeps the DMA stride of the original binding', p.o.riu16(0x1220, 0x30), before)
        icall(p, 'detach', 'MHalVpeSclInstanceDetach', insts)
        icall(p, 'detach again', 'MHalVpeSclInstanceDetach', insts)
        icall(p, 'destroy', 'MHalVpeDestroySclInstance', insts)
        p.call('deinit', 'MHalVpeSclDeInit')
        new_inst(p, 'create after deinit')
    # two instances: the second on the same pipe, then on another
    for second in ((0, 0, 0x30), (2, 0, 0x30), (1, 0, 0x30)):
        p = Pair(res, f'{tag}:two {second}', vko, oko)
        start(p)
        a = new_inst(p, 'create a')
        b = new_inst(p, 'create b')
        icall(p, 'attach a', 'MHalVpeSclInstanceAttach', a, attach_cfg(mask=0x3))
        icall(p, 'attach b', 'MHalVpeSclInstanceAttach', b, attach_cfg(inp=second[0], dev=second[1], mask=second[2]))
        icall(p, 'size b', 'MHalVpeSclPortSizeConfig', b, size_cfg(4, 640, 360))
        run_frame(p, a, {0: 1, 1: 1}, 'a f1')
        run_frame(p, b, {4: 1, 5: 1}, 'b f1')
        icall(p, 'detach a', 'MHalVpeSclInstanceDetach', a)
        run_frame(p, b, {4: 1, 5: 1}, 'b f2')
        icall(p, 'detach b', 'MHalVpeSclInstanceDetach', b)
        p.call('deinit', 'MHalVpeSclDeInit')
    # the ports bound to a pipe: attached again with other masks, on other pipes, after detach, reset and destroy
    for steps in ('x0:3 x0:1 x0:41 x0:3', 'x0:41 x0:3 x0:1 x0:40', 'x0:7f x0:1 x0:40', 'x0:3 x0:1ff x0:104',
                  'x0:1 y0:2 z0:3 z0:1', 'x0:1 y0:2 -y z0:3 z0:2', 'x0:3 -x x0:1', 'x0:3 y2:3 y2:4 -y y2:1',
                  'x0:3 x2:3 x2:1', 'x2:4 y0:44 y0:5', 'x0:3 rx x0:1', 'x0:3 !x y0:1', 'y x0:3 -x x0:1',
                  'y x2:3 -x x2:1', 'x3:1 y0:1', 'x1:3 y1:3 y0:3', 'x1:3 x1:1 y0:1', 'x0:3 y1:3 y4:1'):
        p = Pair(res, f'{tag}:bind {steps}', vko, oko)
        start(p)
        hs = {}
        for st in steps.split():
            name = st.lstrip('-r!')[0]
            if name not in hs:
                hs[name] = new_inst(p, f'create {name}')
            if ':' in st:
                inp, mask = st[1:].split(':')
                icall(p, st, 'MHalVpeSclInstanceAttach', hs[name], attach_cfg(inp=int(inp), mask=int(mask, 16)))
            elif st[0] == '-':
                icall(p, st, 'MHalVpeSclInstanceDetach', hs[name])
            elif st[0] == 'r':
                icall(p, st, 'MHalVpeSclReset', hs[name])
            elif st[0] == '!':
                icall(p, st, 'MHalVpeDestroySclInstance', hs.pop(name))
        p.call('deinit', 'MHalVpeSclDeInit')


@scenario
def sc_refused_attach(res, tag, vko, oko):
    """SCL 1: a refused VIF attach must leave the ISP channel alone."""
    for queued in (False, True):
        p = Pair(res, f'{tag}:cmdq={queued}', vko, oko)
        start(p)
        isp = new_inst(p, 'create ISP')
        vif = new_inst(p, 'create VIF')
        icall(p, 'attach ISP', 'MHalVpeSclInstanceAttach', isp, attach_cfg(mask=1))
        ret = icall(p, 'refuse VIF attach', 'MHalVpeSclInstanceAttach', vif, attach_cfg(inp=2, mask=1))
        res.eq(f'{p.tag}:vendor refuses overlapping ports', ret, 0)
        before = p.each(lambda w: w.riu16(0x121c, 0x58))
        desc = frame_desc({0: 1})
        for w, handle in zip(p.both, vif):
            w.clear()
            q = w.cmdq if queued else 0
            ret = w.call('MHalVpeSclProcess', [handle, q, w.alloc(desc)])
            ours = w is p.o
            side = 'ours' if ours else 'vendor'
            res.eq(f'{p.tag}:{side} process return', ret, 0 if ours else 1)
            if ours:
                res.eq(f'{p.tag}:refused frame writes nothing', (w.env.mmio_writes, w.cmdq_ops), ([], []))
            else:
                writes = cmdq_effect(w.cmdq_ops) if queued else riu_effect(w.riu_log)[0]
                res.eq(f'{p.tag}:vendor sends refused frame writes', bool(writes), True)
            w.set_after_reads(0x1210, 0x26, 0x0200, 1)
            w.clear()
            ret = w.call('MHalVpeSclSetWaitDone', [handle, q, 0])
            res.eq(f'{p.tag}:{side} wait return', ret, 0 if ours else 1)
            if ours:
                res.eq(f'{p.tag}:refused wait writes nothing', (w.env.mmio_writes, w.cmdq_ops, w.env.sleeps),
                       ([], [], []))
        res.eq(f'{p.tag}:vendor updates the ISP counter', p.v.riu16(0x121c, 0x58), before[0] + 1)
        res.eq(f'{p.tag}:our ISP counter stays put', p.o.riu16(0x121c, 0x58), before[1])


@scenario
def sc_handshake(res, tag, vko, oko):
    """Every write mode on a port: the encoder locks, the VENC / JPE handshake lists, rings, IMI sizes, slots."""
    for mode in range(9):
        for fmt in (0xb, 0x0, 0x11, 0x3):
            p = Pair(res, f'{tag}:mode{mode} fmt{fmt:x}', vko, oko)
            start(p)
            insts = new_inst(p)
            icall(p, 'attach', 'MHalVpeSclInstanceAttach', insts, attach_cfg(mask=0x7))
            icall(p, 'size', 'MHalVpeSclPortSizeConfig', insts, size_cfg(1, 640, 360))
            icall(p, 'dma', 'MHalVpeSclDmaPortConfig', insts, dma_cfg(1, fmt, wmode=mode, matchv=99))
            for n, (slot, ring, st, stride) in enumerate(((5, 64, 8, 1280), (6, 0, 0, 2560), (3, 16, 2, 1280), (0, 0, 0, 640))):
                run_frame(p, insts, {0: 1, 1: 1, 2: n % 2}, f'f{n}', slot=slot, ring_h=ring, start=st, stride=stride,
                          hk=(0x30000000 + n * 0x1000, 0x30100000), cmdq=n != 2)
            icall(p, 'dma back', 'MHalVpeSclDmaPortConfig', insts, dma_cfg(1, fmt, wmode=0))
            run_frame(p, insts, {0: 1, 1: 1}, 'f back')
            icall(p, 'detach', 'MHalVpeSclInstanceDetach', insts)
    # two ports of one frame in write modes: one handshake of each encoder at most
    for m1 in range(7):
        p = Pair(res, f'{tag}:two ports mode{m1}', vko, oko)
        start(p)
        insts = new_inst(p)
        icall(p, 'attach', 'MHalVpeSclInstanceAttach', insts, attach_cfg(mask=0x7))
        for m2 in range(7):
            icall(p, f'dma1 {m2}', 'MHalVpeSclDmaPortConfig', insts, dma_cfg(1, 0xb, wmode=m1))
            icall(p, f'dma2 {m2}', 'MHalVpeSclDmaPortConfig', insts, dma_cfg(2, 0xb, wmode=m2))
            run_frame(p, insts, {0: 1, 1: 1, 2: 1}, f'f{m2}', slot=m2, hk=(0x30000000, 0x30100000))


SYSFS_FILES = ('ptgen', 'proc', 'inst', 'ints', 'rot_ints', 'dip_ints', 'm2m_ints', 'vif_ints', 'dbgmg', 'hvsp',
               'func', 'clk', 'csc')


LATE_COUNT = rb'(?m)^Process Late not Drop Count \[(\d+)\]$'


def check_late(res, label, data, expected):
    match = re.search(LATE_COUNT, data)
    res.eq(f'{label} late count', int(match[1]) if match else None, expected)
    return re.sub(LATE_COUNT, b'Process Late not Drop Count []', data)


def stat_text(p, label, w, data, ours_late):
    side = 'ours' if w is p.o else 'vendor'
    return check_late(p.res, f'{p.tag}:{label} {side}', data, ours_late if w is p.o else 1)


def show_all(p, label, names=SYSFS_FILES, late=None):
    def out(w, a, name):
        data = w.ko.read(a[2], 8192).split(b'\0')[0]
        return stat_text(p, f'{label} {name}', w, data, late[name]) if late and name in late else data

    for n in names:
        p.call(f'{label} show {n}', lambda w, n=n: attrs(w)[n][1], lambda w, n=n: [0, attrs(w)[n][0], w.alloc(bytes(8192))],
               out=lambda w, a: out(w, a, n))


def store(p, label, name, text):
    p.call(f'{label} store {name} {text!r}', lambda w: attrs(w)[name][2],
           lambda w: [0, attrs(w)[name][0], w.alloc(text + b'\0'), len(text)])


@scenario
def sc_proc_pages(res, tag, vko, oko):
    """SCL 2: proc walks one used instance per read and wraps past empty slots."""
    p = Pair(res, tag, vko, oko)
    start(p)
    insts = [new_inst(p, f'create {i}') for i in range(4)]
    icall(p, 'make a gap', 'MHalVpeDestroySclInstance', insts[2])
    for i, expected in enumerate((0, 1, 3, 0)):
        v, o = p.each(lambda w: sysfs_show(w, 'proc'))
        res.eq(f'{tag}:page {i} both outputs', o, v)
        ids = [line for line in v[1].splitlines() if line.startswith('Inst ')]
        res.eq(f'{tag}:page {i} vendor instance', ids, [f'Inst          [{expected}]'])
    store(p, 'select instance', 'proc', b'0\n')
    for i in range(2):
        v, o = p.each(lambda w: sysfs_show(w, 'proc'))
        res.eq(f'{tag}:selected page {i} both outputs', o, v)
        ids = [line for line in v[1].splitlines() if line.startswith('Inst ')]
        res.eq(f'{tag}:selected page {i} vendor instance', ids, ['Inst          [0]'])


@scenario
def sc_proc_rotation(res, tag, vko, oko):
    """SCL 3: proc reports the rotate output's configured hardware angle."""
    p = Pair(res, tag, vko, oko)
    start(p)
    insts = new_inst(p)
    icall(p, 'attach rotate', 'MHalVpeSclInstanceAttach', insts, attach_cfg(inp=3))
    store(p, 'select rotate', 'proc', b'0\n')
    for mode in (0, 1, 2, 3, 0):
        icall(p, f'rotation {mode}', 'MHalVpeSclRotationConfig', insts, struct.pack('<I', mode))
        icall(p, f'frame {mode}', 'MHalVpeSclProcess', insts, 0, frame_desc({9: 1, 10: 1}))
        v, o = p.each(lambda w: sysfs_show(w, 'proc'))
        off = 'Rot       [OFF]\n'
        res.eq(f'{tag}:{mode} vendor rotation line', v[1].count(off), 1)
        code = (p.v.riu16(0x1226, 0x01) >> 4) & 3
        res.eq(f'{tag}:{mode} vendor rotate register', code, mode)
        expected = v[1].replace(off, f'Rot       [{code * 90}]\n') if code else v[1]
        res.eq(f'{tag}:{mode} our proc', o, (len(expected), expected))


@scenario
def sc_patgen_pointer(res, tag, vko, oko):
    """SCL 5: the export reads a character through its argument, like the sysfs writer."""
    p = Pair(res, tag, vko, oko)
    start(p)
    insts = new_inst(p)
    icall(p, 'attach', 'MHalVpeSclInstanceAttach', insts, attach_cfg(inp=2, mask=1))
    for cmd, enabled in ((b'1', 1), (b'0', 0)):
        p.call(f'command {cmd!r}', 'DrvSclDebugSetPatgenEx', lambda w: [w.alloc(cmd + b'\n\0')], compare_ret=False)
        icall(p, f'frame {cmd!r}', 'MHalVpeSclProcess', insts, 0, frame_desc({0: 1}))
        p.state(f'pattern enable {cmd!r}', [(0x1210, 0x1c)])
        res.eq(f'{tag}:vendor applies {cmd!r}', p.v.riu16(0x1210, 0x1c) & 1, enabled)

    def numeric(w):
        try:
            w.call('DrvSclDebugSetPatgenEx', [ord('1')])
        except RuntimeError as e:
            return str(e).split(' at pc=')[0]
        return None

    v, o = p.each(numeric)
    res.eq(f'{tag}:vendor reads the numeric argument as an address', v,
           'DrvSclDebugSetPatgenEx: Invalid memory read (UC_ERR_READ_UNMAPPED)')
    res.eq(f'{tag}:same result for the numeric argument', o, v)


@scenario
def sc_dma_skip_flags(res, tag, vko, oko):
    """SCL 6: nonzero DMA debug flags preserve the selected bytes of the level register."""
    for req, th, expected in ((0, 0, 0x3030), (3, 0, 0xa530), (0, 7, 0x305a), (3, 7, 0xa55a)):
        label = f'dmareq={req} dmath={th}'
        p = Pair(res, f'{tag}:{label}', vko, oko)
        start(p)
        insts = new_inst(p)
        store(p, 'request flag', 'func', f'dmareq {req}\n'.encode())
        store(p, 'threshold flag', 'func', f'dmath {th}\n'.encode())
        icall(p, 'attach', 'MHalVpeSclInstanceAttach', insts, attach_cfg(mask=1))
        icall(p, 'NV12', 'MHalVpeSclDmaPortConfig', insts, dma_cfg(0, 0x0b))
        for w in p.both:
            w.env.riu_wr16(0x1220, 0x21, 0xa55a)
        icall(p, 'frame', 'MHalVpeSclProcess', insts, 0, frame_desc({0: 1}))
        p.state('DMA level', [(0x1220, 0x21)])
        res.eq(f'{p.tag}:vendor DMA level', p.v.riu16(0x1220, 0x21), expected)


@scenario
def sc_sysfs(res, tag, vko, oko):
    """Read and write every sysfs file around instances and frames from every pipe."""
    files = {'/tmp/csc': bytes(range(1, 41)), '/tmp/short': b'\x10\x20'}
    p = Pair(res, f'{tag}:files', vko, oko, files=files)
    p.call('module init', '_DrvSclVpeModuleInit')
    show_all(p, 'before init')
    store(p, 'before init', 'clk', b'384000000\n')
    show_all(p, 'before init 2', ('clk',))
    p.call('init', 'MHalVpeSclInit', lambda w: [w.ops, 0])
    show_all(p, 'after init')
    for t in (b'reset 0\n', b'ddaen 0\n', b'hvspscden 1\n', b'ddahthmult 5\n', b'dmath 300\n', b'bogus 1\n',
              b'ddaen\n', b'\n', b'ddaen 1 2\n', b'jpe2sc 0x10\n', b'jpe2sc 1\n', b'ven2sc 0\n', b'ven2sc 1\n',
              b'ddahthdiv -1\n', b'ispack 1\n', b'ispack 0\n', b'vifack 7\n', b'cropframesync 0\n',
              b'cropframesync 1\n', b'dmareq 3\n', b'ddavthmult 3\n', b'ddavthdiv 2\n', b'ddahthmult 2\n',
              b'ddahthdiv 1\n', b'hvspscden 0\n'):
        store(p, 'func', 'func', t)
    show_all(p, 'func', ('func',))
    for t in (b'module 1\n', b'ctx 0x5\n', b'vpescl 3\n', b'vpeiq 7\n', b'vpeisp 7\n', b'irq 7\n', b'prio 300\n',
              b'util 1f\n', b'halif 2\n', b'input 4\n', b'isrban 9\n', b'bogus 1\n', b'\n'):
        store(p, 'dbgmg', 'dbgmg', t)
        p.res.eq(f'{p.tag}:gbDbgMessageLv after {t!r}', p.o.ko.read(p.o.ko.syms['gbDbgMessageLv'], 11),
                 p.v.ko.read(p.v.ko.syms['gbDbgMessageLv'], 11))
    show_all(p, 'dbgmg', ('dbgmg',))
    store(p, 'dbgmg', 'dbgmg', b'reset 1\n')
    show_all(p, 'dbgmg reset', ('dbgmg',))
    for t in (b'480000000\n', b'5\n', b'0\n', b'abc\n', b'384000000 1\n', b'216000000\n', b'86000000\n',
              b'432000000\n'):
        store(p, 'clk', 'clk', t)
        show_all(p, f'clk {t!r}', ('clk',))
    for t in (b'1\n', b'2\n', b'7\n', b'0\n', b'x\n', b'6\n'):
        store(p, 'ptgen', 'ptgen', t)
    for n in ('ints', 'rot_ints', 'dip_ints', 'm2m_ints', 'vif_ints'):
        store(p, n, n, b'1\n')
    for t in (b'wdma 601\n', b'601 wdma\n', b'709 rdma\n', b'user wdma /tmp/csc\n', b'user rdma /tmp/nope\n',
              b'x\n', b'601\n'):
        store(p, 'csc', 'csc', t)
    show_all(p, 'csc', ('csc',))
    p.call('deinit', 'MHalVpeSclDeInit')
    for w in p.both:
        prefill(w, 0, keep_init=False)
    p.call('init with new matrices', 'MHalVpeSclInit', lambda w: [w.ops, 0])
    store(p, 'enable request writes', 'func', b'dmareq 0\n')
    store(p, 'enable threshold writes', 'func', b'dmath 0\n')
    # instances of every pipe, the proc and inst views, the debug instance chosen
    insts = []
    for inp, dev, mask in ((0, 0, 0x3), (1, 0, 0x4), (2, 0, 0x8), (3, 0, 0x1), (1, 1, 0x10), (4, 0, 0x10), (5, 2, 0x20)):
        h = new_inst(p, f'create {inp}.{dev}')
        icall(p, f'attach {inp}.{dev}', 'MHalVpeSclInstanceAttach', h, attach_cfg(inp=inp, dev=dev, mask=mask))
        insts.append(h)
    a = insts[0]
    icall(p, 'crop', 'MHalVpeSclPreCropConfig', a, crop_cfg(0, 1, 16, 8, 1200, 680))
    icall(p, 'size', 'MHalVpeSclPortSizeConfig', a, size_cfg(0, 320, 240))
    for f, m in ((0x11, 0), (0, 2), (1, 5), (0xc, 6), (0xa, 3), (4, 7), (2, 1), (3, 4)):
        icall(p, f'dma {f:x}.{m}', 'MHalVpeSclDmaPortConfig', a, dma_cfg(1, f, wmode=m))
        show_all(p, f'dma {f:x}.{m}', ('proc',))
    icall(p, 'mirror', 'MHalVpeSclPortMirrorFlipConfig', a, struct.pack('<IBB2x', 1, 1, 1))
    icall(p, 'rot', 'MHalVpeSclRotationConfig', insts[3], struct.pack('<I', 2))
    run_frame(p, a, {0: 1, 1: 1}, 'a f1', stride=2560)
    run_frame(p, insts[3], {9: 1, 10: 1}, 'rot f1')
    icall(p, 'rot off', 'MHalVpeSclRotationConfig', insts[3], struct.pack('<I', 0))
    run_frame(p, insts[1], {2: 1, 10: 1}, 'rdma f1')
    # the pattern generator commands on the instances there are: the ISP, VIF and pattern inputs' next frames
    for t, dbg in ((b'1', None), (b'2', None), (b'0', None), (b'3', 2), (b'6', 6), (b'4', 0xff), (b'5', None),
                   (b'9', None)):
        if dbg is not None:
            p.call(f'ptgen dbginst {dbg}', 'DrvSclDebugSetDbgInst', lambda w, d=dbg: [d], compare_ret=False)
        p.call(f'ptgen {t!r}', 'DrvSclDebugSetPatgenEx', lambda w, t=t: [w.alloc(t + b'\n\0')], compare_ret=False)
        for k, port in ((0, 0), (2, 3), (6, 5)):
            run_frame(p, insts[k], {port: 1}, f'ptgen {t!r} inst{k}')
    p.call('ptgen dbginst none', 'DrvSclDebugSetDbgInst', lambda w: [0xff], compare_ret=False)
    for t in (b'255\n', b'0\n', b'1\n', b'3\n', b'49\n', b'x\n', b'255\n'):
        store(p, 'proc', 'proc', t)
        show_all(p, f'proc {t!r}', ('proc', 'inst'))
    other_isp = new_inst(p, 'share ISP for reset')
    for i in range(3):
        icall(p, f'reset {i}', 'MHalVpeSclReset', a)
    icall(p, 'destroy other ISP', 'MHalVpeDestroySclInstance', other_isp)
    show_all(p, 'after resets', ('inst',))
    for t in (b'info 0\n', b'info 1\n', b'info ff\n'):
        store(p, 'dbgmg info', 'dbgmg', t)
        show_all(p, f'dbgmg {t!r}', ('proc', 'inst'))
    show_all(p, 'end', late={'ints': 8, 'vif_ints': 7})
    for fn in ('DrvSclDebugProcShow', 'DrvSclDebugStatisticShow'):
        def out(w, a):
            data = w.ko.read(a[0], 8192).split(b'\0')[0]
            return stat_text(p, fn, w, data, 7) if fn == 'DrvSclDebugStatisticShow' else data

        p.call(fn, fn, lambda w: [w.alloc(bytes(8192))], out=out)
    for v in (3, 255, 0):
        p.call(f'DrvSclDebugSetDbgInst {v}', 'DrvSclDebugSetDbgInst', lambda w, v=v: [v], compare_ret=False)
        show_all(p, f'dbginst {v}', ('proc',))
    for name, v in ((b'ctx', 7), (b'irq', 0x1ff), (b'vpeiq', 4), (b'bogus', 1), (b'ctx 7', 7), (b'info', 2),
                    (b'reset', 0)):
        p.call(f'DrvSclDebugSetMsgDbgLevel {name!r} {v}', 'DrvSclDebugSetMsgDbgLevel',
               lambda w, t=name, v=v: [w.alloc(t + b'\0'), v], compare_ret=False)
        show_all(p, f'msglevel {name!r}', ('dbgmg', 'proc'))
    for t in (b'2', b'9', b'', b'0'):
        p.call(f'DrvSclDebugSetPatgenEx {t!r}', 'DrvSclDebugSetPatgenEx', lambda w, t=t: [w.alloc(t + b'\n\0')],
               compare_ret=False)


@scenario
def sc_statistics(res, tag, vko, oko):
    """Check the counters and histograms with one active input on a controlled clock."""
    p = Pair(res, tag, vko, oko)
    start(p)
    a = new_inst(p)
    icall(p, 'attach ISP', 'MHalVpeSclInstanceAttach', a, attach_cfg(mask=3))
    icall(p, 'NV12', 'MHalVpeSclDmaPortConfig', a, dma_cfg(0, 0x0b))
    # interrupts and frames on a clock
    for w in p.both:
        w.now_us = 5000000
    p.call('irq on', 'MHalVpeSclEnableIrq', lambda w: [w.alloc(irq_cfg(0x20, 0, 0))])
    p.call('irq vif on', 'MHalVpeSclEnableIrq', lambda w: [w.alloc(irq_cfg(0x21, 2, 0, m0=0x12, m1=0x5))])
    gaps = [(1000, 1000, 15000, 1000), (17000, 1000, 30000, 1000), (5000, 1000, 15000, 1000), (150000, 1000, 15000, 1000),
            (1000, 0, 25000, 1000), (1000, 1000, 0, 1000), (95000, 2000, 2000, 2000)]
    for i, (dp, dv, dd, dw) in enumerate(gaps):
        for w in p.both:
            w.now_us += dp
        icall(p, f'stat process {i}', 'MHalVpeSclProcess', a, lambda w: w.cmdq, frame_desc({0: 1, 1: i % 2}),
              decided_ret=(1, 1))
        for dt, bits in ((dv, 0x1), (dd, 0x200)):
            if not dt:
                continue
            for w in p.both:
                w.now_us += dt
            check_irq(p, f'stat irq {i}.{bits:x}', 0, 0, 0, (bits, 0))
        for w in p.both:
            w.now_us += dw
        icall(p, f'stat wait {i}', 'MHalVpeSclSetWaitDone', a, lambda w: w.cmdq, 0)
        show_all(p, f'stat {i}', ('ints', 'inst', 'vif_ints'), late={'ints': int(i == 6)})


@scenario
def sc_os(res, tag, vko, oko):
    """The exported OS, string, file and DMA-memory helpers, before and after the scaler's start."""
    files = {'/tmp/f': b'hello world 123'}
    p = Pair(res, f'{tag}:os', vko, oko, files=files)
    for w in p.both:
        w.now_us = 3007000
    p.call('timestamp', 'DrvSclOsGetSystemTimeStamp', signed=False)
    p.call('delay', 'DrvSclOsDelayTask', lambda w: [7], compare_ret=False)
    p.res.eq(f'{p.tag}:delay sleeps', p.o.env.sleeps, p.v.env.sleeps)
    p.call('attach irq', 'DrvSclOsAttachInterrupt', lambda w: [0x34, 0x1234, 0x55, w.alloc(b'scl\0')])
    res.eq(f'{p.tag}:irq view', world_view(p.o)['irqs'], world_view(p.v)['irqs'])
    p.call('enable irq', 'DrvSclOsEnableInterrupt', lambda w: [0x34])
    p.call('disable irq', 'DrvSclOsDisableInterrupt', lambda w: [0x34])
    p.call('detach irq', 'DrvSclOsDetachInterrupt', lambda w: [0x34])
    res.eq(f'{p.tag}:irq view after', world_view(p.o)['irqs'], world_view(p.v)['irqs'])
    for a, b in ((b'abc', b'abd'), (b'abc', b'abc'), (b'b', b'a')):
        p.call(f'strcmp {a} {b}', 'DrvSclOsStrcmp', lambda w, a=a, b=b: [w.alloc(a + b'\0'), w.alloc(b + b'\0')],
               compare_ret=False, out=lambda w, x: (lambda r: (r > 0) - (r < 0))(s32(w.env.ko.u.reg_read(0x42))))
    p.call('memalloc', 'DrvSclOsMemalloc', lambda w: [0x40, 0x99], compare_ret=False,
           out=lambda w, a: bool(w.env.ko.u.reg_read(0x42)))
    p.call('memfree', 'DrvSclOsMemFree', lambda w: [w.alloc(bytes(16))], compare_ret=False)
    for w in p.both:
        w.mbuf = w.alloc(b'abcdefgh' + bytes(8))
    p.call('memset', 'DrvSclOsMemset', lambda w: [w.mbuf + 2, 0x41, 4], compare_ret=False,
           out=lambda w, a: w.ko.read(w.mbuf, 16))
    p.call('strcat', 'DrvSclOsStrcat', lambda w: [w.mbuf, w.alloc(b'xyz\0')], compare_ret=False,
           out=lambda w, a: w.ko.read(w.mbuf, 16))
    for txt, base in ((b'0x1f', 16), (b'0x1f', 0), (b'123', 10), (b'-45', 10), (b'zz', 16), (b'', 10)):
        p.call(f'strtol {txt} {base}', 'DrvSclOsStrToL', lambda w, t=txt, b=base: [w.alloc(t + b'\0'), b, w.alloc(b'\xee' * 8)],
               out=lambda w, a: w.ko.read(a[2], 8))
    for txt in (b'aa bb cc\n', b'one\n', b'x  y\n', b'\n', b'a b c d e f g h i j k\n', b'ab'):
        def args(w, txt=txt):
            w.tok = w.alloc(bytes(128))
            w.io = w.alloc(struct.pack('<II', 0xeeee, w.tok))
            w.txt = w.alloc(b'_' + txt + b'\0') + 1
            return [w.txt, w.io]
        p.call(f'split {txt!r}', 'DrvSclOsSplitString', args, compare_ret=False,
               out=lambda w, a, txt=txt: (w.ko.u32(w.io), w.ko.read(w.txt - 1, len(txt) + 2),
                                          [w.ko.u32(w.tok + 4 * i) - w.txt if w.ko.u32(w.tok + 4 * i) else None
                                           for i in range(min(w.ko.u32(w.io), 16))]))
    for w in p.both:
        w.fp = w.call('DrvSclFsOpenFile', [w.alloc(b'/tmp/f\0'), 0, 0])
    p.res.eq(f'{p.tag}:open', bool(p.o.fp), bool(p.v.fp))
    p.call('size', 'DrvSclFsGetSize', lambda w: [w.fp])
    p.call('read', 'DrvSclFsReadFile', lambda w: [w.fp, w.alloc(bytes(32)), 5], out=lambda w, a: w.ko.read(a[1], 8))
    p.call('read again', 'DrvSclFsReadFile', lambda w: [w.fp, w.alloc(bytes(32)), 7], out=lambda w, a: w.ko.read(a[1], 8))
    p.call('write', 'DrvSclFsWriteFile', lambda w: [w.fp, w.alloc(b'abc\0'), 3])
    p.call('close', 'DrvSclFsCloseFile', lambda w: [w.fp], compare_ret=False)
    p.call('open missing', 'DrvSclFsOpenFile', lambda w: [w.alloc(b'/nope\0'), 0, 0])
    p.call('open create', 'DrvSclFsOpenFile', lambda w: [w.alloc(b'/tmp/new\0'), 0x41, 0o644], compare_ret=False,
           out=lambda w, a: bool(w.env.ko.u.reg_read(0x42)))
    for when in ('before', 'after', 'deinit'):
        if when == 'after':
            start(p)
        if when == 'deinit':
            p.call('deinit', 'MHalVpeSclDeInit')
        p.call(f'dmem alloc {when}', 'DrvSclOsDirectMemAlloc', lambda w: [w.alloc(b'nm\0'), 0x1000, w.alloc(b'\xee' * 8)],
               compare_ret=False, out=lambda w, a: (bool(w.env.ko.u.reg_read(0x42)), w.ko.read(a[2], 8) != b'\xee' * 8))
        p.call(f'dmem free {when}', 'DrvSclOsDirectMemFree', lambda w: [w.alloc(b'nm\0'), 0x1000, 0x7000, 0x8000])



# ---- the border: our block inside the vendor's mhal.ko, reached from what stays the vendor's ----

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
        sc(res, f'full:{sc.__name__[3:]}', a.vendor, a.ours)
        print(f'full:{sc.__name__[3:]} done, {res.failed - before} failed', flush=True)
    print(f'{res.passed} passed, {res.failed} failed')
    return 1 if res.failed else 0


if __name__ == '__main__':
    sys.exit(main())

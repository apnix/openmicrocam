#!/usr/bin/env python3
"""Compare our g_webcam.ko against the vendor's g_webcam.ko under unicorn (koload.py): each binds and unbinds the USB
device against stand-ins of libcomposite and the function drivers, and the test compares what the UVC function gets.
The UVC stand-in is the function driver of the module's kernel: on 4.9 the camera's usb_f_uvc, whose instance holds
the stream's name in a 32-byte buffer of its own that it frees with the instance, and whose VideoControl interrupt
endpoint is its parameter interrupt_ep_enable (its default read from usb_f_uvc.ko); on 7.3 mainline f_uvc, whose
options hold the name and the endpoint's switch. Each module runs with its own kernel's layouts (klayout.py,
layouts/webcam.c), so --ours takes our 4.9 or our 7.3 build.
usage: webcamcompare.py [--vendor KO] [--ours KO] [-v]
  needs: uv run --with-requirements tools/cam/test/requirements.txt (the pinned unicorn, pyelftools).
  Prints one line per differing check and the summary; exits 1 if any differ."""
import argparse
import os
import struct
import sys

from elftools.elf.elffile import ELFFile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
from koload import Ko  # noqa: E402
import klayout  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

SYSROOT = hostconf.get('MICROCAM_SYSROOT')
MODULES = os.path.join(SYSROOT, 'miservice/modules/4.9.227')
DEF_VENDOR = os.path.join(MODULES, 'g_webcam.ko')
DEF_OURS = os.path.join(REPO, 'kmods/g_webcam/g_webcam.ko')
NAME_BUF = 32	# usb_f_uvc's uvc_alloc_inst: the name's buffer
ENOMEM = 12


def stock_interrupt_ep():
    """usb_f_uvc.ko's interrupt_ep_enable default: the int its __param entry points to."""
    with open(os.path.join(MODULES, 'usb_f_uvc.ko'), 'rb') as f:
        elf = ELFFile(f)
        sym = elf.get_section_by_name('.symtab')
        rel = {r['r_offset']: r for r in elf.get_section_by_name('.rel__param').iter_relocations()}
        param = elf.get_section_by_name('__param').data()

        def target(off):	# the address an ABS32 word holds: its symbol's section and the addend in place
            s = sym.get_symbol(rel[off]['r_info_sym'])
            return elf.get_section(s['st_shndx']), s['st_value'] + struct.unpack_from('<I', param, off)[0]

        sec, at = target(0)
        assert sec.data()[at:].split(b'\0')[0] == b'interrupt_ep_enable'
        sec, at = target(16)	# kernel_param: name, mod, ops, perm, level, flags, arg
        return struct.unpack_from('<i', sec.data(), at)[0]


class Run:
    """One module, one scenario: bind (adding a function to the configuration fails with `add_err`), then unbind
    when bind succeeded."""

    def __init__(self, ko, add_err=0):
        self.L = L = klayout.load(ko, 'webcam')
        self.old = L['RELEASE'] == '4.9.227'
        self.instances, self.puts, self.freed = {}, [], set()
        self.add_err = add_err
        self.m = m = Ko(ko, self.handlers())
        cdev = m.alloc(bytes(1024))
        self.bind = self._signed(m.call('webcam_bind', [cdev]))
        self.uvc = next((a for a, (n, _) in self.instances.items() if n == 'uvc'), None)
        self.after_bind = self.uvc_state(self.uvc) if self.uvc else None
        if self.bind == 0:
            m.call('webcam_unbind', [cdev])

    @staticmethod
    def _signed(v):
        v &= 0xFFFFFFFF
        return v - (1 << 32) if v & 0x80000000 else v

    def uvc_state(self, fi):
        """(the name, whether it is in the instance's own buffer, the interrupt endpoint's switch)."""
        m, L = self.m, self.L
        if self.old:
            p, buf = m.u32(fi + L['UVC_NAME']), self.instances[fi][1]
            raw = m.read(p, NAME_BUF) if p == buf else m.cstr(p, 64) + b'\0'
            name = raw.split(b'\0')[0].decode() if b'\0' in raw else '<unterminated>'
            return name, p == buf, stock_interrupt_ep()
        name = m.cstr(fi + L['UVC_NAME'], 32).decode()
        return name, True, m.read(fi + L['UVC_INTERRUPT_EP'], 1)[0]

    def handlers(self):
        L = self.L

        def get_instance(m, a):
            name = m.cstr(a[0]).decode()
            fi = m.alloc(bytes(4096))
            buf = None
            if name == 'uvc' and self.old:	# uvc_alloc_inst: the name's own buffer, uninitialised memory
                buf = m.alloc(b'\xa5' * NAME_BUF)
                m.write(fi + L['UVC_NAME'], struct.pack('<I', buf))
            self.instances[fi] = (name, buf)
            return fi

        def put_instance(m, a):
            name, buf = self.instances[a[0]]
            if name == 'uvc':	# uvc_free_inst frees the name's pointer on 4.9
                self.puts.append(m.u32(a[0] + L['UVC_NAME']) == buf if self.old else True)
            return 0

        def string_ids(m, a):
            at, i = a[1], 1
            while m.u32(at + L['USB_STRING_S']):
                m.write(at, bytes([i]))
                at, i = at + L['USB_STRING_SIZE'], i + 1
            return 0

        def add_config(m, a):	# the configuration's bind callback adds the functions
            return m.call(a[2], [a[1]])

        def copy(m, a, n, full_length=False):	# strscpy, or strlcpy (the source's length)
            s = m.cstr(a[1])
            m.write(a[0], s[:n - 1] + b'\0')
            return len(s) if full_length or len(s) < n else -7

        def memcpy(m, a):
            m.write(a[0], m.read(a[1], a[2]))
            return a[0]

        def memset(m, a):
            m.write(a[0], bytes([a[1] & 0xFF]) * a[2])
            return a[0]

        def zero(m, a):
            return 0

        return {
            'usb_string_ids_tab': string_ids, 'usb_get_function_instance': get_instance,
            'usb_put_function_instance': put_instance, 'usb_add_config': add_config,
            'usb_get_function': lambda m, a: m.alloc(bytes(512)), 'usb_add_function': lambda m, a: -self.add_err, 'usb_put_function': zero,
            'fsg_common_set_num_buffers': zero, 'fsg_common_set_cdev': zero, 'fsg_common_set_sysfs': zero,
            'fsg_common_create_luns': zero, 'fsg_common_set_inquiry_string': zero,
            'strscpy': lambda m, a: copy(m, a, a[2]), 'sized_strscpy': lambda m, a: copy(m, a, a[2]),
            'strlcpy': lambda m, a: copy(m, a, a[2], True),
            '__kmalloc': lambda m, a: m.alloc(bytes(a[0])), '__kmalloc_noprof': lambda m, a: m.alloc(bytes(a[0])),
            'kfree': zero, 'memcpy': memcpy, 'memset': memset,
            # the vendor's: its parameters, its log and the network function's addresses
            'usb_composite_overwrite_options': zero, 'uvc_set_trace_param': zero, 'printk': zero, '_dev_info': zero,
            'gether_set_qmult': zero, 'gether_set_host_addr': zero, 'gether_set_dev_addr': zero,
        }


class Compare:
    def __init__(self, verbose):
        self.total = self.failed = 0
        self.verbose = verbose

    def check(self, name, vendor, ours):
        self.total += 1
        if vendor != ours:
            self.failed += 1
            print(f'DIFF {name}: vendor {vendor!r}, ours {ours!r}')
        elif self.verbose:
            print(f'ok   {name}: {ours!r}')


def run_all(c, vendor, ours):
    # 1: bind and unbind: the UVC function gets the stream's name in its own buffer and keeps it to its free; the
    # VideoControl interrupt endpoint as stock (4.9: usb_f_uvc's parameter; 7.3: g_webcam switches it on)
    v, o = Run(vendor), Run(ours)
    c.check('bind/result', v.bind, o.bind)
    c.check('bind/uvc_name', v.after_bind[0], o.after_bind[0])
    c.check('bind/uvc_name_in_own_buffer', v.after_bind[1], o.after_bind[1])
    c.check('bind/uvc_interrupt_ep', v.after_bind[2], o.after_bind[2])
    c.check('unbind/uvc_name_freed_is_own_buffer', v.puts, o.puts)
    # 2: a function cannot be added to the configuration: the instances go back, the name's buffer still the function's own
    v, o = Run(vendor, ENOMEM), Run(ours, ENOMEM)
    c.check('bind_fails/result', v.bind, o.bind)
    c.check('bind_fails/uvc_name_freed_is_own_buffer', v.puts, o.puts)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--vendor', default=DEF_VENDOR)
    ap.add_argument('--ours', default=DEF_OURS)
    ap.add_argument('-v', '--verbose', action='store_true')
    args = ap.parse_args()
    c = Compare(args.verbose)
    run_all(c, args.vendor, args.ours)
    print(f'webcamcompare: {c.failed} of {c.total} checks failed')
    sys.exit(1 if c.failed else 0)


if __name__ == '__main__':
    main()

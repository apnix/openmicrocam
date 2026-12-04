#!/usr/bin/env python3
"""Write yz_desc.h, the UVC descriptors of our g_webcam, from uvc.toml: each descriptor's fields laid out in the byte order
of the UVC specification, the control masks from microcamd's control table, and beside them the format list the gadget
shows microcamd (/sys/module/g_webcam/parameters/formats) and each frame's buffer size in the descriptors' order.
usage: gen_desc.py <out.h>"""
import os, re, struct, sys, tomllib, uuid

HERE = os.path.dirname(os.path.abspath(__file__))
spec = tomllib.load(open(os.path.join(HERE, 'uvc.toml'), 'rb'))
CS_INTERFACE = 0x24
GUIDS = {'H264': '34363248-0000-0010-8000-00aa00389b71', 'H265': '35363248-0000-0010-8000-00aa00389b71'}

# Advertised controls = the ones microcamd serves: selector -> bmControls bit (UVC 1.5 table 4-3, camera terminal, and
# table 4-6, processing unit).
CT_BIT = {0x01: 0, 0x02: 1, 0x03: 2, 0x04: 3, 0x05: 4, 0x06: 5, 0x07: 6, 0x09: 7, 0x0a: 8, 0x0b: 9, 0x0c: 10, 0x0d: 11,
          0x0e: 12, 0x0f: 13, 0x10: 14, 0x11: 18, 0x08: 17, 0x12: 19, 0x13: 20, 0x14: 21}
PU_BIT = {0x02: 0, 0x03: 1, 0x06: 2, 0x07: 3, 0x08: 4, 0x09: 5, 0x0a: 6, 0x0c: 7, 0x01: 8, 0x04: 9, 0x05: 10, 0x10: 11,
          0x0b: 12, 0x0d: 13, 0x0e: 14, 0x0f: 15, 0x11: 16, 0x12: 17}
table = open(os.path.join(HERE, '..', '..', 'crates/microcam-core/src/uvc_controls.rs')).read()
served = re.findall(r'\((CAMERA_TERMINAL|PROCESSING_UNIT), (0x[0-9a-fA-F]+)\) =>', table)
masks = {unit: sum(1 << bits[int(sel, 16)] for u, sel in served if u == unit)
         for unit, bits in (('CAMERA_TERMINAL', CT_BIT), ('PROCESSING_UNIT', PU_BIT))}
assert all(masks.values()), served


def descriptor(subtype, body):
    """A class-specific interface descriptor: length, type, subtype, then its fields."""
    return bytes([3 + len(body), CS_INTERFACE, subtype]) + body


def le(value, size):
    return value.to_bytes(size, 'little')


def guid(text):
    return uuid.UUID(text).bytes_le


def control_chain(c):
    """Header, camera terminal, processing unit, the extension units, output terminal: the order the host walks."""
    h, cam, pu, out = c['header'], c['camera'], c['processing'], c['output']
    # the gadget fills in the total length, the interface collection and its interface number
    yield 'vc_header', descriptor(0x01, le(h['uvc'], 2) + le(0, 2) + le(h['clock_hz'], 4) + bytes(2))
    n = cam['control_bytes']
    yield 'camera', descriptor(0x02, bytes([cam['id']]) + le(cam['type'], 2) + bytes([cam.get('assoc', 0), cam.get('string', 0)])
                               + le(cam.get('focal_min', 0), 2) + le(cam.get('focal_max', 0), 2)
                               + le(cam.get('ocular_focal', 0), 2) + bytes([n]) + le(masks['CAMERA_TERMINAL'], n))
    n = pu['control_bytes']
    yield 'processing', descriptor(0x05, bytes([pu['id'], pu['source']]) + le(pu.get('max_multiplier', 0), 2) + bytes([n])
                                   + le(masks['PROCESSING_UNIT'], n) + bytes([pu.get('string', 0)]))
    for xu in c['extension']:
        src, n = xu['sources'], xu['control_bytes']
        yield f'xu{xu["id"]}', descriptor(0x06, bytes([xu['id']]) + guid(xu['guid']) + bytes([0, len(src)]) + bytes(src)
                                          + bytes([n]) + bytes(n) + bytes([xu.get('string', 0)]))
    yield 'output', descriptor(0x03, bytes([out['id']]) + le(out['type'], 2)
                               + bytes([out.get('assoc', 0), out['source'], out.get('string', 0)]))


def streaming(s):
    """Input header; each format, its frames, its still-image frames; colour matching."""
    n = s['control_bytes']
    controls = b''.join(le(v, n) for v in s['format_controls'])
    assert len(s['format_controls']) == s['formats_declared']
    # the gadget fills in the total length and the endpoint address
    yield 'vs_header', descriptor(0x01, bytes([s['formats_declared']]) + le(0, 2) + bytes([0, s.get('info', 0), s['terminal'],
                                  s.get('still_method', 0), s.get('trigger_support', 0), s.get('trigger_usage', 0), n]) + controls)
    for fi, f in enumerate(s['format'], 1):
        name, frames, mjpeg = f['codec'].lower(), f['frames'], f['codec'] == 'MJPEG'
        common = bytes([f['default_frame'], *f.get('aspect', (0, 0)), f.get('interlace', 0), f.get('copy_protect', 0)])
        if mjpeg:
            yield name, descriptor(0x06, bytes([fi, len(frames), f.get('flags', 0)]) + common)
        else:
            yield name, descriptor(0x10, bytes([fi, len(frames)]) + guid(GUIDS[f['codec']]) + bytes([f['bits_per_pixel']])
                                   + common + bytes([f.get('variable_size', 0)]))
        for ri, fr in enumerate(frames, 1):
            w, h = fr['size']
            ints = fr['intervals']
            head = bytes([ri, fr.get('caps', 0)]) + struct.pack('<HHII', w, h, *fr['bitrate'])
            tail = b''.join(le(i, 4) for i in ints)
            if mjpeg:
                body = head + struct.pack('<IIB', fr['max_buffer'], fr['default_interval'], len(ints)) + tail
            else:
                body = head + struct.pack('<IBI', fr['default_interval'], len(ints), fr.get('bytes_per_line', 0)) + tail
            yield f'{name}_f{ri}', descriptor(0x07 if mjpeg else 0x11, body)
        for si, st in enumerate(f.get('stills', ()), 1):
            sizes = b''.join(struct.pack('<HH', *wh) for wh in st['sizes'])
            yield f'{name}_s{si}', descriptor(0x03, bytes([st.get('endpoint', 0), len(st['sizes'])]) + sizes
                                              + bytes([len(st['compression'])]) + bytes(st['compression']))
    c = s['colour']
    yield 'colour', descriptor(0x0d, bytes([c['primaries'], c['transfer'], c['matrix']]))


def format_list():
    """The format list the loaded gadget shows microcamd (parameter `formats`): probe/commit name formats and frames by
    index. Intervals in UVC 100 ns units, fastest first; max_buffer the bytes of each of the gadget's frame buffers."""
    out = ['schema = 2']
    for fi, f in enumerate(spec['streaming']['format'], 1):
        out += ['[[format]]', f'index = {fi}', f'codec = "{f["codec"]}"', f'default_frame = {f["default_frame"]}', 'frame = [']
        for ri, fr in enumerate(f['frames'], 1):
            w, h = fr['size']
            out.append(f'{{index = {ri}, width = {w}, height = {h}, max_buffer = {fr["max_buffer"]}, '
                       f'intervals = [{", ".join(map(str, fr["intervals"]))}], default_interval = {fr["default_interval"]}}},')
        out.append(']')
    text = '\n'.join(out + [''])
    assert len(text) < 4000, 'a module parameter shows at most a page'
    return text


def array(name, chain):
    return 'static struct uvc_descriptor_header *yz_%s[] = {\n%s\tNULL,\n};\n' % (
        name, ''.join(f'\t(struct uvc_descriptor_header *)yz_{n},\n' for n, _ in chain))


control = list(control_chain(spec['control']))
stream = list(streaming(spec['streaming']))
with open(sys.argv[1], 'w') as f:
    f.write('/* Generated by gen_desc.py from uvc.toml; do not edit. */\n')
    for n, x in control + stream:
        f.write('static u8 yz_%s[%d] __aligned(4) = { %s };\n' % (n, len(x), ', '.join('0x%02x' % c for c in x)))
    f.write(array('control', control) + array('streaming', stream))
    f.write('static const u32 yz_frame_buffer[] = { %s };\n' % ', '.join(
        str(fr['max_buffer']) for f_ in spec['streaming']['format'] for fr in f_['frames']))
    f.write('static const char yz_format_list[] =\n%s;\n' % ''.join(
        '\t"%s\\n"\n' % l.replace('"', '\\"') for l in format_list().splitlines()))
print('control', len(control), 'streaming', len(stream))

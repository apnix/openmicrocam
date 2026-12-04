#!/usr/bin/env python3
"""Lay out an ISP API bin (the file microcamd loads as its ISP tuning, iq_bin in config.toml) from its text form: the
header's fields, then each record in text order, its payload filled field by field. The layout:
docs/firmware/components/isp-3-iq-api.md §6.1.
usage: iq-api-bin.py IQ.txt OUT.bin

Text: `chip`, `version`, `key`, `checksum_enable` lines; then per record a line `record ID NAME size BYTES pointers OFF...`
and its fields, one a line: `OFFSET TYPE COUNT SETS STRIDE NAME = VALUES`, COUNT elements at OFFSET in each of SETS sets
STRIDE bytes apart, the values set by set; a field's further values on the indented lines after it. Every payload byte
belongs to exactly one field."""
import struct, sys

TYPES = {'u8': 'B', 's8': 'b', 'u16': 'H', 's16': 'h', 'u32': 'I', 's32': 'i'}


def parse(path):
    header, records, field = {}, [], None
    for line in open(path):
        line = line.split('#', 1)[0].rstrip()
        if not line:
            continue
        if line[0].isspace():
            field['values'] += [int(v, 0) for v in line.split()]
            continue
        words = line.split()
        if words[0] in ('chip', 'version', 'key', 'checksum_enable'):
            header[words[0]] = int(words[1], 0)
        elif words[0] == 'record':
            assert words[3] == 'size' and words[5] == 'pointers', line
            records.append({'id': int(words[1], 16), 'size': int(words[4]), 'pointers': [int(p) for p in words[6:]],
                            'fields': []})
        else:
            spec, values = line.split('=', 1)
            off, kind, count, sets, stride, name = spec.split()
            field = {'off': int(off), 'type': TYPES[kind], 'count': int(count), 'sets': int(sets), 'stride': int(stride),
                     'name': name, 'values': [int(v, 0) for v in values.split()]}
            records[-1]['fields'].append(field)
    return header, records


def payload(record):
    out, owner = bytearray(record['size']), [None] * record['size']
    for f in record['fields']:
        size = struct.calcsize(f['type'])
        assert len(f['values']) == f['count'] * f['sets'], f"{record['id']:#x} {f['name']}: {len(f['values'])} values"
        for s in range(f['sets']):
            at = f['off'] + s * f['stride']
            struct.pack_into(f'<{f["count"]}{f["type"]}', out, at, *f['values'][s * f['count']:(s + 1) * f['count']])
            for b in range(at, at + f['count'] * size):
                assert owner[b] is None, f"{record['id']:#x}: {f['name']} overlaps {owner[b]}"
                owner[b] = f['name']
    assert None not in owner, f"{record['id']:#x}: byte {owner.index(None)} belongs to no field"
    return bytes(out)


def image(path):
    h, records = parse(path)
    data = b''
    for r in records:
        n = len(r['pointers'])
        body = struct.pack(f'<HH{n}I', r['id'], n, *r['pointers']) + payload(r)
        data += struct.pack('<3I', h['key'], 5, len(body)) + body
    return struct.pack('<8I', h['chip'], h['version'], len(data), sum(data) & 0xffffffff, h['key'], 0,
                       h['checksum_enable'], 0) + data


if __name__ == '__main__':
    open(sys.argv[2], 'wb').write(image(sys.argv[1]))

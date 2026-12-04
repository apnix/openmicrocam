# SPDX-License-Identifier: MIT-0 OR GPL-2.0
"""Lay out an IQ file from its text form: every entry of the item schema (items.inc), in item order, with the values the
text gives it, behind the file header (checksum, 0). The layout: docs/firmware/components/isp-4-iq-engine.md §13.2.
usage: iq-image.py IQ.txt > fallback.inc     (the C initializer of the built-in image)
       iq-image.py IQ.txt --bin OUT.bin      (the file itself)"""

import re
import struct
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ITEMS = 0x430
# element type (low 5 bits of the item type) -> struct format of one element
ELEMENT = {0: 'B', 1: 'b', 2: 'H', 3: 'h', 4: 'I', 5: 'i'}
for base in (8, 15):
    for k in range(6):
        ELEMENT[base + k] = ELEMENT[k]


def schema():
    """[(columns, rows, type)] by item number, as config.c builds its table from items.inc."""
    items = [(0, 0, 0)] * ITEMS
    text = (HERE / 'items.inc').read_text()
    for first, last, columns, rows, kind in re.findall(
            r'\[(0x[0-9a-f]+)(?: \.\.\. (0x[0-9a-f]+))?\] = \{ (\d+), (\d+), (0x[0-9a-f]+) \}', text):
        for item in range(int(first, 16), int(last or first, 16) + 1):
            items[item] = (int(columns), int(rows), int(kind, 16))
    return items


def entry(item, shape, values):
    """An item's bytes: none for a marker; {item, the value as a 32-bit word, 0, 0} for a scalar
    (a signed one sign-extended); {item, elements} for the rest."""
    columns, rows, kind = shape
    base = kind & 0x1f
    if base not in ELEMENT:
        assert not values, f'item {item:#x} has no entry but is given values'
        return b''
    if base < 6:
        assert len(values) == 1, f'item {item:#x}: one value'
        return struct.pack('<I', item) + struct.pack('<i' if base & 1 else '<I', values[0]).ljust(12, b'\0')
    assert len(values) == columns * rows, f'item {item:#x}: {rows} x {columns} values, given {len(values)}'
    return struct.pack('<I', item) + struct.pack(f'<{len(values)}{ELEMENT[base]}', *values)


def read(path):
    """{item: [values]} from the text: a line `ITEM NAME v v v ...`, rows of a table on the lines after it."""
    values, item = {}, None
    for line in Path(path).read_text().splitlines():
        line = line.split('#', 1)[0]
        if not line.strip():
            continue
        words = line.split()
        if not line[0].isspace():
            item = int(words[0], 16)
            assert item not in values, f'item {item:#x} twice'
            values[item], words = [], words[2:]
        values[item] += [int(w, 0) for w in words]
    return values


def image(path):
    values = read(path)
    items = schema()
    assert all(item < ITEMS for item in values), 'an item past the schema'
    data = b''.join(entry(item, shape, values.get(item, [])) for item, shape in enumerate(items))
    checksum = sum(w for w, in struct.iter_unpack('<I', data[:len(data) & ~3])) & 0xffffffff
    return struct.pack('<II', checksum, 0) + data


def main():
    data = image(sys.argv[1])
    if sys.argv[2:3] == ['--bin']:
        Path(sys.argv[3]).write_bytes(data)
        return
    for offset in range(0, len(data), 16):
        print('\t' + ', '.join(f'0x{byte:02x}' for byte in data[offset:offset + 16]) + ',')


if __name__ == '__main__':
    main()

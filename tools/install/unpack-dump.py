#!/usr/bin/env python3
"""Unpack a NOR dump of the camera into the tree the build and checkparts.py read.

usage: unpack-dump.py NOR.BIN [OUTDIR]
NOR.BIN: the whole 16 MB flash, or the flash up to the end of its last partition (a dump read through the camera's
kernel, `install.py dump`). OUTDIR gets: nor.bin (a copy), kernel-Image (the kernel uncompressed from its uImage),
kallsyms.txt (its symbols as /proc/kallsyms prints them), kernel.dtb (its built-in device tree), rootfs/ and miservice/
(squashfs), customer/ (jffs2), misc/ (the files of the MISC partition's firmwarefs, the camera's /misc), env.txt (U-Boot's
environment, one NAME=value a line). OUTDIR defaults to MICROCAM_SYSROOT
(docs/TOOLS.md), where the build and the install look for the dump.
Needs unsquashfs (squashfs-tools) and jefferson (pip install jefferson). The regions are those of the tested camera's
partition table; checkparts.py stops when the table (MXPT) of a dump differs.
"""
import binascii, lzma, os, shutil, struct, subprocess, sys, tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from checkparts import MTD, hostconf  # noqa: E402

FLASH = 16 << 20
PARTITIONED = MTD[-1][1] + MTD[-1][2]  # the end of the last partition
REGIONS = {'UBOOT_ENV': (0x6F000, 0x1000), 'KERNEL': (0x70000, 0x210000), 'rootfs': (0x280000, 0x200000),
           'miservice': (0x480000, 0x400000), 'customer': (0x880000, 0x610000), 'misc': (0xE90000, 0xA0000)}
ERASE = 0x10000  # the flash's erase block, firmwarefs's block


def env(blob):
    """U-Boot's environment block: CRC32 (little endian) of the rest, then NAME=value strings up to an empty one."""
    crc = struct.unpack('<I', blob[:4])[0]
    if binascii.crc32(blob[4:]) != crc:
        raise SystemExit('unpack: the U-Boot environment fails its CRC')
    return [s.decode('latin-1') for s in blob[4:].split(b'\0\0')[0].split(b'\0') if s]


def kallsyms(img):
    """The kernel's symbol table from its own kallsyms tables, as [(address, type, name)] in the kernel's order.
    The tables lie in this order: the addresses (or offsets from a base), the count, the compressed names, a marker every
    256 names, 256 tokens, the tokens' 256 offsets; each is found by what the next one says of it."""
    u16 = lambda o: struct.unpack_from('<H', img, o)[0]  # noqa: E731
    u32 = lambda o: struct.unpack_from('<I', img, o)[0]  # noqa: E731
    for p in range(0, len(img) - 512, 4):
        if u16(p) != 0 or u16(p + 2) == 0:
            continue
        idx = struct.unpack_from('<256H', img, p)  # the tokens' offsets: rising by the length of each token
        if any(not 1 < b - a < 64 for a, b in zip(idx, idx[1:])):
            continue
        for t in range(p - idx[-1] - 2, p - idx[-1] - 70, -1):
            if t >= 0 and img[t + idx[-1]] and all(img[t + i - 1] == 0 for i in idx[1:]):
                break
        else:
            continue
        tokens = [img[t + i:img.index(b'\0', t + i)].decode('latin-1') for i in idx]
        m = t - 4
        while u32(m) == 0:
            m -= 4
        marks = []
        while True:
            marks.append(u32(m))
            if marks[-1] == 0:
                break
            m -= 4
        marks.reverse()
        for q in range(m - 4, m - marks[-1] - 0x10000, -4):
            n = u32(q)
            if n == 0 or (n + 255) // 256 != len(marks):
                continue
            for start in range(q + 4, q + 20, 4):  # the names come after the count and its padding
                off, names = start, []
                for i in range(n):
                    if i % 256 == 0 and off - start != marks[i // 256]:
                        break
                    names.append(''.join(tokens[c] for c in img[off + 1:off + 1 + img[off]]))
                    off += 1 + img[off]
                else:
                    break
                if img[start:start + 4] != bytes(4):
                    break
            if len(names) != n:
                continue
            b = q - 4
            while u32(b) == 0:
                b -= 4
            for e in range(b, b - 16, -4):  # offsets from a base: the offsets, padding, the base
                offs = struct.unpack_from(f'<{n}i', img, e - 4 * n)
                if offs[0] == 0 and all(x <= y for x, y in zip(offs, offs[1:])):
                    addrs = [(u32(b) + o) & 0xFFFFFFFF if o >= 0 else (u32(b) - 1 - o) & 0xFFFFFFFF for o in offs]
                    break
            else:
                addrs = struct.unpack_from(f'<{n}I', img, q - 4 * n)
            return [(a, nm[0], nm[1:]) for a, nm in zip(addrs, names)]
    raise SystemExit('unpack: the kernel has no kallsyms tables')


def device_tree(img):
    """The device tree built into the kernel: the flattened tree (magic, a total size that fits, version 17)."""
    at = img.find(b'\xd0\x0d\xfe\xed')
    while at >= 0:
        size, version = struct.unpack_from('>I', img, at + 4)[0], struct.unpack_from('>I', img, at + 20)[0]
        if version == 17 and at + size <= len(img):
            return img[at:at + size]
        at = img.find(b'\xd0\x0d\xfe\xed', at + 1)
    raise SystemExit('unpack: the kernel has no built-in device tree')


def firmwarefs(part):
    """{name: content} of the root directory of a firmwarefs image (docs/firmware/components/misc-firmwarefs.md §2):
    littlefs v2 metadata in erase blocks, file data in subblocks that open with an 8-byte header."""
    def tags(blk):
        """The revision of a metadata block and the tags of its commits whose CRC holds: [(type, id, data)]."""
        d = part[blk * ERASE:(blk + 1) * ERASE]
        out, pending, off, prev, start = [], [], 4, 0xFFFFFFFF, 0
        while off + 4 <= len(d):
            tag = struct.unpack_from('>I', d, off)[0] ^ prev
            kind, tid, size = (tag >> 20) & 0x7FF, (tag >> 10) & 0x3FF, tag & 0x3FF
            n = 0 if size == 0x3FF else size
            if tag >> 31 or off + 4 + n > len(d):
                break
            if kind >> 8 == 5:  # a CRC closes the commit
                if binascii.crc32(d[start:off + 4]) ^ 0xFFFFFFFF != struct.unpack_from('<I', d, off + 4)[0]:
                    break
                out, pending = out + pending, []
                prev = tag ^ ((kind & 1) << 31)
                off = start = off + 4 + n
                continue
            pending.append((kind, tid, d[off + 4:off + 4 + n]))
            prev, off = tag, off + 4 + n
        return struct.unpack_from('<I', d)[0], out

    entries, pair = [], (0, 1)  # entries by id: [(kind, name), struct kind, struct]
    while pair:
        (ra, ta), (rb, tb) = tags(pair[0]), tags(pair[1])
        log = ta if ta and (not tb or (ra - rb) & 0xFFFFFFFF < 0x80000000) else tb
        base, pair = len(entries), None
        for kind, tid, data in log:
            i = base + tid
            if kind == 0x401:
                entries.insert(i, [None, None, None])
            elif kind == 0x4FF:
                del entries[i]
            elif kind >> 8 == 0 and tid != 0x3FF:
                entries += [[None, None, None] for _ in range(i + 1 - len(entries))]
                entries[i][0] = (kind, data.decode('latin-1'))
            elif kind in (0x201, 0x202):
                entries[i][1:] = [kind, data]
            elif kind == 0x601:  # the directory goes on in another pair
                pair = tuple(x & 0x3FFFFF for x in struct.unpack('<II', data))
    sub = struct.unpack_from('<8I', entries[0][2])[7]

    def chain(head, size):
        """A file's data: a skip list of subblocks from its last one; subblock n holds after its header ctz(n)+1
        pointers back (none for the first), pointer 0 to subblock n-1, then data."""
        b = sub - 16
        last = (size - 1) // b
        if last:
            last = (size - 1 - 4 * (bin(last - 1).count('1') + 2)) // b
        chunks, leb = [], head
        for n in range(last, -1, -1):
            at = (leb & 0x3FFFFF) * ERASE + ((leb >> 22) & 0x3F) * sub
            chunks.append(part[at + 8 + (4 * (n & -n).bit_length() if n else 0):at + sub])
            if n:
                leb = struct.unpack_from('<I', part, at + 8)[0]
        return b''.join(reversed(chunks))[:size]

    files = {}
    for name, kind, data in entries[1:]:
        if name and name[0] == 0x001:
            size = struct.unpack_from('<I', data, 4)[0] if kind == 0x202 else 0
            files[name[1]] = chain(struct.unpack_from('<I', data)[0], size) if size else (data if kind == 0x201 else b'')
    return files


def main():
    if len(sys.argv) not in (2, 3):
        sys.exit(__doc__.strip().split('\n')[2])
    src = sys.argv[1]
    out = sys.argv[2] if len(sys.argv) == 3 else hostconf.get('MICROCAM_SYSROOT')
    nor = open(src, 'rb').read()
    if len(nor) not in (FLASH, PARTITIONED):
        sys.exit(f'unpack: {src} has {len(nor)} bytes, a dump of this flash has {FLASH} (or {PARTITIONED}, read through '
                 f'the kernel)')
    # pipx puts jefferson into ~/.local/bin, which a shell opened before that install does not search
    os.environ['PATH'] += os.pathsep + os.path.expanduser('~/.local/bin')
    for tool, pkg in (('unsquashfs', 'sudo apt install squashfs-tools'), ('jefferson', 'pipx install jefferson')):
        if not shutil.which(tool):
            sys.exit(f'unpack: {tool} is not installed ({pkg})')
    os.makedirs(out, exist_ok=True)
    if os.path.abspath(src) != os.path.abspath(os.path.join(out, 'nor.bin')):
        shutil.copyfile(src, os.path.join(out, 'nor.bin'))
    off, _ = REGIONS['KERNEL']
    size = struct.unpack('>I', nor[off + 12:off + 16])[0]
    kernel = lzma.decompress(nor[off + 64:off + 64 + size])
    open(os.path.join(out, 'kernel-Image'), 'wb').write(kernel)
    open(os.path.join(out, 'kallsyms.txt'), 'w').write(''.join(f'{a:08x} {t} {n}\n' for a, t, n in kallsyms(kernel)))
    open(os.path.join(out, 'kernel.dtb'), 'wb').write(device_tree(kernel))
    off, size = REGIONS['misc']
    dest = os.path.join(out, 'misc')
    if os.path.exists(dest):
        shutil.rmtree(dest)
    os.makedirs(dest)
    for name, data in firmwarefs(nor[off:off + size]).items():
        open(os.path.join(dest, name), 'wb').write(data)
    off, size = REGIONS['UBOOT_ENV']
    open(os.path.join(out, 'env.txt'), 'w').write(''.join(l + '\n' for l in env(nor[off:off + size])))
    with tempfile.TemporaryDirectory() as tmp:
        for name, tool in (('rootfs', 'squashfs'), ('miservice', 'squashfs'), ('customer', 'jffs2')):
            off, size = REGIONS[name]
            img = os.path.join(tmp, name)
            open(img, 'wb').write(nor[off:off + size])
            dest = os.path.join(out, name)
            if os.path.exists(dest):
                shutil.rmtree(dest)
            cmd = (['unsquashfs', '-no-xattrs', '-quiet', '-d', dest, img] if tool == 'squashfs'
                   else ['jefferson', '-d', dest, img])
            p = subprocess.run(cmd, capture_output=True, text=True)
            if p.returncode != 0 or not os.path.isdir(dest):
                sys.exit(f'unpack: {name} failed: {(p.stderr or p.stdout).strip()[-300:]}')
            n = sum(len(f) for _, _, f in os.walk(dest))
            print(f'{name}: {n} files')
    print(f'the dump is {os.path.join(out, "nor.bin")}: the camera\'s flash, the copy of the original firmware. The rest of '
          f'{out} is the same flash unpacked, which the build reads')


if __name__ == '__main__':
    main()

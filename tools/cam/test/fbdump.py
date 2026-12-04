"""The facts a framebuffer driver's mi_sys proc dump states (the stock fbdev.ko's text, which ours prints too).

usage (as a library): planes, cursor = dump_facts(text)
"""
import re

# Each fact: (name, its pattern); the groups read as numbers (hex with 0x, a colour key's bare hex) or words.
PLANE_FACTS = [
    ('id', r'Framebuffer id = (.+?) \n'),
    ('mode', r'xres=(\d+), yres=(\d+)'),
    ('virtual', r'xres_virtual=(\d+), yres_virtual=(\d+)'),
    ('offset', r'xoffset=(\d+),yoffset=(\d+)'),
    ('line', r'line_length=(0x[0-9a-f]+)'),
    ('memory', r'smem_start=(0x[0-9a-f]+)\nMemory Size=(0x[0-9a-f]+)'),
    ('layer gwin', r'Gop ID=(\d+)\nGwin ID=(\d+)'),
    ('users', r'Open Count=(\d+)'),
    ('shown', r'Visible State=(\d+)'),
    ('miu', r'\nMIU Sel=(\d)'),
    ('out', r'ColorSpace=(\w+)'),
    ('format', r'ColorFomrmat=(\w+)'),
    ('stretch at', r'StretchWindow Pos\[(\d+),(\d+)\]'),
    ('stretch', r'Src\[(\d+),(\d+)\],StretchWindow Dst\[(\d+),(\d+)\]'),
    ('gwin', r'Gwin Pos\[(\d+),(\d+)\]\nGwin Size\[(\d+),(\d+)\]\nGwin PhyAddr=(0x[0-9a-f]+)'),
    ('key', r'ColorKey Enable=(\d)\nColorKey Val=\[([0-9a-f]+),([0-9a-f]+),([0-9a-f]+)\]'),
    ('alpha', r'Enable Alpha Blend=(\d+)\nEnalbe Multi Alpha=(\d+)\nGlobal Alpha Val=(0x[0-9a-f]+)\n'
     r'Alpha0=(0x[0-9a-f]+),Alpha1=(0x[0-9a-f]+).*\nSupport Set pixel alha val for ARGB1555=(\d)'),
    ('hstart', r'GOP Hstart=(\d+)'),
    ('timing', r'Current TimingWidth=(\d+),TimingWidth=(\d+)'),
]
CURSOR_FACTS = [
    ('layer gwin', r'Cursor Gop ID=(\d+)\nCursor Gwin ID=(\d+)'),
    ('buffer', r'Cursor MIU Sel=(\d)\nCursor PhyAddr=(0x[0-9a-f]+)'),
    ('format', r'Cursor ColorFmt=(\w+)'),
    ('icon', r'Icon Width=(\d+),Height=(\d+)'),
    ('hotspot', r'HotSpot\[(\d+),(\d+)\]'),
    ('pointer', r'request pos\[(\d+),(\d+)\]'),
    ('shown', r'Cursor Visible=(\d+)'),
    ('gwin', r'Cursor Gwin Pos\[(-?\d+),(-?\d+)\]\nCursor Gwin Size\[(-?\d+),(-?\d+)\]\nCursor Gwin Pitch=(0x[0-9a-f]+)'),
    ('stretch', r'StretchWindow pos\[(\d+),(\d+)\]\nCursor StretchWin Src\[(\d+),(\d+)\],Dst\[(\d+),(\d+)\]'),
    ('key', r'Cursor ColorKey Enable=(\d+)\nCursor ColorKey Value=\[(0x[0-9a-f]+),(0x[0-9a-f]+),(0x[0-9a-f]+)\]'),
    ('alpha', r'Cursor AlphaBlend Enable=(\d+)\nCursor MultiAlpha Enable=(\d+)\nCursor Global Alpha Val=(0x[0-9a-f]+)\n'
     r'Cursor Alpha0=(0x[0-9a-f]+),Alpha1=(0x[0-9a-f]+).*\nSupport Set pixel alha val for ARGB1555=(\d)'),
]
WORDS = {'COLORSPACE_UNKNOW': '?', 'COLORFORMAT_UNKNOW': '?'}


def dump_facts(text):
    """The facts of a proc dump: per plane, then the cursor's."""
    parts = text.split('#OnDumpHwcursorAttr#')
    planes, cursor = parts[0].split('#OnDumpOSDAttr#')[1:], (parts[1] if len(parts) > 1 else '')

    def read(block, facts):
        out = []
        for name, pattern in facts:
            mt = re.search(pattern, block, re.S)
            if not mt:
                out.append((name, None))
                continue
            vals = []
            for x in mt.groups():
                if x in WORDS:
                    vals.append(WORDS[x])
                elif re.fullmatch(r'0x[0-9a-f]+', x):
                    vals.append(int(x, 16))
                elif name == 'key' and re.fullmatch(r'[0-9a-f]+', x):
                    vals.append(int(x, 16))
                elif re.fullmatch(r'-?\d+', x):
                    vals.append(int(x))
                else:
                    vals.append(x)
            out.append((name, tuple(vals)))
        return out
    cur = read(cursor, CURSOR_FACTS)
    return [read(b, PLANE_FACTS) for b in planes], (cur if any(v is not None for _, v in cur) else None)

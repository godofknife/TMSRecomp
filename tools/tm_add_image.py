"""Add pictures to one of the game's image tables, so TM_GetTexID(table, 0, number) can show them (issue #38).

python tm_add_image.py <in.tbl> <out.tbl> <picture path>=<width>x<height> [...]
  in.tbl   a copy of e.g. TMTable/_US/TmTable_Event_Image.tbl (table 9) from pack_999_etc_om
  picture  path in pack_080_interface, e.g. Interface/_US/Event/images/my_photo.gtx=2048x1024
Prints the number to use for each picture.
"""
import re, struct, sys


def add(d, pictures):
    u = lambda o: struct.unpack_from('<I', d, o)[0]
    n_tex, tex, n_spr, spr, groups, grp = u(0xc), u(0x10), u(0x14), u(0x18), u(0x34), u(0x38)
    if u(0) != 3 or u(4) or groups != 1 or u(grp) != n_tex or u(grp + 4) != tex:
        raise SystemExit('this table has another layout (only tables with one group are supported)')
    if n_tex + len(pictures) > 1000:
        raise SystemExit('a table holds at most 1000 pictures')
    base = u(spr) // 1000  # sprite records start with their picture's ID
    out = bytearray(d)
    out += bytes(-len(out) % 16)
    new_tex = len(out)
    new_spr = new_tex + (n_tex + len(pictures)) * 0x30
    names = new_spr + (n_spr + len(pictures)) * 0x70
    rows, sprites, text = bytearray(d[tex:tex + n_tex * 0x30]), bytearray(d[spr:spr + n_spr * 0x70]), b''
    for i in range(n_tex):  # the old pictures' links to their sprites
        p, = struct.unpack_from('<I', rows, i * 0x30 + 0x10)
        struct.pack_into('<I', rows, i * 0x30 + 0x10, p - spr + new_spr)
    for path, w, h in pictures:
        i = len(rows) // 0x30
        rows += struct.pack('<12I', names + len(text), 0, 0xff00, 1, new_spr + len(sprites), *[0] * 7)
        sprites += struct.pack('<8I4f', base * 1000 + i, 0, 0, 0, w, h, 0, 0, 1, 1, 0, 0) + struct.pack('<16f', *[1.0] * 16)
        text += path.encode('ascii') + b'\0'
        print(f'{path}: TM_GetTexID({base}, 0, {i})')
    out += rows + sprites + text
    for o, v in ((0xc, n_tex + len(pictures)), (0x10, new_tex), (0x14, n_spr + len(pictures)), (0x18, new_spr),
                 (grp, n_tex + len(pictures)), (grp + 4, new_tex)):
        struct.pack_into('<I', out, o, v)
    return bytes(out)


if __name__ == '__main__':
    if len(sys.argv) < 4:
        raise SystemExit(__doc__)
    want = []
    for a in sys.argv[3:]:
        m = re.fullmatch(r'(.+)=(\d+)x(\d+)', a)
        if not m:
            raise SystemExit(f'not <path>=<width>x<height>: {a}')
        want.append((m[1].replace('\\', '/'), int(m[2]), int(m[3])))
    data = add(open(sys.argv[1], 'rb').read(), want)
    open(sys.argv[2], 'wb').write(data)

"""gpu.cpp and the software backend against pictures worked out by hand or by the small model here (psx-spx, the GPU chapter)."""
import array
import math
import random
import struct
import zlib
from fractions import Fraction

import pytest

from conftest import ROOT, run, run_ok

CLANG = "C:/Program Files/LLVM/bin/clang++.exe"


@pytest.fixture(scope="module")
def exe(tmp_path_factory):
    out = tmp_path_factory.mktemp("gpu") / "gpu_run.exe"
    run_ok(CLANG, "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror", "-D_CRT_SECURE_NO_WARNINGS", "-I", ROOT / "runtime",
           "-I", ROOT / "tools" / "headless", ROOT / "tests" / "gpu_run.cpp", ROOT / "runtime" / "gpu.cpp",
           ROOT / "tools" / "headless" / "gpu_soft.cpp", "-o", out)
    return out


# ---- the words of commands --------------------------------------------------
def xy(x, y):
    return (x & 0xFFFF) | (y & 0xFFFF) << 16


def rgb(r, g=None, b=None):
    g = r if g is None else g
    b = r if b is None else b
    return r | g << 8 | b << 16


def col(r, g=0, b=0, m=0):
    return r | g << 5 | b << 10 | m << 15


def uv(u, v, upper=0):
    return u | v << 8 | upper << 16


def clut(x, y):
    return x // 16 | y << 6


def tpage(x=0, y=0, blend=0, depth=0, dither=0):
    return x // 64 | y // 256 << 4 | blend << 5 | depth << 7 | dither << 9


def e1(*a, flip_x=0, flip_y=0, **k):
    return 0xE1000000 | tpage(*a, **k) | flip_x << 12 | flip_y << 13


def e2(mask_x=0, mask_y=0, off_x=0, off_y=0):
    return 0xE2000000 | mask_x | mask_y << 5 | off_x << 10 | off_y << 15


def area(x0, y0, x1, y1):
    return [0xE3000000 | x0 | y0 << 10, 0xE4000000 | x1 | y1 << 10]


def offset(x, y):
    return 0xE5000000 | (x & 0x7FF) | (y & 0x7FF) << 11


def e6(set_mask=0, check=0):
    return 0xE6000000 | set_mask | check << 1


FULL = area(0, 0, 1023, 511)


def fill(x, y, w, h, colour):
    return [0x02000000 | colour, xy(x, y), xy(w, h)]


def upload(x, y, w, h, pixels):
    pixels = list(pixels) + [0] * (len(pixels) & 1)
    return [0xA0000000, xy(x, y), xy(w, h)] + [pixels[i] | pixels[i + 1] << 16 for i in range(0, len(pixels), 2)]


def copy(sx, sy, dx, dy, w, h):
    return [0x80000000, xy(sx, sy), xy(dx, dy), xy(w, h)]


class Script:
    def __init__(self, full=True):
        self.ops = []
        if full:
            self.gp0(FULL)

    def gp0(self, *words):
        flat = []
        for w in words:
            flat += w if isinstance(w, list) else [w]
        self.ops += [1, len(flat)] + flat
        return self

    def op(self, *words):
        self.ops += list(words)
        return self

    def write(self, address, words):
        return self.op(3, address, len(words), *words)

    def run(self, exe, tmp_path, ok=True):
        script, out = tmp_path / "ops.bin", tmp_path / "vram.bin"
        script.write_bytes(struct.pack("<%dI" % len(self.ops), *[w & 0xFFFFFFFF for w in self.ops]))
        r = run(exe, script, out, timeout=60)
        if not ok:
            return r
        assert r.returncode == 0, r.stdout + r.stderr
        return Vram(out.read_bytes(), r.stdout)


class Vram:
    def __init__(self, data, stdout):
        self.v = array.array("H", data)
        self.stdout = stdout

    def __getitem__(self, p):
        return self.v[(p[1] & 511) * 1024 + (p[0] & 1023)]

    def row(self, x, y, n):
        return [self[x + i, y] for i in range(n)]

    def drawn(self):
        return {(i % 1024, i // 1024): p for i, p in enumerate(self.v) if p}


@pytest.fixture
def go(exe, tmp_path):
    return lambda script, **k: script.run(exe, tmp_path, **k)


def box(x, y, w, h, value):
    return {(x + i, y + j): value for i in range(w) for j in range(h)}


# ---- the model ----------------------------------------------------------------
DITHER = [[-4, 0, -3, 1], [2, -2, 3, -1], [-3, 1, -4, 0], [3, -1, 2, -2]]


def five(c, x, y, dither):
    return min(max(c + (DITHER[y & 3][x & 3] if dither else 0), 0), 255) >> 3


def pack(c, x, y, dither=False):
    return col(*[five(i, x, y, dither) for i in c])


def triangle(pts, attrs=None):
    """Pixels of a triangle with their interpolated values. In means: the point a hair to the right, and a smaller hair down, is inside."""
    (ax, ay), (bx, by), (cx, cy) = pts
    den = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax)
    out = {}
    if den == 0:
        return out
    eps = Fraction(1, 100000)
    for y in range(min(ay, by, cy), max(ay, by, cy) + 1):
        for x in range(min(ax, bx, cx), max(ax, bx, cx) + 1):
            def weights(px, py):
                w1 = Fraction((px - ax) * (cy - ay) - (py - ay) * (cx - ax), den)
                w2 = Fraction((bx - ax) * (py - ay) - (by - ay) * (px - ax), den)
                return 1 - w1 - w2, w1, w2
            if min(weights(x + eps, y + eps * eps)) > 0:
                w = weights(x, y)
                out[x, y] = [math.floor(sum(wi * a[i] for wi, a in zip(w, attrs)) + Fraction(1, 2)) for i in range(len(attrs[0]))] \
                    if attrs else []
    return out


# ---- fill, transfers, copies ----------------------------------------------------
def test_fill_rounds_and_truncates(go):
    v = go(Script().gp0(fill(0x25, 3, 0x11, 2, rgb(0xFF, 0x87, 0x0F))))
    assert v.drawn() == box(0x20, 3, 0x20, 2, col(31, 16, 1))


def test_fill_wraps_and_ignores_clip_offset_and_mask(go):
    s = Script().gp0(area(0, 0, 0, 0), offset(5, 5), upload(1008, 511, 1, 1, [0x8000]), e6(1, 1), fill(1008, 511, 32, 3, rgb(8, 0, 0)))
    v = go(s)
    want = {}
    for dy in range(3):
        for dx in range(32):
            want[(1008 + dx) % 1024, (511 + dy) % 512] = col(1)
    assert v.drawn() == want


@pytest.mark.parametrize("w,h,size", [(0, 5, (0, 0)), (0x400, 1, (0, 0)), (0x3F1, 1, (1024, 1)), (5, 512, (0, 0)), (1, 513, (16, 1))])
def test_fill_size_masks(go, w, h, size):
    v = go(Script().gp0(fill(0, 0, w, h, rgb(255))))
    assert v.drawn() == box(0, 0, *size, 0x7FFF)


def test_upload_wraps_and_pads(go):
    pixels = list(range(1, 16))
    v = go(Script().gp0(upload(1022, 510, 5, 3, pixels), fill(64, 0, 16, 1, rgb(255))))
    for j in range(3):
        assert v.row(1022, (510 + j) % 512, 5) == pixels[j * 5:j * 5 + 5]
    assert v[64, 0] == 0x7FFF       # the command after an odd count of pixels is still read


def test_upload_zero_size_is_all_of_vram_and_positions_are_masked(go):
    pixels = [(i * 7) & 0xFFFF for i in range(1024 * 512)]
    v = go(Script().gp0(upload(1024 + 3, 512 + 2, 0, 0, pixels)))
    assert v[3, 2] == pixels[0] and v[2, 2] == pixels[1023] and v[3, 1] == pixels[511 * 1024]


def test_upload_split_over_calls(go):
    words = upload(10, 10, 4, 4, list(range(1, 17))) + [0x02FFFFFF, xy(64, 0), xy(16, 1)]
    s = Script()
    for chunk in (words[:2], words[2:4], words[4:7], words[7:]):
        s.gp0(chunk)
    v = go(s)
    assert [v.row(10, 10 + j, 4) for j in range(4)] == [list(range(4 * j + 1, 4 * j + 5)) for j in range(4)]
    assert v[79, 0] == 0x7FFF


def test_upload_and_copy_obey_the_mask(go):
    old = [0x8001, 0x0002, 0x8003, 0x0004]
    s = Script().gp0(upload(0, 0, 4, 1, old), upload(0, 1, 4, 1, old), e6(0, 1), upload(0, 0, 4, 1, [10, 11, 12, 13]),
                     e6(1, 0), upload(8, 0, 2, 1, [5, 0]), e6(1, 1), copy(8, 0, 0, 1, 4, 1))
    v = go(s)
    assert v.row(0, 0, 4) == [0x8001, 11, 0x8003, 13]
    assert v.row(8, 0, 2) == [0x8005, 0x8000]
    assert v.row(0, 1, 4) == [0x8001, 0x8000, 0x8003, 0x8000]


def test_copy_wraps_and_masks_sizes(go):
    pixels = [1, 2, 3, 4, 5, 6]
    v = go(Script().gp0(upload(1023, 511, 3, 2, pixels), copy(1023 + 1024, 511 + 512, 100, 100, 3 + 1024, 2 + 512)))
    assert v.row(100, 100, 4) == [1, 2, 3, 0]
    assert v.row(100, 101, 4) == [4, 5, 6, 0]
    assert v[100, 102] == 0


def test_copy_of_zero_size_and_overlap(go):
    v = go(Script().gp0(upload(0, 0, 3, 1, [1, 2, 3]), copy(0, 0, 0, 7, 0, 1), copy(0, 0, 1, 0, 3, 1)))
    assert v.row(0, 7, 4) == [1, 2, 3, 0]
    assert v.row(0, 0, 4) == [1, 1, 2, 3]
    v = go(Script().gp0(upload(0, 0, 1, 2, [1, 2]), copy(0, 0, 0, 1, 1, 3)))
    assert [v[0, y] for y in range(4)] == [1, 1, 1, 1]      # row by row, downwards


def test_read(go):
    v = go(Script().gp0(upload(1023, 511, 2, 2, [1, 2, 3, 4])).op(5, 1023, 511, 2, 2))
    assert v.stdout.split() == ["0001", "0002", "0003", "0004"]


# ---- the lengths of all primitives ------------------------------------------------
def primitive(op):
    words = [op << 24 | 0x808080]
    kind, gouraud, textured = op >> 5, op >> 4 & 1, op >> 2 & 1
    if kind == 1:
        for i in range(4 if op & 8 else 3):
            if gouraud and i:
                words.append(0x808080)
            words.append(xy(1 + i % 2, 1 + i // 2))
            if textured:
                words.append(uv(0, 0, tpage(512, 0, depth=2) if i == 1 else 0))
    elif kind == 2:
        for i in range(3 if op & 8 else 2):
            if gouraud and i:
                words.append(0x808080)
            words.append(xy(1 + i, 1))
        if op & 8:
            words.append(0x55555555)
    else:
        words.append(xy(1, 1))
        if textured:
            words.append(uv(0, 0))
        if not op & 0x18:
            words.append(xy(2, 2))
    return words


def test_every_primitive_takes_its_words(go):
    s = Script()
    for op in range(0x20, 0x80):
        s.gp0(primitive(op) + fill((op - 0x20) * 16 % 1024, 100 + (op - 0x20) // 64, 16, 1, rgb(255)))
    v = go(s)
    for op in range(0x20, 0x80):
        assert v[(op - 0x20) * 16 % 1024, 100 + (op - 0x20) // 64] == 0x7FFF, hex(op)


@pytest.mark.parametrize("word", [0x03000000, 0x04000000, 0xE0000000, 0xE7123456, 0xFF000001])
def test_unknown_command_is_fatal(go, word):
    r = go(Script().gp0(word), ok=False)
    assert r.returncode == 3 and "%08X" % word in r.stderr


def test_commands_that_do_nothing(go):
    v = go(Script().gp0(0x00000000, 0x00ABCDEF, 0x01000000, 0x1F000000, fill(0, 0, 16, 1, rgb(255))))
    assert v.drawn() == box(0, 0, 16, 1, 0x7FFF)


def test_read_command_is_fatal(go):
    r = go(Script().gp0(0xC0000000, 0, xy(1, 1)), ok=False)
    assert r.returncode == 3 and "C0000000" in r.stderr


# ---- polygons -------------------------------------------------------------------
TRIANGLES = [
    [(2, 2), (10, 2), (2, 10)], [(10, 2), (10, 10), (2, 10)], [(5, 1), (13, 9), (1, 12)], [(1, 12), (13, 9), (5, 1)],
    [(0, 0), (37, 5), (11, 29)], [(20, 3), (21, 30), (19, 17)], [(3, 3), (30, 3), (16, 4)], [(0, 0), (5, 5), (10, 10)],
]


@pytest.mark.parametrize("pts", TRIANGLES)
def test_flat_triangle_coverage(go, pts):
    v = go(Script().gp0(0x20000000 | rgb(255), *[xy(*p) for p in pts]))
    assert v.drawn() == {p: 0x7FFF for p in triangle(pts)}


def test_square_is_left_and_top_in_right_and_bottom_out(go):
    v = go(Script().gp0(0x28000000 | rgb(255), xy(10, 20), xy(14, 20), xy(10, 23), xy(14, 23)))
    assert v.drawn() == box(10, 20, 4, 3, 0x7FFF)


def test_quad_is_two_triangles_without_overlap(go):
    pts = [(3, 1), (40, 7), (1, 33), (29, 44)]
    v = go(Script().gp0(e1(blend=1), 0x2A000000 | rgb(64), *[xy(*p) for p in pts]))
    a, b = triangle(pts[:3]), triangle(pts[1:])
    assert not set(a) & set(b)
    assert v.drawn() == {p: col(8, 8, 8) for p in list(a) + list(b)}


@pytest.mark.parametrize("dither", [0, 1])
def test_gouraud_triangle(go, dither):
    pts = [(1, 1), (60, 7), (13, 50)]
    colours = [(255, 3, 0), (0, 250, 7), (130, 9, 255)]
    s = Script().gp0(e1(dither=dither), 0x30000000 | rgb(*colours[0]), xy(*pts[0]), rgb(*colours[1]), xy(*pts[1]),
                     rgb(*colours[2]), xy(*pts[2]))
    v = go(s)
    want = {p: pack(c, *p, dither) for p, c in triangle(pts, colours).items()}
    assert v.drawn() == {p: c for p, c in want.items() if c}


def test_gouraud_quad_splits_along_1_2(go):
    pts = [(0, 0), (16, 0), (0, 16), (16, 16)]
    colours = [(0, 0, 8), (0, 0, 8), (0, 0, 8), (255, 0, 8)]
    words = [0x38000000 | rgb(*colours[0]), xy(*pts[0])]
    for c, p in zip(colours[1:], pts[1:]):
        words += [rgb(*c), xy(*p)]
    v = go(Script().gp0(words))
    want = {p: pack(c, *p) for part in (slice(0, 3), slice(1, 4)) for p, c in triangle(pts[part], colours[part]).items()}
    assert v.drawn() == want
    assert v[3, 3] == col(0, 0, 1)


def test_dither_only_where_the_gpu_dithers(go):
    """Flat colour 0x84: 16.5 in VRAM's steps, so dithering shows as two different values."""
    flat = col(16, 16, 16)
    s = Script().gp0(e1(512, 0, depth=2, dither=1), upload(512, 0, 4, 4, [col(31, 31, 31)] * 16))
    s.gp0(0x28000000 | rgb(0x84), xy(0, 8), xy(4, 8), xy(0, 12), xy(4, 12))                    # flat polygon
    s.gp0(0x60000000 | rgb(0x84), xy(8, 8), xy(4, 4))                                          # rectangle
    s.gp0(0x64000000 | rgb(0x42), xy(16, 8), uv(0, 0), xy(4, 4))                               # modulated sprite
    s.gp0(0x2D000000 | rgb(0x42), xy(24, 8), uv(0, 0), xy(28, 8), uv(4, 0, tpage(512, 0, depth=2)),
          xy(24, 12), uv(0, 4), xy(28, 12), uv(4, 4))                                          # raw texture
    s.gp0(0x2C000000 | rgb(0x42), xy(32, 8), uv(0, 0), xy(36, 8), uv(4, 0, tpage(512, 0, depth=2)),
          xy(32, 12), uv(0, 4), xy(36, 12), uv(4, 4))                                          # modulated polygon
    v = go(s)
    for y in range(8, 12):
        for x in range(4):
            assert v[x, y] == flat
            assert v[8 + x, y] == flat
            assert v[16 + x, y] == col(15, 15, 15)      # 31 * 0x42 / 16 = 127, cut to 15 without dither
            assert v[24 + x, y] == col(31, 31, 31)
            assert v[32 + x, y] == pack([31 * 0x42 >> 4] * 3, 32 + x, y, True)
    assert len({v[32 + x, y] for x in range(4) for y in range(8, 12)}) == 2


def test_vertices_are_11_bits_signed_and_offset_too(go):
    s = Script().gp0(offset(100, 50), 0x60000000 | rgb(255), xy(0x800 + 1, 0xF800 + 2), xy(1, 1),
                     offset(-3, -4), 0x60000000 | rgb(255), xy(200, 100), xy(1, 1),
                     offset(20, 20), 0x60000000 | rgb(255), xy(0x7FF, 0x7FE), xy(1, 1))
    assert go(s).drawn() == {(101, 52): 0x7FFF, (197, 96): 0x7FFF, (19, 18): 0x7FFF}


@pytest.mark.parametrize("pts,drawn", [
    ([(-512, 0), (511, 0), (0, 5)], True), ([(-512, 0), (512, 0), (0, 5)], False),
    ([(0, -256), (10, 255), (0, 255)], True), ([(0, -256), (10, 256), (0, 0)], False),
])
def test_too_large_triangles_are_dropped(go, pts, drawn):
    v = go(Script().gp0(0x20000000 | rgb(255), *[xy(*p) for p in pts]))
    want = {p: 0x7FFF for p in triangle(pts) if 0 <= p[0] < 1024 and 0 <= p[1] < 512}
    assert want and v.drawn() == (want if drawn else {})


def test_one_half_of_a_quad_can_be_too_large(go):
    v = go(Script().gp0(0x28000000 | rgb(255), xy(0, 0), xy(8, 0), xy(0, 8), xy(8, 600)))
    assert v.drawn() == {p: 0x7FFF for p in triangle([(0, 0), (8, 0), (0, 8)])}


def test_clip_is_inclusive(go):
    s = Script().gp0(area(10, 11, 13, 14), 0x60000000 | rgb(255), xy(0, 0), xy(40, 40))
    assert go(s).drawn() == box(10, 11, 4, 4, 0x7FFF)
    s = Script().gp0(area(10, 11, 9, 14), 0x60000000 | rgb(255), xy(0, 0), xy(40, 40))
    assert go(s).drawn() == {}


# ---- textures ---------------------------------------------------------------------
def texture_setup(depth):
    """A page at (512, 256) whose texel (u, v) has a known value; the CLUT at (32, 480)."""
    colours = [0] + [((i * 1237) & 0x7FFF) | 1 | (i & 1) << 15 for i in range(1, 256)]
    words = []
    if depth == 2:
        def index(u, v):
            return (u * 3 + v * 5) & 255
        page = [colours[index(u, v)] for v in range(256) for u in range(256)]
        words += upload(512, 256, 256, 256, page)
    else:
        bits = 4 if depth == 0 else 8

        def index(u, v):
            return (u * 3 + v * 5) & ((1 << bits) - 1)
        per = 16 // bits
        page = [sum(index(x * per + k, v) << (k * bits) for k in range(per)) for v in range(256) for x in range(256 // per)]
        words += upload(512, 256, 256 // per, 256, page)
    words += upload(32, 480, 256, 1, colours)
    return words, lambda u, v: colours[index(u, v)]


@pytest.mark.parametrize("depth", [0, 1, 2, 3])
def test_texture_depths_raw(go, depth):
    words, texel = texture_setup(min(depth, 2))
    s = Script().gp0(words, e1(512, 256, depth=depth), 0x65000000, xy(0, 0), uv(250, 7, clut(32, 480)), xy(20, 4))
    v = go(s)
    for y in range(4):
        assert v.row(0, y, 20) == [texel((250 + x) & 255, 7 + y) for x in range(20)]


def test_transparent_texels_and_black_with_bit_15(go):
    s = Script().gp0(upload(512, 0, 3, 1, [0, 0x8000, 0x8000]), fill(0, 0, 16, 1, rgb(80)), e1(512, 0, depth=2),
                     0x75000000, xy(0, 0), uv(0, 0),                    # 8x8, opaque
                     )
    v = go(s)
    assert v.row(0, 0, 3) == [col(10, 10, 10), 0x8000, 0x8000]


@pytest.mark.parametrize("mask_x,mask_y,off_x,off_y", [(31, 31, 2, 3), (28, 24, 31, 9), (1, 16, 1, 16), (0, 0, 7, 7)])
def test_texture_window(go, mask_x, mask_y, off_x, off_y):
    words, texel = texture_setup(2)
    s = Script().gp0(words, e1(512, 256, depth=2), e2(mask_x, mask_y, off_x, off_y), 0x65000000, xy(0, 0), uv(3, 5), xy(80, 70))
    v = go(s)
    for y in range(70):
        tv = ((5 + y) & ~(mask_y * 8)) | ((off_y & mask_y) * 8)
        assert v.row(0, y, 80) == [texel(((3 + x) & ~(mask_x * 8)) | ((off_x & mask_x) * 8), tv) for x in range(80)]


@pytest.mark.parametrize("depth", [0, 1, 2])
def test_textured_quad_is_affine_and_sets_the_page(go, depth):
    words, texel = texture_setup(depth)
    pts = [(1, 2), (50, 5), (4, 40), (61, 57)]
    uvs = [(0, 0), (200, 13), (7, 180), (255, 255)]
    page = tpage(512, 256, blend=1, depth=depth, dither=1)          # the dither bit of a polygon's page is not taken
    poly = [0x2D000000, xy(*pts[0]), uv(*uvs[0], clut(32, 480)), xy(*pts[1]), uv(*uvs[1], page),
            xy(*pts[2]), uv(*uvs[2]), xy(*pts[3]), uv(*uvs[3])]
    s = Script().gp0(words, poly, 0x65000000, xy(100, 0), uv(9, 9, clut(32, 480)), xy(8, 1))
    s.gp0(0x28000000 | rgb(0x84), xy(200, 0), xy(204, 0), xy(200, 4), xy(204, 4))
    s.gp0(0x2A000000 | rgb(64), xy(200, 0), xy(204, 0), xy(200, 4), xy(204, 4))     # B+F, from the page
    v = go(s)
    want = {}
    for part in (slice(0, 3), slice(1, 4)):
        for p, (tu, tv) in triangle(pts[part], uvs[part]).items():
            want[p] = texel(tu, tv)
    got = {p: c for p, c in v.drawn().items() if p[0] < 70 and p[1] < 60}
    assert got == {p: c for p, c in want.items() if c}
    assert v.row(100, 0, 8) == [texel(9 + x, 9) for x in range(8)]
    assert v[200, 0] == col(24, 24, 24)         # 16 flat without dither, then + 8


@pytest.mark.parametrize("colour", [(0x80, 0x80, 0x80), (0xFF, 0x40, 0x00), (0x81, 0x7F, 0x13)])
def test_modulation(go, colour):
    texels = [col(31, 31, 31), col(17, 9, 1), col(1, 30, 16, 1), col(0, 0, 0, 1)]
    s = Script().gp0(upload(512, 0, 4, 1, texels), e1(512, 0, depth=2, dither=1), 0x64000000 | rgb(*colour), xy(0, 0), uv(0, 0), xy(4, 1))
    v = go(s)
    want = [col(*[min(((t >> 5 * i & 31) * colour[i]) >> 7, 31) for i in range(3)], m=t >> 15) for t in texels]
    assert v.row(0, 0, 4) == want
    if colour[0] == 0x80:
        assert want == texels


@pytest.mark.parametrize("mode", range(4))
def test_blend_modes(go, mode):
    def mix(b, f):
        return min(max([(b + f) // 2, b + f, b - f, b + f // 4][mode], 0), 31)
    backs = [(0, 0, 0), (31, 31, 31), (5, 17, 30), (13, 1, 8)]
    front = (19, 30, 7)
    s = Script().gp0(upload(0, 0, 4, 1, [col(*b, m=1) for b in backs]), e1(blend=mode), 0x62000000 | rgb(*[c * 8 + 7 for c in front]),
                     xy(0, 0), xy(4, 1))
    assert go(s).row(0, 0, 4) == [col(*[mix(b[i], front[i]) for i in range(3)]) for b in backs]


def test_semi_transparent_texture_only_where_bit_15_is_set(go):
    s = Script().gp0(upload(512, 0, 2, 1, [col(10, 10, 10), col(10, 10, 10, 1)]), upload(0, 0, 4, 1, [col(4, 4, 4)] * 4),
                     e1(512, 0, blend=1, depth=2), 0x67000000, xy(0, 0), uv(0, 0), xy(2, 1),
                     0x65000000, xy(2, 0), uv(0, 0), xy(2, 1))
    assert go(s).row(0, 0, 4) == [col(10, 10, 10), col(14, 14, 14, 1), col(10, 10, 10), col(10, 10, 10, 1)]


def test_mask_bits_when_drawing(go):
    s = Script().gp0(upload(0, 0, 2, 1, [0x8001, 0x0001]), e6(1, 1), 0x60000000 | rgb(255), xy(0, 0), xy(3, 1))
    assert go(s).row(0, 0, 3) == [0x8001, 0xFFFF, 0xFFFF]
    s = Script().gp0(upload(0, 0, 2, 1, [0x8001, 0x0001]), e6(0, 0), 0x60000000 | rgb(255), xy(0, 0), xy(2, 1))
    assert go(s).row(0, 0, 2) == [0x7FFF, 0x7FFF]


# ---- rectangles ------------------------------------------------------------------
@pytest.mark.parametrize("op,size", [(0x68, 1), (0x70, 8), (0x78, 16)])
def test_fixed_rectangles(go, op, size):
    v = go(Script().gp0(op << 24 | rgb(255), xy(5, 6)))
    assert v.drawn() == box(5, 6, size, size, 0x7FFF)


@pytest.mark.parametrize("w,h,size", [(3, 2, (3, 2)), (0, 9, (0, 0)), (9, 0, (0, 0)), (1024 + 2, 512 + 3, (2, 3))])
def test_variable_rectangle_size(go, w, h, size):
    v = go(Script().gp0(0x60000000 | rgb(255), xy(5, 6), xy(w, h)))
    assert v.drawn() == box(5, 6, *size, 0x7FFF)


def test_clipped_sprite_keeps_its_texture_place(go):
    words, texel = texture_setup(2)
    s = Script().gp0(words, e1(512, 256, depth=2), area(2, 3, 9, 9), 0x65000000, xy(-4, -2), uv(10, 20), xy(30, 30))
    v = go(s)
    for y in range(3, 10):
        assert v.row(2, y, 8) == [texel(10 + 4 + x, 20 + 2 + y) for x in range(2, 10)]


@pytest.mark.parametrize("flip_x,flip_y", [(1, 0), (0, 1), (1, 1)])
def test_flipped_sprites(go, flip_x, flip_y):
    words, texel = texture_setup(2)
    s = Script().gp0(words, e1(512, 256, depth=2, flip_x=flip_x, flip_y=flip_y), 0x65000000, xy(0, 0), uv(40, 50), xy(6, 5))
    v = go(s)
    for y in range(5):
        assert v.row(0, y, 6) == [texel(40 - x if flip_x else 40 + x, 50 - y if flip_y else 50 + y) for x in range(6)]


# ---- lines ------------------------------------------------------------------------
def line(a, b, ca=(255, 255, 255), cb=None, dither=False):
    cb = cb or ca
    n = max(abs(b[0] - a[0]), abs(b[1] - a[1]))
    out = {}
    for i in range(n + 1):
        t = Fraction(i, n) if n else 0
        x, y, *c = [math.floor(p + (q - p) * t + Fraction(1, 2)) for p, q in zip(list(a) + list(ca), list(b) + list(cb))]
        out[x, y] = pack(c, x, y, dither)
    return out


LINES = [((2, 2), (10, 2)), ((10, 2), (2, 2)), ((3, 1), (3, 9)), ((1, 1), (9, 9)), ((0, 0), (20, 7)), ((20, 7), (0, 0)),
         ((30, 1), (25, 40)), ((9, 4), (2, 8)), ((5, 5), (5, 5))]


@pytest.mark.parametrize("a,b", LINES)
def test_lines(go, a, b):
    v = go(Script().gp0(0x40000000 | rgb(255), xy(*a), xy(*b)))
    assert v.drawn() == line(a, b)


@pytest.mark.parametrize("a,b", [((0, 0), (20, 7)), ((20, 7), (0, 0)), ((30, 1), (25, 40))])
@pytest.mark.parametrize("dither", [0, 1])
def test_gouraud_and_dithered_lines(go, a, b, dither):
    ca, cb = (255, 8, 100), (9, 200, 100)
    v = go(Script().gp0(e1(dither=dither), 0x50000000 | rgb(*ca), xy(*a), rgb(*cb), xy(*b)))
    assert v.drawn() == line(a, b, ca, cb, dither)
    v = go(Script().gp0(e1(dither=dither), 0x40000000 | rgb(0x84), xy(*a), xy(*b)))
    assert v.drawn() == line(a, b, (0x84,) * 3, dither=dither)      # one colour, dithered all the same


@pytest.mark.parametrize("end", [0x55555555, 0x50005000, 0x5ABC5123])
def test_poly_line(go, end):
    pts = [(1, 1), (9, 1), (9, 9), (1, 9)]
    v = go(Script().gp0(0x48000000 | rgb(255), [xy(*p) for p in pts], end, fill(32, 0, 16, 1, rgb(255))))
    want = {}
    for a, b in zip(pts, pts[1:]):
        want.update(line(a, b))
    want.update(box(32, 0, 16, 1, 0x7FFF))
    assert v.drawn() == want


def test_gouraud_poly_line_and_joint_drawn_twice(go):
    s = Script().gp0(e1(blend=1), 0x5A000000 | rgb(64), xy(0, 0), rgb(64), xy(4, 0), rgb(64), xy(4, 4), 0x50005000)
    v = go(s)
    assert v[4, 0] == col(16, 16, 16) and v[3, 0] == col(8, 8, 8) and v[4, 4] == col(8, 8, 8)


def test_poly_line_over_two_calls(go):
    v = go(Script().gp0(0x48000000 | rgb(255), xy(0, 0), xy(3, 0)).gp0(xy(3, 3), 0x55555555))
    assert v.drawn() == {**line((0, 0), (3, 0)), **line((3, 0), (3, 3))}


@pytest.mark.parametrize("b,drawn", [((1023, 0), True), ((0, 511), True), ((-1024 + 1023, 0), True), ((1023, 512), False)])
def test_line_size_limit(go, b, drawn):
    v = go(Script().gp0(0x40000000 | rgb(255), xy(0, 0), xy(*b)))
    assert bool(v.drawn()) == drawn


# ---- lists, state, display ----------------------------------------------------------
def node(words, next_address):
    return [len(words) << 24 | (next_address & 0xFFFFFF)] + words


def test_list(go):
    s = Script(full=False)
    s.write(0x80010000, node([e1(dither=0), e2(), *FULL, offset(1, 0), e6(), 0x02FFFFFF, xy(0, 0), xy(16, 1)], 0x1FF000))
    s.write(0x801FF000, node([], 0x20000))
    up = upload(0, 2, 2, 2, [1, 2, 3, 4])
    s.write(0x80020000, node(up[:4], 0x20100))          # the data of an upload goes on in the next packet
    s.write(0x80020100, node(up[4:] + [0x68FFFFFF, xy(0, 1)], 0xFFFFFF))
    v = go(s.op(2, 0x80010000))
    assert v.drawn() == {**box(0, 0, 16, 1, 0x7FFF), (0, 2): 1, (1, 2): 2, (0, 3): 3, (1, 3): 4, (1, 1): 0x7FFF}


def test_list_in_the_scratchpad(go):
    s = Script().write(0x1F800000, node([0x02FFFFFF, xy(0, 0), xy(16, 1)], 0x800100))
    s.write(0x1F800100, node([0x02FFFFFF, xy(16, 0), xy(16, 1)], 0xFFFFFF))
    assert go(s.op(2, 0x1F800000)).drawn() == box(0, 0, 32, 1, 0x7FFF)


def test_endless_list_is_fatal(go):
    r = go(Script().write(0x80010000, node([], 0x10000)).op(2, 0x80010000), ok=False)
    assert r.returncode == 3 and "never ends" in r.stderr


def test_state_is_saved_and_loaded(go):
    s = Script(full=False).gp0(e1(512, 0, blend=1, depth=2, dither=1), e2(1, 0, 1, 0), area(2, 3, 20, 30), offset(1, 2), e6(1, 0),
                               upload(520, 0, 8, 1, [col(1, 2, 3)] * 8))
    s.op(4).gp0(0x75000000, xy(1, 1), uv(0, 0))
    v = go(s)
    state = bytes.fromhex(v.stdout.strip())
    assert len(state) == 96 and any(state)
    got = {p: c for p, c in v.drawn().items() if p[0] < 100}
    assert got == {(x, 3): col(1, 2, 3, 1) for x in range(2, 10)}       # the window makes u 0..7 read 8..15; only v = 0 has texels


def test_init_resets_the_state(go):
    s = Script().gp0(offset(5, 5), e6(1, 1)).op(7).gp0(0x70FFFFFF, xy(0, 0))
    assert go(s).drawn() == {(0, 0): 0x7FFF}    # no offset, no mask, and the drawing area is (0,0)-(0,0) again


def read_png(path):
    data = path.read_bytes()
    assert data[:8] == b"\x89PNG\r\n\x1a\n"
    at, chunks = 8, {}
    while at < len(data):
        n = struct.unpack(">I", data[at:at + 4])[0]
        body = data[at + 4:at + 8 + n]
        assert zlib.crc32(body) == struct.unpack(">I", data[at + 8 + n:at + 12 + n])[0]
        chunks[body[:4]] = body[4:]
        at += 12 + n
    w, h = struct.unpack(">II", chunks[b"IHDR"][:8])
    raw = zlib.decompress(chunks[b"IDAT"])
    assert len(raw) == h * (1 + 3 * w) and not any(raw[::1 + 3 * w])
    return w, h, [raw[y * (1 + 3 * w) + 1:(y + 1) * (1 + 3 * w)] for y in range(h)]


def test_picture_15_bit(go, tmp_path):
    s = Script().gp0(upload(1022, 510, 4, 4, [col(31, 0, 1)] * 16)).op(6, 1022, 510, 320, 240, 0, 1)
    v = go(s)
    assert v.stdout.strip() == "frames 1"
    w, h, rows = read_png(tmp_path / "vram.bin.png")
    assert (w, h) == (320, 240)         # more than one stored block
    assert rows[0][:15] == bytes([255, 0, 8] * 4 + [0, 0, 0])


def test_picture_24_bit_and_off(go, tmp_path):
    pixels = bytes(range(1, 13))
    s = Script().gp0(upload(10, 0, 6, 1, list(struct.unpack("<6H", pixels)))).op(6, 10, 0, 4, 1, 1, 1)
    go(s)
    assert read_png(tmp_path / "vram.bin.png")[2][0] == pixels
    go(s.op(6, 10, 0, 4, 1, 1, 0))
    assert read_png(tmp_path / "vram.bin.png")[2][0] == bytes(12)


# ---- exact points -------------------------------------------------------------
def bits(f):
    return struct.unpack("<I", struct.pack("<f", f))[0]


NOWHERE = (0, 0, 0)


def exact(script, words, points):
    """The words with exact points; points: {index of the word: (x, y, z)}."""
    return script.op(9, len(words), *words, *[bits(f) for i in range(len(words)) for f in points.get(i, NOWHERE)])


def floor_xy(p):
    return xy(math.floor(p[0]), math.floor(p[1]))


def covered(points):
    """The pixels whose middle is in the triangle, those on a top or a left edge with it."""
    p = [tuple(Fraction(c) for c in q[:2]) for q in points]
    turn = (p[1][0] - p[0][0]) * (p[2][1] - p[0][1]) - (p[1][1] - p[0][1]) * (p[2][0] - p[0][0])
    if turn < 0:
        p[1], p[2] = p[2], p[1]
    out = set()
    if not turn:
        return out
    for y in range(max(0, math.floor(min(q[1] for q in p))), math.ceil(max(q[1] for q in p)) + 1):
        for x in range(max(0, math.floor(min(q[0] for q in p))), math.ceil(max(q[0] for q in p)) + 1):
            for a, b in ((0, 1), (1, 2), (2, 0)):
                dx, dy = p[b][0] - p[a][0], p[b][1] - p[a][1]
                w = dx * (y + Fraction(1, 2) - p[a][1]) - dy * (x + Fraction(1, 2) - p[a][0])
                if w < 0 or (w == 0 and not (dy < 0 or (dy == 0 and dx > 0))):
                    break
            else:
                out.add((x, y))
    return out


POINTS = [(10.3, 12.8, 500), (47.9, 20.2, 900), (22.6, 51.4, 700)]


def test_exact_triangle_covers_the_middles_of_pixels(go):
    rng = random.Random(5)
    for points in [POINTS, [(8, 8, 1), (24, 8, 1), (8, 24, 1)], [(8.5, 8.5, 1), (24.5, 8.5, 1), (8.5, 24.5, 1)],
                   *[[(rng.randrange(0, 60 * 16) / 16, rng.randrange(0, 60 * 16) / 16, 300) for _ in range(3)] for _ in range(6)]]:
        s = exact(Script().op(8, 1), [0x20FFFFFF, *map(floor_xy, points)], dict(enumerate(points, 1)))
        assert go(s).drawn() == dict.fromkeys(covered(points), 0x7FFF)


def test_exact_points_go_with_the_offset(go):
    s = Script().op(8, 1).gp0(offset(100, 40))
    exact(s, [0x20FFFFFF, *map(floor_xy, POINTS)], dict(enumerate(POINTS, 1)))
    assert go(s).drawn() == dict.fromkeys(covered([(x + 100, y + 40) for x, y, _ in POINTS]), 0x7FFF)


@pytest.mark.parametrize("on, change", [(0, {}), (1, {2: NOWHERE}), (1, {2: (47.9, 20.2, -900)}), (1, {1: NOWHERE, 2: NOWHERE, 3: NOWHERE})])
def test_drawn_as_the_ps1_does_without_all_exact_points(go, on, change):
    words = [0x30FF0000, xy(10, 12), 0x00FF00, xy(47, 20), 0x0000FF, xy(22, 51)]
    points = {1: POINTS[0], 3: POINTS[1], 5: POINTS[2]}
    points.update({2 * i - 1: p for i, p in change.items()})
    assert go(exact(Script().op(8, on), words, points)).drawn() == go(Script().gp0(words)).drawn()


@pytest.mark.parametrize("bad", range(4))
@pytest.mark.parametrize("point", [NOWHERE, (30.5, 30.5, -300)])
def test_quadrangle_needs_all_four_exact_points(go, bad, point):
    q = [(10.3, 12.8, 500), (47.9, 20.2, 900), (22.6, 51.4, 700), (55.5, 58.1, 800)]
    words = [0x28FFFFFF, *map(floor_xy, q)]
    points = dict(enumerate(q, 1))
    assert go(exact(Script().op(8, 1), words, points)).drawn() != go(Script().gp0(words)).drawn()
    points[bad + 1] = point
    assert go(exact(Script().op(8, 1), words, points)).drawn() == go(Script().gp0(words)).drawn()


def test_exact_mesh_has_no_gaps_and_no_pixel_twice(go):
    """Semi-transparent quadrangles added to black: each pixel inside must have been drawn once."""
    rng = random.Random(9)
    n = 8
    at = {(i, j): (20 + 9 * i + rng.random() * 4 * (0 < i < n), 20 + 9 * j + rng.random() * 4 * (0 < j < n), 200 + rng.random() * 900)
          for i in range(n + 1) for j in range(n + 1)}
    s = Script().op(8, 1).gp0(e1(blend=1))
    for i in range(n):
        for j in range(n):
            q = [at[i, j], at[i + 1, j], at[i, j + 1], at[i + 1, j + 1]]
            exact(s, [0x2A080808, *map(floor_xy, q)], dict(enumerate(q, 1)))
    assert go(s).drawn() == box(20, 20, 9 * n, 9 * n, col(1, 1, 1))


def test_exact_texture_and_colour_in_perspective(go):
    """A wall that goes away from the viewer: u and red over its width are those of the place on the wall."""
    near, far, width = 100, 400, 96
    texture = [col(u & 31, u >> 5) for u in range(256)]
    s = Script().op(8, 1).gp0(upload(512, 0, 256, 1, texture), upload(512, 1, 256, 1, texture), e1())
    q = [(0, 0, near), (width, 0, far), (0, 8, near), (width, 8, far)]
    page = tpage(512, 0, depth=2) << 16
    exact(s, [0x2D000000, xy(0, 0), uv(0, 0), xy(width, 0), uv(200, 0, page >> 16), xy(0, 8), uv(0, 1), xy(width, 8), uv(200, 1)],
          {1: q[0], 3: q[1], 5: q[2], 7: q[3]})
    exact(s, [0x38000000, xy(0, 8), 0x0000F8, xy(width, 8), 0, xy(0, 16), 0x0000F8, xy(width, 16)],
          {1: (0, 8, near), 3: (width, 8, far), 5: (0, 16, near), 7: (width, 16, far)})
    v = go(s)
    for x in range(width):
        t = Fraction(2 * x + 1, 2 * width)
        place = t / far / ((1 - t) / near + t / far)
        assert v[x, 2] == texture[math.floor(200 * place + Fraction(1, 2))], x
        assert v[x, 10] == math.floor(0xF8 * place + Fraction(1, 2)) >> 3, x


def test_list_takes_the_points_of_its_words(go):
    """A point holds as long as its word is the same."""
    def script(change):
        s = Script().op(8, 1).write(0x80010000, [0x04FFFFFF, 0x20FFFFFF, 0, 0, 0])
        for i, p in enumerate(POINTS):
            s.op(10, 0x80010008 + 4 * i, floor_xy(p), *map(bits, p))
        return s.write(0x80010008, change).op(2, 0x10000)
    assert go(script([])).drawn() == dict.fromkeys(covered(POINTS), 0x7FFF)
    assert go(script([floor_xy(POINTS[0])])).drawn() == dict.fromkeys(covered(POINTS), 0x7FFF)
    assert go(script([xy(9, 12)])).drawn() == go(Script().gp0(0x20FFFFFF, xy(9, 12), *map(floor_xy, POINTS[1:]))).drawn()

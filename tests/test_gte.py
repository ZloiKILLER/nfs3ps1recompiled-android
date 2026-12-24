"""The port's GTE against gte_ref.py, which was written from the hardware's description without sight of it."""
import random
import struct
import sys
from fractions import Fraction

import pytest
from conftest import BUILD, TESTS, run_ok

COMMANDS = {"RTPS": 0x01, "NCLIP": 0x06, "OP": 0x0C, "DPCS": 0x10, "INTPL": 0x11, "MVMVA": 0x12, "NCDS": 0x13, "CDP": 0x14, "NCDT": 0x16,
            "NCCS": 0x1B, "CC": 0x1C, "NCS": 0x1E, "NCT": 0x20, "SQR": 0x28, "DCPL": 0x29, "DPCT": 0x2A, "AVSZ3": 0x2D, "AVSZ4": 0x2E,
            "RTPT": 0x30, "GPF": 0x3D, "GPL": 0x3E, "NCCT": 0x3F}
EDGE = [0, 1, 0xFFFFFFFF, 0x7FFF, 0x8000, 0x7FFF7FFF, 0x80008000, 0x7FFFFFFF, 0x80000000, 0x1000, 0xF000F000, 0x10001000, 0xFFFF, 0x10000]


def record(rng, op):
    kind = rng.random()

    def value():
        x = rng.random()
        if x < 0.15:
            return rng.choice(EDGE)
        if kind < 0.4:                              # like the numbers of a game: small vectors, unit matrices
            return (rng.randrange(-0x1200, 0x1200) & 0xFFFF) << 16 | rng.randrange(-0x1200, 0x1200) & 0xFFFF
        if kind < 0.6:
            return rng.randrange(-0x20000, 0x20000) & 0xFFFFFFFF
        return rng.getrandbits(32)
    word = op | rng.getrandbits(1) << 10 | rng.getrandbits(2) << 13 | rng.getrandbits(2) << 15 | rng.getrandbits(2) << 17 | rng.getrandbits(1) << 19
    return struct.pack("<65I", word, *(value() for _ in range(64)))


@pytest.mark.parametrize("name", COMMANDS)
def test_command(name, tmp_path):
    rng = random.Random(name)
    data = b"".join(record(rng, COMMANDS[name]) for _ in range(4000))
    (tmp_path / "in").write_bytes(data)
    run_ok(BUILD / "gte_run", tmp_path / "in", tmp_path / "port")
    run_ok(sys.executable, TESTS / "gte_ref.py", tmp_path / "in", tmp_path / "ref")
    port, ref = (tmp_path / "port").read_bytes(), (tmp_path / "ref").read_bytes()
    assert len(port) == len(ref) == 4000 * 256
    bad = []
    for k in range(4000):
        p, r = struct.unpack_from("<64I", port, k * 256), struct.unpack_from("<64I", ref, k * 256)
        if p != r:
            bad.append((k, struct.unpack_from("<I", data, k * 260)[0], [(i, f"{x:08X}", f"{y:08X}") for i, (x, y) in enumerate(zip(p, r)) if x != y]))
    assert not bad, f"{len(bad)} of 4000 differ (register, port, reference), first: {bad[0]}"


@pytest.mark.parametrize("word", [0x180001, 0x280030, 0x1400006, 0x168002E, 0x480012, 0x486012, 0x49E012, 0x780010, 0xF8002A, 0x108041B, 0x178000C,
                                  0xA00428, 0x190003D])
def test_commands_as_the_game_gives_them(word, tmp_path):
    """The words in the game's code: each has a function of its own (gte_cmd)."""
    rng = random.Random(word)
    data = b"".join(struct.pack("<I", word) + record(rng, 0)[4:] for _ in range(6000))
    (tmp_path / "in").write_bytes(data)
    run_ok(BUILD / "gte_run", tmp_path / "in", tmp_path / "port")
    run_ok(sys.executable, TESTS / "gte_ref.py", tmp_path / "in", tmp_path / "ref")
    port, ref = (tmp_path / "port").read_bytes(), (tmp_path / "ref").read_bytes()
    assert len(port) == len(ref) == 6000 * 256
    bad = [k for k in range(6000) if port[k * 256:(k + 1) * 256] != ref[k * 256:(k + 1) * 256]]
    assert not bad, f"{len(bad)} of 6000 differ, first: {bad[0]}"


def test_beyond_the_units_limits(tmp_path):
    """gte_beyond: a point farther than 1023 m or more than 512 m to the side comes where it belongs, to the pixel, and FLAG has no error."""
    rng = random.Random(4)
    data, want = b"", []
    while len(want) < 2000:
        d, c = [0] * 32, [0] * 32
        c[0], c[2], c[4] = 0x1000, 0x1000, 0x1000
        z = rng.randrange(30000, 100000)            # 64 to a metre
        x, y = rng.randrange(-z, z), rng.randrange(-z // 2, z // 2)
        if z < 0x10000 and abs(x) < 0x8000 and abs(y) < 0x8000:
            continue
        v = [rng.randrange(-3000, 3000) for _ in range(3)]
        c[5], c[6], c[7] = (x - v[0]) & 0xFFFFFFFF, (y - v[1]) & 0xFFFFFFFF, z - v[2]
        c[24], c[25], c[26] = 160 << 16, 120 << 16, 190
        d[0], d[1] = (v[1] & 0xFFFF) << 16 | v[0] & 0xFFFF, v[2] & 0xFFFF
        data += struct.pack("<65I", 0x180001, *d, *c)
        want.append((x * 190 / z + 160, y * 190 / z + 120, z))
    (tmp_path / "in").write_bytes(data)
    run_ok(BUILD / "gte_run", tmp_path / "in", tmp_path / "out", tmp_path / "exact", "beyond")
    out, exact = (tmp_path / "out").read_bytes(), (tmp_path / "exact").read_bytes()
    for k, (x, y, z) in enumerate(want):
        r = struct.unpack_from("<64I", out, k * 256)
        sx, sy = struct.unpack("<2h", struct.pack("<I", r[14]))
        assert abs(sx - x) <= 1.1 and abs(sy - y) <= 1.1 and r[19] == z and not r[63] >> 31, (k, sx, sy, x, y, z)
        assert struct.unpack_from("<3f", exact, k * 36 + 24) == pytest.approx((x, y, z), abs=0.05)


def test_exact_points(tmp_path):
    """The screen points of RTPS and RTPT before the unit's rounding and limits, near ones and those behind the camera too."""
    rng = random.Random(3)
    data, want = b"", []
    for _ in range(3000):
        three = rng.random() < 0.5
        d, c = [0] * 32, [0] * 32
        turn = [rng.randrange(-0x1000, 0x1001) for _ in range(9)]
        packed = [t & 0xFFFF for t in turn] + [0]
        for i in range(5):
            c[i] = packed[2 * i] | packed[2 * i + 1] << 16
        move = [rng.randrange(-3000, 3000), rng.randrange(-3000, 3000), rng.randrange(-300, 9000)]
        c[5:8] = [m & 0xFFFFFFFF for m in move]
        ofx, ofy, h = rng.randrange(0, 320 << 16), rng.randrange(0, 240 << 16), rng.randrange(100, 400)
        c[24:27] = ofx, ofy, h
        points = []
        for i in range(3):
            v = [rng.randrange(-2000, 2000) for _ in range(3)]
            d[2 * i], d[2 * i + 1] = v[0] & 0xFFFF | (v[1] & 0xFFFF) << 16, v[2] & 0xFFFF
            x, y, z = (move[r] + Fraction(sum(turn[3 * r + k] * v[k] for k in range(3)), 4096) for r in range(3))
            points.append((Fraction(ofx, 65536) + x * h / z, Fraction(ofy, 65536) + y * h / z, z) if z else (0, 0, 0))
        want.append(points if three else [None, None, points[0]])
        data += struct.pack("<65I", (0x280030 if three else 0x180001), *d, *c)
    (tmp_path / "in").write_bytes(data)
    run_ok(BUILD / "gte_run", tmp_path / "in", tmp_path / "out", tmp_path / "exact")
    got = struct.iter_unpack("<9f", (tmp_path / "exact").read_bytes())
    for k, (g, w) in enumerate(zip(got, want, strict=True)):
        for i in range(3):
            if w[i] is None:                        # what was there before: nothing
                assert g[3 * i:3 * i + 3] == (0, 0, 0)
                continue
            for a, b in zip(g[3 * i:3 * i + 3], w[i]):
                assert a == pytest.approx(float(b), rel=1e-4, abs=1e-2), (k, i)

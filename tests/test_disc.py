import struct

import disc
import extract
import pytest


def test_check_refuses_another_file(monkeypatch, tmp_path):
    class Fake:
        def files(self):
            return ["SLES_011.54", "FRONT.BIN"]

        def read(self, _path):
            return b"another"

    monkeypatch.setattr(extract, "open_disc", lambda _image: Fake())
    monkeypatch.setattr(extract, "folder", lambda name: tmp_path / name)
    with pytest.raises(SystemExit, match="SLES_011.54 is not the one of the europe edition"):
        extract.main("x.bin")
    assert not list((tmp_path / "europe").iterdir())
    Fake.files = lambda _self: ["PSX.EXE"]
    with pytest.raises(SystemExit, match="none of the editions"):
        extract.main("x.bin")


def record(name, lba, size, folder=False):
    n = 33 + len(name) + (len(name) + 1) % 2
    return struct.pack("<BBI4xI4x7xB2x4xB", n, 0, lba, size, 2 if folder else 0, len(name)) + name + b"\0" * (n - 33 - len(name))


def test_bin(tmp_path):
    """A BIN with one file in the root and one in a folder."""
    text, inner = b"x" * 3000, b"inner"
    sectors = {16: b"\x01CD001" + b"\0" * 150 + record(b"\0", 18, 2048, True),
               18: record(b"\0", 18, 2048, True) + record(b"\1", 18, 2048, True) + record(b"A.BIN;1", 20, 3000) + record(b"DIR", 19, 2048, True),
               19: record(b"\0", 19, 2048, True) + record(b"\1", 18, 2048, True) + record(b"B;1", 22, 5),
               20: text[:2048], 21: text[2048:], 22: inner}
    image = b"".join(b"\0" * 24 + sectors.get(i, b"").ljust(2048, b"\0") + b"\0" * 280 for i in range(23))
    (tmp_path / "d.bin").write_bytes(image)
    d = disc.open_disc(tmp_path / "d.bin")
    assert d.files() == {"A.BIN": (20, 3000), "DIR/B": (22, 5)}
    assert d.read("A.BIN") == text and d.read("DIR/B") == inner and len(d.raw(5)) == 2352
    with pytest.raises(SystemExit, match="no C"):
        d.read("C")


def test_not_a_disc(tmp_path):
    (tmp_path / "d.bin").write_bytes(b"\0" * 2352 * 20)
    with pytest.raises(SystemExit, match="no ISO 9660 volume"):
        disc.open_disc(tmp_path / "d.bin").files()

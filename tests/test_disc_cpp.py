"""runtime/disc.cpp against tools/recomp/disc.py on the game's image, and on small images made here."""
import os
import shutil
import struct
import subprocess
import zlib

import pytest

from conftest import ROOT
from disc import open_disc

IMAGE = ROOT / "Need for Speed III - Hot Pursuit (USA).chd"
LLVM = "C:/Program Files/LLVM/bin"
SYNC = b"\0" + b"\xff" * 10 + b"\0"
needs_image = pytest.mark.skipif(not IMAGE.exists(), reason="no game image")

# the same lines the shared CMakeLists.txt needs, so that they are tested
CMAKE = """cmake_minimum_required(VERSION 3.22)
project(disc_test CXX C)
set(CMAKE_CXX_STANDARD 17)
add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
set(CHDR_WANT_TESTS OFF CACHE BOOL "" FORCE)
set(WITH_LZMA_ASM OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF)
add_subdirectory("{root}/third_party/libchdr" libchdr EXCLUDE_FROM_ALL)
add_compile_definitions(WITH_EUROPE WITH_JAPAN)
add_executable(disc_run "{root}/tests/disc_run.cpp" "{root}/runtime/disc.cpp" "{root}/runtime/edition.cpp")
target_include_directories(disc_run PRIVATE "{root}/runtime" "{root}/third_party/libchdr/deps/miniz-3.1.2")
target_compile_options(disc_run PRIVATE -Wall -Wextra)
target_link_libraries(disc_run PRIVATE chdr-static)
"""


def call(*args):
    """Runs a program; its output is UTF-8 whatever the console's code page is."""
    r = subprocess.run([str(a) for a in args], stdin=subprocess.DEVNULL, capture_output=True, timeout=120)
    return r.returncode, r.stdout.decode("utf-8").replace("\r\n", "\n"), r.stderr.decode("utf-8", "replace")


@pytest.fixture(scope="session")
def exe(tmp_path_factory):
    src = tmp_path_factory.mktemp("disc_build")
    (src / "CMakeLists.txt").write_text(CMAKE.format(root=ROOT.as_posix()), encoding="utf-8")
    cmake = shutil.which("cmake")
    for args in ([cmake, "-S", src, "-B", src / "b", "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
                  f"-DCMAKE_C_COMPILER={LLVM}/clang.exe", f"-DCMAKE_CXX_COMPILER={LLVM}/clang++.exe",
                  f"-DCMAKE_RC_COMPILER={LLVM}/llvm-rc.exe", "-DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY"],
                 [cmake, "--build", src / "b"]):
        code, out, err = call(*args)
        assert code == 0, (out + err)[-3000:]
    return src / "b" / "disc_run.exe"


# ---- the game's image --------------------------------------------------------

@pytest.fixture(scope="module")
def game():
    return open_disc(IMAGE)


@needs_image
def test_every_file(exe, game, tmp_path):
    # all of the disc takes over a minute: every file up to 2 MB and each eighth of the larger ones; DISC_ALL=1 takes them all
    everything = sorted(game.files())
    large = [f for f in everything if game.files()[f][1] > 2_000_000]
    files = everything if os.environ.get("DISC_ALL") else sorted(set(everything) - set(large) | set(large[::8]))
    listing = tmp_path / "files.txt"
    listing.write_text("".join(f + "\n" for f in files), encoding="ascii")
    code, out, _ = call(exe, IMAGE, "list", listing)
    assert code == 0, out
    lines = out.splitlines()
    assert len(lines) == len(files) > 10
    for name, line in zip(files, lines):
        data = game.read(name)
        lba, size = game.files()[name]
        assert line == f"{lba} {size} {zlib.crc32(data):08x} {size}", name


@needs_image
def test_names_and_sectors(exe, game):
    files = game.files()
    deep = next(f for f in sorted(files) if "/" in f)
    names = [deep, deep.lower(), "/" + deep.replace("/", "\\") + ";1", deep.title() + ";23", deep.split("/")[0], "NO/SUCH.FILE", ""]
    code, out, _ = call(exe, IMAGE, "files", *names)
    lines = out.splitlines()
    assert code == 0 and len(set(lines[:4])) == 1 and lines[0].startswith(f"{files[deep][0]} {files[deep][1]} ")
    assert lines[4:] == ["none"] * 3
    code, out, _ = call(exe, IMAGE, "info")
    # disc.py counts the padding of the track to 4 frames as well
    assert code == 0 and 0 <= game.sectors - int(out) < 4


@needs_image
def test_raw_sectors_of_movies(exe, game, tmp_path):
    movies = {f: e for f, e in game.files().items() if f.startswith("MOVIES/")}
    assert movies
    lbas = set()
    for lba, size in movies.values():
        n = (size + 2047) // 2048
        for start in (0, n // 2, max(n - 24, 0)):
            lbas.update(range(lba + start, lba + min(start + 24, n)))
    end = int(call(exe, IMAGE, "info")[1])
    lbas = [0, 16] + sorted(lbas) + [end - 1]
    out_file = tmp_path / "raw.bin"
    code, out, _ = call(exe, IMAGE, "raw", out_file, *lbas, end, end + 1000, 4294967295)
    assert code == 0
    assert out.splitlines() == [f"read {n}" for n in lbas] + [f"fail {n}" for n in (end, end + 1000, 4294967295)]
    got = out_file.read_bytes()
    submodes = set()
    for i, lba in enumerate(lbas):
        ours, theirs = got[i * 2352:(i + 1) * 2352], game.raw(lba)
        assert ours[:12] == SYNC and ours[15] == 2, lba
        msf = lba + 150
        assert ours[12:15] == bytes.fromhex(f"{msf // 4500:02}{msf // 75 % 60:02}{msf % 75:02}"), lba
        assert ours[16:2076] == theirs[16:2076], lba
        # disc.py leaves zeros where the CHD dropped sync and ECC; everything it does have must match
        assert all(b == 0 or a == b for a, b in zip(ours, theirs)), lba
        submodes.add(ours[18])
    assert len(submodes) > 1    # the movies really mix kinds of sectors


def reads_ahead(exe, image, seed):
    """The thread that reads ahead gives the same sectors, and the same ones cannot be read."""
    code, out, _ = call(exe, image, "ahead", seed)
    count, differ = map(int, out.split())
    assert code == 0 and count > 500 and differ == 0


@pytest.mark.parametrize("seed", range(4))
def test_reading_ahead(exe, game, seed):
    reads_ahead(exe, IMAGE, seed)


def test_reading_ahead_of_damage(exe, tmp_path):
    sectors = [sector(i, d) for i, d in enumerate(volume(sectors=200))]
    image = make_chd(tmp_path / "x.chd", [cht2(1, "MODE2_RAW", 200)], sectors)
    reads_ahead(exe, image, 1)
    image.write_bytes(image.read_bytes()[:-60 * 2448])
    assert "fail" in call(exe, image, "raw", tmp_path / "raw", 150, 199)[1]
    reads_ahead(exe, image, 2)


@needs_image
def test_truncated_chd(exe, tmp_path):
    cut = tmp_path / "cut.chd"
    with open(IMAGE, "rb") as f:
        cut.write_bytes(f.read(3_000_000))
    assert call(exe, cut, "info")[:2] == (2, "error: The image is damaged or incomplete.\n")
    cut.write_bytes(cut.read_bytes()[:60])
    assert call(exe, cut, "info")[:2] == (2, "error: The image is damaged or incomplete.\n")


# ---- small images made here --------------------------------------------------

def record(name, lba, size, folder=False):
    n = 33 + len(name) + (len(name) + 1) % 2
    r = bytearray(n)
    r[0] = n
    r[2:10] = struct.pack("<I", lba) + struct.pack(">I", lba)
    r[10:18] = struct.pack("<I", size) + struct.pack(">I", size)
    r[25] = 2 if folder else 0
    r[32] = len(name)
    r[33:33 + len(name)] = name
    return bytes(r)


def bcd_header(lba):
    msf = lba + 150
    return bytes.fromhex(f"{msf // 4500:02}{msf // 75 % 60:02}{msf % 75:02}02")


A_TXT = b"hello, disc\n"
B_BIN = bytes(range(256)) * 20     # two and a half sectors


def volume(system=b"PLAYSTATION", sectors=30):
    """The 2048-byte data of each sector of a small volume with a subfolder."""
    data = [bytes(2048)] * sectors

    def put(lba, content):
        data[lba] = content.ljust(2048, b"\0")

    def folder(lba, parent, *entries):
        put(lba, record(b"\0", lba, 2048, True) + record(b"\1", parent, 2048, True) + b"".join(entries))

    pvd = bytearray(2048)
    pvd[0:6] = b"\x01CD001"
    pvd[8:40] = system.ljust(32)
    pvd[156:190] = record(b"\0", 18, 2048, True)
    put(16, bytes(pvd))
    folder(18, 18, record(b"A.TXT;1", 20, len(A_TXT)), record(b"SUB", 19, 2048, True))
    folder(19, 18, record(b"b.Bin;3", 21, len(B_BIN)), record(b"EMPTY.;1", 24, 0))
    put(20, A_TXT)
    for i in range(3):
        put(21 + i, B_BIN[i * 2048:(i + 1) * 2048])
    return data


def sector(lba, data):
    return (SYNC + bcd_header(lba) + bytes((0, 0, 8, 0)) * 2 + data).ljust(2352, b"\0")


def make_bin(path, **options):
    path.write_bytes(b"".join(sector(i, d) for i, d in enumerate(volume(**options))))
    return path


def make_chd(path, tracks, frames, unit=2448):
    """An uncompressed CHD v5: `frames` are the 2352-byte sectors as stored, `tracks` the texts of the CHT2 entries."""
    hunk = 8 * unit
    body = b"".join(f.ljust(unit, b"\0") for f in frames)
    hunks = (len(body) + hunk - 1) // hunk
    meta = b""
    for i, text in enumerate(tracks):
        entry = text.encode() + b"\0"
        after = 124 + len(meta) + 16 + len(entry)
        meta += b"CHT2" + struct.pack(">I", 0x01000000 | len(entry)) + struct.pack(">Q", after if i + 1 < len(tracks) else 0) + entry
    map_at = 124 + len(meta)
    first = (map_at + 4 * hunks + hunk - 1) // hunk
    header = b"MComprHD" + struct.pack(">II16xQQQII", 124, 5, len(body), map_at, 124 if tracks else 0, hunk, unit) + bytes(60)
    head = header + meta + b"".join(struct.pack(">I", first + i) for i in range(hunks))
    path.write_bytes(head.ljust(first * hunk, b"\0") + body.ljust(hunks * hunk, b"\0"))
    return path


def cht2(number, kind, frames, pregap=0, pgtype="MODE1", postgap=0):
    return f"TRACK:{number} TYPE:{kind} SUBTYPE:NONE FRAMES:{frames} PREGAP:{pregap} PGTYPE:{pgtype} PGSUB:NONE POSTGAP:{postgap}"


def check_volume(exe, image):
    code, out, _ = call(exe, image, "files", "a.txt", "SUB/B.BIN", "sub\\b.bin;1", "Sub/Empty", "SUB", "B.BIN")
    a = f"20 {len(A_TXT)} {zlib.crc32(A_TXT):08x} {len(A_TXT)}"
    b = f"21 {len(B_BIN)} {zlib.crc32(B_BIN):08x} {len(B_BIN)}"
    assert (code, out.splitlines()) == (0, [a, b, b, "24 0 00000000 0", "none", "none"])


def test_made_bin(exe, tmp_path):
    folder = tmp_path / "папка с образом ü"
    folder.mkdir()
    image = make_bin(folder / "игра.bin")
    check_volume(exe, image)
    assert call(exe, image, "info")[:2] == (0, "30\n")
    code, out, _ = call(exe, image, "raw", tmp_path / "raw", 29, 0, 30)
    assert out.splitlines() == ["read 29", "read 0", "fail 30"]
    whole = image.read_bytes()
    assert (tmp_path / "raw").read_bytes() == whole[29 * 2352:] + whole[:2352]


def test_made_chd_without_sync_and_header(exe, tmp_path):
    frames = [b"\0" * 16 + sector(i, d)[16:] for i, d in enumerate(volume())]
    image = make_chd(tmp_path / "игра.chd", [cht2(1, "MODE2_RAW", 30)], frames + [b""] * 2)
    check_volume(exe, image)
    assert call(exe, image, "info")[:2] == (0, "30\n")
    code, out, _ = call(exe, image, "raw", tmp_path / "raw", *range(31))
    assert out.splitlines()[-2:] == ["read 29", "fail 30"]
    assert (tmp_path / "raw").read_bytes() == b"".join(sector(i, d) for i, d in enumerate(volume()))


def test_chd_tracks_pregaps_and_padding(exe, tmp_path):
    # track 1: 2 stored pregap frames and 30 sectors; track 2: a pregap that is not stored; track 3: a stored one
    data = [sector(i, d) for i, d in enumerate(volume())]
    one = [b"\x55" * 2352] * 2 + data                           # 32 frames
    two = [bytes((2, i)) * 1176 for i in range(5)]              # 5 frames, padded to 8
    three = [bytes((3, i)) * 1176 for i in range(6)]            # 6 frames of which 2 are pregap
    tracks = [cht2(1, "MODE2_RAW", 32, 2, "VMODE2_RAW"), cht2(2, "AUDIO", 5, 3, "AUDIO", 1), cht2(3, "AUDIO", 6, 2, "VAUDIO")]
    image = make_chd(tmp_path / "multi.chd", tracks, one + two + [b""] * 3 + three + [b""] * 2)
    check_volume(exe, image)
    assert call(exe, image, "info")[:2] == (0, "45\n")          # 30, 3 + 5 + 1, 6
    code, out, _ = call(exe, image, "raw", tmp_path / "raw", 30, 33, 37, 38, 39, 44, 45)
    assert out.splitlines()[-1] == "fail 45"
    got = [(tmp_path / "raw").read_bytes()[i * 2352:(i + 1) * 2352] for i in range(6)]
    silence = bytes(2352)
    # audio is stored big-endian, so the bytes come back swapped
    assert got == [silence, bytes((0, 2)) * 1176, bytes((4, 2)) * 1176, silence, bytes((0, 3)) * 1176, bytes((5, 3)) * 1176]


@pytest.mark.parametrize("kind, message", [
    ("MODE1_RAW", "This isn't a PlayStation disc image."),
    ("AUDIO", "This isn't a PlayStation disc image."),
])
def test_chd_wrong_first_track(exe, tmp_path, kind, message):
    image = make_chd(tmp_path / "x.chd", [cht2(1, kind, 30)], [sector(i, d) for i, d in enumerate(volume())])
    assert call(exe, image, "info")[:2] == (2, f"error: {message}\n")


def pbp(raw):
    """As popstation packs it: blocks of 16 sectors, deflated without a header, or as they are if that is no smaller."""
    blocks = [raw[i:i + 0x9300].ljust(0x9300, b"\0") for i in range(0, len(raw), 0x9300)]
    index = body = b""
    for i, block in enumerate(blocks):
        z = zlib.compressobj(9, zlib.DEFLATED, -15)
        packed = block if i == 1 else z.compress(block) + z.flush()
        index += struct.pack("<IHH", len(body), len(packed), 0) + bytes(24)
        body += packed
    head = b"\0PBP" + struct.pack("<I8I", 0x10000, *[0x28] * 7, 0x1000)
    psar = (b"PSISOIMG0000" + struct.pack("<I", 0x100000 + len(body))).ljust(0x400, b"\0") + b"_SLUS_00620"
    return head.ljust(0x1000, b"\0") + (psar.ljust(0x4000, b"\0") + index).ljust(0x100000, b"\0") + body


def ecm(raw):
    """As ecm-tools do: sync and address as they are, then the sector without EDC and ECC; the file's EDC at the end is not looked at."""
    def run(kind, count):
        count -= 1
        out = bytearray([kind | (count & 31) << 2])
        count >>= 5
        while count:
            out[-1] |= 0x80
            out.append(count & 0x7F)
            count >>= 7
        return bytes(out)

    out = b"ECM\0"
    for i in range(0, len(raw), 2352):
        s = raw[i:i + 2352]
        form2 = s[18] & 0x20
        out += run(0, 16) + s[:16] + run(2 if not form2 else 3, 1) + s[20:24 + (2324 if form2 else 2048)]
    return out + b"\xfc\xff\xff\xff\x3f" + bytes(4)


GAP = [sector(i - 150, bytes(2048)) for i in range(150)]
SUBCODE = b"\xa5" * 96
FORMS = {
    # name: (the file, are the sectors as in the BIN)
    "plain.img": lambda s: b"".join(s),
    "subcode.img": lambda s: b"".join(x + SUBCODE for x in s),
    "q.mdf": lambda s: b"".join(x + SUBCODE[:16] for x in s),
    "gap.nrg": lambda s: b"".join(GAP + s) + b"CUEX" + bytes(500) + b"NER5" + bytes(8),
    "silent_gap.nrg": lambda s: bytes(150 * 2352) + b"".join(s) + b"NER5" + bytes(8),
    "form.bin": lambda s: b"".join(x[16:] for x in s),
    "form_gap.nrg": lambda s: b"".join(x[16:] for x in GAP + s),
    "data.iso": lambda s: b"".join(x[24:2072] for x in s),
    "eboot.pbp": lambda s: pbp(b"".join(s)),
    "gap.pbp": lambda s: pbp(b"".join(GAP + s)),
    "a.bin.ecm": lambda s: ecm(b"".join(s)),
    "elsewhere.bin": lambda s: b"".join(x[:12] + b"\x71\0\0" + x[15:] for x in s),
}


@pytest.mark.parametrize("name", FORMS)
def test_every_form_of_image(exe, tmp_path, name):
    sectors = [sector(i, d) for i, d in enumerate(volume(sectors=200))]
    sectors[100] = sectors[100][:16] + bytes((1, 2, 0x64, 1)) * 2 + bytes(range(256)) * 9 + bytes(24)           # a movie's sound
    image = tmp_path / name
    image.write_bytes(FORMS[name](sectors))
    check_volume(exe, image)
    reads_ahead(exe, image, 1)
    count = int(call(exe, image, "info")[1])
    assert 200 <= count < 216                   # behind it may be something, and a PBP is filled up to 16
    order = [100, 16, 199, 0, 17, 21, 100, 1]
    call(exe, image, "raw", tmp_path / "raw", *order)
    got = (tmp_path / "raw").read_bytes()
    for i, lba in enumerate(order):
        ours, want = got[i * 2352:(i + 1) * 2352], sectors[lba]
        if name == "data.iso":
            assert ours[:16] + ours[24:2072] == want[:16] + want[24:2072] and ours[18] == 8
        elif name == "elsewhere.bin":
            assert ours[16:] == want[16:]
        else:
            assert ours == want, lba
    assert call(exe, image, "edition")[1].endswith("|0\n" if name == "data.iso" else "|1\n")


def test_chd_of_other_sectors(exe, tmp_path):
    sectors = [sector(i, d) for i, d in enumerate(volume())]
    for kind, part, unit in (("MODE2", slice(16, 2352), 2448), ("MODE2_FORM_MIX", slice(16, 2352), 2448), ("MODE1", slice(24, 2072), 2448), ("", slice(24, 2072), 2048)):
        image = make_chd(tmp_path / "x.chd", [cht2(1, kind, 30)] if kind else [], [s[part] for s in sectors] + [b""] * 2, unit)
        check_volume(exe, image)
        call(exe, image, "raw", tmp_path / "raw", *range(30))
        assert (tmp_path / "raw").read_bytes() == b"".join(sectors), kind


def edition(exe, tmp_path, config, files=()):
    """What is said of a disc with this SYSTEM.CNF."""
    data = volume(sectors=700)
    entries, at = [], 30
    for name, content in [(b"SYSTEM.CNF;1", config), *files]:
        entries.append(record(name, at, len(content)))
        for i in range(0, len(content), 2048):
            data[at] = content[i:i + 2048].ljust(2048, b"\0")
            at += 1
    data[18] = (record(b"\0", 18, 2048, True) + record(b"\1", 18, 2048, True) + b"".join(entries)).ljust(2048, b"\0")
    (tmp_path / "e.bin").write_bytes(b"".join(sector(i, d) for i, d in enumerate(data)))
    code, out, _ = call(exe, tmp_path / "e.bin", "edition")
    assert code == 0
    return out.strip().split("|")


def test_editions(exe, tmp_path):
    def of(serial):
        return edition(exe, tmp_path, b"BOOT = cdrom:\\" + serial + b";1\r\nTCB = 4\r\n")

    have = ["SLUS-00620", "SLES-01154", "SLPS-01593"]
    needed = f"This is a different game. You need Need for Speed III: Hot Pursuit ({', '.join(have)})."
    unsupported = f"This version (%s) isn't supported. These ones are: {', '.join(have)}."
    for program, serial in ((b"SLES_011.54", "SLES-01154"), (b"SLPS_015.93", "SLPS-01593")):
        # without the game's files on it, a disc of an edition that can be played is no better than another
        assert of(program)[:3] == ["2", serial, needed]
    assert of(b"SLPM_802.98")[:3] == ["2", "SLPM-80298", unsupported % "SLPM-80298"]
    assert of(b"SCUS_944.26")[:3] == ["2", "SCUS-94426", needed]
    assert of(b"PSX.EXE")[:3] == ["2", "", needed]
    assert edition(exe, tmp_path, b"")[:2] == ["2", ""]
    ours = b"BOOT=cdrom:slus_006.20"
    assert edition(exe, tmp_path, ours)[:2] == ["2", "SLUS-00620"]
    changed = edition(exe, tmp_path, ours, [(b"FRONT.BIN;1", b"front"), (b"SLUS_006.20;1", bytes(1144832))])
    assert changed[:2] == ["1", "SLUS-00620"] and changed[2].startswith("This image has been modified")


@needs_image
def test_the_right_edition(exe):
    assert call(exe, IMAGE, "edition")[1] == "0|SLUS-00620||1\n"
    for image, serial in ((ROOT / "Need for Speed III - Hot Pursuit (Europe) (EnFrDeEsItSv).chd", "SLES-01154"),
                          (ROOT / "work" / "images" / "japan.bin", "SLPS-01593")):
        if image.exists():
            assert call(exe, image, "edition")[1].startswith(f"0|{serial}||"), serial


def test_bad_images(exe, tmp_path):
    frames = [sector(i, d) for i, d in enumerate(volume())]
    good = make_bin(tmp_path / "good.bin").read_bytes()
    (tmp_path / "text").write_bytes(b"this is not a disc\n" * 1000)
    (tmp_path / "empty").write_bytes(b"")
    (tmp_path / "half.bin").write_bytes(good[:len(good) // 2 + 100])
    (tmp_path / "short.bin").write_bytes(good[:22 * 2352])      # whole sectors, but a file sticks out
    make_bin(tmp_path / "other.bin", system=b"SOMETHING")
    make_chd(tmp_path / "nometa.chd", [], frames)
    make_chd(tmp_path / "harddisk.chd", [cht2(1, "MODE2_RAW", 30)], frames, unit=2352)
    make_chd(tmp_path / "toolong.chd", [cht2(1, "MODE2_RAW", 3000)], frames)
    whole_pbp, whole_ecm = pbp(good), ecm(good)
    for name, data in [("a.zip", b"PK\3\4" + bytes(99)), ("a.7z", b"7z\xbc\xaf\x27\x1c" + bytes(99)), ("a.cso", b"CISO" + bytes(99)),
                       ("a.cue", b'FILE "a.bin" BINARY\n'), ("a.ccd", b"[CloneCD]\nVersion=3\n"), ("a.mds", b"MEDIA DESCRIPTOR" + bytes(99)),
                       ("cut.pbp", whole_pbp[:-5000]), ("cut.ecm", whole_ecm[:len(whole_ecm) // 2]), ("end.ecm", whole_ecm[:-9]),
                       ("store.pbp", whole_pbp.replace(b"_SLUS_00620", b"\x81encrypted.")), ("psp.pbp", whole_pbp.replace(b"PSISOIMG0000", b"NPUMDIMG    "))]:
        (tmp_path / name).write_bytes(data)
    described = "This file only describes the image. Choose the large file next to it: BIN, IMG or MDF."
    broken = "The image is damaged or incomplete."
    not_ps1 = "This isn't a PlayStation disc image."
    for name, message in [("missing.chd", "Image file not found."), ("нет/такого.bin", "Image file not found."),
                          ("text", not_ps1), ("empty", not_ps1), ("half.bin", broken), ("short.bin", broken), ("other.bin", not_ps1),
                          ("a.zip", "This is an archive. Unpack it and choose the image inside."), ("a.7z", "This is an archive. Unpack it and choose the image inside."),
                          ("a.cso", "CSO and ZSO are PSP and PS2 formats. Convert the image to CHD or BIN."),
                          ("a.cue", described), ("a.ccd", described), ("a.mds", described), ("cut.pbp", broken), ("cut.ecm", broken), ("end.ecm", broken),
                          ("store.pbp", "This PBP is from the PlayStation Store and is encrypted, so it won't work."), ("psp.pbp", "There's no PlayStation game in this PBP."),
                          ("nometa.chd", "This isn't a CD image."), ("harddisk.chd", not_ps1), ("toolong.chd", broken)]:
        assert call(exe, tmp_path / name, "info")[:2] == (2, f"error: {message}\n"), name
    code, out, _ = call(exe, tmp_path, "info")                  # a folder
    assert code == 2 and out.startswith("error: ")


def test_folders_in_a_circle(exe, tmp_path):
    """A folder that has itself fifty times over inside is refused at once, not walked through for ever."""
    data = volume()
    data[18] = (record(b"\0", 18, 2048, True) + record(b"\1", 18, 2048, True) + b"".join(record(b"D%02d" % i, 18, 2048, True) for i in range(50))).ljust(2048, b"\0")
    image = tmp_path / "circle.bin"
    image.write_bytes(b"".join(sector(i, d) for i, d in enumerate(data)))
    assert call(exe, image, "info")[:2] == (2, "error: The image is damaged or incomplete.\n")

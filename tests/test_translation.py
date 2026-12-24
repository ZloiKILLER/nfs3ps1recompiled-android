"""The translated code against the interpreter: the made-up program, broken translations of it, and the game itself."""
import os
import struct
import sys
from concurrent.futures import ThreadPoolExecutor

import discover
import gen
import pytest
import synth
from asm import Code
from conftest import BUILD, ROOT, TESTS, run, run_ok
from image import Image
from r3000 import decode

CLANG = "C:/Program Files/LLVM/bin/clang++.exe"
JOBS = max(2, (os.cpu_count() or 4) - 2)


def clang(*args, cwd=None):
    run_ok(CLANG, "-std=c++17", "-w", "-fwrapv", "-fno-strict-aliasing", "-DPSX_STRICT", "-I", ROOT / "runtime", *args, cwd=cwd)


def compare(exe, image, runs, shards=JOBS, seed=1):
    """(lines of all shards, covered words)"""
    def shard(k):
        r = run(exe, image, runs, k, shards, seed)
        return r.stdout + ("" if "\nSUM " in r.stdout else f"FAIL shard {k} died with {r.returncode}: {r.stderr[-300:]}\n")
    with ThreadPoolExecutor(shards) as pool:
        lines = "".join(pool.map(shard, range(shards))).splitlines()
    covered = set()
    for line in lines:
        if line.startswith("COVER"):
            for part in line.split()[1:]:
                a, n = (int(x, 16) for x in part.split("+"))
                covered.update(range(a, a + n * 4, 4))
    return [x for x in lines if not x.startswith("COVER")], covered


def test_synthetic_program():
    im, p = synth.program()
    lines, covered = compare(BUILD / "synthtest", ROOT / "work" / "synth" / "image.bin", 40)
    assert [x for x in lines if x.startswith(("FAIL", "NEVER"))] == []
    all_of_it = {a & 0x1FFFFF for f in p.functions.values() for a in f.insns}
    # not all of it: some of its branches go one way whatever the registers hold. But no instruction may be left out altogether.
    assert len(covered & all_of_it) > 0.85 * len(all_of_it)
    names = lambda words: {decode(im.word(a | 0x80000000)).name for a in words}
    assert names(covered & all_of_it) == names(all_of_it)


@pytest.fixture(scope="module")
def broken(tmp_path_factory):
    """What the comparison says about each broken translation."""
    top = tmp_path_factory.mktemp("faults")

    # what does not depend on the translation is compiled once
    common = [TESTS / "difftest.cpp", ROOT / "runtime" / "psx.cpp", ROOT / "runtime" / "gte.cpp"]
    clang("-O1", "-c", "-I", ROOT / "work" / "synth", *common, cwd=top)     # for untouched.inc: no function of it is replaced

    def build(k_fault):
        k, fault = k_fault
        d = top / str(k)
        run_ok(sys.executable, TESTS / "synth.py", d, fault or "")
        exe = d / "synthtest.exe"
        clang("-O0", "-I", d, *d.glob("*.cpp"), *(top / f"{f.stem}.o" for f in common), "-o", exe)
        return compare(exe, d / "image.bin", 10, 1)[0]
    with ThreadPoolExecutor(JOBS) as pool:
        return dict(zip(synth.FAULTS, pool.map(build, enumerate(synth.FAULTS))))


@pytest.mark.parametrize("fault", synth.FAULTS)
def test_a_broken_translation_is_seen(broken, fault):
    lines = broken[fault]
    assert not any("died" in x for x in lines)
    assert any(x.startswith("FAIL") for x in lines) == (fault is not None)


def test_a_loop_that_waits_ends(tmp_path):
    c = Code(0x80050000)
    c.label("wait")
    c("lui", 3, 0x8010)                                     # inside, as in the game: the compiler then knows the address is plain memory
    c("lw", 2, 0, 3), c("nop"), c("beq", 2, 0, "wait"), c("nop"), c("jr", 31), c("nop")
    im = Image([(c.base, struct.pack(f"<{len(c.words())}I", *c.words()))], [(c.base, c.here)], [c.base])
    gen.write_program(im, discover.run(im), tmp_path, {}, 1)
    exe = tmp_path / "waittest.exe"
    clang("-O2", "-I", tmp_path, *tmp_path.glob("*.cpp"), TESTS / "waittest.cpp", ROOT / "runtime" / "psx.cpp", ROOT / "runtime" / "gte.cpp", "-o", exe)
    r = run(exe, timeout=20)
    assert (r.returncode, r.stdout) == (0, "ended with 1\n")


@pytest.mark.parametrize("edition", ["usa", "europe", "japan"])
def test_game(edition):
    end = "" if edition == "usa" else f"_{edition}"
    image = ROOT / "work" / f"gen{end}" / "image.bin"
    if not image.exists():
        pytest.skip("this edition has not been translated here")
    _im, p = discover.run_game(edition)
    lines, covered = compare(BUILD / f"difftest{end}", image, 16)
    (ROOT / "work" / "compare.txt").write_text("\n".join(lines) + "\n")
    assert [x for x in lines if x.startswith("FAIL")] == []
    all_of_it = {a & 0x1FFFFF for f in p.functions.values() for a in f.insns}
    share = len(covered & all_of_it) / len(all_of_it)
    never = sum(x.startswith("NEVER") for x in lines)
    print(f"\ngame: {share:.1%} of the instructions compared, {len(p.functions) - never} of {len(p.functions)} functions")
    # the Japanese library waits for the next beat in more places, and here that never comes: 76 functions run to the limit every time
    assert share > (0.55 if edition == "japan" else 0.60), share


@pytest.mark.skipif(not any(ROOT.glob("*.chd")), reason="no game image")
def test_game_numbers_the_port_may_change():
    """g_tune starts with what the game's own code has there."""
    import re
    import image
    import r3000
    words = image.load_game().words
    ours = {n: eval(v.replace("u", "")) & 0xFFFFFFFF for n, v in
            re.findall(r"(\w+) = ([^,;]+)", re.search(r"struct Tune \{(.*?)\};", (ROOT / "runtime/psx.h").read_text(), re.S)[1])}
    seen = set()
    for line in (ROOT / "tools/recomp/tuned.txt").read_text().splitlines():
        if line and line[0] != "#":
            address, name = line.split()
            i = r3000.decode(words[int(address, 16)])
            assert ours[name] == {"lui": i.imm << 16, "ori": i.imm}.get(i.name, i.simm & 0xFFFFFFFF), line
            seen.add(name)
    assert seen == set(ours)

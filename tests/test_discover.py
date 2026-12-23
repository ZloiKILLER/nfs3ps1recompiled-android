import struct

import discover
import pytest
import r3000
from asm import Code, asm
from image import Image

BASE, DATA = 0x80050000, 0x80040000


def image(code, data=(), entries=(BASE,)):
    w = code.words()
    return Image([(DATA, struct.pack(f"<{len(data)}I", *data)), (BASE, struct.pack(f"<{len(w)}I", *w))], [(BASE, BASE + len(w) * 4)], list(entries))


def ret(c):
    c("jr", 31), c("nop")


def test_decode():
    d = lambda *a, **k: r3000.decode(asm(*a, **k))
    for name in r3000.SPECIAL.values():
        n = 3 if name in ("sll", "srl", "sra", "sllv", "srlv", "srav") or name in r3000._ALU3 else 2 if name in r3000._MULDIV or name == "jalr" else 0 if name in ("syscall", "break") else 1
        assert d(name, *(5, 6, 7)[:n]).name == name
    for name in r3000.MAIN.values():
        a = {"j": (BASE,), "jal": (BASE,), "beq": (1, 2, BASE), "bne": (1, 2, BASE), "blez": (1, BASE), "bgtz": (1, BASE), "lui": (1, 2)}.get(name, (1, 2, 3))
        assert d(name, *a, at=BASE + 8).name == name
    assert d("lw", 4, -8, 29).reads() == {29} and d("lw", 4, -8, 29).writes() == {4} and d("lw", 4, -8, 29).is_load
    assert d("lwl", 4, 3, 5).reads() == {4, 5} and d("sw", 4, 0, 29).reads() == {4, 29} and not d("sw", 4, 0, 29).writes()
    assert d("jalr", 31, 2).reads() == {2} and d("jalr", 31, 2).writes() == {31}
    assert d("mfc2", 4, 24).writes() == {4} and d("mfc2", 4, 24).is_load and not d("swc2", 4, 0, 5).writes()
    assert d("beq", 0, 0, BASE, at=BASE + 8).goes_to(BASE + 8) == BASE and d("j", BASE).goes_to(BASE + 8) == BASE
    assert r3000.decode(0xFFFFFFFF).name == r3000.decode(0x00200000).name == "invalid"


def test_table():
    c = Code(BASE)
    c("sltiu", 2, 4, 3), c("beq", 2, 0, "out"), c("sll", 2, 4, 2)
    c("lui", 1, DATA >> 16), c("addu", 1, 1, 2), c("lw", 2, 4, 1), c("nop"), c("jr", 2), c("nop")
    cases = [c.label(k) for k in "a"]
    c("addiu", 2, 0, 1)
    cases.append(c.label("b"))
    c("j", "out"), c("nop")
    cases.append(c.label("c"))
    c("addiu", 2, 0, 2)
    c.label("out")
    ret(c)
    p = discover.run(image(c, [0, *cases, BASE]))           # the word after the table is not an entry of it
    assert list(p.functions) == [BASE] and list(p.tables.values()) == [cases]
    assert set(cases) <= p.functions[BASE].labels and not p.dead


def test_functions_known_by_pointers_only():
    c = Code(BASE)
    c("lui", 4, 0x8005), c("addiu", 4, 4, "code"), ret(c)
    c.labels["code"] = 0                                    # set below, when it is known
    c.data(0x12345678)
    first = c.here
    c("addiu", 2, 0, 1), ret(c)
    second = c.here
    c("addiu", 2, 0, 2), ret(c)
    c.labels["code"] = second & 0xFFFF
    p = discover.run(image(c, [first, first + 4]))
    assert second in p.functions and first not in p.functions       # what follows data and is not like a function is reported instead
    assert (DATA, first) in p.doubtful or (DATA, first + 4) in p.doubtful
    c.items[4] = ("nop", ())
    p = discover.run(image(c, [first]))
    assert set(p.functions) == {BASE, first, second} and not p.orphans


def test_fall_into_another_function_and_orphans():
    c = Code(BASE)
    c("jal", "second"), c("nop"), c("addiu", 2, 0, 1)
    second = c.label("second")
    c("addiu", 2, 2, 1), ret(c)
    alone = c.here
    c("addiu", 2, 0, 5), ret(c)
    p = discover.run(image(c))
    assert p.functions[BASE].tails == {second} and p.functions[BASE].insns == [BASE, BASE + 8]
    assert p.orphans == {alone}


def test_data_between_functions_is_not_code():
    c = Code(BASE)
    ret(c)
    at = c.here
    c.data(0xFFFFFFFF), c.data(0xFEFEFEFE)
    p = discover.run(image(c))
    assert list(p.functions) == [BASE] and p.dead == [(at, at + 8)]


@pytest.mark.parametrize("load, use", [(("lw", 2, 0, 4), ("addu", 3, 2, 0)), (("mfc2", 2, 24), ("sw", 2, 0, 29)), (("lwl", 2, 3, 4), ("sw", 2, 0, 29))])
def test_use_of_a_register_in_its_load_delay_stops_it(load, use):
    c = Code(BASE)
    c(*load), c(*use), ret(c)
    with pytest.raises(discover.BadCode, match="in its delay"):
        discover.run(image(c))
    c = Code(BASE)                                          # over a jump too
    c("beq", 5, 0, "there"), c(*load), c("nop")
    c.label("there")
    c(*use), ret(c)
    with pytest.raises(discover.BadCode, match="in its delay"):
        discover.run(image(c))


def test_jump_in_a_delay_slot_stops_it():
    c = Code(BASE)
    c("beq", 5, 0, BASE), c("jr", 31), c("nop")
    with pytest.raises(discover.BadCode, match="delay slot"):
        discover.run(image(c))


def test_game():
    from editions import folder
    if not (folder("usa") / "FRONT.BIN").exists():
        pytest.skip("the game's files are not here")
    im, p = discover.run_game()
    menu = [a for a in p.tables if a < 0x80043000]
    assert len(p.tables) == 46 and len(menu) == 13
    assert {0x800E0928, 0x800E2698, 0x8007A9A4, 0x800C6CA8} <= set(p.functions)
    assert not discover.loops_of_tails(p)
    # a jump by a register that is no table's is a call of the BIOS or of the kernel's saved handlers
    for a in {a for f in p.functions.values() for a in f.computed}:
        before = [r3000.decode(im.word(b)) for b in (a - 4, a - 8)]
        assert any(i.name == "addiu" and i.rs == 0 and i.imm in (0xA0, 0xB0, 0xC0) for i in before) or a in (0x800C7260, 0x800C7274), f"{a:08X}"
    assert len(p.doubtful) == 6

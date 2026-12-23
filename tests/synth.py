"""A made-up program with every instruction in many surroundings, for the comparison with the interpreter.

python tests/synth.py <folder> [fault] writes it there translated. A fault breaks the generator on purpose: the comparison has to see it.
An empty fault is the smaller program the faults are put in, without any.
"""
import pathlib
import random
import struct
import sys

sys.path[:0] = [str(pathlib.Path(__file__).resolve().parent), str(pathlib.Path(__file__).resolve().parents[1] / "tools" / "recomp")]
import discover
import gen
import r3000
from asm import Code
from image import Image

BASE, DATA, COUNT = 0x80050000, 0x80040000, 260
ALU3 = ["add", "addu", "sub", "subu", "and", "or", "xor", "nor", "slt", "sltu"]
ALUI = ["addi", "addiu", "slti", "sltiu"]
LOGI = ["andi", "ori", "xori"]
GTE = [0x01, 0x06, 0x0C, 0x10, 0x11, 0x12, 0x13, 0x14, 0x16, 0x1B, 0x1C, 0x1E, 0x20, 0x28, 0x29, 0x2A, 0x2D, 0x2E, 0x30, 0x3D, 0x3E, 0x3F]
IMMEDIATES = [0, 1, -1, 0x7FFF, -0x8000, 4, -4, 0x80, 0xFF]


class Maker:
    # r1-r15 and r24, r25 are for values, r16 counts loops, r17 holds an address, r29 is the stack
    VALUES = [*range(1, 16), 24, 25]

    def __init__(self, rng, code, functions, tables):
        self.rng, self.c, self.functions, self.tables = rng, code, functions, tables
        self.n = 0

    def reg(self):
        return self.rng.choice(self.VALUES + [0])

    def imm(self):
        return self.rng.choice(IMMEDIATES) if self.rng.random() < 0.4 else self.rng.randrange(-0x8000, 0x8000)

    def simple(self):
        """An instruction that can be anywhere, a delay slot included."""
        g, c = self.rng, self.c
        k = g.randrange(9)
        if k < 3:
            c(g.choice(ALU3), self.reg(), self.reg(), self.reg())
        elif k == 3:
            c(g.choice(ALUI), self.reg(), self.reg(), self.imm())
        elif k == 4:
            c(g.choice(LOGI), self.reg(), self.reg(), self.imm())
        elif k == 5:
            c(g.choice(["sll", "srl", "sra"]), self.reg(), self.reg(), g.choice([0, 1, 15, 16, 31, g.randrange(32)]))
        elif k == 6:
            c(g.choice(["sllv", "srlv", "srav"]), self.reg(), self.reg(), self.reg())
        elif k == 7:
            c("lui", self.reg(), self.imm())
        else:
            c(g.choice(["sb", "sh", "sw", "swl", "swr"]), self.reg(), g.randrange(16), 17)

    def address(self):
        c = self.c
        c("andi", 17, self.reg(), 0xFF)
        c("lui", 1, 0x8015)
        c("addu", 17, 17, 1)

    def memory(self):
        g, c = self.rng, self.c
        self.address()
        for _ in range(g.randrange(1, 4)):
            r = g.choice(self.VALUES)
            k, off = g.randrange(4), g.randrange(-8, 24)
            if k == 0:                                              # an unaligned word
                a, b = [("lwl", off + 3), ("lwr", off)][:: g.choice([1, -1])]
                c(a[0], r, a[1], 17), c(b[0], r, b[1], 17), c("nop")
            elif k == 1:
                c(g.choice(["lwl", "lwr"]), r, off, 17), c("nop")
            elif k == 2:
                c(g.choice(["lb", "lbu", "lh", "lhu", "lw"]), r, off, 17), c("nop")
            else:
                c(g.choice(["sb", "sh", "sw", "swl", "swr"]), self.reg(), off, 17)

    def muldiv(self):
        g, c = self.rng, self.c
        if g.random() < 0.2:
            c(g.choice(["mthi", "mtlo"]), self.reg())
        c(g.choice(["mult", "multu", "div", "divu"]), self.reg(), self.reg())
        c("mflo", self.reg()), c("mfhi", self.reg())

    def gte(self):
        g, c = self.rng, self.c
        c(g.choice(["mtc2", "ctc2"]), self.reg(), g.randrange(32))
        if g.random() < 0.3:
            self.address()
            c(g.choice(["lwc2", "swc2"]), g.randrange(32), g.randrange(8) * 4, 17)
        c("cop2", g.choice(GTE) | g.getrandbits(1) << 10 | g.getrandbits(6) << 13 | g.getrandbits(1) << 19)
        c(g.choice(["mfc2", "cfc2"]), g.choice(self.VALUES), g.randrange(32)), c("nop")

    def fresh(self):
        self.n += 1
        return f"{self.c.here:x}_{self.n}"

    def branch(self, target):
        """A branch whose delay slot often changes the register it looks at."""
        g, c = self.rng, self.c
        a, b = g.choice(self.VALUES), self.reg()
        n = g.choice(["beq", "bne", "blez", "bgtz", "bltz", "bgez"])
        c(n, a, *([b] if n in ("beq", "bne") else []), target)
        k = g.randrange(3)
        if k == 0:
            c("nop")
        elif k == 1:
            c(g.choice(ALU3), a, self.reg(), self.reg())
        else:
            self.simple()

    def call(self):
        g, c = self.rng, self.c
        if not self.functions:
            return
        f = g.choice(self.functions[-12:])
        k = g.randrange(4)
        if k == 0:
            c("jal", f)
        elif k == 1:
            c("lui", 2, f >> 16), c("ori", 2, 2, f & 0xFFFF)
            c("jalr", g.choice([31, 31, 31]), 2)
            c("addiu", 2, 2, 4)                                     # the target is read before this
            return
        elif k == 2:
            c(g.choice(["bltzal", "bgezal"]), g.choice(self.VALUES), f)
        else:
            c("jal", f)
            c("addu", g.choice(self.VALUES), 31, 0)                 # ra is already the new one in the slot
            return
        self.simple()

    def switch(self, depth):
        g, c = self.rng, self.c
        n, end, r = g.randrange(2, 7), self.fresh(), g.choice(self.VALUES[1:])
        table = DATA + len(self.tables) * 4
        labels = [self.fresh() for _ in range(n)]
        self.tables += [(c, x) for x in labels]
        c("andi", r, r, 7), c("sltiu", 2, r, n), c("beq", 2, 0, end), c("sll", 2, r, 2)
        c("lui", 1, table + 0x8000 >> 16), c("addu", 1, 1, 2), c("lw", 2, (table & 0xFFFF ^ 0x8000) - 0x8000, 1), c("nop")
        c("jr", 2), self.simple()
        for k, x in enumerate(labels):
            c.label(x)
            self.block(depth + 1)
            if k + 1 < n and g.random() < 0.7:
                c("j", end), self.simple()
        c.label(end)

    def loop(self, depth):
        g, c = self.rng, self.c
        top, end, kind = self.fresh(), self.fresh(), g.randrange(3)
        c("addiu", 16, 0, g.randrange(1, 5))
        c.label(top)
        if kind == 1:                                               # closed by a j
            c("addiu", 16, 16, -1), c("blez", 16, end), self.simple()
        self.block(depth + 1)
        if kind == 0:
            c("addiu", 16, 16, -1), c("bgtz", 16, top), self.simple()
        elif kind == 1:
            c("j", top), self.simple()
        else:                                                       # closed by a jump table
            table = DATA + len(self.tables) * 4
            self.tables += [(c, x) for x in (end, top, top, top, top)]
            c("addiu", 16, 16, -1), c("sltiu", 2, 16, 5), c("beq", 2, 0, end), c("sll", 2, 16, 2)
            c("lui", 1, table + 0x8000 >> 16), c("addu", 1, 1, 2), c("lw", 2, (table & 0xFFFF ^ 0x8000) - 0x8000, 1), c("nop")
            c("jr", 2), self.simple()
        c.label(end)

    def block(self, depth):
        g, c = self.rng, self.c
        for _ in range(g.randrange(1, 5)):
            k = g.randrange(14)
            if k < 5:
                self.simple()
            elif k < 7:
                self.memory()
            elif k == 7:
                self.muldiv()
            elif k == 8:
                self.gte()
            elif k == 9:
                self.call()
            elif k == 10 and depth < 3:
                over = self.fresh()
                self.branch(over)
                self.block(depth + 1)
                c.label(over)
            elif k == 11 and depth < 1:
                self.loop(depth)
            elif k == 12 and depth < 2:
                self.switch(depth)
            elif k == 13:                                           # a jump into a delay slot
                slot, over = self.fresh(), self.fresh()
                c("beq", self.reg(), self.reg(), slot), c("nop")
                c("bne", self.reg(), self.reg(), over)
                c.label(slot)
                self.simple()
                self.simple()
                c.label(over)

    def function(self):
        c, saved = self.c, [16, 17, 31]
        start = c.here
        c("addiu", 29, 29, -32)
        for k, r in enumerate(saved):
            c("sw", r, 16 + k * 4, 29)
        self.block(0), self.block(0)
        if self.functions and self.rng.random() < 0.15:             # the last call as a jump
            for k, r in enumerate(saved):
                c("lw", r, 16 + k * 4, 29)
            c("nop")
            c("j", self.rng.choice(self.functions[-12:])), c("addiu", 29, 29, 32)
        else:
            for k, r in enumerate(saved):
                c("lw", r, 16 + k * 4, 29)
            c("nop")
            c("jr", 31), c("addiu", 29, 29, 32)
        self.functions.append(start)


def program(count=COUNT):
    rng, code, functions, tables = random.Random(3), Code(BASE), [], []
    for _ in range(count):
        Maker(rng, code, functions, tables).function()
    words = code.words()
    table = [c.labels[x] for c, x in tables]
    im = Image([(DATA, struct.pack(f"<{len(table)}I", *table)), (BASE, struct.pack(f"<{len(words)}I", *words))],
               [(BASE, BASE + len(words) * 4)], functions)
    return im, discover.run(im)


def _swap(old, new, names=None):
    """A fault: the text of the given instructions changed."""
    true = gen.statement

    def statement(a, i):
        t = true(a, i)
        return t.replace(old, new) if names is None or i.name in names else t
    gen.statement = statement


def _late_condition():
    true = gen.Writer.control

    def control(self, a, i):
        s = true(self, a, i)
        k = next((k for k, x in enumerate(s) if x[0] == "test"), None)
        if k is not None:
            j = next(j for j, x in enumerate(s) if x[0] == "if")
            s = s[:k] + s[k + 1:j] + [s[k]] + s[j:]
        return s
    gen.Writer.control = control


def _late_target():
    true = gen.Writer.control

    def control(self, a, i):
        s = true(self, a, i)
        if i.name == "jalr":
            s = s[1:-1] + [s[0], s[-1]]
        return s
    gen.Writer.control = control


def _lost_flush():
    true = gen.Writer.dirty
    gen.Writer.dirty = lambda self: [frozenset(x for x in f if x != 9) for f in true(self)]


def _no_reload():
    true = gen.Writer.write
    gen.Writer.write = lambda self: [t if "psx_poll" in t else t.replace("(c); LOAD", "(c);") for t in true(self)]


def _forget_at_poll():
    """Takes a poll for a place where the registers surely go to the Ctx, though they do only if something is due."""
    true = gen.Writer.dirty

    def dirty(self):
        kept, self.steps = self.steps, [("call", s[0]) if s[0] == "poll" else s for s in self.steps]
        flush = true(self)
        self.steps = kept
        return flush
    gen.Writer.dirty = dirty


def _only_some_polls(kind):
    true = gen.Writer.control

    def control(self, a, i):
        s = true(self, a, i)
        return [x for x in s if x[0] != "poll"] if i.name == kind else s
    gen.Writer.control = control


def _poll(change):
    true = gen.Writer.write

    def write(self):
        return [change(t) if "psx_poll" in t else t for t in true(self)]
    gen.Writer.write = write


FAULTS = {
    None: lambda: None,                                     # the control: built the same way and not broken
    "no polls": lambda: _poll(lambda t: ""),
    "no polls at j": lambda: _only_some_polls("j"),
    "no polls at jump tables": lambda: _only_some_polls("jr"),
    "registers forgotten at a poll": _forget_at_poll,
    "registers not stored for a poll": lambda: _poll(lambda t: "    if (psx_due()) { psx_poll(c); LOAD }"),
    "registers not taken back from a poll": lambda: _poll(lambda t: t.replace("; LOAD", ";")),
    "sra as srl": lambda: _swap("(s32)", "", {"sra"}),
    "sltu signed": lambda: (_swap("= r", "= (s32)r", {"sltu"}), _swap("< r", "< (s32)r", {"sltu"})),
    "sltiu unsigned immediate": lambda: _swap("0xffff", "0x", {"sltiu"}),
    "lb unsigned": lambda: _swap("(s8)", "", {"lb"}),
    "lh unsigned": lambda: _swap("(s16)", "", {"lh"}),
    "lwl as lwr": lambda: _swap("op_lwl", "op_lwr"),
    "swr as swl": lambda: _swap("op_swr", "op_swl"),
    "div as divu": lambda: _swap("op_div(", "op_divu("),
    "srav not masked": lambda: _swap(" & 31", " & 15", {"srav"}),
    "condition after the slot": _late_condition,
    "jalr target after the slot": _late_target,
    "a register not stored": _lost_flush,
    "registers not taken back": _no_reload,
}


def write(folder, fault=None):
    if fault is not None:
        FAULTS[fault or None]()
    im, p = program(COUNT if fault is None else 60)
    gen.write_program(im, p, pathlib.Path(folder), {}, 8 if fault is None else 1)
    gen.write_image(im, p, pathlib.Path(folder) / "image.bin")
    return im, p


if __name__ == "__main__":
    im, p = write(*sys.argv[1:])
    seen = {r3000.decode(im.word(a)).name for f in p.functions.values() for a in f.insns}
    print(len(p.functions), "functions,", len(im.words), "words,", len(p.tables), "tables; not used:",
          sorted((set(r3000.SPECIAL.values()) | set(r3000.MAIN.values()) | set(r3000.REGIMM.values())) - seen))

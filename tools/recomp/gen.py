"""Writes the game's code as C++: python tools/recomp/gen.py [usa|europe|japan]

One C++ function per function of the game, F_<address>(Ctx &). The registers a function uses are its locals; they go to the Ctx before
a call and before the return, and come back after a call. A branch back lets waiting events in, so a loop that waits for one ends.
"""
import pathlib
import re
import struct
import sys

import discover
import editions
from r3000 import BRANCHES, decode

ROOT = pathlib.Path(__file__).resolve().parents[2]
NATIVE = ROOT / "tools" / "recomp" / "native.txt"
TUNED = ROOT / "tools" / "recomp" / "tuned.txt"
CALLED = ROOT / "tools" / "recomp" / "called.txt"
# All addresses here and in the files are those of the American edition; editions.py finds the others'.
# The code that draws the world and the cars, and the menus' car. Here a word that is loaded and stored takes its exact screen point along,
# see ScreenPoint in psx.h.
# In PIECES a point is a corner or a middle point of a near quadrangle that is drawn in pieces, and the port knows it better than the GTE.
PIECES = {0x800B084C, 0x800B1168}
# These draw what is near, cars, shadows, the ground and what lies on it, and take places in 1/256 m instead of 1/64.
NEAR = {0x800A7AB4, 0x800A81C8, 0x800A8884, 0x800A8DCC, 0x800A988C, 0x800A9DB4, 0x800ACC94, 0x800AD8B4, 0x800AE7A4, 0x800B2EA8, 0x800B31CC, 0x800B3C18}
POINTS = [range(0x800A7A00, 0x800C7000), range(0x8003DABC, 0x8003DABD)]
POINT_ON_STACK = (0x800B97F8, "lw")             # the panorama: one corner of each piece


def R(n):
    return f"r{n}" if n else "0u"


def statement(a, i):
    """C++ for an instruction that is not a jump. The registers are the locals r1..r31, hi, lo."""
    n, rs, rt, rd = i.name, R(i.rs), R(i.rt), R(i.rd)
    at = f"{rs} + {i.simm & 0xFFFFFFFF:#x}u" if i.simm else rs
    if n in ("mult", "multu", "div", "divu"):
        return f"op_{n}({rs}, {rt}, hi, lo);"
    if n in ("mthi", "mtlo"):
        return f"{n[2:]} = {rs};"
    if n in ("sb", "sh", "sw"):
        return f"{n.upper()}({at}, {rt});"
    if n in ("swl", "swr"):
        return f"op_{n}({at}, {rt});"
    if n == "lwc2":
        return f"gte_mtc2(c.gte, {i.rt}, LW({at}));"
    if n == "swc2" and 12 <= i.rt <= 15:
        return f"SXY({at}, c.gte, {i.rt});"
    if n == "swc2":
        return f"SW({at}, gte_mfc2(c.gte, {i.rt}));"
    if n in ("mtc2", "ctc2"):
        return f"gte_{n}(c.gte, {i.rd}, {rt});"
    if n == "cop2":
        return f"gte_cmd(c.gte, {i.word & 0x1FFFFFF:#x}u);"
    if n == "mtc0":
        return f"psx_mtc0(c, {i.rd}, {rt});"
    if n == "rfe":
        return "psx_rfe(c);"
    value, to = {
        "sll": (f"{rt} << {i.sa}", i.rd), "srl": (f"{rt} >> {i.sa}", i.rd), "sra": (f"(u32)((s32){rt} >> {i.sa})", i.rd),
        "sllv": (f"{rt} << ({rs} & 31)", i.rd), "srlv": (f"{rt} >> ({rs} & 31)", i.rd),
        "srav": (f"(u32)((s32){rt} >> ({rs} & 31))", i.rd),
        "mfhi": ("hi", i.rd), "mflo": ("lo", i.rd),
        "add": (f"{rs} + {rt}", i.rd), "addu": (f"{rs} + {rt}", i.rd), "sub": (f"{rs} - {rt}", i.rd), "subu": (f"{rs} - {rt}", i.rd),
        "and": (f"{rs} & {rt}", i.rd), "or": (f"{rs} | {rt}", i.rd), "xor": (f"{rs} ^ {rt}", i.rd), "nor": (f"~({rs} | {rt})", i.rd),
        "slt": (f"(s32){rs} < (s32){rt}", i.rd), "sltu": (f"{rs} < {rt}", i.rd),
        "addi": (at, i.rt), "addiu": (at, i.rt),
        "slti": (f"(s32){rs} < {i.simm}", i.rt), "sltiu": (f"{rs} < {i.simm & 0xFFFFFFFF:#x}u", i.rt),
        "andi": (f"{rs} & {i.imm:#x}u", i.rt), "ori": (f"{rs} | {i.imm:#x}u", i.rt), "xori": (f"{rs} ^ {i.imm:#x}u", i.rt),
        "lui": (f"{i.imm << 16:#x}u", i.rt),
        "lb": (f"(u32)(s32)(s8)LB({at})", i.rt), "lbu": (f"LB({at})", i.rt),
        "lh": (f"(u32)(s32)(s16)LH({at})", i.rt), "lhu": (f"LH({at})", i.rt), "lw": (f"LW({at})", i.rt),
        "lwl": (f"op_lwl({at}, {rt})", i.rt), "lwr": (f"op_lwr({at}, {rt})", i.rt),
        "mfc0": (f"psx_mfc0(c, {i.rd})", i.rt),
        "mfc2": (f"gte_mfc2(c.gte, {i.rd})", i.rt), "cfc2": (f"gte_cfc2(c.gte, {i.rd})", i.rt),
    }[n]
    if to:
        return f"r{to} = {value};"
    # a load into register 0 still reads: a device sees it
    return f"(void){value};" if n in ("lb", "lbu", "lh", "lhu", "lw") else ""


def condition(i):
    s, t = R(i.rs), R(i.rt)
    return {"beq": f"{s} == {t}", "bne": f"{s} != {t}", "blez": f"(s32){s} <= 0", "bgtz": f"(s32){s} > 0",
            "bltz": f"(s32){s} < 0", "bltzal": f"(s32){s} < 0", "bgez": f"(s32){s} >= 0", "bgezal": f"(s32){s} >= 0"}[i.name]


HI, LO = 32, 33                                         # in the sets of registers, next to 1..31
NAMES = {**{n: f"r{n}" for n in range(1, 32)}, HI: "hi", LO: "lo"}
FIELDS = {**{n: f"c.r[{n}]" for n in range(1, 32)}, HI: "c.hi", LO: "c.lo"}


def written(i):
    w = set(i.writes())
    if i.name in ("mult", "multu", "div", "divu"):
        w |= {HI, LO}
    elif i.name in ("mthi", "mtlo"):
        w.add(HI if i.name == "mthi" else LO)
    return w


def used(i):
    u = set(i.reads()) | written(i)
    if i.name in ("mfhi", "mflo"):
        u.add(HI if i.name == "mfhi" else LO)
    return u


class Writer:
    """One function. The steps, in the order of the code:
    ("do", text, registers written)      a statement
    ("call", text) ("tail", text)        what sees the Ctx: the registers go there first; after a call they come back
    ("poll",)                            lets events in
    ("goto", a) ("label", a) ("ret",) ("if", condition) ("endif",) ("switch", [a])
    """

    tuned = {}                                          # {address: field of g_tune}

    def __init__(self, image, program, f):
        self.im, self.p, self.f = image, program, f
        self.inside = set(f.insns)
        self.steps, self.used = [], set()
        # the registers that take a word from one place in memory to another
        code = [i for a in f.insns for i in ([self.ins(a), self.ins(a + 4)] if self.ins(a).is_control else [self.ins(a)])]
        moves = {name: {i.rt for i in code if i.name == name and i.rs != 29} for name in ("lw", "sw")}
        self.carried = moves["lw"] & moves["sw"] - {0} if any(f.entry in r for r in POINTS) else set()

    def ins(self, a):
        return decode(self.im.word(a))

    def plain(self, a, i):
        self.used |= used(i)
        if i.name in ("lw", "sw") and (i.rs != 29 or (self.f.entry, i.name) == POINT_ON_STACK) and i.rt in self.carried:
            at = f"{R(i.rs)} + {i.simm & 0xFFFFFFFF:#x}u"
            text = f"r{i.rt} = LWP({at}, p{i.rt});" if i.name == "lw" else f"SWP({at}, r{i.rt}, p{i.rt});"
            return [("do", text, frozenset(written(i)))]
        if i.name == "syscall":
            return [("call", f"psx_syscall(c, {a:#x}u);")]
        if i.name == "break":
            return [("tail", f"psx_break(c, {a:#x}u);")]
        text = statement(a, i)
        if a in self.tuned:
            literal, value = (f"< {i.simm}", f"< (s32)g_tune.{self.tuned[a]}") if i.name == "slti" else (
                f"{(i.imm if i.name == 'ori' else i.simm & 0xFFFFFFFF):#x}u", f"g_tune.{self.tuned[a]}")
            if i.name == "lui":
                literal = f"{i.imm << 16:#x}u"
            if i.name not in ("slti", "ori", "addiu", "lui") or literal not in text:
                sys.exit(f"gen: {a:08X} in tuned.txt has no number that can be changed")
            text = text.replace(literal, value)
        if self.f.entry in PIECES:
            text = text.replace("SXY(", "SXY_PIECE(", 1)
        elif self.f.entry in NEAR:
            text = text.replace("SXY(", "SXY_NEAR(", 1)
        return [("do", text, frozenset(written(i)))] if text else []

    def call(self, target):
        if target not in self.p.functions:
            sys.exit(f"gen: {self.f.entry:08X} calls {target:08X}, which is no function")
        return f"F_{target:08X}(c);"

    def jump(self, target, at):
        """Leaves for the target; `at` is the address of the jump."""
        if target == self.f.entry or target not in self.f.tails:
            return ([("poll",)] if target <= at else []) + [("goto", target)]
        return [("tail", self.call(target))]

    def link(self, reg, a):
        self.used.add(reg)
        return [("do", f"r{reg} = {a + 8:#x}u;", frozenset((reg,)))] if reg else []

    def control(self, a, i):
        slot = self.plain(a + 4, self.ins(a + 4))
        self.used |= used(i) - {0}
        n = i.name
        if n in BRANCHES:
            t = i.goes_to(a)
            if n in ("bltzal", "bgezal"):               # ra is written whether it jumps or not
                then = [("call", self.call(t))]
                slot = slot and self.link(31, a) + slot or self.link(31, a)
            else:
                then = self.jump(t, a)
            if i.word >> 16 == 0x1000:
                return slot + then
            test = condition(i)
            if a in self.tuned:                         # what is compared with 0
                if n not in ("bltz", "bgez"):
                    sys.exit(f"gen: {a:08X} in tuned.txt has no number that can be changed")
                test = test.removesuffix("0") + f"(s32)g_tune.{self.tuned[a]}"
            return [("test", test)] + slot + [("if", "k")] + then + [("endif",)]
        if n == "j":
            return slot + self.jump(i.goes_to(a), a)
        if n == "jal":
            return self.link(31, a) + slot + [("call", self.call(i.goes_to(a)))]
        if n == "jalr":
            return [("target", R(i.rs))] + self.link(i.rd, a) + slot + [("call", "psx_call(c, t);")]
        if i.rs == 31:
            return slot + [("ret",)]
        targets = self.p.tables.get(a)
        if targets is None:
            return [("target", R(i.rs))] + slot + [("tail", "psx_call(c, t);")]
        out = [("target", R(i.rs))] + slot
        if any(t <= a for t in targets):
            out.append(("poll",))
        return out + [("switch", sorted(set(targets)))]

    def build(self):
        ends = {"goto", "tail", "ret", "switch"}
        order = self.f.insns
        for k, a in enumerate(order):
            i = self.ins(a)
            if a in self.f.labels or a == self.f.entry:
                self.steps.append(("label", a))
            steps = self.control(a, i) if i.is_control else self.plain(a, i)
            self.steps += steps
            if steps and steps[-1][0] in ends:
                continue
            following = a + 8 if i.is_control else a + 4
            if following in self.f.tails:
                self.steps.append(("tail", self.call(following)))
            elif k + 1 == len(order) or order[k + 1] != following:
                self.f.labels.add(following)            # its code is elsewhere, or behind a delay slot that is code by itself too
                self.steps.append(("goto", following))
        # a label may have been asked for after its place was written
        have = {s[1] for s in self.steps if s[0] == "label"}
        missing = {t for s in self.steps for t in ((s[1],) if s[0] == "goto" else s[1] if s[0] == "switch" else ())} - have
        if missing:
            self.steps, self.used = [], set()
            self.f.labels |= missing
            if not missing <= self.inside:
                sys.exit(f"gen: {self.f.entry:08X} jumps to {min(missing):08X}, which is not its own")
            return self.build()
        return self.dirty()

    def dirty(self):
        """For each step that shows the Ctx to others, the registers that may differ from it there."""
        at_label, flush = {}, [frozenset()] * len(self.steps)
        changed = True
        while changed:
            changed, now, live, outer = False, frozenset(), True, []
            for k, s in enumerate(self.steps):
                kind = s[0]
                if kind == "label":
                    if live and not now <= at_label.get(s[1], frozenset()):
                        at_label[s[1]] = at_label.get(s[1], frozenset()) | now
                        changed = True
                    now, live = at_label.get(s[1], frozenset()), True
                elif kind == "do":
                    now = now | s[2]
                elif kind == "call":
                    flush[k], now = now, frozenset()
                elif kind == "poll":
                    flush[k] = now
                elif kind in ("tail", "ret"):
                    flush[k], live = now, False
                elif kind in ("goto", "switch"):
                    for t in (s[1],) if kind == "goto" else s[1]:
                        if t not in at_label or not now <= at_label[t]:
                            at_label[t] = at_label.get(t, frozenset()) | now
                            changed = True
                    flush[k], live = now, False
                elif kind == "if":
                    outer.append(now)
                elif kind == "endif":
                    now, live = outer.pop(), True
        return flush

    def write(self):
        flush = self.build()
        regs = sorted(self.used - {0})
        load = " ".join(f"{NAMES[r]} = {FIELDS[r]};" for r in regs)

        def store(k):
            return "".join(f"{FIELDS[r]} = {NAMES[r]}; " for r in sorted(flush[k]))

        name = f"F_{self.f.entry:08X}"
        out = [f"#define LOAD {load}", f"void {name}(Ctx &__restrict c)", "{"]
        if regs:
            out.append(f"    u32 {', '.join(NAMES[r] for r in regs)}; LOAD")
        if self.carried:
            out.append(f"    ScreenPoint {', '.join(f'p{r} = {{}}' for r in sorted(self.carried))};")
        kinds = {s[0] for s in self.steps}
        if "test" in kinds:
            out.append("    bool k;")
        if "target" in kinds:
            out.append("    u32 t;")
        jumped = {t for s in self.steps for t in ((s[1],) if s[0] == "goto" else s[1] if s[0] == "switch" else ())}
        for k, s in enumerate(self.steps):
            kind = s[0]
            if kind == "label":
                if s[1] in jumped:
                    out.append(f"L_{s[1]:X}:;")
            elif kind == "do":
                out.append(f"    {s[1]}")
            elif kind == "test":
                out.append(f"    k = {s[1]};")
            elif kind == "target":
                out.append(f"    t = {s[1]};")
            elif kind == "call":
                out.append(f"    {store(k)}{s[1]} LOAD")
            elif kind == "tail":
                out.append(f"    {store(k)}{s[1]} return;")
            elif kind == "ret":
                out.append(f"    {store(k)}return;")
            elif kind == "poll":
                out.append(f"    if (psx_due()) {{ {store(k)}psx_poll(c); LOAD }}")
            elif kind == "goto":
                out.append(f"    goto L_{s[1]:X};")
            elif kind == "if":
                out.append(f"    if ({s[1]}) {{")
            elif kind == "endif":
                out.append("    }")
            elif kind == "switch":
                cases = " ".join(f"case {t:#x}u: goto L_{t:X};" for t in s[1])
                out.append(f"    switch (t) {{ {cases} default: {store(k)}psx_call(c, t); return; }}")
        return out + ["}", "#undef LOAD", ""]


def load_native(path=NATIVE):
    """{address: name}: the functions the port has its own version of, or the numbers it may change. A line is `address name`, # starts a comment."""
    out = {}
    for line in path.read_text(encoding="utf-8").splitlines() if path.exists() else ():
        line = line.split("#")[0].split()
        if line:
            out[int(line[0], 16)] = line[1]
    return out


def used_by_port():
    """The addresses that the port's own code asks for: at(0x80...)"""
    return sorted({int(a, 16) for p in (ROOT / "runtime").glob("*.cpp") for a in re.findall(r"\bat\((0x80[0-9A-F]{6})\)", p.read_text(encoding="utf-8"))})


def moved(table, image, same_number=False):
    """The same for the image's edition. same_number: the instructions there have to have the American numbers, the port starts with those."""
    out = {}
    for a, name in table.items():
        b = image.places.at(a)
        if same_number:
            american = decode(struct.unpack_from("<I", image.places.usa[0][1], a - image.places.usa[0][0])[0])
            if american.imm != decode(image.word(b)).imm:
                sys.exit(f"gen: {name} has another number in the {image.places.name} edition")
        out[b] = name
    return out


def write_program(image, program, out, native, files, called=None, places=None):
    out.mkdir(parents=True, exist_ok=True)
    for a in native:
        if a not in program.functions:
            sys.exit(f"gen: {a:08X} in native.txt is no function")
    texts, sizes = [[] for _ in range(files)], [0] * files
    for a, f in program.functions.items():
        k = sizes.index(min(sizes))
        if a in native:
            # The game's own body stays there as T_name: the port may want it, and the checks compare it with the original.
            body = [line.replace(f"void F_{a:08X}(", f"void T_{native[a]}(") for line in Writer(image, program, f).write()]
            text = [f"void N_{native[a]}(Ctx &c);", f"void F_{a:08X}(Ctx &c) {{ N_{native[a]}(c); }}", *body]
        else:
            text = Writer(image, program, f).write()
        texts[k] += text
        sizes[k] += len(text)
    head = "// made by tools/recomp/gen.py, not to be edited\n"
    wanted = {out / "funcs.h": head + "#pragma once\n#include \"psx.h\"\n" + "".join(f"void F_{a:08X}(Ctx &);\n" for a in program.functions)
              + "".join(f"void T_{name}(Ctx &);\n" for name in native.values()),
              # for a program without the port: each replaced function is the game's own again
              out / "untouched.inc": head + '#include "funcs.h"\n'
              + "".join(f"void N_{name}(Ctx &c) {{ T_{name}(c); }}\n" for name in native.values()),
              out / "table.cpp": head + '#include "funcs.h"\nconst PsxFunc g_functions[] = {\n'
              + "".join(f"    {{{a:#x}u, F_{a:08X}}},\n" for a in program.functions)
              + "};\nconst int g_function_count = sizeof g_functions / sizeof *g_functions;\n"
              + "".join(f"void G_{name}(Ctx &c) {{ F_{a:08X}(c); }}\n" for a, name in (called or {}).items())}
    if places:
        wanted[out / "addresses.h"] = head + "// The edition's address of what is at `usa` in the American one\n#pragma once\n#include \"psx.h\"\n" + (
            "constexpr u32 at(u32 usa)\n{\n    switch (usa) {\n" + "".join(f"    case {a:#x}: return {b:#x};\n" for a, b in places.items())
            + "    }\n    return 0;\n}\n" + f"constexpr const char *EDITION_PROGRAM = \"{editions.EDITIONS[image.places.name][0]}\";\n"
            + f"constexpr u32 EDITION_GP = {image.places.parts[0][2]:#x};        // r28, the middle of the small variables\n")
    for k, t in enumerate(texts):
        wanted[out / f"code{k:02}.cpp"] = head + '#include "funcs.h"\n#include "ops.h"\n\n' + "\n".join(t) + "\n"
    for p in out.glob("*.cpp"):
        if p not in wanted:
            p.unlink()
    for p, text in wanted.items():                      # an unchanged file keeps its time, so it is not compiled again
        if not p.exists() or p.read_text(encoding="utf-8") != text:
            p.write_text(text, encoding="utf-8", newline="\n")


def write_image(image, program, path):
    """The program for tests/difftest.cpp: memory, code ranges, the jump tables' words, the jumps that
    go by a table, those of them that may go back."""
    def u32(*v):
        return struct.pack(f"<{len(v)}I", *v)
    out = u32(len(image.segments)) + b"".join(u32(a, len(d)) + d for a, d in image.segments)
    out += u32(len(image.code)) + b"".join(u32(*c) for c in image.code)
    back = [a for a, targets in program.tables.items() if any(t <= a for t in targets)]
    out += u32(len(program.table_words), *sorted(program.table_words)) + u32(len(program.tables), *sorted(program.tables))
    out += u32(len(back), *sorted(back))
    path.write_bytes(out)


def main():
    name = sys.argv[1] if len(sys.argv) > 1 else "usa"
    image, program = discover.run_game(name)
    at = image.places.at
    out = ROOT / "work" / ("gen" if name == "usa" else f"gen_{name}")
    loops = discover.loops_of_tails(program)
    if loops:
        sys.exit("gen: jumps between functions go round in a loop at " + " ".join(f"{a:08X}" for a in loops))
    global PIECES, NEAR, POINTS, POINT_ON_STACK
    PIECES, NEAR = {at(a) for a in PIECES}, {at(a) for a in NEAR}
    POINTS = [range(at(r[0]), at(r[-1] & ~3) + 4) for r in POINTS]
    POINT_ON_STACK = (at(POINT_ON_STACK[0]), POINT_ON_STACK[1])
    Writer.tuned = moved(load_native(TUNED), image, True)
    own = load_native(NATIVE.with_name(f"native_{name}.txt"))
    write_program(image, program, out, moved(load_native(), image) | own, 32, moved(load_native(CALLED), image), {a: at(a) for a in used_by_port()})
    write_image(image, program, out / "image.bin")
    print(f"gen: {name}, {len(program.functions)} functions")


if __name__ == "__main__":
    main()

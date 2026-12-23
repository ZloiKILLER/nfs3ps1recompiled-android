"""Decoder of the R3000A's instructions, the GTE's moves included."""
from functools import lru_cache

SPECIAL = {0: "sll", 2: "srl", 3: "sra", 4: "sllv", 6: "srlv", 7: "srav", 8: "jr", 9: "jalr", 12: "syscall", 13: "break",
           16: "mfhi", 17: "mthi", 18: "mflo", 19: "mtlo", 24: "mult", 25: "multu", 26: "div", 27: "divu",
           32: "add", 33: "addu", 34: "sub", 35: "subu", 36: "and", 37: "or", 38: "xor", 39: "nor", 42: "slt", 43: "sltu"}
REGIMM = {0: "bltz", 1: "bgez", 16: "bltzal", 17: "bgezal"}
MAIN = {2: "j", 3: "jal", 4: "beq", 5: "bne", 6: "blez", 7: "bgtz", 8: "addi", 9: "addiu", 10: "slti", 11: "sltiu", 12: "andi",
        13: "ori", 14: "xori", 15: "lui", 32: "lb", 33: "lh", 34: "lwl", 35: "lw", 36: "lbu", 37: "lhu", 38: "lwr", 40: "sb",
        41: "sh", 42: "swl", 43: "sw", 46: "swr", 50: "lwc2", 58: "swc2"}
MOVES = {(16, 0): "mfc0", (16, 4): "mtc0", (18, 0): "mfc2", (18, 2): "cfc2", (18, 4): "mtc2", (18, 6): "ctc2"}

BRANCHES = frozenset(("beq", "bne", "blez", "bgtz", "bltz", "bgez", "bltzal", "bgezal"))
CONTROL = BRANCHES | {"j", "jal", "jr", "jalr"}
LOADS = frozenset(("lb", "lh", "lwl", "lw", "lbu", "lhu", "lwr"))
STORES = frozenset(("sb", "sh", "swl", "sw", "swr"))
_DELAYED = LOADS | {"mfc0", "mfc2", "cfc2"}         # the result is not there for the next instruction
_SHIFT = frozenset(("sll", "srl", "sra"))
_SHIFTV = frozenset(("sllv", "srlv", "srav"))
_ALU3 = frozenset(("add", "addu", "sub", "subu", "and", "or", "xor", "nor", "slt", "sltu"))
_MULDIV = frozenset(("mult", "multu", "div", "divu"))
_ALUI = frozenset(("addi", "addiu", "slti", "sltiu", "andi", "ori", "xori"))


class Insn:
    __slots__ = ("word", "name", "rs", "rt", "rd", "sa", "imm", "simm", "target", "_reads", "_writes")

    def __init__(self, word):
        self.word = word
        self.rs, self.rt, self.rd = word >> 21 & 31, word >> 16 & 31, word >> 11 & 31
        self.sa, self.imm = word >> 6 & 31, word & 0xFFFF
        self.simm = self.imm - 0x10000 if self.imm & 0x8000 else self.imm
        self.target = (word & 0x3FFFFFF) << 2           # of j and jal, without the top 4 bits
        self.name = self._name()
        self._reads, self._writes = self._registers()

    def _name(self):
        op, f = self.word >> 26, self.word & 63
        rs, rt, rd, sa = self.rs, self.rt, self.rd, self.sa
        if op == 0:
            n = SPECIAL.get(f, "invalid")
            # the fields an instruction does not use are zero in all real code: what has them set is data
            unused = {"jr": rt | rd | sa, "jalr": rt | sa, "mfhi": rs | rt | sa, "mflo": rs | rt | sa, "mthi": rt | rd | sa,
                      "mtlo": rt | rd | sa}.get(n, 0)
            if n in _SHIFT:
                unused = rs
            elif n in _SHIFTV or n in _ALU3:
                unused = sa
            elif n in _MULDIV:
                unused = rd | sa
            return "invalid" if unused else n
        if op == 1:
            return REGIMM.get(rt, "invalid")
        if op in (16, 18):
            if rs & 16:
                return "cop2" if op == 18 else "rfe" if self.word == 0x42000010 else "invalid"
            return "invalid" if self.word & 0x7FF else MOVES.get((op, rs), "invalid")
        n = MAIN.get(op, "invalid")
        if (n in ("blez", "bgtz") and rt) or (n == "lui" and rs):
            return "invalid"
        return n

    def _registers(self):
        n, rs, rt, rd = self.name, self.rs, self.rt, self.rd
        r, w = (), ()
        if n in _SHIFT:
            r, w = (rt,), (rd,)
        elif n in _SHIFTV or n in _ALU3:
            r, w = (rs, rt), (rd,)
        elif n in _MULDIV or n in ("beq", "bne"):
            r = (rs, rt)
        elif n in _ALUI:
            r, w = (rs,), (rt,)
        elif n in ("lwl", "lwr"):
            r, w = (rs, rt), (rt,)
        elif n in LOADS:
            r, w = (rs,), (rt,)
        elif n in STORES:
            r = (rs, rt)
        elif n in ("lwc2", "swc2", "blez", "bgtz", "bltz", "bgez", "jr", "mthi", "mtlo"):
            r = (rs,)
        elif n in ("bltzal", "bgezal"):
            r, w = (rs,), (31,)
        elif n == "jalr":
            r, w = (rs,), (rd,)
        elif n == "jal":
            w = (31,)
        elif n in ("mfhi", "mflo"):
            w = (rd,)
        elif n in ("lui", "mfc0", "mfc2", "cfc2"):
            w = (rt,)
        elif n in ("mtc0", "mtc2", "ctc2"):
            r = (rt,)
        return frozenset(r) - {0}, frozenset(w) - {0}

    def reads(self):
        return self._reads

    def writes(self):
        return self._writes

    @property
    def is_load(self):
        return self.name in _DELAYED

    @property
    def is_control(self):
        return self.name in CONTROL

    def goes_to(self, a):
        """Where a branch, j or jal at address a goes."""
        if self.name in BRANCHES:
            return (a + 4 + self.simm * 4) & 0xFFFFFFFF
        return ((a + 4) & 0xF0000000) | self.target


@lru_cache(maxsize=None)
def decode(word):
    return Insn(word)

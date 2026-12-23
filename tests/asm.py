"""Words of R3000A instructions, for programs made by hand: asm("addu", rd, rs, rt), operands in the order of an assembler."""
import r3000

FUNCT = {n: f for f, n in r3000.SPECIAL.items()}
OPCODE = {n: o for o, n in r3000.MAIN.items()}
REGIMM = {n: o for o, n in r3000.REGIMM.items()}
MOVE = {n: k for k, n in r3000.MOVES.items()}


def _r(rs=0, rt=0, rd=0, sa=0, f=0):
    return rs << 21 | rt << 16 | rd << 11 | sa << 6 | f


def _i(op, rs, rt, imm):
    return op << 26 | rs << 21 | rt << 16 | imm & 0xFFFF


def asm(name, *a, at=0):
    """Branches and jumps take the address they go to; `at` is the instruction's own."""
    if name == "nop":
        return 0
    if name in FUNCT:
        f = FUNCT[name]
        if name in ("sll", "srl", "sra"):
            return _r(rt=a[1], rd=a[0], sa=a[2], f=f)
        if name in ("sllv", "srlv", "srav"):
            return _r(rd=a[0], rt=a[1], rs=a[2], f=f)
        if name in ("jr", "mthi", "mtlo"):
            return _r(rs=a[0], f=f)
        if name == "jalr":
            return _r(rd=a[0], rs=a[1], f=f)
        if name in ("mfhi", "mflo"):
            return _r(rd=a[0], f=f)
        if name in ("mult", "multu", "div", "divu"):
            return _r(rs=a[0], rt=a[1], f=f)
        if name in ("syscall", "break"):
            return f
        return _r(rd=a[0], rs=a[1], rt=a[2], f=f)
    if name in REGIMM:
        return _i(1, a[0], REGIMM[name], (a[1] - at - 4) >> 2)
    if name in MOVE:
        op, rs = MOVE[name]
        return op << 26 | rs << 21 | a[0] << 16 | a[1] << 11
    if name == "cop2":
        return 0x4A000000 | a[0]
    op = OPCODE[name]
    if name in ("j", "jal"):
        return op << 26 | a[0] >> 2 & 0x3FFFFFF
    if name in ("beq", "bne"):
        return _i(op, a[0], a[1], (a[2] - at - 4) >> 2)
    if name in ("blez", "bgtz"):
        return _i(op, a[0], 0, (a[1] - at - 4) >> 2)
    if name == "lui":
        return _i(op, 0, a[0], a[1])
    if op >= 32:                                            # rt, offset, base
        return _i(op, a[2], a[0], a[1])
    return _i(op, a[1], a[0], a[2])                         # rt, rs, immediate


class Code:
    """Instructions one after another, with labels: c("bne", 4, 0, "loop")."""

    def __init__(self, base):
        self.base, self.items, self.labels = base, [], {}

    def __call__(self, name, *a):
        self.items.append((name, a))

    @property
    def here(self):
        return self.base + len(self.items) * 4

    def label(self, name):
        self.labels[name] = self.here
        return self.here

    def data(self, word):
        self.items.append((None, (word,)))

    def words(self):
        out = []
        for k, (name, a) in enumerate(self.items):
            a = [self.labels[x] if isinstance(x, str) else x for x in a]
            out.append(a[0] if name is None else asm(name, *a, at=self.base + k * 4))
        return out

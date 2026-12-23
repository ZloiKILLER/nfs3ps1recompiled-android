"""Finds the functions of a program and what each is made of.

A function is what can be reached from its entry without following calls. Two functions may share code: a second entry in the middle
of a function gives a function of its own, and the code after it is in both. A jump or a fall into another function's entry is a call
of it and a return.
"""
from dataclasses import dataclass, field

from r3000 import BRANCHES, decode


class BadCode(Exception):
    pass


@dataclass
class Function:
    entry: int
    insns: list                                 # addresses in order; a delay slot is here only if something jumps to it
    labels: set                                 # addresses something in the function jumps to
    calls: set                                  # targets of jal, and entries it jumps or falls into
    tails: set                                  # the latter alone
    computed: list = field(default_factory=list)     # jr by a register that is neither ra nor a table's


@dataclass
class Program:
    functions: dict                             # {entry: Function}
    tables: dict                                # {address of the jr: [targets]}
    table_words: set                            # addresses of the tables' words
    orphans: set                                # functions nothing is seen to call
    doubtful: list                              # (where, address): pointers into code that were not taken for functions
    dead: list                                  # (first, end) of what is in no function


def is_const_op(ins):
    return ins.name in ("lui", "addiu", "ori", "addu")


class Finder:
    def __init__(self, image, tables=None, entries=(), not_entries=()):
        self.im = image
        self.table_at = dict(tables or {})
        self.not_entries = set(not_entries)
        self.entries = set(image.entries) | set(entries)
        self.tables, self.table_words = {}, set()
        self.functions = {}

    def ins(self, a):
        if not self.im.in_code(a):
            raise BadCode(f"{a:08X} is outside the code")
        i = decode(self.im.word(a))
        if i.name == "invalid":
            raise BadCode(f"{a:08X}: {i.word:08X} is not an instruction")
        return i

    # ---- jump tables ---------------------------------------------------------
    def constant(self, reg, a, depth=0):
        """The register's value before the instruction at a, if the code just above makes it of constants."""
        if reg == 0:
            return 0
        for b in range(a - 4, a - 4 * 40, -4):
            if not self.im.in_code(b):
                return None
            i = decode(self.im.word(b))
            if reg in i.writes():
                if i.name == "lui":
                    return i.imm << 16
                if depth < 4 and i.name in ("addiu", "ori"):
                    v = self.constant(i.rs, b, depth + 1)
                    return None if v is None else (v + i.simm if i.name == "addiu" else v | i.imm) & 0xFFFFFFFF
                return None
        return None

    def table(self, a):
        """The targets of the jump table behind `jr` at a, None if it is not one."""
        if a in self.tables:
            return self.tables[a]
        found = self.table_at.get(a)
        if found is None:
            reg = decode(self.im.word(a)).rs
            for b in range(a - 4, a - 4 * 12, -4):
                if not self.im.in_code(b):
                    return None
                i = decode(self.im.word(b))
                if reg not in i.writes():
                    continue
                if i.name != "lw":
                    return None
                base = self.table_base(i, b)
                size = self.table_size(b)
                if base is None or size is None:
                    return None
                found = base, size
                break
            else:
                return None
        base, size = found
        words = [base + k * 4 for k in range(size)]
        targets = [self.im.words.get(w) for w in words]
        for w, t in zip(words, targets):
            if t is None or not self.im.in_code(t):
                raise BadCode(f"{a:08X}: the jump table at {base:08X} has no code address at {w:08X}")
        self.tables[a] = targets
        self.table_words.update(words)
        return targets

    def table_base(self, lw, at):
        for b in range(at - 4, at - 4 * 12, -4):
            if not self.im.in_code(b):
                return None
            i = decode(self.im.word(b))
            if lw.rs in i.writes():
                if i.name != "addu":
                    return None
                known = [v for v in (self.constant(i.rs, b), self.constant(i.rt, b)) if v is not None]
                return known[0] + lw.simm & 0xFFFFFFFF if len(known) == 1 else None
        return None

    def table_size(self, at):
        for b in range(at - 4, at - 4 * 24, -4):
            if not self.im.in_code(b):
                return None
            i = decode(self.im.word(b))
            if i.name == "sltiu":
                return i.imm
        return None

    # ---- one function --------------------------------------------------------
    def trace(self, entry):
        seen, labels, calls, tails, computed = set(), set(), set(), set(), []
        todo = [entry]

        def goes(target):
            if target != entry and target in self.entries:
                tails.add(target)
            else:
                self.ins(target)
                labels.add(target)
                todo.append(target)

        while todo:
            a = todo.pop()
            while a not in seen:
                if a != entry and a in self.entries:
                    tails.add(a)
                    break
                i = self.ins(a)
                seen.add(a)
                if i.name == "break":           # the game ends there: the code after it is reached some other way or not at all
                    break
                if not i.is_control:
                    self.check_load(i, a, a + 4)
                    a += 4
                    continue
                slot = self.ins(a + 4)
                if slot.is_control:
                    raise BadCode(f"{a + 4:08X}: a jump in a delay slot")
                n = i.name
                if n == "jr":
                    if i.rs != 31:
                        targets = self.table(a)
                        if targets is None:
                            computed.append(a)
                        else:
                            for t in targets:
                                self.check_load(slot, a + 4, t)
                                goes(t)
                    break
                if n == "j":
                    self.check_load(slot, a + 4, i.goes_to(a))
                    goes(i.goes_to(a))
                    break
                if n in ("jal", "bltzal", "bgezal"):
                    calls.add(i.goes_to(a))
                    self.check_load(slot, a + 4, i.goes_to(a))
                elif n in BRANCHES:
                    self.check_load(slot, a + 4, i.goes_to(a))
                    goes(i.goes_to(a))
                    if i.word >> 16 == 0x1000:              # beq zero, zero
                        break
                if n not in ("jal", "jalr"):
                    self.check_load(slot, a + 4, a + 8)
                a += 8
        return Function(entry, sorted(seen), labels, calls | tails, tails, computed)

    def check_load(self, i, at, following):
        """A register just loaded has its old value for one instruction more. The translation does not do that: the code must not use it."""
        if not i.is_load or not i.writes() or not self.im.in_code(following):
            return
        j = decode(self.im.word(following))
        used = i.writes() & j.reads()
        if used and not (i.name in ("lwl", "lwr") and j.name in ("lwl", "lwr") and i.rt == j.rt and i.rt != j.rs):
            raise BadCode(f"{following:08X} uses the register loaded at {at:08X} in its delay")

    # ---- entries -------------------------------------------------------------
    def entry_like(self, a):
        """Does a function start here, going by what is before it?"""
        w = self.im.word(a)
        if w >> 16 == 0x27BD and w & 0x8000:                # addiu sp, sp, -n
            return True
        b = a - 4
        while self.im.in_code(b) and self.im.word(b) == 0 and self.im.in_code(b - 4) and self.im.word(b - 4) == 0:
            b -= 4
        if not self.im.in_code(b):
            return True
        for c in (b, b - 4):                                # the jump itself, or its delay slot, is the last word before the padding
            if self.im.in_code(c):
                i = decode(self.im.word(c))
                if i.name in ("jr", "j") or i.word >> 16 == 0x1000:
                    return True
        return False

    def reads_as_function(self, a):
        if not self.entry_like(a):
            return False
        try:
            self.trace(a)
        except BadCode:
            return False
        return True

    def pointers_in_data(self):
        for a, w in self.im.words.items():
            if a not in self.table_words and not self.im.in_code(a) and self.im.in_code(w):
                yield a, w

    def pointers_in_code(self, f):
        known = {}
        for a in f.insns:
            pair = [(a, decode(self.im.word(a)))]
            if pair[0][1].is_control:
                pair.append((a + 4, decode(self.im.word(a + 4))))
            for at, i in pair:
                v = None
                if i.name == "lui":
                    v = i.imm << 16
                elif i.name in ("addiu", "ori") and i.rs in known:
                    v = (known[i.rs] + i.simm if i.name == "addiu" else known[i.rs] | i.imm) & 0xFFFFFFFF
                    if self.im.in_code(v):
                        yield at, v
                for r in i.writes():
                    known.pop(r, None)
                    if v is not None:
                        known[r] = v
            if pair[0][1].name in ("jr", "j"):
                known = {}

    def grow(self):
        """Traces every entry and what they call, till there is nothing new. The pointers that do not look like functions come back."""
        # every table first: a case after a jump looks like a function to entry_like()
        for lo, hi in self.im.code:
            for a in range(lo, hi, 4):
                i = decode(self.im.word(a))
                if i.name == "jr" and i.rs != 31:
                    self.table(a)
        doubtful = {}
        while True:
            known = len(self.entries)
            self.functions = {}
            todo = list(self.entries)
            while todo:
                e = todo.pop()
                if e in self.functions:
                    continue
                f = self.functions[e] = self.trace(e)
                todo += [t for t in f.calls if t not in self.functions]
                self.entries |= f.calls
            doubtful = {}
            found = [p for f in self.functions.values() for p in self.pointers_in_code(f)] + list(self.pointers_in_data())
            for where, t in found:
                if t in self.entries or t in self.not_entries:
                    continue
                if self.reads_as_function(t):
                    self.entries.add(t)
                else:
                    doubtful[t] = where
            if len(self.entries) == known:
                return doubtful

    def covered(self):
        c = set()
        for f in self.functions.values():
            for a in f.insns:
                c.add(a)
                if decode(self.im.word(a)).is_control:
                    c.add(a + 4)
        return c

    def orphans(self):
        """Functions nothing is seen to call: what is left between the others and reads as whole functions."""
        covered, found = self.covered(), set()
        for lo, hi in self.im.code:
            a = lo
            while a < hi:
                if a in covered or self.im.word(a) == 0:
                    a += 4
                    continue
                try:
                    if not self.entry_like(a):
                        raise BadCode("in the middle of something")
                    f = self.trace(a)
                    for t in f.calls:
                        self.trace(t)
                except BadCode:
                    a += 4
                    continue
                found.add(a)
                for b in f.insns:
                    covered.add(b)
                    if decode(self.im.word(b)).is_control:
                        covered.add(b + 4)
        return found

    def run(self):
        doubtful = self.grow()
        orphans = set()
        while True:
            new = self.orphans() - self.entries
            if not new:
                break
            orphans |= new
            self.entries |= new
            doubtful = self.grow()
        covered, dead = self.covered(), []
        for lo, hi in self.im.code:
            for a in range(lo, hi, 4):
                if a in covered or self.im.word(a) == 0:
                    continue
                if dead and all(self.im.word(b) == 0 and b not in covered for b in range(dead[-1][1], a, 4)):
                    dead[-1] = dead[-1][0], a + 4
                else:
                    dead.append((a, a + 4))
        return Program(dict(sorted(self.functions.items())), self.tables, self.table_words, orphans,
                       sorted((w, t) for t, w in doubtful.items()), dead)


def run(image, tables=None, entries=(), not_entries=()):
    return Finder(image, tables, entries, not_entries).run()


def run_game(name="usa"):
    import overrides
    from image import load_game
    im = load_game(name)
    at = im.places.at
    return im, run(im, {at(a): (at(t), n) for a, (t, n) in overrides.TABLES.items()}, [at(a) for a in overrides.ENTRIES], {at(a) for a in overrides.NOT_ENTRIES})


def loops_of_tails(program):
    """Entries that can be reached from themselves by jumps alone: going round such a loop would eat the host's stack."""
    bad = []
    for e in program.functions:
        seen, todo = set(), list(program.functions[e].tails)
        while todo:
            t = todo.pop()
            if t == e:
                bad.append(e)
                break
            if t not in seen:
                seen.add(t)
                todo += program.functions[t].tails
    return bad


if __name__ == "__main__":
    im, p = run_game()
    print(len(p.functions), "functions,", sum(len(f.insns) for f in p.functions.values()), "instructions,", len(p.tables), "jump tables")
    print("orphans:", len(p.orphans), " ".join(f"{a:08X}" for a in sorted(p.orphans)))
    print("computed jumps:", " ".join(f"{a:08X}" for a in sorted({a for f in p.functions.values() for a in f.computed})))
    print("doubtful pointers:", " ".join(f"{w:08X}->{t:08X}" for w, t in p.doubtful))
    print("in no function:", " ".join(f"{a:08X}+{b - a:X}" for a, b in p.dead))
    print("loops of tail jumps:", " ".join(f"{a:08X}" for a in loops_of_tails(p)))

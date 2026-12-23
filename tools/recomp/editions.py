"""Where the things of the American program are in another edition's: python tools/recomp/editions.py europe|japan [address]

The port knows the game by addresses of the American edition. The others are the same source with small changes, so their code is laid beside
the American one, and what the instructions that belong together point at gives the address of each function and variable.
"""
import bisect
import collections
import difflib
import hashlib
import pathlib
import struct
import sys

from r3000 import decode

ROOT = pathlib.Path(__file__).resolve().parents[2]
JUMPS = (2, 3)
CODE = [(0x800496CC, 0x800F3F18), (0x80014B70, 0x80042B10)]         # the American program's, and the menus' overlay's below it
# the name: (the program's file, its sha256, FRONT.BIN's); the port was made with the first
EDITIONS = {
    "usa": ("SLUS_006.20", "e0ba7a13c9b437f9d1fbf0cf46217478ade9bdc2f20bfeda514e2e1af1d3c651",
            "3d669243396324ebb119194fc2d62f2cf072be5072efd7f60e995424d35c12f1"),
    "europe": ("SLES_011.54", "f7cc694a087de4bf55180e2c90e1251687c8d2bdaf97d638d90dea5b070861b7", "0fb0c95a553e3843c73b6aa71745ed6260ec77269bbee667f2639d84a33ac5cb"),
    "japan": ("SLPS_015.93", "81f8090f7a0805c21fd9bc4d926f35b2fd939dffefab258376a9a4ef489474b2", "367240c832ff6e3a99bf754c05317b4d522368a5e76cb7d152784e835c24dcc1"),
}


def words(blob):
    return struct.unpack(f"<{len(blob) // 4}I", blob[:len(blob) // 4 * 4])


def shape(w):
    """The word without what may be a part of an address."""
    op = w >> 26
    if op in JUMPS:
        return op << 26
    return w & 0xFFFF0000 if op in (8, 9, 13, 15) or 0x20 <= op < 0x3C else w


def lay(a, b, near=3000, least=12):
    """[(place in a, place in b, length)]: the runs that are the same but for addresses, in order."""
    sa, sb = [shape(w) for w in a], [shape(w) for w in b]
    index = collections.defaultdict(list)
    for j in range(len(sb) - least + 1):
        index[tuple(sb[j:j + least])].append(j)
    runs, i, shift, end = [], 0, 0, 0
    while i <= len(sa) - least:
        places = index.get(tuple(sa[i:i + least]), ())
        at = bisect.bisect_left(places, i + shift)
        near_by = [k for k in places[max(at - 1, 0):at + 1] if k >= end and abs(k - i - shift) < near]
        if not near_by or len(set(sa[i:i + least])) < 4:
            i += 1
            continue
        k, n = min(near_by, key=lambda k: abs(k - i - shift)), 0
        while i + n < len(sa) and k + n < len(sb) and sa[i + n] == sb[k + n]:
            n += 1
        runs.append((i, k, n))
        i, shift, end = i + n, k - i, k + n
    # what lies between two runs, by smaller pieces
    out, pa, pb = [], 0, 0
    for i, k, n in runs + [(len(sa), len(sb), 0)]:
        if i > pa and k > pb and i - pa < 1500 and k - pb < 1500:
            for m in difflib.SequenceMatcher(None, sa[pa:i], sb[pb:k], autojunk=False).get_matching_blocks():
                if m.size >= 3:
                    out.append((pa + m.a, pb + m.b, m.size))
        if n:
            out.append((i, k, n))
        pa, pb = i + n, k + n
    return out


def points(code, base, gp):
    """{place: address} of the instructions that make or use an address of their own, from the lui before them in the same stretch."""
    out, high = {}, {}
    for n, w in enumerate(code):
        i = decode(w)
        if i.name in ("jal", "j"):
            out[n] = i.goes_to(base + n * 4)
            if i.name == "jal":
                continue
        if i.name == "lui":
            high[i.rt] = (i.imm << 16, n)
            continue
        if i.name in ("addiu", "ori", "lb", "lbu", "lh", "lhu", "lw", "sb", "sh", "sw", "lwl", "lwr", "swl", "swr", "lwc2", "swc2"):
            if i.rs == 28 and i.name != "ori":
                out[n] = (gp + i.simm) & 0xFFFFFFFF
            elif i.rs in high and n - high[i.rs][1] < 24:
                value = high[i.rs][0]
                out[n] = (value | i.imm) if i.name == "ori" else (value + i.simm) & 0xFFFFFFFF
        for r in i.writes():
            high.pop(r, None)
    return out


class Beside:
    """Another edition's program beside the American one. Each is a list of (address, bytes, gp), `code` the American (first, end) of the code
    in each; the other's is looked for around it."""

    def __init__(self, usa, other, code):
        self.code, self.votes, self.runs = {}, collections.defaultdict(collections.Counter), []
        self.odd = []
        for (ua, ub, ugp), (oa, ob, ogp), (first, end) in zip(usa, other, code):
            a, b = words(ub)[(first - ua) // 4:(end - ua) // 4], words(ob)
            skip = max((first - oa) // 4 - 100, 0)
            b, ua, oa = b[skip:(end - oa) // 4 + 1500], first, oa + skip * 4
            runs = lay(a, b)
            pa, pb = points(a, ua, ugp), points(b, oa, ogp)
            for i, k, n in runs:
                self.runs.append((ua + i * 4, oa + k * 4, n))
                for t in range(n):
                    self.code[ua + (i + t) * 4] = oa + (k + t) * 4
                    p, q = pa.get(i + t), pb.get(k + t)
                    if p is not None and q is not None:
                        self.votes[p][q] += 1
                    elif a[i + t] != b[k + t] and decode(a[i + t]).name not in ("lui", "j", "jal"):
                        self.odd.append((ua + (i + t) * 4, a[i + t], oa + (k + t) * 4, b[k + t]))
        self.known = sorted(self.votes)

    def data(self, a):
        """The other edition's address for the American `a`, None if it is not known for sure."""
        v = self.votes.get(a)
        if v:
            (best, n), *rest = v.most_common(2)
            return best if not rest or n > 3 * rest[0][1] else None
        k = bisect.bisect(self.known, a)
        if 0 < k < len(self.known):
            low, high = self.known[k - 1], self.known[k]
            p, q = self.data(low), self.data(high)
            if p is not None and q is not None and p - low == q - high and high - low < 0x4000:
                return a + p - low
        return None

    def function(self, a):
        return self.code.get(a) or (self.data(a) if a in self.votes else None)


def folder(name):
    """Where extract.py has put the edition's program."""
    return ROOT / "work" / "editions" / name


def start_gp(body, pc):
    regs = {}
    for n in range(200):
        i = decode(struct.unpack_from("<I", body, pc - 0x80010000 + n * 4)[0])
        if i.name == "lui":
            regs[i.rt] = i.imm << 16
        elif i.name == "addiu" and i.rs in regs:
            regs[i.rt] = (regs[i.rs] + i.simm) & 0xFFFFFFFF
            if i.rt == 28:
                return regs[28]
    sys.exit("editions: the program's start does not set gp")


def load(name):
    """(the first instruction, [(address, bytes, gp)] of the program and of the menus' overlay)"""
    exe, *sums = EDITIONS[name]
    out = []
    for file, wanted in zip((exe, "FRONT.BIN"), sums):
        data = (folder(name) / file).read_bytes()
        if hashlib.sha256(data).hexdigest() != wanted:
            sys.exit(f"editions: {file} is not the one of the {name} edition")
        out.append(data)
    pc, _gp, base, size = struct.unpack("<4I", out[0][0x10:0x20])
    gp = start_gp(out[0][0x800:], pc)
    return pc, [(base, out[0][0x800:0x800 + size], gp), (0x80010008, out[1], gp)]


class Places:
    """The addresses of an edition by those of the American one."""

    def __init__(self, name):
        self.name, self.usa = name, load("usa")[1]
        self.pc, self.parts = load(name)
        self.beside = None if name == "usa" else Beside(self.usa, self.parts, CODE)
        self.told = {}                                  # what a person has found
        path = pathlib.Path(__file__).with_name(f"places_{name}.txt")
        for line in path.read_text(encoding="utf-8").splitlines() if path.exists() else ():
            line = line.split("#")[0].split()
            if line:
                self.told[int(line[0], 16)] = int(line[1], 16)
        self.code = CODE if name == "usa" else [(self.at(a), self.at(b - 4) + 4) for a, b in CODE]

    def at(self, a):
        if self.beside is None:
            return a
        found = self.told.get(a) or self.beside.code.get(a) or self.beside.data(a)
        if not found:
            sys.exit(f"editions: where is {a:08X} in the {self.name} edition? Write it into tools/recomp/places_{self.name}.txt")
        return found


if __name__ == "__main__":
    if len(sys.argv) < 2 or sys.argv[1] not in EDITIONS:
        sys.exit(__doc__)
    places = Places(sys.argv[1])
    for a in sys.argv[2:]:
        print(a, f"{places.at(int(a, 16)):08X}")
    if places.beside:
        print("code " + ", ".join(f"{a:08X}-{b:08X}" for a, b in places.code), f"{len(places.beside.code)} words of it are the same, numbers apart")

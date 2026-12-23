"""The port's GTE against answers recorded on a real console: python tests/console_gte.py

Reads gte/test-all/tests.c of github.com/JaCzekanski/ps1-tests over the network each time and keeps nothing, so it is not a part of
`build.py test`.
"""
import re
import struct
import tempfile
import urllib.request
from pathlib import Path

from conftest import BUILD, run_ok

URL = "https://raw.githubusercontent.com/JaCzekanski/ps1-tests/master/gte/test-all/tests.c"
NO_COMMAND = 0xFFFFFFFF


def cases(text):
    for block in re.split(r"\n\{ // ", text)[1:]:
        i, j, k = (block.index(x) for x in (".input", ".opcode", ".output"))
        numbers = [[int(x, 16) for x in re.findall(r"^\s*(0x\w+),", part, re.M)] for part in (block[i:j], block[k:])]
        assert len(numbers[0]) == len(numbers[1]) == 64
        yield re.search(r'\.name = "([^"]*)"', block)[1], int(re.search(r"\.opcode = (0x\w+|\d+)", block)[1], 0), *numbers


def main():
    with urllib.request.urlopen(URL, timeout=30) as r:
        tests = list(cases(r.read().decode()))
    records = b""
    for _name, op, d, _expected in tests:
        # gte_run leaves out registers 15 and 28, which the console was given last: the state they leave goes in directly
        s = list(d)
        s[12:15] = d[13:16]
        s[9:12] = [(d[28] >> 5 * k & 31) << 7 for k in range(3)]
        records += struct.pack("<65I", 0 if op == NO_COMMAND else op, *s[:32], *d[32:])
    with tempfile.TemporaryDirectory() as t:
        (Path(t) / "in").write_bytes(records)
        run_ok(BUILD / "gte_run", Path(t) / "in", Path(t) / "out")
        out = (Path(t) / "out").read_bytes()
    bad = 0
    for n, (name, op, _d, expected) in enumerate(tests):
        got = struct.unpack_from("<64I", out, n * 256)
        # gte_run always runs a command, which clears FLAG
        wrong = [(i, f"{got[i]:08X}", f"{expected[i]:08X}") for i in range(63 if op == NO_COMMAND else 64) if got[i] != expected[i]]
        if wrong:
            bad += 1
            print(name, f"{op:08X}", "(register, port, console)", wrong[:6])
    print(f"{len(tests)} cases recorded on a console, {bad} differ")
    return bad


if __name__ == "__main__":
    raise SystemExit(main() != 0)

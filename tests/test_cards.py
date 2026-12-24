"""The memory cards: the game itself saves by its menus, and what it has written is looked at from outside and by a second start."""
from concurrent.futures import ThreadPoolExecutor

import numpy as np
import pytest
from conftest import BUILD, EDITION, IMAGES, ROOT, run
from PIL import Image

pytestmark = pytest.mark.skipif(not IMAGES, reason="no game image")

FRAME, BLOCK, CARD = 128, 8192, 128 * 1024
NAME = {"usa": b"BASLUS-00620", "europe": b"BESLES-01154", "japan": b"BISLPS-01593"}[EDITION]


def presses(text):
    return [x for p in text.split() for x in (f"press {p.partition(':')[0]}", f"wait {p.partition(':')[2] or 30}")]


CARD_MENU = "down down down cross:70 down down down down cross:300"             # from the first menu; its first line is "save settings"
JAPAN = EDITION == "japan"                      # it loads nothing by itself, and asks about the formatting only when it is to save
LOAD = CARD_MENU + " down down cross:300 left cross:700 triangle:100 triangle:100"
EXPERT = "down down right"                      # race mode, style, skill level
SAVE = "cross:700"
START = ["wait 640"]                            # the longest: with a full card the game says so for some time


def sealed(frame):
    x = 0
    for b in frame[:127]:
        x ^= b
    return bytes(frame[:127]) + bytes([x])


def entry(state, size=0, following=0xFFFF, name=b""):
    return sealed(state.to_bytes(4, "little") + size.to_bytes(4, "little") + following.to_bytes(2, "little") + name.ljust(117, b"\0"))


def card(files=()):
    """A card as an emulator makes it, with files of (name, blocks), each block filled with its number."""
    data = bytearray(CARD)
    data[:FRAME] = data[63 * FRAME:64 * FRAME] = sealed(b"MC" + bytes(125))
    for i in range(16, 36):
        data[i * FRAME:(i + 1) * FRAME] = sealed(b"\xff" * 4 + bytes(4) + b"\xff" * 2 + bytes(117))
    at = 1
    for name, blocks in files:
        for i in range(blocks):
            state = 0x51 if i == 0 else 0x53 if i + 1 == blocks else 0x52
            data[at * FRAME:(at + 1) * FRAME] = entry(state, blocks * BLOCK if i == 0 else 0, 0xFFFF if i + 1 == blocks else at, name if i == 0 else b"")
            data[at * BLOCK:(at + 1) * BLOCK] = bytes([at]) * BLOCK
            at += 1
    for i in range(at, 16):
        data[i * FRAME:(i + 1) * FRAME] = entry(0xA0)
    return bytes(data)


def files(data):
    """{name: its bytes}; also checks that the card's own bookkeeping is right."""
    assert len(data) == CARD and data[:2] == b"MC"
    frames = [data[i * FRAME:(i + 1) * FRAME] for i in range(64)]
    assert all(f == sealed(f) for f in frames[:36])
    out, seen = {}, set()
    for i in range(1, 16):
        if frames[i][0] != 0x51:
            continue
        chain, at = [], i
        while at != 0x10000:
            assert at not in seen and frames[at][0] == (0x51 if not chain else 0x53 if frames[at][8:10] == b"\xff\xff" else 0x52)
            seen.add(at)
            chain.append(at)
            at = int.from_bytes(frames[at][8:10], "little") + 1
        assert int.from_bytes(frames[i][4:8], "little") == len(chain) * BLOCK
        out[frames[i][10:30].rstrip(b"\0")] = b"".join(data[b * BLOCK:(b + 1) * BLOCK] for b in chain)
    assert all(frames[i][0] & 0xF0 == 0xA0 for i in range(1, 16) if i not in seen)
    return out


OTHERS = [(b"BASLUS-01234GAME", 3), (b"BESLES-00001", 1)]
FIRST = {
    # name: (what is in the slots before, what is done)
    "new": ({}, [*presses(EXPERT), "shot new_set", *presses("up up"), *presses(CARD_MENU), *presses(SAVE), "shot new_saved"]),
    "others": ({1: card(OTHERS)}, [*presses(CARD_MENU), *presses(SAVE), *presses("down " + SAVE)]),
    "full": ({1: card([(b"BASLUS-01234GAME", 15)])}, [*presses(CARD_MENU), *presses(SAVE), "shot full"]),
    "unformatted": ({1: b"\xff" * CARD}, [*presses(CARD_MENU), "shot unformatted", *presses("cross:400 left " + SAVE if JAPAN else "left cross:400 cross:400 " + SAVE)]),
    "short": ({1: b"not a card"}, [*presses(CARD_MENU), "shot short", *presses(SAVE)]),
}


@pytest.fixture(scope="module")
def runs(tmp_path_factory):
    folder = tmp_path_factory.mktemp("cards")

    def go(name, slots, lines, file=None):
        script = folder / f"{name}.txt"
        script.write_text("\n".join([*(f"card {s} {file or name}{s}.mcr" for s in slots), *START, *lines, "where", "quit"]) + "\n")
        return run(BUILD / "headless.exe", IMAGES[0], script, folder, cwd=ROOT, timeout=250)

    def first(name):
        before, lines = FIRST[name]
        for slot, data in before.items():
            (folder / f"{name}{slot}.mcr").write_bytes(data)
        return go(name, (1,), lines)

    with ThreadPoolExecutor(8) as pool:
        done = dict(zip(FIRST, pool.map(first, FIRST)))
    done["again"] = go("again", (1,), [*(presses(LOAD) if JAPAN else ()), "shot again"], "new")
    assert all(r.returncode == 0 for r in done.values()), {n: r.stdout[-300:] for n, r in done.items() if r.returncode}
    return folder, done


def picture(runs, name):
    return np.asarray(Image.open(runs[0] / f"{name}.png").convert("RGB")).astype(int)


def test_a_new_card_is_made_and_known_again(runs):
    saved = files((runs[0] / "new1.mcr").read_bytes())
    assert list(saved) == [NAME] and len(saved[NAME]) == 2 * BLOCK and saved[NAME][:2] == b"SC"
    where, light = (slice(95, 105), slice(376, 450)) if JAPAN else (slice(100, 108), slice(238, 300)), 50 if JAPAN else 120
    skill = lambda name: picture(runs, name)[where].max(2) > light              # the word right of "skill level"
    assert skill("new_set").sum() > 40 and (skill("new_set") == skill("again")).mean() > (0.9 if JAPAN else 0.97)      # there the line is not a chosen one then


def test_the_files_of_other_games_stay(runs):
    before, after = files(card(OTHERS)), files((runs[0] / "others1.mcr").read_bytes())
    assert after.keys() == before.keys() | {NAME} and all(after[n] == before[n] for n in before)


def test_a_full_card_is_left_alone(runs):
    assert (runs[0] / "full1.mcr").read_bytes() == FIRST["full"][0][1]


def test_an_unformatted_card_is_formatted_when_told_to(runs):
    assert files((runs[0] / "unformatted1.mcr").read_bytes()).keys() <= {NAME}


def test_what_is_no_card_is_left_alone(runs):
    assert (runs[0] / "short1.mcr").read_bytes() == b"not a card" and "is no card" in runs[1]["short"].stdout
    assert not list(runs[0].glob("*.new"))


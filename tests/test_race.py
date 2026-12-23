"""Whole races, run without a window or drawing. The player's car is driven by the game itself where a race has to be finished."""
import random
import re
import struct
from concurrent.futures import ThreadPoolExecutor

import pytest
from conftest import BUILD, EDITION, IMAGES, ROOT, run

pytestmark = pytest.mark.skipif(not IMAGES, reason="no game image")

LOADED, LAPS, GO, STEPS, PAUSED, OVER, AGAIN = "800F9FF0", "800F9F48", "801083B4", "801083E0", "801083D4", "801083D0", "801083CC"
CAR = "800F8278+"                               # the player's car
FLAGS, LAPS_DONE, FORWARD = CAR + "234", CAR + "238", CAR + "fc"
TRACK, MODE = "800F9F80", "800F9F44"
TRACKS = [0, 1, 3, 4, 0x10, 0x11, 0x13, 0x14]          # the game's own numbers of the eight
STEERING = "80125E18"                           # what the race takes from the pad: steering, gas, brake, buttons


def menu(mode=0, setup=()):
    """From the start to the loading of a race. mode: 0 single race, 1 hot pursuit, 2 tournament, 3 knockout, 4 practice."""
    return ["wait 220", *["press right", "wait 40"] * mode, *["press start", "wait 100"] * (4 if mode < 2 else 3), *setup, f"poke {LOADED} 0",
            "press cross"]


def by_itself(mode=0, setup=()):
    """One lap, driven by the game: the player's car is loaded as one of the others, and the start repeated as such."""
    return [*menu(mode, setup), f"until {LOADED} 1 1500", f"poke {LAPS} 1", f"poke {LOADED} 3", f"until {GO} 1 4000", f"poke {LOADED} 1",
            f"poke {FLAGS} 10B", f"poke {AGAIN} 1", f"poke {OVER} 1", f"until {OVER} 0 900", f"until {GO} 1 4000", f"until {OVER} 1 40000",
            f"peek {MODE}", f"peek {TRACK}", f"peek {LAPS_DONE}", "wait 700", "where"]


def track(n):
    return f"poke 800FA9CC 0{n}000001", f"poke 800FA9D0 0000000{n}"


def at_random(seed):
    """Presses of a player who does not look: through a race, its pause and whatever comes after."""
    r = random.Random(seed)
    n = r.randrange(8)
    out = menu(seed % 2, (f"poke 800FA9CC 0{n}{r.randrange(2):02}{r.randrange(2):02}{r.randrange(2):02}", f"poke 800FA9D0 0000000{n}"))
    out += [f"until {GO} 1 4000"]
    for _ in range(220):
        out += ["release", *(["hold cross"] if r.random() < 0.8 else []), *([f"hold {r.choice(['left', 'right'])}"] if r.random() < 0.6 else []),
                f"wait {r.randrange(10, 80)}"]
        if r.random() < 0.3:
            out += [f"press {r.choice(['triangle', 'circle', 'square', 'l1', 'l2', 'r1', 'select', 'start', 'up', 'down'])}", "wait 5"]
        out += [f"peek {STEPS}"]
    return [*out, "release", "wait 10", "hash", "where"]


STILL = [f"peek {STEPS}", "wait 300", f"peek {STEPS}"]
QUIT = ["press start", "wait 60", *["press up", "wait 10", "press cross", "wait 60"] * 2, "wait 500", "where"]


def goes_on(mode):
    """The first race is ended by a poke of the laps done; then through the results to the next one."""
    return [*menu(mode), f"until {GO} 1 4000", f"peek {MODE}", f"peek {TRACK}", f"poke {LAPS} 1", f"poke {LAPS_DONE} 1", "wait 400",
            *["wait 200", "press triangle"] * (EDITION == "japan"),    # the name: there this is the cross (conftest.py), and it alone ends it
            *["wait 200", "press cross"] * 6, f"poke {GO} 0", f"until {GO} 1 4000", f"peek {MODE}", f"peek {TRACK}", "where"]


JOBS = {
    **{f"track{n}": by_itself(setup=track(n)) for n in range(8)},
    "pursuit": by_itself(1), "practice": by_itself(4),
    "steer": [*menu(), f"until {GO} 1 4000", "hold cross", "wait 250", f"peek {FORWARD} 3", "hold left", "wait 40", f"peek {STEERING}",
              f"peek {FORWARD} 3", "release", "hold right", "wait 10", f"peek {STEERING}", "release", "wait 10", f"peek {STEERING}"],
    "time": [*menu(), f"until {GO} 1 4000", f"peek {STEPS}", "wait 2997", f"peek {STEPS}"],
    "pause": [*menu(), f"until {GO} 1 4000", "press start", "wait 60", *STILL, "press cross", "wait 60", *STILL],
    "unplug": [*menu(), f"until {GO} 1 4000", "unplug", "wait 120", f"peek {PAUSED}", *STILL, "plug", "wait 60", "press cross", "wait 60", *STILL],
    "quit_early": [*menu(), f"until {LOADED} 1 1500", "wait 300", *QUIT, "press cross", "wait 200",
                   *["press start", "wait 100"] * 4, f"poke {GO} 0", "press cross", f"until {GO} 1 4000", *QUIT],
    "restart": [*menu(), f"until {GO} 1 4000", "wait 600", f"peek {STEPS}", "press start", "wait 60", "press down", "wait 60", "press cross",
                "wait 60", "press up", "wait 60", "press cross", "wait 60", f"poke {GO} 0", f"until {GO} 1 4000", f"peek {STEPS}", "wait 60", f"peek {STEPS}"],
    # to the finish, through the results to the menu, and once more
    "menu_after": [*menu(), f"until {LOADED} 1 1500", "wait 300", *QUIT, "press cross", "wait 200", "hold left", "wait 5", "peek 80130368 2"],
    "twice": [*by_itself(), "press cross", "wait 300", "where", *["press start", "wait 100"] * 4, f"poke {LOADED} 0", f"poke {GO} 0", "press cross",
              f"until {GO} 1 4000", *STILL],
    "gone_for_a_moment": [*menu(), f"until {GO} 1 4000", "unplug", "wait 60", "plug", "wait 60", f"peek {PAUSED}", *STILL],
    "exact": [*menu(), f"until {GO} 1 4000", "hold cross", "wait 200", "draw on", "exact on", "wait 20", "record exact", "wait 4", "stop"],
    "knockout": goes_on(3), "tournament": goes_on(2),
    **{f"random{n}": at_random(n) for n in range(4)}, "random0_again": at_random(0),
}


@pytest.fixture(scope="module")
def runs(tmp_path_factory):
    folder = tmp_path_factory.mktemp("race")

    def go(name):
        script = folder / f"{name}.txt"
        script.write_text("\n".join([*JOBS[name], "quit"]) + "\n")
        r = run(BUILD / "headless.exe", IMAGES[0], script, folder, "blind", cwd=ROOT, timeout=100)
        words = [[int(w, 16) for w in line.split(": ")[1].split()] for line in r.stdout.splitlines() if re.match(r"\[\d+\] 8.{7}: ", line)]
        return r, words

    with ThreadPoolExecutor(8) as pool:
        yield dict(zip(JOBS, pool.map(go, JOBS))) | {"folder": folder}


def done(runs, name):
    r, words = runs[name]
    assert r.returncode == 0, r.stdout[-2000:] + r.stderr[-500:]
    return r.stdout, words


@pytest.mark.parametrize("name", [n for n in JOBS if n.startswith("track")] + ["pursuit", "practice"])
def test_to_the_finish(runs, name):
    text, words = done(runs, name)
    track = TRACKS[int(name[5:])] if name.startswith("track") else 0
    assert words == [[{"pursuit": 1, "practice": 4}.get(name, 0)], [track], [1]]        # it was that race, and one lap of it
    assert "T_Race" not in text.splitlines()[-1]            # out of the race, at the results
    assert "F_8001FDE0" in text.splitlines()[-1]


def test_arrows_steer(runs):
    before, left, after, right, none = done(runs, "steer")[1]
    assert (left[0] & 0xFF, right[0] & 0xFF, none[0] & 0xFF) == (0x81, 0x7F, 0)
    assert abs(((after[0] ^ 1 << 31) - (before[0] ^ 1 << 31))) > 0x1000


def test_arrows_leave_the_stick_alone_in_the_menus(runs):
    """The screen where controls are chosen would take the stick for the player's choice."""
    buttons, sticks = done(runs, "menu_after")[1][0]
    assert buttons >> 16 == 0xFF7F and sticks == 0x80808080


def test_64_steps_a_second(runs):
    before, after = done(runs, "time")[1]
    assert abs(after[0] - before[0] - 3200) <= 2                # 2997 beats of the screen are 50 seconds


def test_pause(runs):
    a, b, c, d = (w[0] for w in done(runs, "pause")[1])
    assert a == b and d - c > 310


def test_pad_unplugged(runs):
    paused, a, b, c, d = (w[0] for w in done(runs, "unplug")[1])
    assert paused and a == b and d - c > 310


def test_leave_and_race_again(runs):
    text, _ = done(runs, "quit_early")
    places = [line for line in text.splitlines() if "where" in line]
    assert len(places) == 2 and all("F_8001FDE0" in p and "T_Race" not in p for p in places)


def test_restart(runs):
    before, after, later = (w[0] for w in done(runs, "restart")[1])
    assert before > 1000 and after < 600 and later - after > 60


def test_finish_and_race_again(runs):
    text, words = done(runs, "twice")
    places = [line for line in text.splitlines() if "where" in line]
    assert len(places) == 2 and "F_8001FA50" in places[1]        # the menu before a race
    assert words[-1][0] - words[-2][0] > 310


def test_pad_lost_for_a_moment(runs):
    """What the phone does when a gamepad is gone: the screen's buttons take over, but the race stops first."""
    paused, a, b = (w[0] for w in done(runs, "gone_for_a_moment")[1])
    assert paused and a == b


@pytest.mark.parametrize("name, mode", [("tournament", 2), ("knockout", 3)])
def test_goes_on_to_the_next_race(runs, name, mode):
    text, words = done(runs, name)
    assert "T_Race" in text.splitlines()[-1] and words == [[mode], [0], [mode], [1]]


@pytest.mark.parametrize("name", [n for n in JOBS if n.startswith("random")])
def test_any_presses(runs, name):
    text, words = done(runs, name)
    steps = [w[0] for w in words]
    assert len(steps) == 220 and sum(a != b for a, b in zip(steps, steps[1:])) > 60     # it did not stand all the time


def test_same_every_time(runs):
    assert runs["random0"][0].stdout == runs["random0_again"][0].stdout


def polygons(data):
    """Of a recording with exact points (tools/headless/main.cpp): how many corners a polygon has and how many of them are known."""
    assert data[:4] == b"GPUY"
    at = 4 + 96 + 1024 * 512 * 2 + 16
    while at < len(data):
        n, = struct.unpack_from("<I", data, at)
        words = struct.unpack_from(f"<{n}I", data, at + 4)
        at += 4 + 4 * n
        count, = struct.unpack_from("<I", data, at)
        known = {i for i, _, _, z, _, _ in struct.iter_unpack("<I3f2h", data[at + 4:at + 4 + 20 * count]) if z}
        at += 4 + 20 * count
        i = 0
        while i < n:
            op = words[i] >> 24
            if 0x20 <= op < 0x40:
                corners, textured, gouraud = 4 if op & 8 else 3, op >> 2 & 1, op >> 4 & 1
                yield corners, sum(i + 1 + k * (1 + textured + gouraud) in known for k in range(corners))
                i += 1 + corners * (1 + textured) + gouraud * (corners - 1)
            elif 0x40 <= op < 0x60 and op & 8:
                i += 1
                while words[i] & 0xF000F000 != 0x50005000:
                    i += 1
                i += 1
            elif 0x40 <= op < 0x60:
                i += 4 if op & 16 else 3
            elif 0x60 <= op < 0x80:
                i += 2 + (op >> 2 & 1) + (op & 0x18 == 0)
            elif op in (0x02, 0x80):
                i += 3 if op == 0x02 else 4
            elif op == 0xA0:
                i += 3 + ((words[i + 2] & 0xFFFF) * (words[i + 2] >> 16) + 1) // 2
            else:
                i += 1


def test_the_world_has_exact_points(runs):
    """They reach the polygons through all the copies that the game makes: a polygon has all or, on the instruments, none."""
    assert runs["exact"][0].returncode == 0
    found = list(polygons((runs["folder"] / "exact.gpu").read_bytes()))
    assert [p for p in found if 0 < p[1] < p[0]] == []
    whole = sum(corners == known for corners, known in found)
    assert whole > 1000 and whole > 0.9 * len(found)

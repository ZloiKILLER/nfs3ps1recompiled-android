"""The replay after a race goes as evenly as the race at each of its speeds (N_Step in runtime/native_fine.cpp), and what the police say over a wide
picture stays in one piece (flat_list() in runtime/gpu.cpp)."""
import re
from concurrent.futures import ThreadPoolExecutor

import numpy as np
import pytest
from conftest import BUILD, EDITION, IMAGES, ROOT, run
from PIL import Image
from test_race import CAR, GO, LAPS, LAPS_DONE, menu

pytestmark = pytest.mark.skipif(not IMAGES, reason="no game image")

REPLAY, SPEED = "80125FBC", "800FD838"          # 2 in a replay; 0 to 3: a quarter, half, as it was, twice
SAYS = {0: [], 2: ["keep 800F9848 1", "keep 800F9858 00020000"], 3: ["keep 800F9B84 3"]}        # fined, arrested
DRIVEN = ["exact on", *menu(), f"until {GO} 1 4000", "hold cross", "wait 900", "press left 20", "wait 200", "release"]
WATCH = [f"poke {LAPS} 1", f"poke {LAPS_DONE} 1", "wait 500", "press cross", "wait 200", *["press triangle", "wait 200"] * (EDITION == "japan"),
         "press cross", "wait 200", *["press down", "wait 60"] * 2, "press cross", f"until {GO} 1 4000"]
SPEEDS = {"quarter": 0, "half": 1, "one": 2, "twice": 3}
PURSUIT = ["wide 0.6", *menu(1), f"until {GO} 1 4000", "draw on", "wait 200"]
FAST = ["wide 0.6", *menu(1), f"until {GO} 1 4000", "hold cross", "wait 900", "draw on", "wait 8"]
JOBS = {
    "race": DRIVEN + ["hold cross"] + ["wait 1", "drawn"] * 240,
    **{name: DRIVEN + WATCH + [f"keep {SPEED} {n}", f"wait {(2400, 1200, 700, 400)[n]}", f"peek {REPLAY}"] + ["wait 1", "drawn"] * 400 for name, n in SPEEDS.items()},
    **{f"{name}_{n}": start + SAYS[n] + ["wait 6", f"shot {name}_{n}"] for name, start in (("stands", PURSUIT), ("fast", FAST)) for n in SAYS},
}


@pytest.fixture(scope="module")
def runs(tmp_path_factory):
    folder = tmp_path_factory.mktemp("replay")

    def go(name):
        script = folder / f"{name}.txt"
        script.write_text("\n".join([*JOBS[name], "quit"]) + "\n")
        r = run(BUILD / "headless.exe", IMAGES[0], script, folder, "blind", cwd=ROOT, timeout=250)
        assert r.returncode == 0, name + r.stdout[-2000:] + r.stderr[-500:]
        return r.stdout

    with ThreadPoolExecutor(6) as pool:
        yield dict(zip(JOBS, pool.map(go, JOBS))) | {"folder": folder}


def uneven(out):
    """How far the car goes in a picture, and how far it is off the middle between the pictures before and after, in metres."""
    seen = np.array([[int(w) for w in line.split()] for line in re.findall(r" drawn (.*)", out)], float)
    car = seen[:, 13:16] / 65536
    off = np.linalg.norm(car[1:-1] - (car[:-2] + car[2:]) / 2, axis=1)
    return seen[:, 0].mean(), np.linalg.norm(np.diff(car, axis=0), axis=1).mean(), np.percentile(off, 90)


def test_the_race_is_even(runs):
    evenly, goes, off = uneven(runs["race"])
    assert evenly == 1 and goes > 0.3 and off < 0.05


@pytest.mark.parametrize("name", SPEEDS)
def test_the_replay_is_even(runs, name):
    assert re.search(r": 00000002", runs[name])
    evenly, goes, off = uneven(runs[name])
    assert evenly > 0.97
    assert goes > 0.05
    assert off < max(0.05 * goes, 0.01), goes


@pytest.mark.parametrize("name", ["stands", "fast"])
@pytest.mark.parametrize("n", [2, 3])
def test_what_the_police_say_is_in_one_piece(runs, name, n):
    before, says = (np.asarray(Image.open(runs["folder"] / f"{name}_{k}.png").convert("RGB")).astype(int) for k in (0, n))
    changed = np.abs(says - before).max(axis=2) > 0
    columns, rows = np.flatnonzero(changed.any(axis=0)), np.flatnonzero(changed.any(axis=1))
    half = {2: 45, 3: 62}[n]        # three fifths of what it takes in the PS1's picture
    assert 160 - half <= columns[0] and columns[-1] <= 160 + half
    assert columns[-1] - columns[0] > half and rows[-1] - rows[0] < 40

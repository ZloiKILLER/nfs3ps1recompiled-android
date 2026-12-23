"""Two players: the split screen, the second pad, and what the launcher's switches do there."""
import math
import re
from concurrent.futures import ThreadPoolExecutor

import numpy as np
import pytest
from conftest import BUILD, IMAGES, ROOT, run
from PIL import Image
from test_race import AGAIN, FLAGS, GO, LAPS, LOADED, OVER, PAUSED, STEPS, LAPS_DONE, track

pytestmark = pytest.mark.skipif(not IMAGES, reason="no game image")

CARS = ("800F8278+", "800F827C+")
PLAYERS, VIEW = "800F9F54", "800FD73C"  # 1: two of them; where the camera of the view drawn last was, the second


def menu(kind=0):
    """The second player leafs through the page of the second car. kind: 0 single race, 1 hot pursuit."""
    return ["pad 2", "plug", "pad 1", "wait 300", "press right", "wait 60", *["press down", "wait 30", "press right", "wait 60"] * kind,
            *["press start", "wait 150"] * 3, "pad 2", "press start", "wait 150", "pad 1", *["press start", "wait 150"] * (kind == 0), f"poke {LOADED} 0", "press start"]


SEEN = 0x80E30000           # as in test_look.py
START = [*menu(), f"until {GO} 1 4000"]
PLACES = [f"peek {car}98 3" for car in CARS]
DRIVE = ["wait 100", *PLACES, "hold cross", "wait 200", *PLACES, "release", "pad 2", "hold cross", "wait 200", *PLACES]
BOTH = [x for p in (1, 2) for x in (f"pad {p}", "hold cross")]
LOOK = ["wait 160", "draw on", "wait 4", "shot {}", "where"]
JOBS = {
    "pads": [*START, f"peek {PLAYERS}", *DRIVE],
    "switched": ["detail on", "far 4", "both on", "extras hlst", "exact on", "wide 0.6", *START, f"peek {PLAYERS}", *DRIVE],
    "plain": [*START, *BOTH, *LOOK],
    "detail": ["detail on", "far 4", *START, *BOTH, *LOOK],
    "pursuit": ["detail on", "far 4", "both on", "extras hlst", "exact on", "wide 0.6", *menu(1), f"until {GO} 1 4000", *BOTH, "wait 900", f"peek {PLAYERS}", f"peek {STEPS}", "where"],
    **{f"reach_{x}": ["far 4", f"both {x}", *menu()[:-1], *track(2), "press start", f"until {GO} 1 4000", *BOTH, "wait 200", "peek 80126124", f"peek {SEEN:X} 768"] for x in ("off", "on")},
    "pause": [*START, "pad 2", "press start", "wait 60", f"peek {PAUSED}", f"peek {STEPS}", "wait 200", f"peek {STEPS}", "press cross", "wait 60", f"peek {STEPS}"],
    "unplug": [*START, "pad 2", "unplug", "wait 120", f"peek {PAUSED}", f"peek {STEPS}", "wait 200", f"peek {STEPS}", "plug", "wait 60", "press cross", "wait 100", f"peek {STEPS}"],
    **{f"way_{x}": [f"exact {x}", *START, *BOTH, "wait 100", *["wait 1", f"peek {VIEW} 3"] * 60] for x in ("off", "on")},
    # to the end by a poke of both players' laps, through the results into the next race
    "end": [*START, f"poke {LAPS} 1", *(f"poke {car}238 1" for car in CARS), f"until {OVER} 1 4000", *["wait 200", "press start"] * 6, f"poke {GO} 0", *["wait 200", "press start"] * 3,
            "wait 600", "where"],
    # without the second pad there is no such choice
    "alone": ["wait 300", "press up", "wait 40", "press right", "wait 60", *["press start", "wait 150"] * 4, "press cross", f"until {GO} 1 4000", f"peek {PLAYERS}"],
}


@pytest.fixture(scope="module")
def runs(tmp_path_factory):
    folder = tmp_path_factory.mktemp("two")

    def go(name):
        script = folder / f"{name}.txt"
        script.write_text("\n".join([*(line.format(name) for line in JOBS[name]), "quit"]) + "\n")
        return run(BUILD / "headless.exe", IMAGES[0], script, folder, "blind", cwd=ROOT, timeout=100)

    with ThreadPoolExecutor(8) as pool:
        yield dict(zip(JOBS, pool.map(go, JOBS))) | {"folder": folder}


def words(runs, name):
    r = runs[name]
    assert r.returncode == 0, r.stdout[-2000:] + r.stderr[-500:]
    return [[int(w, 16) for w in line.split(": ")[1].split()] for line in r.stdout.splitlines() if re.match(r"\[\d+\] 8.{7}: ", line)]


def way(a, b):
    return math.dist(*([(w ^ 0x80000000) - 0x80000000 for w in place] for place in (a, b))) / 65536


def test_each_pad_drives_its_car(runs):
    players, *places = words(runs, "pads")
    assert players == [1]
    ways = [[way(places[i + car], places[i + 2 + car]) for i in (0, 2)] for car in (0, 1)]
    assert ways[0][0] > 20 and ways[1][0] < 2 and ways[1][1] > 20, ways         # the first drives off, then the second too


def test_the_race_is_the_same_with_all_switches(runs):
    assert words(runs, "switched") == words(runs, "pads")


def test_the_cars_are_there_in_full_detail(runs):
    """The game has not loaded their finest form for two players: they were gone, only their shadows were left."""
    pictures = []
    for name in ("plain", "detail"):
        words(runs, name)
        pictures.append(np.asarray(Image.open(runs["folder"] / f"{name}.png").convert("RGB")).astype(int))
    red = [((p[..., 0] > 90) & (p[..., 1] < 40) & (p[..., 2] < 60))[125:215, 10:240].sum() for p in pictures]
    assert red[0] > 8 and red[1] > red[0] * 0.6, red


def test_pursuit(runs):
    (players,), (steps,) = words(runs, "pursuit")
    assert players == 1 and steps > 700


def test_both_see_as_far(runs):
    assert [words(runs, f"reach_{x}")[0] for x in ("off", "on")] == [[0x1770], [0x6000]]        # the table of depths: the PS1's, and two long ones
    away = words(runs, "reach_on")[1][1::3]
    away = away[:next((i for i in range(1, len(away)) if away[i] < away[i - 1]), len(away))]
    assert 680 < math.sqrt(away[-1] * 64) / 16 <= 1360


@pytest.mark.parametrize("name", ["pause", "unplug"])
def test_the_second_pad_stops_the_race(runs, name):
    paused, a, b, later = (w for w, in words(runs, name))
    assert paused and a == b and later > b


def test_the_second_camera_goes_evenly(runs):
    uneven = {}
    for name in ("way_off", "way_on"):
        places = words(runs, name)
        ways = [way(a, b) for a, b in zip(places, places[1:])]
        assert min(ways) > 0.02, ways
        uneven[name] = max(abs(a - b) / a for a, b in zip(ways, ways[1:]))
    assert uneven["way_off"] > 0.7 and uneven["way_on"] < 0.15, uneven


def test_to_the_end_and_on(runs):
    words(runs, "end")


def test_one_pad_one_player(runs):
    assert words(runs, "alone") == [[0]]

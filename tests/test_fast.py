"""More than 30 pictures a second (runtime/redraw.h, gpu_queue.h): the game draws a race as often as the PS1 and goes just as it does there; what the
screen gets are its pictures, moved to the time of each refresh. That moves evenly, looks like the game's own picture of the same moment, and
the thread that draws may be stopped anywhere."""
import re
from concurrent.futures import ThreadPoolExecutor

import numpy as np
import pytest
from conftest import BUILD, FAST, IMAGES, ROOT, run
from PIL import Image
from test_race import GO, QUIT, menu, track
from test_replay import DRIVEN, REPLAY, SPEED, WATCH
from test_two import BOTH
from test_two import menu as menu_of_two

pytestmark = pytest.mark.skipif(not IMAGES or bool(FAST), reason="no game image" if not IMAGES else "it asks for this itself")

BEATS, KEPT = "801083E0", (300, 600)            # the race's steps, and those after which the memory is compared
SCREENS = (60, 90, 120, 144)
START = [f"until {GO} 1 4000"]
STEPS = [f"steps NAME_ {' '.join(map(str, KEPT))}", *START, "hold cross", f"until {BEATS} {KEPT[-1] + 40:X} 4000"]
WAYS = {"alone": ["fast 60"], "thread": ["queue on", "fast 60"], "stops": ["queue on 1", "fast 60"], "taken": ["queue on 3 taken", "fast 60"]}
AFTER = ["blind", "press start", "wait 60", "press cross", "wait 90", *QUIT, "moves"]      # into the pause and on, and then out of the race
LOOKS = {"day": (0, 0, ["wait 60"]), "bend": (1, 3, ["wait 200"]), "rain": (1, 5, ["wait 90"])}
SPEEDS = range(4)
JOBS = {
    **{f"race{hz}": ["exact on", f"fast {hz}", *menu(1, track(3)), *STEPS, "trace NAME_t", f"wait {3 * hz}", "trace off"] for hz in SCREENS},
    **{f"one_{way}": ["exact on", *say, *menu(), *STEPS, *AFTER] for way, say in WAYS.items()},
    **{f"two_{way}": ["exact on", *say, *menu_of_two(), STEPS[0], *START, *BOTH, STEPS[-1], *AFTER] for way, say in WAYS.items()},
    **{f"replay{n}": [*DRIVEN, *WATCH, f"keep {SPEED} {n}", f"wait {(2400, 1200, 700, 400)[n]}", "fast 120", "wait 100", f"peek {REPLAY}", "trace NAME_t", "wait 600", "trace off"] for n in SPEEDS},
    **{f"phone{hz}": ["exact on", f"phone {hz}", *menu(1, track(3)), *START, "hold cross", "wait 500", "trace NAME_t", "wait 400", "trace off", *QUIT, "wait 200", "moves",
                      "wait 200", "moves"] for hz in (60, 120)},
    # a replay whose camera goes round over the car, as a phone shows it: there the picture is older than with an even clock, and is moved further
    "whirl": ["exact on", "detail on", "far 4", "wide 0.6", "phone 120", *menu(1, track(3)), *START, "hold cross", "wait 900", "release", *WATCH, "wait 900", "trace NAME_t", "wait 330", "trace off"],
    **{f"look_{name}": ["exact on", "fast 60", "blind", *menu(mode, track(n)), *START, "hold cross", *more, "draw on", "pairs NAME_ 8", "wait 48"]
       for name, (mode, n, more) in LOOKS.items()},
}


@pytest.fixture(scope="module")
def runs(tmp_path_factory):
    folder = tmp_path_factory.mktemp("fast")

    def go(name):
        script = folder / f"{name}.txt"
        script.write_text("\n".join([*JOBS[name], "quit"]).replace("NAME", name) + "\n")
        r = run(BUILD / "headless.exe", IMAGES[0], script, folder, "blind", cwd=ROOT, timeout=250)
        assert r.returncode == 0, name + r.stdout[-2000:] + r.stderr[-500:]
        return r.stdout

    with ThreadPoolExecutor(6) as pool:
        yield dict(zip(JOBS, pool.map(go, JOBS))) | {"folder": folder}


def memory(runs, name):
    return [(runs["folder"] / f"{name}_{beat}.ram").read_bytes() for beat in KEPT]


def shown(runs, name):
    """Of each refresh: the moment that was shown, and the places of the camera and the player's car."""
    seen = np.loadtxt(runs["folder"] / f"{name}_t.txt")
    return seen[:, 1], seen[:, 3:6], seen[:, 9:12]


def off(places):
    """How far the way from one refresh to the next differs from the one before, and how long it is, both in metres."""
    way = np.diff(places, axis=0)
    return np.linalg.norm(np.diff(way, axis=0), axis=1), np.linalg.norm(way, axis=1)


@pytest.mark.parametrize("hertz", SCREENS)
def test_a_race_moves_evenly(runs, hertz):
    moments, *things = shown(runs, f"race{hertz}")
    assert len(moments) > 2.9 * hertz
    assert np.abs(np.diff(moments) - 64 / hertz).max() < 0.05          # 64 steps a second
    for places in things:
        change, way = off(places)
        assert way.mean() * hertz > 5                                   # metres a second
        assert np.percentile(change, 90) < 0.1 * way.mean()


@pytest.mark.parametrize("speed", SPEEDS)
def test_a_replay_moves_evenly(runs, speed):
    assert re.search(r": 00000002", runs[f"replay{speed}"])
    moments, _camera, car = shown(runs, f"replay{speed}")
    assert np.diff(moments).min() > 0
    change, way = off(car)
    assert np.median(way) > 0.01
    assert np.percentile(change, 85) < max(0.1 * np.median(way), 0.005)


def test_a_camera_that_turns_quickly_does_not_stop(runs):
    moments, camera, _car = shown(runs, "whirl")
    seen = np.loadtxt(runs["folder"] / "whirl_t.txt")
    ahead = seen[:, 6:9] / np.linalg.norm(seen[:, 6:9], axis=1, keepdims=True)
    turned = np.degrees(np.arccos(np.clip((ahead[1:] * ahead[:-1]).sum(axis=1), -1, 1)))
    assert turned.max() > 1.5 and len(seen) > 150                       # it is that place
    assert not seen[:, -2].any()                                        # it is held back nowhere
    if len(seen) < 600:
        pytest.skip("the computer is too busy to show 120 pictures a second")
    went = np.diff(moments)
    goes = np.flatnonzero(went > 0.05)
    fast = np.linalg.norm(np.diff(camera, axis=0), axis=1)[goes] / went[goes]
    usual = np.array([np.median(fast[max(0, i - 6):i + 7]) for i in range(len(fast))])
    stood = goes[(usual > 0.03) & (fast < usual / 2)]
    assert [(i, moments[i - 2:i + 4].tolist(), camera[i - 2:i + 4].tolist(), seen[i - 2:i + 4, -7:].tolist()) for i in stood] == []


@pytest.mark.parametrize("hertz", (60, 120))
def test_a_phone_shows_it_evenly(runs, hertz):
    """By the time of day, each picture asked for some refreshes before it is seen."""
    seen = np.loadtxt(runs["folder"] / f"phone{hertz}_t.txt")
    off_by = np.abs(np.diff(seen[:, 1]) - np.diff(seen[:, 0]) * 64)     # steps
    assert len(seen) > 200 and np.percentile(off_by, 75) < 0.03
    assert np.mean(seen[:, 1] % 1 == 0) < 0.05                          # there it would be held up by what the game has not told of yet
    # Out of the race the thread leaves the menus' pictures alone: it is the game that says when one of those is shown.
    assert re.findall(r" moves .* (\d+) \d+\n", runs[f"phone{hertz}"])[1] == "0"


def test_the_screen_does_not_change_the_race(runs):
    assert len({tuple(memory(runs, f"race{hz}")) for hz in SCREENS}) == 1


@pytest.mark.parametrize("way", [w for w in WAYS if w != "alone"])
@pytest.mark.parametrize("players", ["one", "two"])
def test_the_thread_does_not_change_the_race(runs, players, way):
    name = f"{players}_{way}"
    assert memory(runs, name) == memory(runs, f"{players}_alone")
    assert int(re.search(r" moves .* (\d+)\n", runs[name])[1]) > 300    # drawn by the thread
    where = [re.search(r"where: (.*)", runs[n])[1] for n in (name, f"{players}_alone")]
    assert where[0] == where[1]                                         # it has got out of the pause and the race


@pytest.mark.parametrize("name", LOOKS)
def test_a_moved_picture_is_like_the_next_one(runs, name):
    folder = runs["folder"]
    pairs = [(p, p.with_name(p.name.replace("o.png", "m.png"))) for p in folder.glob(f"look_{name}_*o.png")]
    assert len(pairs) >= 7
    for own, moved in pairs:
        a, b = (np.asarray(Image.open(p).convert("RGB")).astype(int) for p in (own, moved))
        assert np.abs(a - b).mean() < 6, own.name

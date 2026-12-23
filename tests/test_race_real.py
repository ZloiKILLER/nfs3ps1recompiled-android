"""The race with the real clock, on a phone that shows pictures slowly or not at all. It measures time: nothing else should run meanwhile."""
import re
from concurrent.futures import ThreadPoolExecutor

import pytest
from conftest import BUILD, ROOT, run
from test_race import GO, IMAGES, PAUSED, STEPS, menu

pytestmark = pytest.mark.skipif(not IMAGES, reason="no game image")
LOOK = ["clock", f"peek {STEPS}"]
START = [*menu(), f"until {GO} 1 4000", "hold cross", "wait 30", "real"]        # the way there with the fixed clock, it is faster
JOBS = {
    **{f"slow{ms}": [*START, f"slow {ms}", "wait 10", *LOOK, f"wait {4000 // max(17, ms)}", *LOOK] for ms in (0, 12, 20, 40, 100)},
    # the queue of transfers to the sound memory: how many wait, and the table of them
    **{f"sound{ms}": [*START, f"slow {ms}", *["wait 7", "peek 8012CE54", "peek 8012CE64 50"] * 60] for ms in (0, 10, 40)},
    "away": [*START, "wait 60", *LOOK, "away 3000", *LOOK, "wait 60", *LOOK],
    "away_paused": [*START[:-1], "release", "press start", "wait 60", "real", *LOOK, "away 1000", "wait 60", *LOOK, f"peek {PAUSED}"],
}


@pytest.fixture(scope="module")
def runs(tmp_path_factory):
    folder = tmp_path_factory.mktemp("real")

    def go(name):
        script = folder / f"{name}.txt"
        script.write_text("\n".join([*JOBS[name], "quit"]) + "\n")
        r = run(BUILD / "headless.exe", IMAGES[0], script, folder, "blind", cwd=ROOT, timeout=60)
        assert r.returncode == 0, name + r.stdout[-3000:]
        if name.startswith("sound"):
            return r.stdout
        clocks = [tuple(map(int, c)) for c in re.findall(r"clock (\d+) work (\d+) unseen (\d+)", r.stdout)]
        return clocks, [int(w, 16) for w in re.findall(r"\] 8\w{7}: (\w+)", r.stdout)]

    with ThreadPoolExecutor(len(JOBS)) as pool:
        return dict(zip(JOBS, pool.map(go, JOBS)))


@pytest.mark.parametrize("ms", [0, 12, 20, 40])
def test_speed_holds(runs, ms):
    clocks, steps = runs[f"slow{ms}"]
    seconds = (clocks[1][0] - clocks[0][0]) / 1000
    assert abs((steps[1] - steps[0]) / seconds - 64) < 4


def test_very_slow_pictures_do_not_stop_it(runs):
    _, steps = runs["slow100"]
    assert steps[1] - steps[0] > 60


def test_sleeps_between_pictures(runs):
    clocks, _ = runs["slow0"]
    assert clocks[1][1] - clocks[0][1] < 0.4 * (clocks[1][0] - clocks[0][0])


def test_time_stands_while_away(runs):
    clocks, steps = runs["away"]
    assert clocks[1][0] - clocks[0][0] >= 2900 and steps[1] - steps[0] <= 1
    seconds = (clocks[2][0] - clocks[1][0]) / 1000              # not by pictures: a busy computer shows fewer
    assert abs((steps[2] - steps[1]) / seconds - 64) < 6       # and it does not make up for the time away


def test_away_in_the_pause(runs):
    _, (before, after, paused) = runs["away_paused"]
    assert before == after and paused


@pytest.mark.parametrize("ms", [0, 10, 40])
def test_sound_queue_stays_right(runs, ms):
    """The game shuts out interrupts while it changes the queue. The end of a transfer in the middle of that would lose count of it."""
    peeks = [line.split(": ")[1].split() for line in runs[f"sound{ms}"].splitlines() if "] 8012CE" in line]
    counts, tables = [int(w[0], 16) & 0xFF for w in peeks[::2]], peeks[1::2]
    assert len(tables) == 60 and all(len(t) == 80 for t in tables)
    assert counts == [sum(int(w, 16) != 0 for w in t[::5]) for t in tables]


@pytest.mark.parametrize("ms", [0, 12])
def test_each_picture_is_shown(runs, ms):
    clocks, _ = runs[f"slow{ms}"]
    assert clocks[1][2] - clocks[0][2] <= 5

"""Drawing in a thread of its own (runtime/gpu_queue.h): the backend is told the same, in the same order, and the picture and the game are the same."""
import re
import subprocess
from concurrent.futures import ThreadPoolExecutor

import pytest
from conftest import BUILD, IMAGES, ROOT, run
from test_race import GO, menu, track
from test_two import START as TWO

pytestmark = pytest.mark.skipif(not IMAGES, reason="no game image")

PROGRAM = BUILD / "headless.exe"
SAY = ["calls", "hash"]
LOOKS = ["detail on", "far 4", "wide 0.6", "extras hlst", "exact on"]
RACE = [f"until {GO} 1 4000", "hold cross", "wait 200", "draw on", "wait 20", *SAY]
PAUSE = ["press start", "wait 60", *SAY, "shot paused", "press cross", "wait 60", *SAY]
QUIT = ["blind", "press start", "wait 60", *["press up", "wait 10", "press cross", "wait 60"] * 2, "wait 500", "draw on", "wait 30", *SAY, "shot results"]
JOBS = {
    "movie": ["movies on", "draw on", *["wait 100", *SAY] * 6],
    "race": [*menu(), *RACE, *PAUSE, *QUIT],
    "looks": [*LOOKS, "rate 120", *menu(setup=track(2)), *RACE, *PAUSE, *QUIT],
    "two": [*LOOKS, *TWO, "hold cross", "wait 100", "draw on", "wait 20", *SAY],
}
# with a number both threads stop now and then; "taken": the thread also ends and begins again in the middle of anything, as it does when the
# application leaves the screen
WAYS = {"plain": [], "thread": ["queue on"], "stops1": ["queue on 1"], "stops2": ["queue on 2"], "taken": ["queue on 3 taken"]}


@pytest.fixture(scope="module")
def runs(tmp_path_factory):
    base = tmp_path_factory.mktemp("queue")

    def go(which):
        job, way = which
        folder = base / f"{job}_{way}"
        folder.mkdir()
        lines = [JOBS[job][0], "look", *WAYS[way], *JOBS[job][1:]]
        script = folder / "script.txt"
        script.write_text("\n".join([*lines, "quit"]) + "\n")
        r = run(PROGRAM, IMAGES[0], script, folder, "blind", cwd=ROOT, timeout=250)
        assert r.returncode == 0, (which, r.stdout[-2000:] + r.stderr[-500:])
        return re.findall(r"\] ((?:calls|hash) .*)", r.stdout), {p.name: p.read_bytes() for p in folder.glob("*.png")}

    every = [(job, way) for job in JOBS for way in WAYS]
    with ThreadPoolExecutor(8) as pool:
        yield dict(zip(every, pool.map(go, every)))


@pytest.mark.parametrize("ms", [(8, 1), (0, 8)], ids=["waits", "never waits"])
def test_a_menu_is_not_taken_for_a_race(ms):
    """The thread still turns for the race's last picture when the menu's first one comes. (ms: of its turns, and of showing a picture.)"""
    out = subprocess.run([str(BUILD / "queue_run.exe"), *map(str, ms)], stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=30, check=True).stdout
    shown, of, race, taken, longest = map(int, re.findall(r"\d+", out))
    assert shown == of and race > 40 and taken == 0 and longest < 250, out


@pytest.mark.parametrize("way", [w for w in WAYS if w != "plain"])
@pytest.mark.parametrize("job", JOBS)
def test_the_same_is_drawn(runs, job, way):
    said, shots = runs[job, way]
    calls = [int(n) for n in said[-2].split()[1:11]]
    assert calls[6] > 20 and calls[4 if job == "movie" else 0] > 100, calls     # reads; uploads or triangles
    assert (said, shots) == runs[job, "plain"]
    assert len(shots) == (2 if job in ("race", "looks") else 0)

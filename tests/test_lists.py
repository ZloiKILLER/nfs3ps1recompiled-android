"""The lists of a race go to the backend straight from the game's memory (gpu_list() in runtime/gpu.cpp). That is held against the way word by word, list
by list: the program stops at the first one of which the backend is told something else."""
import re
from concurrent.futures import ThreadPoolExecutor

import pytest
from conftest import BUILD, FAST, IMAGES, ROOT, run
from test_look import NIGHT
from test_race import GO, QUIT, menu, track
from test_replay import DRIVEN, REPLAY, WATCH

pytestmark = pytest.mark.skipif(not IMAGES or bool(FAST), reason="no game image" if not IMAGES else "it asks for this itself")

ALL = ["exact on", "detail on", "far 4", "wide 0.6", "extras hlstm"]
GOES = [f"until {GO} 1 4000", "hold cross"]
RACE = "801083E0"           # the race's steps
JOBS = {
    "pursuit": [*ALL, *menu(1, track(3)), *GOES, "wait 700"],
    "two_cars": [*ALL, "fast 120", *menu(2, track(1)), *GOES, "wait 500"],
    "whole_pixels": ["exact off", "detail on", "extras hl", "far 2", "wide 0.7", "fast 60", *menu(0, track(5)), *GOES, "wait 700"],
    "plain": [*menu(2, track(1)), *GOES, "wait 700"],
    "night": [*ALL, *NIGHT[:NIGHT.index(f"until {GO} 1 4000") + 1], "wait 300"],
    "replay": ["wide 0.6", "extras hlstm", *DRIVEN, *WATCH, "wait 700", *["press square 2", "wait 60"] * 11, f"peek {REPLAY}"],
    # another track after the first: nothing that was remembered of its textures may be left
    "two_races": [*ALL, *menu(0, track(1)), *GOES, "wait 300", "release", *QUIT, "press cross", "wait 200", *["press start", "wait 100"] * 4, f"poke {GO} 0",
                  *track(4), "press cross", *GOES, "wait 500"],
}


@pytest.fixture(scope="module")
def runs(tmp_path_factory):
    folder = tmp_path_factory.mktemp("lists")

    def go(name):
        script = folder / f"{name}.txt"
        script.write_text("\n".join(["lists both", *JOBS[name], f"peek {RACE}", "lists straight", "quit"]) + "\n")
        return run(BUILD / "headless.exe", IMAGES[0], script, folder, "blind", cwd=ROOT, timeout=250)

    with ThreadPoolExecutor(4) as pool:
        yield dict(zip(JOBS, pool.map(go, JOBS)))


@pytest.mark.parametrize("name", JOBS)
def test_a_list_is_drawn_as_word_by_word(runs, name):
    r = runs[name]
    assert r.returncode == 0, r.stdout[-1000:] + r.stderr[-500:]
    assert int(re.findall(r"lists (\d+)\n", r.stdout)[-1]) > 1000
    assert int(re.findall(rf"\] 80\w{{6}}: (\w{{8}})", r.stdout)[-1], 16) > 200      # it is in a race
    if name == "replay":
        assert ": 00000002" in r.stdout

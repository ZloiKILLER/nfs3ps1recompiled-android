"""The game itself, run without a window: from the start through the menus, by presses of the pad. The game image is needed."""
from concurrent.futures import ThreadPoolExecutor

import pytest
from conftest import BUILD, EDITION, IMAGES, ROOT, run
from PIL import Image

pytestmark = pytest.mark.skipif(not IMAGES, reason="no game image")

# The screen's name stands at the top of the picture. Known by how much of its yellow is in each ten columns: a glint that runs over
# the letters now and then changes that a little.
TITLES = {
    "GAME SETUP": [0, 0, 0, 30, 79, 67, 90, 66, 72, 54, 72, 100, 85, 37, 108, 91, 107, 75, 51, 65, 51, 43, 58],
    "TRACK": [0, 0, 0, 0, 0, 0, 0, 0, 5, 10, 10, 10, 19, 25, 90, 70, 77, 88, 83, 91, 58, 66, 58],
    "COURSE": [0, 0, 0, 0, 0, 0, 0, 0, 5, 10, 10, 10, 79, 70, 88, 89, 79, 39, 62, 81, 78, 91, 69],        # the Japanese name of TRACK
    "RACE": [0, 0, 0, 0, 0, 0, 0, 0, 5, 10, 10, 10, 19, 20, 20, 20, 66, 88, 83, 91, 58, 66, 55],
    "OPTIONS": [0, 0, 0, 0, 0, 0, 0, 0, 5, 10, 64, 75, 77, 70, 60, 96, 62, 51, 66, 69, 51, 50, 53],
    "AUDIO": [0, 0, 0, 0, 0, 0, 0, 0, 5, 10, 10, 10, 19, 20, 20, 88, 110, 62, 38, 61, 64, 61, 61],
    "DISPLAY": [0, 0, 0, 0, 0, 0, 0, 0, 5, 10, 10, 54, 80, 84, 83, 112, 79, 51, 64, 38, 52, 91, 43],
    "CONTROLLERS": [0, 66, 49, 69, 68, 49, 52, 39, 81, 54, 72, 99, 76, 82, 81, 65, 61, 38, 47, 90, 69, 70, 85],
}
OPTIONS = ["down"] * 3 + ["cross"]
# The presses that lead to a screen. "": the game loads something, a press would be lost.
WAYS = {
    "track": (["start"], "COURSE" if EDITION == "japan" else "TRACK"),
    "track_and_back": (["start", "triangle"], "GAME SETUP"),
    "through_all": (["start"] * 4, "RACE"),
    "audio": (OPTIONS + ["cross"], "AUDIO"),
    "display": (OPTIONS + ["down", "cross"], "DISPLAY"),
    "controllers": (OPTIONS + ["down"] * 3 + ["cross"], "CONTROLLERS"),
    "credits_and_back": (OPTIONS + ["up", "cross", "", "triangle"], "OPTIONS"),
}


def title(picture):
    """The name of the screen, None if it is none of these."""
    strip = Image.open(picture).convert("RGB").crop((210, 18, 440, 38))
    yellow = [sum(r > 120 and g > 90 and b < 70 for x in range(at, at + 10) for r, g, b in [strip.getpixel((x, y)) for y in range(20)])
              for at in range(0, 230, 10)]
    near = [n for n, t in TITLES.items() if sum(abs(p - q) for p, q in zip(t, yellow)) < 40]
    return near[0] if len(near) == 1 else None


def go(folder, name, presses):
    script = folder / f"{name}.txt"
    lines = ["wait 220"] + [x for b in presses for x in ((f"press {b}", "wait 70") if b else ("wait 150",))] + ["wait 200", f"shot {name}", "hash"]
    script.write_text("\n".join(lines) + "\n")
    return run(BUILD / "headless.exe", IMAGES[0], script, folder, cwd=ROOT, timeout=100)


@pytest.fixture(scope="module")
def runs(tmp_path_factory):
    folder = tmp_path_factory.mktemp("menus")
    jobs = {n: w[0] for n, w in WAYS.items()} | {"again": WAYS["through_all"][0]}
    with ThreadPoolExecutor(8) as pool:
        return folder, dict(zip(jobs, pool.map(lambda n: go(folder, n, jobs[n]), jobs)))


@pytest.mark.parametrize("name", WAYS)
def test_gets_there(runs, name):
    folder, done = runs
    assert done[name].returncode == 0, done[name].stdout[-2000:]
    assert title(folder / f"{name}.png") == WAYS[name][1], f"another screen: {folder / (name + '.png')}"


def test_same_every_time(runs):
    """With the fixed clock two runs are the same to the last byte of the memories."""
    assert "hash" in runs[1]["again"].stdout
    assert runs[1]["again"].stdout == runs[1]["through_all"].stdout


def test_another_program_is_refused(tmp_path):
    (tmp_path / "s.txt").write_text("wait 5\nquit\n")
    (tmp_path / "no.chd").write_bytes(b"MComprHD" + bytes(200))
    r = run(BUILD / "headless.exe", tmp_path / "no.chd", tmp_path / "s.txt", tmp_path, cwd=ROOT, timeout=30)
    assert r.returncode not in (0, None) and r.stdout + r.stderr

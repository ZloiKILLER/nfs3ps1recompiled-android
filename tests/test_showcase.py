"""A car's showcase: what the disc has about it, and the slide show, whose pictures the console's MDEC chip unpacked. The game image is needed."""
import wave
from concurrent.futures import ThreadPoolExecutor

import numpy as np
import pytest
from conftest import BUILD, IMAGES, ROOT, run
from PIL import Image

import disc

pytestmark = pytest.mark.skipif(not IMAGES, reason="no game image")

OPEN = ["wait 220", *["press start", "wait 150"] * 2, *["press down", "wait 20"] * 5, "press cross", "wait 260"]
SLIDES = [*["press down", "wait 20"] * 3, "press cross"]


def leaf(way, *names):
    return [line for n in names for line in (f"press {way}", "wait 100", f"shot {n}")]


def slides_of(car):
    """A picture is 8 pieces of 4 sectors."""
    return len(disc.open_disc(IMAGES[0]).read(f"ZZ{car}.SHW")) // 2048 // 32


JOBS = {
    "vette": lambda: OPEN + ["shot open", *SLIDES, "sound slides", "wait 150", "shot s0", *leaf("right", *(f"s{i}" for i in range(1, slides_of("VETTE") + 2))),
                             *leaf("left", "again"), "sound off", "press triangle", "wait 200", "shot closed"],
    "queue": lambda: ["queue on 5", *OPEN, "shot open", *SLIDES, "wait 150", "shot s0", *leaf("right", "s1", "s2", "s3")],
    "next_car": lambda: OPEN + ["press right", "wait 260", *SLIDES, "wait 150", "shot s0", *leaf("right", "s1", "s2")],
}


@pytest.fixture(scope="module")
def runs(tmp_path_factory):
    top = tmp_path_factory.mktemp("showcase")

    def go(name):
        folder = top / name
        folder.mkdir()
        script = folder / "script.txt"
        script.write_text("\n".join([*JOBS[name](), "quit"]) + "\n")
        r = run(BUILD / "headless.exe", IMAGES[0], script, folder, cwd=ROOT, timeout=100)
        return folder, r

    with ThreadPoolExecutor(3) as pool:
        yield dict(zip(JOBS, pool.map(go, JOBS)))


def shots(runs, name, *which):
    folder, r = runs[name]
    assert r.returncode == 0, r.stdout[-1000:] + r.stderr[-300:]
    return [np.asarray(Image.open(folder / f"{n}.png").convert("RGB")).astype(int) for n in which]


def photo(p):
    """The part of a slide that nothing lies over."""
    return p[40:180]


def test_slides_come_round(runs):
    n = slides_of("VETTE")
    all_of_them = [photo(p) for p in shots(runs, "vette", *(f"s{i}" for i in range(n + 2)))]
    assert n == 13 and all_of_them[0].shape == (140, 512, 3)
    for i in range(1, n):
        assert np.abs(all_of_them[i] - all_of_them[i - 1]).mean() > 15 and all_of_them[i].std() > 25, i
    assert (all_of_them[n + 1] == all_of_them[1]).all()
    again, = shots(runs, "vette", "again")
    assert np.abs(photo(again)[60:] - all_of_them[0][60:]).mean() < 3        # above, two names take turns


def test_the_pieces_fit(runs):
    """Each slide is put together from pieces of 256x64: at their edges it changes no more than beside them."""
    pictures = [photo(p) for p in shots(runs, "vette", *(f"s{i}" for i in range(1, 13)))] + [photo(p) for p in shots(runs, "next_car", "s1", "s2")]
    across = np.mean([np.abs(np.diff(p, axis=1)).mean(axis=(0, 2)) for p in pictures], axis=0)
    assert across[255] < 1.5 * np.median(across[240:272])
    down = np.mean([np.abs(np.diff(p, axis=0)).mean(axis=(1, 2)) for p in pictures], axis=0)
    assert max(down[i] / np.median(down[max(i - 12, 0):i + 13]) for i in range(len(down))) < 2


def test_a_red_car(runs):
    s1, = shots(runs, "vette", "s1")            # its bonnet fills the middle
    r, g, b = np.median(s1[70:110, 200:400], axis=(0, 1))
    assert r > 100 and r > 2 * g and r > 2 * b


def test_back_to_the_showcase(runs):
    opened, closed = shots(runs, "vette", "open", "closed")
    assert np.abs(opened - closed)[60:, 200:].mean() < 3


def test_music_goes_on(runs):
    shots(runs, "vette", "s0")
    with wave.open(str(runs["vette"][0] / "slides.wav")) as f:
        sound = np.frombuffer(f.readframes(f.getnframes()), np.int16).astype(float)
    loud = [np.sqrt((part ** 2).mean()) for part in np.array_split(sound, len(sound) // 88200)]
    assert min(loud[1:]) > 300


def test_with_the_drawing_in_its_own_thread(runs):
    which = ("s1", "s2", "s3")
    for a, b in zip(shots(runs, "queue", *which), shots(runs, "vette", *which)):
        assert (photo(a) == photo(b)).all()


def test_the_next_car(runs):
    mine, other = shots(runs, "vette", "s1"), shots(runs, "next_car", "s1")
    assert np.abs(photo(mine[0]) - photo(other[0])).mean() > 15

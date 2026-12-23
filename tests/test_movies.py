"""The movies: the two decoders against their arithmetic written down again here, and the player within the game."""
import math
import re
import struct
import subprocess
import wave
from concurrent.futures import ThreadPoolExecutor

import numpy as np
import pytest
from conftest import BUILD, EDITION, IMAGES, ROOT, run
from PIL import Image



def decode(data, *what):
    return subprocess.run([str(BUILD / "movie_run.exe"), *map(str, what)], input=data, capture_output=True, timeout=30)


def test_sound():
    """Every filter and shift, from random bits: the last two of a side go on into the next group."""
    rng = np.random.default_rng(1)
    data = bytearray(rng.integers(0, 256, 2 * 2304, dtype=np.uint8).tobytes())
    want, last = [], [[0, 0], [0, 0]]
    for sector in range(2):
        for group in range(18):
            at = sector * 2304 + group * 128
            for unit in range(8):
                data[at + 4 + unit] = rng.integers(0, 4) << 4 | rng.integers(0, 13)
            units = []
            for unit in range(8):
                head, side, out = data[at + 4 + unit], last[unit & 1], []
                a, b = ((0, 0), (60, 0), (115, -52), (98, -55))[head >> 4]
                for i in range(28):
                    n = data[at + 16 + 4 * i + unit // 2] >> (4 if unit & 1 else 0) & 15
                    v = ((n - 16 if n > 7 else n) << 12 >> (head & 15)) + (side[0] * a + side[1] * b + 32 >> 6)
                    side[:] = max(-32768, min(32767, v)), side[0]
                    out.append(side[0])
                units.append(out)
            want += [v for pair in range(0, 8, 2) for both in zip(units[pair], units[pair + 1]) for v in both]
    got = np.frombuffer(decode(bytes(data), "sound").stdout, np.int16)
    assert len(got) == 2 * 2016 * 2 and (got == want).all()


ZIGZAG = sorted(range(64), key=lambda i: (i // 8 + i % 8, i // 8 if (i // 8 + i % 8) % 2 else i % 8))


def block(first, *pairs, scale=1):
    return [scale << 10 | first & 0x3FF, *(run << 10 | value & 0x3FF for run, value in pairs), 0xFE00]


def picture(blocks, w, h):
    r = decode(struct.pack(f"<{len(blocks)}H", *blocks), "picture", w, h)
    return r.returncode, np.frombuffer(r.stdout, np.uint8).reshape(h, w, 3).astype(int)


def test_picture_colours_and_order():
    """Even squares: down first, then to the right; and the colours of the standard."""
    squares = [(0, 0, 0), (0, 0, 200), (150, 0, 0), (0, 150, 100)]             # red, blue, brightness, each as the first value (8 times too large / 2)
    code, p = picture([v for red, blue, light in squares for v in block(red) + block(blue) + block(light) * 4], 32, 32)
    assert code == 0
    for (red, blue, light), (x, y) in zip(squares, ((0, 0), (0, 16), (16, 0), (16, 16))):
        red, blue, light = red / 4, blue / 4, light / 4 + 128
        want = [light + 1.402 * red, light - 0.3437 * blue - 0.7143 * red, light + 1.772 * blue]
        assert np.abs(p[y:y + 16, x:x + 16] - np.clip(want, 0, 255)).max() <= 1


def test_picture_waves():
    """One wave of each kind in the brightness, with its place in the zigzag and its scale."""
    table = [2, 16, 16, 19, 16, 19, 22, 22, 22, 22, 22, 22, 26, 24, 26, 27, 27, 27, 26, 26, 26, 26, 27, 27, 27, 29, 29, 29, 34, 34, 34, 29,
             29, 29, 27, 27, 29, 29, 32, 32, 34, 34, 37, 38, 37, 35, 35, 34, 35, 38, 38, 40, 40, 40, 48, 48, 46, 46, 56, 56, 58, 69, 69, 83]
    ks = [1, 2, 3, 5, 9, 14, 20, 27, 28, 35, 36, 44, 53, 61, 62, 63]
    blocks = [v for i in range(0, 16, 4) for v in block(0) * 2 + [x for k in ks[i:i + 4] for x in block(0, (k - 1, 20), scale=3)]]
    code, p = picture(blocks, 16, 64)
    assert code == 0
    for i, k in enumerate(ks):
        v, u = divmod(ZIGZAG[k], 8)
        size = 20 * table[k] * 3 / 8 * (math.sqrt(0.125) if u == 0 else 0.5) * (math.sqrt(0.125) if v == 0 else 0.5)
        want = [[128 + size * math.cos((2 * x + 1) * u * math.pi / 16) * math.cos((2 * y + 1) * v * math.pi / 16) for x in range(8)] for y in range(8)]
        y, x = i // 4 * 16 + i % 4 // 2 * 8, i % 2 * 8
        assert np.abs(p[y:y + 8, x:x + 8, 1] - np.clip(want, 0, 255)).max() <= 1, k


def test_picture_that_breaks_off():
    code, p = picture(block(0) * 6 + block(0)[:1], 32, 32)
    assert code == 3 and (p[:16, :16] == 128).all() and (p[16:, 16:] == 7).all()
    rng = np.random.default_rng(2)
    for _ in range(20):                         # anything: no crash
        assert decode(rng.integers(0, 256, 5000, dtype=np.uint8).tobytes(), "picture", 256, 240).returncode in (0, 3)


# ---- within the game
PLAY = ["movies on"]
JOBS = {
    "alone": PLAY + ["sound alone", "wait 200", "shot logo", "wait 700", "sound off"],
    # NLOGVA.XA is ended by START: the title is left out too. By another button: the title comes.
    "start": PLAY + ["wait 200", "press start", "wait 300", "shot start"],
    "cross": PLAY + ["wait 200", "press cross", "wait 200", "press cross", "wait 300", "shot cross"],
    # nobody touches the menu for half a minute: one of the three demos, and back
    "demo": ["blind on", "wait 220", *PLAY, "wait 2300", "draw on", "wait 30", "shot demo", "press cross", "wait 300", *["press start", "wait 100"] * 2, "shot track"],
}


@pytest.fixture(scope="module")
def runs(tmp_path_factory):
    folder = tmp_path_factory.mktemp("movies")

    def go(name):
        script = folder / f"{name}.txt"
        script.write_text("\n".join([*JOBS[name], "where", "quit"]) + "\n")
        return run(BUILD / "headless.exe", IMAGES[0], script, folder, cwd=ROOT, timeout=100)

    with ThreadPoolExecutor(4) as pool:
        yield dict(zip(JOBS, pool.map(go, JOBS))) | {"folder": folder}


def played(runs, name):
    r = runs[name]
    assert r.returncode == 0, r.stdout[-1000:] + r.stderr[-300:]
    return [tuple(map(int, m)) for m in re.findall(r"\[(\d+)\] movie (\d): (\d+) pictures", r.stdout)]


game = pytest.mark.skipif(not IMAGES, reason="no game image")


@game
def test_a_movie_to_its_end(runs):
    (when, number, pictures), = played(runs, "alone")
    assert number == 4 and pictures == 190 and (EDITION != "usa" or 760 < when - 52 < 790)            # 192 of them, 15 a second
    logo = np.asarray(Image.open(runs["folder"] / "logo.png").convert("RGB")).astype(int)
    assert logo.shape == (240, 256, 3) and logo[:60].max() < 60 and logo[110:130, 30:230].max() > 180          # ELECTRONIC ARTS
    with wave.open(str(runs["folder"] / "alone.wav")) as f:
        sound = np.frombuffer(f.readframes(f.getnframes()), np.int16).reshape(-1, 2).astype(float)
    loud = [np.sqrt((sound[i * 44100:(i + 1) * 44100] ** 2).mean()) for i in range(12)]
    assert max(loud) > 3000 and loud[0] < 100


@game
def test_buttons_end_a_movie(runs):
    assert [n for _, n, _ in played(runs, "start")] == [4]
    assert [n for _, n, _ in played(runs, "cross")] == [4, 0]
    menu = [np.asarray(Image.open(runs["folder"] / f"{n}.png").convert("RGB")).astype(int) for n in ("start", "cross")]
    assert np.abs(menu[0] - menu[1])[20:200, 100:].mean() < 4 and menu[0].shape[1] == 512 and menu[0].max() > 150


@game
def test_a_demo_when_nobody_plays(runs):
    demos = played(runs, "demo")
    assert len(demos) == 1 and demos[0][1] in (1, 2, 3) and demos[0][2] > 20
    assert Image.open(runs["folder"] / "demo.png").size == (256, 240) and Image.open(runs["folder"] / "track.png").size[0] == 512

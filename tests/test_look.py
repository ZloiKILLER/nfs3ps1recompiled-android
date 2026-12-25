"""What the launcher's switches change in a race: full detail, a greater distance, the wide picture (g_look), no trembling (gpu_exact), haze, soft shadows,
sharp instruments (gpu_extras). And that they change nothing else."""
import math
import re
import struct
from concurrent.futures import ThreadPoolExecutor

import numpy as np
import pytest
from conftest import BUILD, EDITION, ROOT, run
from PIL import Image
from test_race import CAR, GO, IMAGES, OVER, STEPS, TRACKS, at_random, by_itself, menu, track

pytestmark = pytest.mark.skipif(not IMAGES, reason="no game image")

ALL = ["detail on", "far 4", "wide 0.6", "extras hlst"]
FORMS = [f"peek {0x80127080 + 0x1C * i:X}" for i in range(8)]                   # how each car is drawn: 0 the finest form, 0xFFFFFFFF not at all
RACE = by_itself(setup=track(1))
START = RACE[:RACE.index(f"until {OVER} 1 40000")]                              # as far as the lap that the game drives
DRIVE = sum(([f"wait 180", *FORMS] for _ in range(6)), [f"peek {STEPS}", f"peek {CAR}98 3"])
SEEN = 0x80E30000           # the port's list of the blocks in the view: SEEN in runtime/native_world.cpp
MIRROR = "800FA07C"         # 1 with the driving mirror, as the Japanese edition begins
SKY_FAR = 1048576           # how the depths of the sky are told from the world's: runtime/gpu.h
VIEW = "800FD73C"           # where the camera of the last picture was


def twice(jobs):
    """The same for twice as many pictures a second."""
    return [f"wait {2 * int(j[5:])}" if j.startswith("wait ") else j for j in jobs]


SHOTS = ["wait 200", "draw on", "wait 8"]
NIGHT = by_itself(setup=["poke 800FA9CC 00000100", "poke 800FA9D0 00000000"])
ROADS = ["road both", "wait 6", "road ours", "wait 200"] * 3

JOBS = {
    **{f"track{n}": ALL + by_itself(setup=track(n)) for n in range(8)},
    **{f"random{n}": ALL + at_random(n) for n in (4, 5)},
    # switched while a race is on: nothing may be left hanging
    "switched": START + sum(([*ALL, "wait 90", "detail off", "far off", "wide 1", "wait 90"] for _ in range(4)), []) + ["where"],
    "plain": START + DRIVE + [f"peek {CAR}98 3"],
    "detail": ["detail on"] + START + DRIVE + [f"peek {CAR}98 3"],
    "far": ["far 2"] + START + DRIVE + [f"peek {CAR}98 3"],
    # with this one the race may begin a picture later, as more has to be loaded
    **{f"steps_{n}": [f"far {n}"] + START + ["wait 300"] + ["wait 1", f"peek {STEPS}", f"peek {CAR}98 3"] * 100 for n in ("off", "4")},
    "extras": ["extras hlst"] + START + DRIVE + [f"peek {CAR}98 3"],
    "steady": ["exact on"] + START + DRIVE + [f"peek {CAR}98 3"],
    **{f"way_{x}": [f"exact {x}"] + START + ["wait 400"] + ["wait 1", f"peek {VIEW} 3"] * 100 for x in ("off", "on")},
    "thirty": ["exact on", "rate 30"] + START + ["wait 400"] + ["wait 1", f"peek {VIEW} 3"] * 100,
    "fast": ["exact on", "rate 120"] + START + ["wait 800"] + ["wait 1", f"peek {VIEW} 3"] * 200,
    "fast_same": ["exact on", "rate 120"] + START + twice(DRIVE) + [f"peek {CAR}98 3"],
    **{f"screen_{h}": ["exact on", f"screen {h}"] + START + [f"wait {h * 5}"] + ["wait 1", f"peek {STEPS}", f"peek {CAR}98 3", f"peek {VIEW} 3"] * (h * 5) for h in (60, 90, 144, 165)},
    "fast_cut": ["rate 120"] + START + ["wait 600", "where"],
    "sky": ["exact on"] + START + ["wait 300", "draw on", "wait 4", "record sky", "wait 2", "stop"],
    # the ground near the camera, whole and in the parts the game splits it into
    **{f"road_{detail}_{split}": ["exact on", f"detail {detail}", f"split {split}"] + START + ["wait 260"]
       + sum((["draw on", "wait 4", f"shot road_{detail}_{split}_{i}", "blind", "wait 36"] for i in range(5)), []) for detail in ("off", "on") for split in ("off", "on")},
    **{f"reach_{n}{mirror}": [f"far {n}", "wide 0.6"] + (r := by_itself(setup=[*track(2), *([f"keep {MIRROR} 1", "keep 800F9B3C 1"] if mirror else [])]))[:r.index(f"until {OVER} 1 40000")]
       + ["wait 200", f"peek {SEEN:X} 768", "draw on", "wait 8", f"shot reach_{n}{mirror}"] for n in ("off", "2", "4") for mirror in ("", "1")},
    "narrow_picture": START + SHOTS + ["shot narrow_picture"],
    "wide_pause": ["wide 0.6", "racing x", *menu(), f"until {GO} 1 4000", "wait 100", "draw on", "wait 8", "shot racing", "racing x", "press start", "wait 60", "racing x",
                   "shot paused_1",
                   "wait 1", "shot paused_2", "wait 1", "shot paused_3", *["press up", "wait 10", "press cross", "wait 60"] * 2, "wait 200", "shot results"],
    # from behind the car, for its shadow
    **{f"extra_{x}{y}": [f"extras {x}", f"exact {y}"] + START + [f"press {'circle' if EDITION == 'japan' else 'triangle'}", *SHOTS, f"shot extra_{x}{y}"] for x in "0hl" for y in ("off", "on")},
    # the port's own drawing of the near road and the game's, the same calls by both: by night with headlights, and by day as far and wide as it goes
    "roads_night": ["exact on"] + NIGHT[:NIGHT.index(f"until {OVER} 1 40000")] + ROADS,
    "roads_wide": ["exact on", "detail on", "rate 120", "far 4", "wide 0.6"] + START + ROADS,
    "wide_picture": ["wide 0.6"] + START + SHOTS + ["shot wide_picture"],
}


@pytest.fixture(scope="module")
def runs(tmp_path_factory):
    folder = tmp_path_factory.mktemp("look")

    def go(name):
        script = folder / f"{name}.txt"
        script.write_text("\n".join([*JOBS[name], "quit"]) + "\n")
        return run(BUILD / "headless.exe", IMAGES[0], script, folder, "blind", cwd=ROOT, timeout=250)

    with ThreadPoolExecutor(8) as pool:
        yield dict(zip(JOBS, pool.map(go, JOBS))) | {"folder": folder}


def words(runs, name):
    r = runs[name]
    assert r.returncode == 0, r.stdout[-2000:] + r.stderr[-500:]
    return [[int(w, 16) for w in line.split(": ")[1].split()] for line in r.stdout.splitlines() if re.match(r"\[\d+\] 8.{7}: ", line)]


@pytest.mark.parametrize("n", range(8))
def test_to_the_finish_with_everything_on(runs, n):
    assert words(runs, f"track{n}") == [[0], [TRACKS[n]], [1]]


@pytest.mark.parametrize("name", ["random4", "random5", "switched", "fast_cut"])
def test_goes_on_whatever_is_pressed(runs, name):
    words(runs, name)


@pytest.mark.parametrize("name", ["detail", "far", "steady", "extras"])
def test_the_race_itself_is_the_same(runs, name):
    plain, other = words(runs, "plain"), words(runs, name)
    assert plain[:2] == other[:2] and plain[-1] == other[-1]
    assert plain[1] != plain[-1]                # it did drive


def test_the_race_is_the_same_four_times_as_far(runs):
    """Compared by the race's own steps."""
    way = [{step: place for (step,), place in zip(w[-200::2], w[-199::2])} for w in (words(runs, f"steps_{n}") for n in ("off", "4"))]
    both = way[0].keys() & way[1].keys()
    assert len(both) > 50 and all(way[0][s] == way[1][s] for s in both)


def test_cars_in_their_finest_form(runs):
    forms = lambda name: {w[0] for w in words(runs, name)[2:-1]}
    assert forms("plain") & {1, 2}
    assert forms("detail") <= {0, 0xFFFFFFFF, 0x63} and 0 in forms("detail")


def test_the_wide_picture_shows_more_at_the_sides(runs):
    """Its middle is the narrow one, squeezed. Compared below the instruments at the top and beside the map."""
    for name in ("narrow_picture", "wide_picture"):
        words(runs, name)
    narrow, wide = (Image.open(runs["folder"] / f"{n}.png").convert("RGB") for n in ("narrow_picture", "wide_picture"))
    w, h = narrow.size
    assert wide.size == (w, h) == (320, 256 if EDITION == "europe" else 240)
    left = round(w * 0.2)
    middle = np.asarray(narrow.resize((w - 2 * left, h), Image.BOX)).astype(int)[60:200, 10:-60]
    same = np.asarray(wide).astype(int)[60:200, left + 10:w - left - 60]
    stretched = np.asarray(narrow).astype(int)[60:200, left + 10:w - left - 60]
    smooth = lambda a: a[: a.shape[0] // 4 * 4, : a.shape[1] // 4 * 4].reshape(a.shape[0] // 4, 4, a.shape[1] // 4, 4, 3).mean((1, 3))
    apart = lambda a, b: np.abs(smooth(a) - smooth(b)).mean()
    assert apart(middle, same) < 8 and apart(middle, same) < apart(stretched, same) / 2


@pytest.mark.parametrize("mirror", ["", "1"])
@pytest.mark.parametrize("n, metres", [("2", 680), ("4", 1360)])
def test_all_blocks_within_reach_are_drawn(runs, n, metres, mirror):
    """The list goes from near to far; behind its end is what was left there before."""
    assert not any(words(runs, f"reach_off{mirror}")[-1])
    away = words(runs, f"reach_{n}{mirror}")[-1][1::3]
    away = away[:next((i for i in range(1, len(away)) if away[i] < away[i - 1]), len(away))]
    far = [math.sqrt(a * 64) / 16 for a in away]
    assert metres * 0.7 < far[-1] <= metres and len(far) > 10, far


@pytest.mark.parametrize("exact", ["off", "on"])
def test_haze_and_soft_shadows(runs, exact):
    """Haze is in the distance and not on the road before the camera; the shadow is softer near the car alone."""
    pictures = {}
    for x in "0hl":
        words(runs, f"extra_{x}{exact}")
        pictures[x] = np.asarray(Image.open(runs["folder"] / f"extra_{x}{exact}.png").convert("RGB")).astype(int)
    haze, shadow = (np.abs(pictures[x] - pictures["0"]).max(2) for x in "hl")
    assert (haze[60:120] > 8).mean() > 0.1 and (haze[len(haze) * 87 // 100:] > 8).mean() < 0.01
    assert (shadow > 8).sum() > 60 and (shadow[:120] > 8).sum() < 30


def test_the_road_before_the_car_does_not_jump(runs):
    """Drawn in parts it has to look as when it is whole. That can be told where all of it is before the camera, which is not so in each picture."""
    apart = {}
    for detail in ("off", "on"):
        for split in ("off", "on"):
            words(runs, f"road_{detail}_{split}")
        a, b = ([np.asarray(Image.open(runs["folder"] / f"road_{detail}_{split}_{i}.png").convert("RGB")).astype(int)[140:160, 60:240] for i in range(5)] for split in ("off", "on"))
        apart[detail] = [(np.abs(x - y).max(2) > 8).mean() for x, y in zip(a, b)]
    assert np.median(apart["on"]) < 0.02 and max(apart["off"]) > 0.1, apart


@pytest.mark.parametrize("name", ["roads_night", "roads_wide"])
def test_the_near_road_is_drawn_as_by_the_game(runs, name):
    words(runs, name)                   # it stops at the first difference in memory, in the GTE or in the registers
    assert sum(int(n) for n in re.findall(r"road (\d+)", runs[name].stdout)) > 200


def test_a_pause_is_wide_and_the_results_are_not(runs):
    """The pause's window is put into the picture by the game itself: it has to be as narrow there as all that is flat, in the middle."""
    words(runs, "wide_pause")
    assert re.findall(r"(\w+) is 0.60 wide", runs["wide_pause"].stdout) == ["racing", "paused_1", "paused_2", "paused_3"]
    # it is 163 of the PS1's pixels wide
    before, after = (np.asarray(Image.open(runs["folder"] / f"{n}.png").convert("RGB")).astype(int) for n in ("racing", "paused_2"))
    changed = np.flatnonzero(np.abs(before - after)[70:108].max(2).mean(0) > 40)
    assert abs((changed[0] + changed[-1]) / 2 - 160) < 6 and abs(changed[-1] - changed[0] - 163 * 0.6) < 8, (changed[0], changed[-1])


def test_the_camera_goes_evenly(runs):
    """The race has 64 steps a second and the screen 60 pictures: without help four times a second it goes twice as far as else."""
    uneven = {}
    for name in ("way_off", "way_on"):
        places = [[(w ^ 0x80000000) - 0x80000000 for w in place] for place in words(runs, name)[-100:]]
        ways = [math.dist(a, b) / 65536 for a, b in zip(places, places[1:])]
        assert min(ways) > 0.05
        uneven[name] = max(abs(a - b) / a for a, b in zip(ways, ways[1:]))
    assert uneven["way_off"] > 0.8 and uneven["way_on"] < 0.05, uneven


def test_the_horizon_is_a_ring_around_the_camera(runs):
    """The lower edge of the panorama: all its points are equally far from the camera, wherever on the screen."""
    words(runs, "sky")
    data, at, far = (runs["folder"] / "sky.gpu").read_bytes(), 4 + 96 + 1024 * 1024 + 16, []
    middle, place = 128 if EDITION == "europe" else 120, {}
    while at < len(data):
        count, = struct.unpack_from("<I", data, at)
        gp0 = struct.unpack_from(f"<{count}I", data, at + 4)
        at += 4 + 4 * count
        known, = struct.unpack_from("<I", data, at)
        exact = {i: (x, y, z / SKY_FAR) for i, x, y, z in struct.iter_unpack("<I3f4x", data[at + 4:at + 4 + 20 * known])}
        at += 4 + 20 * known
        place |= {w >> 24: w & 0x3FF for w in gp0[:6] if w >> 24 in (0xE3, 0xE4)} if gp0 and gp0[0] >> 24 >= 0xE1 else {}
        mirror = len(place) == 2 and place[0xE4] - place[0xE3] < 200
        if not mirror and count == 9 and gp0[0] >> 24 == 0x2C and exact.get(1, [0] * 3)[2] > 5000:
            far.append([math.hypot((x - 160) / 190, (y - middle) / 190, 1) * z for x, y, z in (exact[5], exact[7])])
    assert len(far) >= 4
    all_of_them = [d for pair in far for d in pair]
    assert max(all_of_them) - min(all_of_them) < (30 if EDITION == "europe" else 10), far     # its picture is a little higher than that


def test_half_as_many_pictures(runs):
    """30 a second instead of 60: the race goes as fast, and evenly."""
    words(runs, "thirty")
    places = [[(w ^ 0x80000000) - 0x80000000 for w in place] for place in words(runs, "thirty")[-100:]]
    new = [a for a, b in zip(places, places[1:]) if a != b]
    assert 48 <= len(new) <= 51
    ways = [math.dist(a, b) / 65536 for a, b in zip(new, new[1:])]
    assert max(abs(a - b) / a for a, b in zip(ways, ways[1:])) < 0.1, ways
    sixty = [[(w ^ 0x80000000) - 0x80000000 for w in place] for place in words(runs, "way_on")[-100:]]
    assert abs(math.dist(new[0], new[-1]) / math.dist(sixty[0], sixty[-1]) - 1) < 0.1


def test_twice_as_many_pictures(runs):
    """120 a second: each shows a new place, evenly, and the race goes as fast."""
    places = [[(w ^ 0x80000000) - 0x80000000 for w in place] for place in words(runs, "fast")[-200:]]
    ways = [math.dist(a, b) / 65536 for a, b in zip(places, places[1:])]
    assert min(ways) > 0 and max(abs(a - b) / a for a, b in zip(ways, ways[1:])) < 0.1, ways
    sixty = [[(w ^ 0x80000000) - 0x80000000 for w in place] for place in words(runs, "way_on")[-100:]]
    assert abs(math.dist(places[0], places[-1]) / math.dist(sixty[0], sixty[-1]) - 1) < 0.1


def test_the_race_is_the_same_at_120(runs):
    """After as much time each car is where it is at 60."""
    plain, fast = words(runs, "plain"), words(runs, "fast_same")
    assert plain[-3:] == fast[-3:]


# The clock of these runs goes by the program's steps, and the mirror of the Japanese race takes many: at 165 Hz not all pictures are ready in time.
@pytest.mark.parametrize("hertz", [90, 144] if EDITION == "japan" else [90, 144, 165])
def test_a_picture_for_each_refresh(runs, hertz):
    """Each shows a new place, evenly, and after each step of the race the car is where it is at 60."""
    def told(h):
        w = words(runs, f"screen_{h}")[-3 * 5 * h:]
        return {tuple(step): car for step, car in zip(w[::3], w[1::3])}, [[(x ^ 0x80000000) - 0x80000000 for x in place] for place in w[2::3]]

    (cars, places), (sixty, _) = told(hertz), told(60)
    ways = [math.dist(a, b) / 65536 for a, b in zip(places, places[1:])]
    assert min(ways) > 0 and max(abs(a - b) / a for a, b in zip(ways, ways[1:])) < 0.1
    both = cars.keys() & sixty.keys()
    assert len(both) > 250 and all(cars[step] == sixty[step] for step in both)


def test_the_buttons_layout_follows_the_race(runs):
    words(runs, "wide_pause")
    assert re.findall(r"racing (\d)", runs["wide_pause"].stdout) == ["0", "1", "0"]

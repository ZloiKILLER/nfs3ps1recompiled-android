"""The refresh each picture is given (runtime/pace.h) on a screen that is played: with even beats the pictures come evenly, wherever the beats fall."""
import subprocess

import pytest
from conftest import BUILD


def played(hertz=120, part=0.5, work=6, late=0, halves=2, drift=0, paced=1, places=5):
    out = subprocess.run([str(BUILD / "pace_run.exe"), *map(str, (hertz, part, work, late, halves, drift, paced, places))], stdin=subprocess.DEVNULL,
                         capture_output=True, text=True, timeout=30, check=True).stdout.splitlines()
    return [int(n) for n in out[0].split()], float(out[1])


PARTS = [i / 12 for i in range(12)]


@pytest.mark.parametrize("hertz,each", [(120, 2), (240, 4), (180, 3)])
def test_even(hertz, each):
    for part in PARTS:
        stays, wait = played(hertz, part)
        assert sum(n != each for n in stays[600:]) == 0, part
        assert wait < 30


def test_without_it_the_pictures_are_uneven():
    assert max(sum(n != 2 for n in played(part=part, paced=0)[0]) for part in PARTS) > 1000


def test_thirty():
    """One step in two minutes may be left, where the beat began at the very edge."""
    for part in PARTS:
        assert sum(n != 4 for n in played(part=part, halves=4)[0][300:]) <= 1


@pytest.mark.parametrize("places", [3, 4, 5])
@pytest.mark.parametrize("work", [3, 5, 7])
def test_a_hundred_and_twenty(places, work):
    """A picture for each refresh of the S20+, with a screen's queue that has room for few."""
    for part in PARTS:
        stays, wait = played(part=part, halves=1, drift=-3630, work=work, places=places)
        assert sum(n != 1 for n in stays[1200:]) <= len(stays) / 200, part
        assert wait < 35


def test_a_picture_drawn_too_long_moves_no_other():
    """One of 40 is 6 ms late. It may come a refresh later, but then the next one is on time again, and most need not even that."""
    for part in PARTS:
        stays, _ = played(part=part, late=40)
        assert sum(n != 2 for n in stays[600:]) <= 2 * len(stays) / 40
        assert set(stays[600:]) <= {1, 2, 3}


@pytest.mark.parametrize("drift", [-7000, -3630, -100, 100, 3630, 7000])
def test_a_screen_with_a_rate_of_its_own(drift):
    """The S20+ has 120.44 Hz, that is -3630: with a beat of just 60 Hz a picture would stay a refresh longer every 2.3 seconds."""
    for part in PARTS:
        assert sum(n != 2 for n in played(part=part, drift=drift)[0][600:]) == 0, part


def test_the_s20():
    """Its rate, 14 ms of drawing by the graphics chip, now and then a picture that takes longer."""
    for part in PARTS:
        stays, wait = played(part=part, drift=-3630, work=14, late=100)
        assert sum(n != 2 for n in stays[1200:]) <= 2 * len(stays) / 100        # one that comes late is two odd steps
        assert wait < 35


def test_hard_work():
    """Pictures that take 14 ms more get one refresh more, and are even then."""
    for part in PARTS:
        stays, _ = played(part=part, work=14)
        assert sum(n != 2 for n in stays[1200:]) == 0


def turns(stays):
    """How many different ways there are for five in a row: two and three refreshes by the same turns, or one now and then."""
    return len(set(zip(stays, stays[1:], stays[2:], stays[3:], stays[4:])))


@pytest.mark.parametrize("hertz,ways", [(75, 4), (90, 2), (144, 5), (165, 4)])
def test_sixty_where_it_does_not_fit(hertz, ways):
    """60 pictures a second on such a screen cannot be even, but they always take the same turns."""
    for part in PARTS[::3]:
        stays, wait = played(hertz, part, drift=-3000, late=40, work=5)
        assert turns(stays[1200:]) == ways and wait < 30, part
    assert turns(played(hertz, drift=-3000, late=40, work=5, paced=0)[0][1200:]) > ways


@pytest.mark.parametrize("hertz", [72, 90, 144, 165, 240])
def test_a_picture_for_each_refresh(hertz):
    for part in PARTS[::3]:
        stays, wait = played(hertz, part, drift=-3000, work=5 if hertz < 200 else 3, halves=0, places=4)
        assert set(stays[1200:]) == {1} and wait < 35, part
    assert set(played(hertz, drift=-3000, work=5, halves=0, places=4, paced=0)[0][1200:]) != {1}


def test_sixty_hertz():
    """There only the length of the beat is changed: the pictures are to come as soon as before."""
    for part in PARTS[::3]:
        (stays, wait), (before, waited) = [played(60, part, drift=-3000, paced=paced) for paced in (1, 0)]
        assert set(stays[1200:]) == {1} != set(before[1200:]) and wait < waited + 9


def kept(hertz, *parts):
    out = subprocess.run([str(BUILD / "pace_run.exe"), "keep", *map(str, (hertz, *parts))], stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=30, check=True)
    return [int(n) for n in out.stdout.split()]


def test_a_phone_that_keeps_up_shows_all():
    assert set(kept(144, 300, 6)) == set(kept(120, 300, 7.5)) == set(kept(90, 300, 10)) == {1}


@pytest.mark.parametrize("hertz,ms,every", [(144, 9, 2), (144, 16, 3), (120, 10, 2), (90, 14, 2), (165, 7, 2)])
def test_a_phone_that_does_not_is_even_at_a_lower_rate(hertz, ms, every):
    """It tries the faster one now and then, but ever less often."""
    seconds = kept(hertz, 1200, ms)
    assert sum(n != every for n in seconds[10:]) < 40
    assert set(seconds[-200:]) <= {every, every - 1}


def test_not_below_forty():
    assert max(kept(60, 200, 30)) == 1 and max(kept(90, 200, 40)) == 2 and max(kept(144, 200, 60)) == 3


def test_it_comes_back():
    """A hot minute, and then there is time again."""
    seconds = kept(120, 60, 6, 60, 11, 300, 6)
    assert set(seconds[:58]) == {1} and seconds[100] == 2 and set(seconds[-120:]) == {1}


def again(hertz, every=1, work=3, late=0, drift=-3000, places=4, told=1, waits=1):
    """How many refreshes each picture that is drawn for its refresh stayed."""
    out = subprocess.run([str(BUILD / "pace_run.exe"), "again", *map(str, (hertz, every, work, late, drift, places, told, waits))], stdin=subprocess.DEVNULL,
                         capture_output=True, text=True, timeout=30, check=True)
    return [int(n) for n in out.stdout.splitlines()[0].split()]


@pytest.mark.parametrize("waits", [0, 1])
@pytest.mark.parametrize("late", [0, -1])
@pytest.mark.parametrize("hertz,places", [(60, 4), (90, 4), (90, 5), (120, 4), (120, 5), (144, 4), (144, 5), (165, 4), (165, 5)])
def test_a_short_queue_does_not_halve_the_rate(hertz, places, late, waits):
    """Three buffers, or four. Five long pictures in a row, or the rate alone, made the lead longer than such a queue holds: then every second refresh had no
    picture of its own till the end of the race, though the phone had time for all."""
    stays = again(hertz, late=late, places=places, waits=waits)
    assert sum(n != 1 for n in stays[-3000:]) == 0


@pytest.mark.parametrize("hertz,places", [(120, 5), (144, 5), (165, 5)])
def test_a_long_one_now_and_then_stays_alone(hertz, places):
    stays = again(hertz, late=300, places=places)
    assert sum(n != 1 for n in stays[-3000:]) <= 3000 / 300 * 2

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


@pytest.mark.parametrize("hertz", [60, 90, 144])
def test_other_screens_are_left_alone(hertz):
    assert played(hertz, paced=1) == played(hertz, paced=0)

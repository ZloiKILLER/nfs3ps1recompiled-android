"""What of the sound waits for the phone (runtime/sound_queue.h), with a phone that is played: a moment's standstill must not leave the sound late."""
import subprocess

import pytest
from conftest import BUILD


def played(seconds, stall=0, every=0):
    """What waited in each half second in ms, the ms of silence, the greatest jump between two samples."""
    out = subprocess.run([str(BUILD / "sound_run.exe"), str(seconds), str(stall), str(every)], stdin=subprocess.DEVNULL, capture_output=True, text=True, check=True).stdout
    waits, end = out.strip().splitlines()
    return [int(w) for w in waits.split()], *map(int, end.split())


def test_even():
    waits, silent, jump = played(60)
    assert all(50 <= w <= 72 for w in waits) and not silent
    assert jump <= 50               # the wave itself


@pytest.mark.parametrize("stall", [60, 120, 170, 200, 250, 400])
def test_a_standstill_does_not_leave_it_late(stall):
    waits, _, jump = played(12, stall)
    assert max(waits[11:]) <= 80    # three seconds after it
    assert jump <= 60               # what is left out makes no click


@pytest.mark.parametrize("stall, every", [(100, 1000), (40, 300), (150, 1500)])
def test_what_is_needed_stays(stall, every):
    assert played(10, stall, every)[1] <= stall     # no more than the first of them is heard as a gap

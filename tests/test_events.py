"""The core of the events, with the fixed clock and with the real one."""
import pytest
from conftest import BUILD, run


@pytest.mark.parametrize("clock", ["fixed", "real"])
def test_events(clock):
    r = run(BUILD / "events_run.exe", clock, timeout=30)
    assert r.returncode == 0 and "\n0 failures" in r.stdout, r.stdout + r.stderr


def test_sound_chip():
    r = run(BUILD / "spu_run.exe", timeout=30)
    assert r.returncode == 0 and "\n0 failures" in r.stdout, r.stdout + r.stderr

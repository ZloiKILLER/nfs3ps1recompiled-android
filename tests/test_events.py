"""The core of the events, with the fixed clock and with the real one."""
from concurrent.futures import ThreadPoolExecutor
import pytest
from conftest import BUILD, run


@pytest.mark.parametrize("clock", ["fixed", "real"])
def test_events(clock):
    r = run(BUILD / "events_run.exe", clock, timeout=30)
    assert r.returncode == 0 and "\n0 failures" in r.stdout, r.stdout + r.stderr


def test_sound_chip():
    r = run(BUILD / "spu_run.exe", timeout=30)
    assert r.returncode == 0 and "\n0 failures" in r.stdout, r.stdout + r.stderr


def test_sound_voice_by_voice():
    """The chip told anything at any moment: each voice played through many samples at once gives what going sample by sample gives."""
    def both(seed):
        return [run(BUILD / "spu_run.exe", "random", seed, 400, way, timeout=60).stdout for way in ("voices", "samples")]

    with ThreadPoolExecutor(8) as pool:
        for a, b in pool.map(both, [*range(48), *range(1000, 1048)]):
            assert a == b and " heard " in a

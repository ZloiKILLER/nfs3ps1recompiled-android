"""game.log (runtime/journal.h): all of it in the debug mode, else only what a run that went wrong had to say."""
import subprocess

import pytest
from conftest import BUILD


def written(tmp_path, debug, lines, end, before=None):
    file = tmp_path / "game.log"
    if before is not None:
        file.write_text(before)
    subprocess.run([str(BUILD / "journal_run.exe"), str(file), str(debug), str(lines), end], stdin=subprocess.DEVNULL, capture_output=True, timeout=30, check=True)
    return file.read_text().splitlines() if file.exists() else None


def test_quiet_run_leaves_the_file_alone(tmp_path):
    assert written(tmp_path, 0, 50, "quiet") is None
    assert written(tmp_path, 0, 50, "quiet", "the last trouble\n") == ["the last trouble"]


def test_trouble_is_told_with_what_came_before(tmp_path):
    lines = written(tmp_path, 0, 50, "keep", "old\n")
    assert lines[1:] == [f"line {i}" for i in range(50)] + ["after"]


def test_of_a_long_run_the_last_lines_are_kept(tmp_path):
    lines = written(tmp_path, 0, 100000, "keep")
    assert lines[-1] == "after" and len(lines) > 1000
    first = int(lines[0].split()[1])
    assert lines[:-1] == [f"line {i}" for i in range(first, 100000)]


@pytest.mark.parametrize("end", ["quiet", "keep"])
def test_debug_mode_writes_all(tmp_path, end):
    lines = written(tmp_path, 1, 5000, end)
    assert lines[1:] == [f"line {i}" for i in range(5000)] + ["after"] * (end == "keep")

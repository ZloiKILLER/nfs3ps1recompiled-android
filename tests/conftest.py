"""What the checks share. EDITION=europe or japan in the environment: the checks that play the game do so with that edition's program and
image. They are written with the addresses of the American one; run() puts the others in their place."""
import functools
import os
import pathlib
import re
import subprocess
import sys

TESTS = pathlib.Path(__file__).resolve().parent
ROOT = TESTS.parent
BUILD = ROOT / "build" / "host"
sys.path[:0] = [str(TESTS), str(ROOT / "tools" / "recomp")]

EDITION = os.environ.get("EDITION", "usa")
# work/images: what has been taken out of an archive
IMAGES = sorted(p for d in (ROOT, ROOT / "work" / "images") if d.exists() for p in d.iterdir()
                if p.suffix.lower() in (".chd", ".bin") and EDITION in p.name.lower())
# to where the American edition is right after its start
BEFORE = {"europe": ["wait 520", "press cross", "wait 500"],            # the choice of the language
          "japan": ["wait 180", "press left", "wait 40"]}               # there a race with the police is the first choice


# in the menus of the Japanese one the circle agrees, the cross goes back and the triangle helps
BUTTONS = {"cross": "circle", "triangle": "cross", "circle": "triangle"} if EDITION == "japan" else {}


@functools.cache
def places():
    from editions import Places
    p = Places(EDITION)
    return p, {b: a for a, b in p.beside.code.items()}


def of_edition(text):
    """A script with the edition's addresses."""
    p, _back = places()
    text = re.sub(r"\bpress (\w+)", lambda m: f"press {BUTTONS.get(m[1], m[1])}", text)
    return re.sub(r"\b80[01][0-9A-Fa-f]{5}\b", lambda m: f"{p.at(int(m[0], 16)):08X}", text)


def american(text):
    """The names of functions as in the American edition."""
    _p, back = places()
    return re.sub(r"\bF_(80[01][0-9A-F]{5})\b", lambda m: f"F_{back.get(int(m[1], 16), 0):08X}", text)


FAST = os.environ.get("FAST")          # a screen of so many hertz, on which the pictures of a race are shown several times


def run(*args, cwd=None, timeout=300):
    """Runs a program and gives back what it did. All three streams are set: under pytest the process has none a child could take over."""
    args = [str(a) for a in args]
    if FAST and pathlib.Path(args[0]).stem == "headless":
        script = pathlib.Path(args[2])
        args[2] = str(script.with_suffix(".fast"))
        pathlib.Path(args[2]).write_text(f"fast {FAST}\n" + script.read_text())
    game = EDITION != "usa" and pathlib.Path(args[0]).stem == "headless"
    if game:
        args[0] = str(BUILD / f"headless_{EDITION}")
        script = pathlib.Path(args[2])
        args[2] = str(script.with_suffix(f".{EDITION}"))
        text, before, plug = script.read_text(), BEFORE[EDITION], "pad 2\nplug\npad 1\nwait 300\n"
        if EDITION == "japan" and text.startswith("movies on"):
            before = []                                 # they come at once
        elif EDITION == "japan" and plug in text:       # with a second pad the menu begins one line higher
            text, before = text.replace(plug, plug + "press down\nwait 30\npress left\nwait 40\npress up\nwait 30\n"), []
        pathlib.Path(args[2]).write_text("".join(x + "\n" for x in before) + of_edition(text))
    r = subprocess.run(args, cwd=cwd, timeout=timeout, stdin=subprocess.DEVNULL, capture_output=True, text=True)
    if game:
        r.stdout = american(r.stdout)
    return r


def run_ok(*args, **options):
    r = run(*args, **options)
    assert r.returncode == 0, (r.stdout + r.stderr)[-3000:]
    return r

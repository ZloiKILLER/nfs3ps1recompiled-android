"""python build.py gen | host | compare | apk | test : make the C++ of the game, build it for this PC's checks,
build the phone's check of its drawing, build the application, run the checks."""
import os
import pathlib
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

ROOT = pathlib.Path(__file__).resolve().parent
SDK = pathlib.Path(os.environ.get("ANDROID_HOME", "D:/Android_SDK"))
NDK = SDK / "ndk" / "28.2.13676358"
LLVM = pathlib.Path("C:/Program Files/LLVM/bin")


def run(*args):
    print("+", *args, flush=True)
    subprocess.run([str(a) for a in args], check=True, cwd=ROOT)


def gen():
    editions = [n for n in ("usa", "europe", "japan") if (ROOT / "work" / "editions" / n / "FRONT.BIN").exists()]       # by tools/recomp/extract.py
    with ThreadPoolExecutor() as pool:
        list(pool.map(lambda n: run(sys.executable, "tools/recomp/gen.py", n), editions))


def build(name, *options, target="all"):
    out = ROOT / "build" / name
    if not (out / "build.ninja").exists():
        run("cmake", "-S", ROOT, "-B", out, "-G", "Ninja", *options)
    run("cmake", "--build", out, "--target", target)


def host():
    build("host", "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_CXX_FLAGS_RELEASE=-O1", f"-DCMAKE_CXX_COMPILER={(LLVM / 'clang++.exe').as_posix()}",
          f"-DCMAKE_C_COMPILER={(LLVM / 'clang.exe').as_posix()}",
          f"-DCMAKE_RC_COMPILER={(LLVM / 'llvm-rc.exe').as_posix()}", "-DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY")


def compare():
    build("arm64", "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_CXX_FLAGS_RELEASE=-O2", "-DANDROID_ABI=arm64-v8a", "-DANDROID_PLATFORM=android-23",
          f"-DCMAKE_TOOLCHAIN_FILE={(NDK / 'build/cmake/android.toolchain.cmake').as_posix()}", target="gpu_compare")


def apk():
    """build/nfs3ps1.apk, signed with this PC's debug key."""
    android = ROOT / "android"
    subprocess.run([str(android / "gradlew.bat"), "--offline", "-q", "assembleRelease"], check=True, cwd=android)
    tools = max((SDK / "build-tools").iterdir(), key=lambda p: [int(n) for n in p.name.split("-")[0].split(".")])
    out = ROOT / "build" / "nfs3ps1.apk"
    run(tools / "zipalign.exe", "-f", "-p", "4", android / "app/build/outputs/apk/release/app-release-unsigned.apk", out)
    run(tools / "apksigner.bat", "sign", "--ks", pathlib.Path.home() / ".android" / "debug.keystore", "--ks-pass", "pass:android", out)


def test():
    run(sys.executable, "tests/synth.py", "work/synth")
    host()
    run(sys.executable, "-m", "pytest", "-q", "-p", "no:cacheprovider", "tests/test_events.py", "tests/test_race_real.py")     # measure time: on their own
    parts = (["tests/test_race.py"], ["tests/test_look.py"], ["tests/test_translation.py", "-k", "test_game"], ["tests/test_translation.py", "-k", "not test_game"],
             ["tests/test_gte_ref.py"], ["tests/test_cards.py"], ["tests/test_movies.py"], ["tests/test_two.py"], ["tests/test_menus.py"], ["tests/test_disc_cpp.py"], ["tests/test_gpu.py"],
             ["tests/test_queue.py"], ["tests/test_showcase.py"], ["tests/test_replay.py"], ["tests/test_fast.py"], ["tests/test_lists.py"],
             ["tests/test_disc.py", "tests/test_discover.py", "tests/test_gte.py", "tests/test_launcher.py", "tests/test_pace.py", "tests/test_journal.py", "tests/test_sound.py"])

    # the checks that play the game, with each other edition there is
    of_editions = [[f"tests/test_{t}.py", e] for e in ("europe", "japan") if (ROOT / "build" / "host" / f"headless_{e}.exe").exists()
                   for t in ("race", "look", "two", "cards", "movies", "menus", "queue", "showcase", "replay")]

    def check(files):
        edition = files[-1] if files[-1] in ("europe", "japan") else "usa"
        files = [f for f in files if f != edition]
        return subprocess.run([sys.executable, "-m", "pytest", "-q", "-p", "no:cacheprovider", *files], cwd=ROOT, stdin=subprocess.DEVNULL,
                              env={**os.environ, "EDITION": edition}).returncode

    with ThreadPoolExecutor(4) as pool:         # all at once would take more memory than there may be
        codes = list(pool.map(check, [*parts, *of_editions]))
    if any(codes):
        sys.exit("build: a check failed")


if __name__ == "__main__":
    steps = {"gen": gen, "host": host, "compare": compare, "apk": apk, "test": test}
    if len(sys.argv) < 2 or any(a not in steps for a in sys.argv[1:]):
        sys.exit(__doc__)
    for a in sys.argv[1:]:
        steps[a]()

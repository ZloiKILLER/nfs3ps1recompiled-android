"""The launcher's parts that need no phone: what is taken for an image, memory card files, which gamepad is whose; and its words."""
import os
import pathlib
import re
import subprocess
import xml.dom.minidom

ROOT = pathlib.Path(__file__).resolve().parent.parent
APP = ROOT / "android/app/src/main"
JAVA = pathlib.Path(os.environ["JAVA_HOME"]) / "bin"
SDK = pathlib.Path(os.environ.get("ANDROID_HOME", "D:/Android_SDK"))


def test_launcher(tmp_path):
    jar = max((SDK / "platforms").glob("android-*/android.jar"))
    code = [APP / "java/dev/nfs3ps1/port" / f"{name}.java" for name in ("ImageSource", "MemoryCard", "GamepadSlots", "GameImage", "GamePreferences", "Device", "ScreenRate", "XiaomiScreen", "Language", "AppUpdater", "UpdateInstallReceiver")]
    names = sorted(set(re.findall(r"R\.(\w+)\.(\w+)", "".join(p.read_text(encoding="utf-8") for p in code))) - {("string", "ok")})
    kinds = "".join(f"static final class {kind} {{ static final int {', '.join(f'{n} = 0' for k, n in names if k == kind)}; }} " for kind in sorted({k for k, _ in names}))
    (tmp_path / "R.java").write_text(f"package dev.nfs3ps1.port; final class R {{ {kinds}}}", encoding="utf-8")       # what the Android build makes
    code.append(tmp_path / "R.java")
    made = subprocess.run([JAVA / "javac", "-encoding", "UTF-8", "-cp", jar, "-d", tmp_path, *code, ROOT / "tests/java/LauncherTest.java"], stdin=subprocess.DEVNULL, capture_output=True, text=True, encoding="utf-8", errors="replace")
    assert made.returncode == 0, made.stderr
    run = subprocess.run([JAVA / "java", f"-Droots={APP / 'res/raw/github_roots.pem'}", "-cp", f"{tmp_path}{os.pathsep}{jar}", "dev.nfs3ps1.port.LauncherTest"], stdin=subprocess.DEVNULL, capture_output=True, text=True, encoding="utf-8", errors="replace")
    assert run.returncode == 0, run.stdout + run.stderr


def test_arguments():
    """The game knows every option that the application starts it with, and is given every one it knows."""
    port = APP / "java/dev/nfs3ps1/port"
    java = "".join((port / name).read_text(encoding="utf-8") for name in ("GamePreferences.java", "GameActivity.java"))
    native = (ROOT / "runtime/android_main.cpp").read_text(encoding="utf-8")
    given = set(re.findall(r'"(--[\w-]+)"', java)) - {"--pad"} | {"--pad1", "--pad2"}
    assert given == set(re.findall(r'option == "(--[\w-]+)"', native))


def words(folder):
    text = (APP / "res" / folder / "strings.xml").read_text(encoding="utf-8")
    xml.dom.minidom.parseString(text.encode())
    return dict(re.findall(r'<string name="(\w+)"(?: translatable="false")?>(.*?)</string>', text, re.S))


def languages():
    """Those the launcher's list has, without English; each has its folder and there is no other."""
    java = (APP / "java/dev/nfs3ps1/port/Language.java").read_text(encoding="utf-8")
    tags, names = (re.findall(r'"([^"]+)"', re.search(rf"> {what} = .*?\((?:Arrays\.asList\()?(.*?)\)\);", java, re.S)[1]) for what in ("ALL", "NAMES"))
    assert tags[0] == "en" and len(tags) == len(names) == len(set(tags))
    assert {p.parent.name for p in (APP / "res").glob("values-*/strings.xml")} == {f"values-{tag}" for tag in tags[1:]}
    return tags[1:]


def places(text):
    return sorted(re.findall(r"%\d\$\w|%%", text))


def test_words():
    """Every text is there in all the languages, with the same places for what is put in, and is used."""
    english = words("values")
    for language in languages():
        texts = words(f"values-{language}")
        assert list(texts) == [name for name in english if name not in ("app_name", "developer_email")], language
        for name, text in texts.items():
            assert places(text) == places(english[name]), (language, name)
            assert text.strip() and not re.search(r"(?<!\\)['\"]", re.sub(r"<[^>]*>", "", text)), (language, name)     # Android drops a bare one
    code = "".join(p.read_text(encoding="utf-8") for p in (APP / "java/dev").rglob("*") if p.is_file()) + (APP / "AndroidManifest.xml").read_text(encoding="utf-8")
    assert not [name for name in english if not re.search(rf"R\.string\.{name}\b|@string/{name}\b", code)]


def test_words_name_what_is_there():
    """What a text calls by name is what the launcher's own buttons and settings are called."""
    between = "[\"“”„«»‹›’‘\\s]*"
    for folder in ["values"] + [f"values-{language}" for language in languages()]:
        texts = words(folder)
        names = {t for n, t in texts.items() if not n.startswith("help_")}
        for name, text in texts.items():
            if name.startswith("help_") and name != "help_trouble":        # there it is headings
                assert not set(re.findall("<b>(.*?)</b>", text)) - names, (folder, name)
        for name in ("stopped", "start_no_graphics", "debug_file"):
            assert re.search(re.escape(texts["data_settings"]) + between + "→" + between + re.escape(texts["logs_title"]), texts[name]), (folder, name)
        assert texts["steady"] in texts["detail_note"], folder


def test_words_of_the_native_side():
    """runtime/texts.h, Texts.java and the resources have the same texts in the same order."""
    native = re.findall(r'^    T\((\w+), "(.*)"\)', (ROOT / "runtime/texts.h").read_text(encoding="utf-8"), re.M)
    java = (APP / "java/dev/nfs3ps1/port/Texts.java").read_text(encoding="utf-8")
    assert re.findall(r"R\.string\.(\w+)", java) == [name for name, _ in native] and len(native) > 20
    english = words("values")
    for name, text in native:
        assert text == english[name].replace("\\'", "'"), name

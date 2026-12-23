"""Takes the two files with the game's code out of disc images: python tools/recomp/extract.py <image>..."""
import hashlib
import sys

from disc import open_disc
from editions import EDITIONS, folder


def main(image):
    disc = open_disc(image)
    files = {p.split("/")[-1]: p for p in disc.files()}
    name = next((n for n, (exe, *_sums) in EDITIONS.items() if exe in files), None)
    if not name:
        sys.exit(f"extract: {image} is none of the editions " + ", ".join(e[0] for e in EDITIONS.values()))
    exe, *sums = EDITIONS[name]
    folder(name).mkdir(parents=True, exist_ok=True)
    for file, wanted in zip((exe, "FRONT.BIN"), sums):
        data = disc.read(files[file])
        got = hashlib.sha256(data).hexdigest()
        if got != wanted:
            sys.exit(f"extract: {file} is not the one of the {name} edition (sha256 {got})")
        (folder(name) / file).write_bytes(data)
        print(f"{name}: {files[file]}, {len(data)} bytes, {got} ok")


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    for path in sys.argv[1:]:
        main(path)

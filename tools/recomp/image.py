"""The game's memory as it is when both code files are loaded."""
import struct

from editions import Places


class Image:
    """segments: [(address, bytes)], a later one lies over an earlier one; code: [(first, end)] address ranges that hold code."""

    def __init__(self, segments, code, entries):
        self.segments = [(a, bytes(b) + b"\0" * (-len(b) % 4)) for a, b in segments]
        self.code, self.entries = code, entries
        self.words = {}
        for base, blob in self.segments:
            for i, w in enumerate(struct.unpack(f"<{len(blob) // 4}I", blob)):
                self.words[base + i * 4] = w

    def word(self, a):
        return self.words[a]

    def in_code(self, a):
        return a & 3 == 0 and any(lo <= a < hi for lo, hi in self.code)


def load_game(name="usa"):
    places = Places(name)
    # an empty function at the start of the program, just below the overlay, is one the menus call
    im = Image([(a, blob) for a, blob, _gp in places.parts], [(0x80010000, 0x80010008), *sorted(places.code)], [places.pc])
    im.places = places
    return im

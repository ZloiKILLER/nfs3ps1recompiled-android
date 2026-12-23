"""Reading a PS1 disc image: CHD v5 (CD codecs without FLAC) or a raw 2352-byte BIN."""
import lzma
import struct
import sys
import zlib

FRAME = 2352            # raw sector
CHD_FRAME = 2352 + 96   # raw sector plus subcode


class _Bits:
    def __init__(self, data):
        self.data, self.pos = data, 0

    def read(self, n):
        if n == 0:
            return 0
        first, last = self.pos >> 3, (self.pos + n + 7) >> 3
        x = int.from_bytes(self.data[first:last].ljust(last - first, b"\0"), "big") >> (last * 8 - self.pos - n)
        self.pos += n
        return x & ((1 << n) - 1)


def _huffman(bits):
    """The code table of the compressed hunk map: {(length, code): symbol}."""
    lengths = []
    while len(lengths) < 16:
        n = bits.read(4)
        if n != 1:
            lengths.append(n)
            continue
        n = bits.read(4)
        lengths += [1] if n == 1 else [n] * (bits.read(4) + 3)
    count = [0] * 33
    for n in lengths:
        count[n] += 1
    code = 0
    for n in range(32, 0, -1):
        code, count[n] = (code + count[n]) >> 1, code
    table = {}
    for symbol, n in enumerate(lengths):
        if n:
            table[(n, count[n])] = symbol
            count[n] += 1
    return table


class _Chd:
    def __init__(self, f):
        self.f = f
        f.seek(0)
        h = f.read(124)
        if struct.unpack(">I", h[12:16])[0] != 5:
            sys.exit("disc: only CHD version 5 is supported")
        self.codecs = [h[16 + i * 4:20 + i * 4] for i in range(4)]
        size, map_at, _meta = struct.unpack(">QQQ", h[32:56])
        self.hunk_bytes, unit = struct.unpack(">II", h[56:64])
        if unit != CHD_FRAME:
            sys.exit("disc: this CHD is not a CD image")
        self.per_hunk = self.hunk_bytes // CHD_FRAME
        hunks = (size + self.hunk_bytes - 1) // self.hunk_bytes
        self.sectors = size // CHD_FRAME
        self.cache = {}
        self._read_map(map_at, hunks)

    def _read_map(self, map_at, hunks):
        self.f.seek(map_at)
        m = self.f.read(16)
        offset = int.from_bytes(m[4:10], "big")
        length_bits, self_bits = m[12], m[13]
        bits = _Bits(self.f.read(struct.unpack(">I", m[:4])[0]))
        table = _huffman(bits)

        def symbol():
            code = 0
            for n in range(1, 9):
                code = code << 1 | bits.read(1)
                if (n, code) in table:
                    return table[(n, code)]
            sys.exit("disc: damaged CHD map")

        kinds, last, repeat = [], 0, 0
        for _ in range(hunks):
            if repeat:
                repeat -= 1
            else:
                s = symbol()
                if s == 7:
                    repeat = 2 + symbol()
                elif s == 8:
                    repeat = 18 + (symbol() << 4)
                    repeat += symbol()
                else:
                    last = s
            kinds.append(last)
        self.map, ref = [], 0
        for kind in kinds:
            if kind < 4:
                n = bits.read(length_bits)
                bits.read(16)
                self.map.append((kind, offset, n))
                offset += n
            elif kind == 4:
                bits.read(16)
                self.map.append((4, offset, self.hunk_bytes))
                offset += self.hunk_bytes
            elif kind in (5, 9, 10):
                ref = bits.read(self_bits) if kind == 5 else ref + (kind == 10)
                self.map.append((5, ref, 0))
            else:
                sys.exit("disc: a CHD with a parent is not supported")

    def _hunk(self, i):
        """(the hunk's bytes, bytes from one sector to the next)"""
        if i in self.cache:
            return self.cache[i]
        kind, at, n = self.map[i]
        if kind == 5:
            return self._hunk(at)
        self.f.seek(at)
        d = self.f.read(n)
        if kind == 4:
            r = d, CHD_FRAME
        else:
            codec, want = self.codecs[kind], self.per_hunk * FRAME
            ecc = (self.per_hunk + 7) // 8
            body = d[ecc + 2:ecc + 2 + int.from_bytes(d[ecc:ecc + 2], "big")]
            if codec == b"cdlz":
                f = [{"id": lzma.FILTER_LZMA1, "lc": 3, "lp": 0, "pb": 2, "dict_size": 1 << 26}]
                r = lzma.LZMADecompressor(lzma.FORMAT_RAW, filters=f).decompress(body, want), FRAME
            elif codec == b"cdzl":
                r = zlib.decompressobj(-15).decompress(body, want), FRAME
            else:
                sys.exit(f"disc: sector data packed with {codec.decode('latin1')} is not supported")
            if len(r[0]) != want:
                sys.exit("disc: damaged CHD hunk")
        if len(self.cache) > 256:
            self.cache.clear()
        self.cache[i] = r
        return r

    def raw(self, lba):
        data, step = self._hunk(lba // self.per_hunk)
        at = lba % self.per_hunk * step
        return data[at:at + FRAME]


class _Bin:
    def __init__(self, f):
        self.f = f
        f.seek(0, 2)
        self.sectors = f.tell() // FRAME

    def raw(self, lba):
        self.f.seek(lba * FRAME)
        return self.f.read(FRAME)


class Disc:
    def __init__(self, path):
        f = open(path, "rb")
        self.image = (_Chd if f.read(8) == b"MComprHD" else _Bin)(f)
        self.sectors = self.image.sectors
        self._files = None

    def raw(self, lba):
        """A sector as it is on the disc, 2352 bytes. A CHD drops the sync and ECC it can work out again: those are zero."""
        return self.image.raw(lba)

    def data(self, lba):
        """The 2048 bytes of a MODE2 form 1 sector."""
        return self.raw(lba)[24:2072]

    def _extent(self, lba, size):
        return b"".join(self.data(lba + i) for i in range((size + 2047) // 2048))[:size]

    def files(self):
        """{path: (first sector, size)} of every file."""
        if self._files is None:
            pvd = self.data(16)
            if pvd[1:6] != b"CD001":
                sys.exit("disc: no ISO 9660 volume in the image")
            self._files = {}
            self._walk(*struct.unpack("<I4xI", pvd[158:170]), "")
        return self._files

    def _walk(self, lba, size, prefix):
        d, p = self._extent(lba, size), 0
        while p < len(d):
            n = d[p]
            if n == 0:
                p = (p // 2048 + 1) * 2048
                continue
            at, length = struct.unpack("<I4xI", d[p + 2:p + 14])
            name = d[p + 33:p + 33 + d[p + 32]]
            if name not in (b"\0", b"\1"):
                path = prefix + name.decode("latin1").split(";")[0]
                if d[p + 25] & 2:
                    self._walk(at, length, path + "/")
                else:
                    self._files[path] = (at, length)
            p += n

    def read(self, name):
        if name not in self.files():
            sys.exit(f"disc: there is no {name} in the image")
        return self._extent(*self.files()[name])


def open_disc(path):
    return Disc(path)

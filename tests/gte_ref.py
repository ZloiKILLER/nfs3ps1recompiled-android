#!/usr/bin/env python3
"""Reference model of the PS1 GTE (COP2), written from psx-spx for differential testing.

Bulk mode: python gte_ref.py <in.bin> <out.bin>
  input records: 65 LE u32 (op, 32 data, 32 control); output: 64 LE u32 (mfc2 0..31, cfc2 0..31).

Readings chosen where psx-spx is silent or ambiguous:
  * IR1-3 and the colour FIFO are saturated from the 32-bit (truncated) MAC1-3 value.
  * SX2/SY2, IR0 and OTZ are saturated from the full (untruncated) MAC0 result.
  * Bugged MVMVA cv=2: the discarded FC+column1 term is saturated with lm=0 (flags only).
  * RTPS/RTPT: FLAG.22 depends only on (44-bit sum SAR 12) outside -8000h..7FFFh, for both sf.
"""
import struct
import sys

M32 = 0xFFFFFFFF
UNR = [max(0, (0x40000 // (i + 0x100) + 1) // 2 - 0x101) for i in range(257)]

_DATA_S16 = frozenset((1, 3, 5, 8, 9, 10, 11))
_DATA_U16 = frozenset((7, 16, 17, 18, 19))
_CTRL_S16 = frozenset((4, 12, 20, 26, 27, 29, 30))
_M44_HALF = 1 << 43
_M44_MASK = (1 << 44) - 1


def s16(v):
    return ((v & 0xFFFF) ^ 0x8000) - 0x8000


def s32(v):
    return ((v & M32) ^ 0x80000000) - 0x80000000


class Gte:
    def __init__(self):
        self.d = [0] * 32
        self.c = [0] * 32

    # ------------------------------------------------------------ register access

    def mtc2(self, reg, value):
        value &= M32
        d = self.d
        if reg in _DATA_S16:
            d[reg] = s16(value) & M32
        elif reg in _DATA_U16:
            d[reg] = value & 0xFFFF
        elif reg == 15:
            d[12] = d[13]
            d[13] = d[14]
            d[14] = value
        elif reg == 28:
            d[9] = (value & 0x1F) << 7
            d[10] = ((value >> 5) & 0x1F) << 7
            d[11] = ((value >> 10) & 0x1F) << 7
        elif reg == 29 or reg == 31:
            pass  # read only
        else:
            d[reg] = value

    def mfc2(self, reg):
        d = self.d
        if reg == 15:
            return d[14]
        if reg == 28 or reg == 29:
            out = 0
            for i in range(3):
                v = s32(d[9 + i]) >> 7
                out |= (0 if v < 0 else 31 if v > 31 else v) << (5 * i)
            return out
        if reg == 31:
            v = d[30]
            if v & 0x80000000:
                v ^= M32
            return 32 - v.bit_length()
        return d[reg]

    def ctc2(self, reg, value):
        value &= M32
        if reg in _CTRL_S16:
            value = s16(value) & M32
        elif reg == 31:
            value &= 0x7FFFF000
            if value & 0x7F87E000:
                value |= 0x80000000
        self.c[reg] = value

    def cfc2(self, reg):
        return self.c[reg]

    # ------------------------------------------------------------ helpers

    def _add(self, a, b, i):
        """One step of the 44-bit MACi accumulator (i = 1..3)."""
        r = a + b
        if r >= _M44_HALF:
            self.flag |= 1 << (31 - i)      # 30, 29, 28
        elif r < -_M44_HALF:
            self.flag |= 1 << (28 - i)      # 27, 26, 25
        else:
            return r
        return ((r + _M44_HALF) & _M44_MASK) - _M44_HALF

    def _sat(self, v, lo, hi, bit):
        if v < lo:
            self.flag |= 1 << bit
            return lo
        if v > hi:
            self.flag |= 1 << bit
            return hi
        return v

    def _set_mac(self, i, value):
        """Store an already accumulated 44-bit value in MACi; returns the signed 32-bit MACi."""
        v = s32(value >> self.shift)
        self.d[24 + i] = v & M32
        return v

    def _set_ir(self, i, v, lm):
        self.d[8 + i] = self._sat(v, 0 if lm else -0x8000, 0x7FFF, 25 - i) & M32   # 24, 23, 22

    def _mac_ir(self, i, value):
        self._set_ir(i, self._set_mac(i, value), self.lm)

    def _mac0(self, value):
        if value > 0x7FFFFFFF:
            self.flag |= 1 << 16
        elif value < -0x80000000:
            self.flag |= 1 << 15
        self.d[24] = value & M32
        return value

    def _vec(self, n):
        d = self.d
        if n == 3:
            return s32(d[9]), s32(d[10]), s32(d[11])
        xy = d[2 * n]
        return s16(xy), s16(xy >> 16), s32(d[2 * n + 1])

    def _matrix(self, base):
        c = self.c
        a, b, e, f = c[base], c[base + 1], c[base + 2], c[base + 3]
        return ((s16(a), s16(a >> 16), s16(b)),
                (s16(b >> 16), s16(e), s16(e >> 16)),
                (s16(f), s16(f >> 16), s32(c[base + 4])))

    def _translation(self, base):
        c = self.c
        return s32(c[base]), s32(c[base + 1]), s32(c[base + 2])

    def _mul(self, m, v, t=None):
        """[MAC, IR] = (t*1000h + m*v) SAR shift."""
        add = self._add
        x, y, z = v
        for i in (1, 2, 3):
            row = m[i - 1]
            acc = t[i - 1] << 12 if t is not None else 0
            acc = add(acc, row[0] * x, i)
            acc = add(acc, row[1] * y, i)
            acc = add(acc, row[2] * z, i)
            self._mac_ir(i, acc)

    def _push_color(self):
        d = self.d
        r = self._sat(s32(d[25]) >> 4, 0, 0xFF, 21)
        g = self._sat(s32(d[26]) >> 4, 0, 0xFF, 20)
        b = self._sat(s32(d[27]) >> 4, 0, 0xFF, 19)
        d[20] = d[21]
        d[21] = d[22]
        d[22] = r | (g << 8) | (b << 16) | (d[6] & 0xFF000000)

    def _interpolate(self, mac):
        """MAC+(FC-MAC)*IR0, then SAR shift; mac is the unshifted input triple."""
        far = self._translation(21)
        for i in (1, 2, 3):
            v = self._set_mac(i, self._add(far[i - 1] << 12, -mac[i - 1], i))
            self._set_ir(i, v, 0)
        ir0 = s32(self.d[8])
        for i in (1, 2, 3):
            self._mac_ir(i, self._add(s32(self.d[8 + i]) * ir0, mac[i - 1], i))

    def _rgb_times_ir(self):
        rgbc = self.d[6]
        d = self.d
        return tuple((((rgbc >> (8 * k)) & 0xFF) * s32(d[9 + k])) << 4 for k in range(3))

    # ------------------------------------------------------------ commands

    def _rtp(self, n, last):
        d, c = self.d, self.c
        add = self._add
        rt = self._matrix(0)
        tr = self._translation(5)
        x, y, z = self._vec(n)
        sums = []
        for i in (1, 2, 3):
            row = rt[i - 1]
            acc = add(tr[i - 1] << 12, row[0] * x, i)
            acc = add(acc, row[1] * y, i)
            sums.append(add(acc, row[2] * z, i))
        self._mac_ir(1, sums[0])
        self._mac_ir(2, sums[1])
        mac3 = self._set_mac(3, sums[2])
        zz = sums[2] >> 12
        if zz < -0x8000 or zz > 0x7FFF:
            self.flag |= 1 << 22
        lo = 0 if self.lm else -0x8000
        d[11] = (lo if mac3 < lo else 0x7FFF if mac3 > 0x7FFF else mac3) & M32
        sz3 = self._sat(zz, 0, 0xFFFF, 18)
        d[16] = d[17]
        d[17] = d[18]
        d[18] = d[19]
        d[19] = sz3

        h = c[26] & 0xFFFF
        if h < sz3 * 2:
            sh = 16 - sz3.bit_length()
            num = h << sh
            den = sz3 << sh
            u = UNR[(den - 0x7FC0) >> 7] + 0x101
            den = (0x2000080 - den * u) >> 8
            den = (0x80 + den * u) >> 8
            q = min(0x1FFFF, (num * den + 0x8000) >> 16)
        else:
            q = 0x1FFFF
            self.flag |= 1 << 17

        sx = self._mac0(q * s32(d[9]) + s32(c[24])) >> 16
        sy = self._mac0(q * s32(d[10]) + s32(c[25])) >> 16
        sx = self._sat(sx, -0x400, 0x3FF, 14)
        sy = self._sat(sy, -0x400, 0x3FF, 13)
        d[12] = d[13]
        d[13] = d[14]
        d[14] = (sx & 0xFFFF) | ((sy & 0xFFFF) << 16)

        if last:
            dq = self._mac0(q * s32(c[27]) + s32(c[28]))
            d[8] = self._sat(dq >> 12, 0, 0x1000, 12)

    def _rtps(self):
        self._rtp(0, True)

    def _rtpt(self):
        self._rtp(0, False)
        self._rtp(1, False)
        self._rtp(2, True)

    def _nclip(self):
        d = self.d
        x0, y0 = s16(d[12]), s16(d[12] >> 16)
        x1, y1 = s16(d[13]), s16(d[13] >> 16)
        x2, y2 = s16(d[14]), s16(d[14] >> 16)
        self._mac0(x0 * y1 + x1 * y2 + x2 * y0 - x0 * y2 - x1 * y0 - x2 * y1)

    def _op(self):
        c = self.c
        d1, d2, d3 = s16(c[0]), s16(c[2]), s16(c[4])
        ir1, ir2, ir3 = self._vec(3)
        self._mac_ir(1, ir3 * d2 - ir2 * d3)
        self._mac_ir(2, ir1 * d3 - ir3 * d1)
        self._mac_ir(3, ir2 * d1 - ir1 * d2)

    def _dpc(self, color):
        self._interpolate(tuple(((color >> (8 * k)) & 0xFF) << 16 for k in range(3)))
        self._push_color()

    def _dpcs(self):
        self._dpc(self.d[6])

    def _dpct(self):
        for _ in range(3):
            self._dpc(self.d[20])

    def _intpl(self):
        self._interpolate(tuple(v << 12 for v in self._vec(3)))
        self._push_color()

    def _mvmva(self):
        op = self.op
        mx = (op >> 17) & 3
        vx = (op >> 15) & 3
        cv = (op >> 13) & 3
        if mx == 3:
            d, c = self.d, self.c
            r = (d[6] & 0xFF) << 4
            rt13 = s16(c[1])
            rt22 = s16(c[2])
            m = ((-r, r, s32(d[8])), (rt13, rt13, rt13), (rt22, rt22, rt22))
        else:
            m = self._matrix(8 * mx)
        v = self._vec(vx)
        t = None if cv == 3 else self._translation((5, 13, 21)[cv])
        if cv != 2:
            self._mul(m, v, t)
            return
        # hardware bug: FC + first column only reaches the flags
        for i in (1, 2, 3):
            row = m[i - 1]
            s = self._set_mac(i, self._add(t[i - 1] << 12, row[0] * v[0], i))
            self._set_ir(i, s, 0)
            acc = self._add(row[1] * v[1], row[2] * v[2], i)
            self._mac_ir(i, acc)

    def _light(self, n):
        """LLM*Vn, then BK*1000h + LCM*IR."""
        self._mul(self._matrix(8), self._vec(n))
        self._color_matrix()

    def _color_matrix(self):
        self._mul(self._matrix(16), self._vec(3), self._translation(13))

    def _color_color(self):
        mac = self._rgb_times_ir()
        for i in (1, 2, 3):
            self._mac_ir(i, mac[i - 1])
        self._push_color()

    def _depth_color(self):
        self._interpolate(self._rgb_times_ir())
        self._push_color()

    def _ncs_one(self, n):
        self._light(n)
        self._push_color()

    def _nccs_one(self, n):
        self._light(n)
        self._color_color()

    def _ncds_one(self, n):
        self._light(n)
        self._depth_color()

    def _ncs(self):
        self._ncs_one(0)

    def _nct(self):
        for n in range(3):
            self._ncs_one(n)

    def _nccs(self):
        self._nccs_one(0)

    def _ncct(self):
        for n in range(3):
            self._nccs_one(n)

    def _ncds(self):
        self._ncds_one(0)

    def _ncdt(self):
        for n in range(3):
            self._ncds_one(n)

    def _cc(self):
        self._color_matrix()
        self._color_color()

    def _cdp(self):
        self._color_matrix()
        self._depth_color()

    def _dcpl(self):
        self._depth_color()

    def _sqr(self):
        for i, v in enumerate(self._vec(3), 1):
            self._mac_ir(i, v * v)

    def _avsz(self, scale, total):
        v = self._mac0(s32(self.c[scale]) * total)
        self.d[7] = self._sat(v >> 12, 0, 0xFFFF, 18)

    def _avsz3(self):
        d = self.d
        self._avsz(29, d[17] + d[18] + d[19])

    def _avsz4(self):
        d = self.d
        self._avsz(30, d[16] + d[17] + d[18] + d[19])

    def _gpf(self):
        ir0 = s32(self.d[8])
        for i, v in enumerate(self._vec(3), 1):
            self._mac_ir(i, v * ir0)
        self._push_color()

    def _gpl(self):
        d = self.d
        ir0 = s32(d[8])
        for i, v in enumerate(self._vec(3), 1):
            base = s32(d[24 + i]) << self.shift
            self._mac_ir(i, self._add(base, v * ir0, i))
        self._push_color()

    _TABLE = {
        0x01: _rtps, 0x06: _nclip, 0x0C: _op, 0x10: _dpcs, 0x11: _intpl,
        0x12: _mvmva, 0x13: _ncds, 0x14: _cdp, 0x16: _ncdt, 0x1B: _nccs,
        0x1C: _cc, 0x1E: _ncs, 0x20: _nct, 0x28: _sqr, 0x29: _dcpl,
        0x2A: _dpct, 0x2D: _avsz3, 0x2E: _avsz4, 0x30: _rtpt, 0x3D: _gpf,
        0x3E: _gpl, 0x3F: _ncct,
    }

    def cmd(self, op):
        self.op = op
        self.shift = 12 if op & 0x80000 else 0
        self.lm = (op >> 10) & 1
        self.flag = 0
        fn = self._TABLE.get(op & 0x3F)
        if fn is not None:
            fn(self)
        flag = self.flag
        if flag & 0x7F87E000:
            flag |= 0x80000000
        self.c[31] = flag


def run_bulk(in_path, out_path):
    with open(in_path, "rb") as f:
        data = f.read()
    if len(data) % (65 * 4):
        raise SystemExit("input size is not a multiple of 260 bytes")
    pack = struct.Struct("<64I").pack
    out = []
    for rec in struct.iter_unpack("<65I", data):
        g = Gte()
        for r in range(32):
            g.ctc2(r, rec[33 + r])
        for r in range(32):
            if r != 15 and r != 28 and r != 29:
                g.mtc2(r, rec[1 + r])
        g.cmd(rec[0])
        out.append(pack(*[g.mfc2(r) for r in range(32)], *g.c))
    with open(out_path, "wb") as f:
        f.write(b"".join(out))


if __name__ == "__main__":
    if len(sys.argv) != 3:
        raise SystemExit("usage: gte_ref.py <in.bin> <out.bin>")
    run_bulk(sys.argv[1], sys.argv[2])

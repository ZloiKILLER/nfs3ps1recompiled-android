"""Hand-derived sanity tests for gte_ref.py. Run: python tests/test_gte_ref.py"""
import unittest

from gte_ref import UNR, Gte

SF, LM = 1 << 19, 1 << 10
M32 = 0xFFFFFFFF


def xy(x, y):
    return (x & 0xFFFF) | ((y & 0xFFFF) << 16)


def identity(g, base):
    for r, v in enumerate((0x1000, 0, 0x1000, 0, 0x1000)):
        g.ctc2(base + r, v)


class Sanity(unittest.TestCase):
    def test_unr_table(self):
        self.assertEqual((len(UNR), UNR[0], UNR[1], UNR[0x3F], UNR[0x80], UNR[255], UNR[256]),
                         (257, 0xFF, 0xFD, 0x9A, 0x54, 0, 0))

    def test_registers(self):
        g = Gte()
        for v, n in ((0, 32), (M32, 32), (1, 31), (0x80000000, 1), (0x00FF0000, 8), (0xFFFF0000, 16)):
            g.mtc2(30, v)
            self.assertEqual(g.mfc2(31), n)
        for v in (1, 2, 3):
            g.mtc2(15, v)
        self.assertEqual([g.mfc2(r) for r in (12, 13, 14, 15)], [1, 2, 3, 3])
        g.mtc2(28, 0x7FFF)
        self.assertEqual((g.mfc2(9), g.mfc2(29)), (0xF80, 0x7FFF))
        g.mtc2(9, 0x8000)
        self.assertEqual((g.mfc2(9), g.mfc2(28) & 31), (0xFFFF8000, 0))
        g.ctc2(26, 0x8000)
        self.assertEqual(g.cfc2(26), 0xFFFF8000)
        g.ctc2(31, M32)
        self.assertEqual(g.cfc2(31), 0xFFFFF000)
        g.ctc2(31, 0x00401000)          # bits 22 and 12 are not part of the summary
        self.assertEqual(g.cfc2(31), 0x00401000)
        g.cmd(0)
        self.assertEqual(g.cfc2(31), 0)

    def test_rtps(self):
        g = Gte()
        identity(g, 0)
        for r, v in ((7, 1000), (24, 160 << 16), (25, 120 << 16), (26, 200), (27, 0x100)):
            g.ctc2(r, v)
        g.mtc2(0, xy(100, -50))
        g.cmd(SF | 1)
        # SZ=1000, H/SZ=0.2 -> quotient 13107 (0x3333)
        self.assertEqual(g.mfc2(19), 1000)
        self.assertEqual(g.mfc2(14), xy((13107 * 100 + (160 << 16)) >> 16, (-13107 * 50 + (120 << 16)) >> 16))
        self.assertEqual(g.mfc2(24), 13107 * 0x100)
        self.assertEqual(g.mfc2(8), (13107 * 0x100) >> 12)
        self.assertEqual(g.cfc2(31), 0)

    def test_divide_overflow(self):
        g = Gte()
        g.ctc2(26, 200)
        g.ctc2(7, 100)                 # H >= SZ*2
        g.cmd(SF | 1)
        self.assertEqual(g.cfc2(31), 0x80020000)

    def test_rtps_ir3_quirk(self):
        g = Gte()
        g.ctc2(7, 0x10)                # MAC3 = 0x10000 with sf=0, MAC3>>12 = 0x10
        g.cmd(1)
        self.assertEqual((g.mfc2(11), g.mfc2(19), g.cfc2(31) & (1 << 22)), (0x7FFF, 0x10, 0))

    def test_nclip_avsz(self):
        g = Gte()
        g.mtc2(12, xy(0, 0))
        g.mtc2(13, xy(10, 0))
        g.mtc2(14, xy(0, 10))
        g.cmd(0x06)
        self.assertEqual(g.mfc2(24), 100)
        for r, v in zip((16, 17, 18, 19), (100, 200, 300, 400)):
            g.mtc2(r, v)
        g.ctc2(29, 0x555)
        g.ctc2(30, 0x400)
        g.cmd(0x2D)
        self.assertEqual((g.mfc2(24), g.mfc2(7)), (0x555 * 900, 0x555 * 900 >> 12))
        g.cmd(0x2E)
        self.assertEqual((g.mfc2(24), g.mfc2(7)), (1024000, 250))

    def test_mvmva_fc_bug(self):
        g = Gte()
        for r, v in enumerate((xy(1, 2), xy(3, 4), xy(5, 6), xy(7, 8), 9)):
            g.ctc2(r, v)
        g.mtc2(0, xy(100, 10))
        g.mtc2(1, 1)
        g.ctc2(21, 0x10000)            # FC + col1 saturates IR1 only in the flags
        g.cmd(0x12 | (2 << 13))
        self.assertEqual([g.mfc2(r) for r in (25, 26, 27)], [23, 56, 89])
        self.assertEqual(g.cfc2(31), 0x81000000)

    def test_mac_overflow_and_order(self):
        g = Gte()
        g.ctc2(0, 0x7FFF)
        g.ctc2(5, 0x7FFFFFFF)
        g.mtc2(0, 0x7FFF)
        g.cmd(0x12 | SF)
        self.assertEqual(g.cfc2(31) & (1 << 30), 1 << 30)
        g = Gte()                       # overflow then return: flagged mid-sum
        g.ctc2(0, xy(0x7FFF, -0x8000))
        g.ctc2(5, 0x7FFFFFFF)
        g.mtc2(0, xy(0x7FFF, 0x7FFF))
        g.cmd(0x12 | SF)
        self.assertEqual(g.cfc2(31) & (1 << 30), 1 << 30)

    def test_op_sqr_gpf_gpl(self):
        g = Gte()
        for r, v in ((0, 1), (2, 2), (4, 3)):
            g.ctc2(r, v)
        for r, v in ((9, 4), (10, 5), (11, 6)):
            g.mtc2(r, v)
        g.cmd(0x0C)
        self.assertEqual([g.mfc2(r) for r in (25, 26, 27)], [(6 * 2 - 5 * 3) & M32, 6, (5 - 8) & M32])
        g.cmd(0x28 | LM)
        self.assertEqual([g.mfc2(r) for r in (9, 10, 11)], [9, 36, 9])
        g.mtc2(8, 0x1000)
        g.mtc2(6, 0xAB000000)
        g.cmd(0x3D | SF)
        self.assertEqual(g.mfc2(22), 0xAB000200)     # (9,36,9)/16
        g.cmd(0x3E | SF)
        self.assertEqual([g.mfc2(r) for r in (25, 26, 27)], [18, 72, 18])

    def test_colors(self):
        g = Gte()
        g.mtc2(6, 0x2C804020)
        g.cmd(0x10 | SF)                # IR0=0: colour unchanged
        self.assertEqual(g.mfc2(22), 0x2C804020)
        g.mtc2(8, 0x1000)               # IR0=1: far colour
        for r, v in ((21, 0x100), (22, 0x200), (23, 0x300)):
            g.ctc2(r, v)
        g.cmd(0x10 | SF)
        self.assertEqual(g.mfc2(22), 0x2C302010)
        identity(g, 8)
        identity(g, 16)
        g.mtc2(0, xy(0x1000, 0x800))
        g.mtc2(1, 0x400)
        g.mtc2(8, 0)
        for op in (0x1E, 0x1B, 0x13):
            g.cmd(op | SF | LM)
        self.assertEqual([g.mfc2(r) for r in (20, 21, 22)],
                         [0x2C4080FF, 0x2C202020, 0x2C202020])
        g.mtc2(20, 0x00030201)
        g.mtc2(21, 0x00060504)
        g.mtc2(22, 0x00090807)
        g.cmd(0x2A | SF)
        self.assertEqual([g.mfc2(r) for r in (20, 21, 22)], [0x2C030201, 0x2C060504, 0x2C090807])

    def test_all_opcodes_run(self):
        for op in range(64):
            for bits in (0, SF, LM, SF | LM):
                g = Gte()
                g.cmd(op | bits)


if __name__ == "__main__":
    unittest.main()

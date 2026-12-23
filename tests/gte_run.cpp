// The port's GTE over the records of a file, for comparison with gte_ref.py: gte_run <in.bin> <out.bin> [exact.bin [beyond]]. See gte_ref.py for the format.
// The third file gets the exact points: three times x, y, z as floats for each record. Any fourth argument switches gte_beyond on.
#include <cstdio>
#include <vector>

#include "gte.h"

int main(int argc, char **argv)
{
    gte_beyond = argc == 5;
    if (argc < 3 || argc > 5)
        return 2;
    FILE *in = fopen(argv[1], "rb"), *out = fopen(argv[2], "wb"), *exact = argc > 3 ? fopen(argv[3], "wb") : nullptr;
    if (!in || !out || (argc > 3 && !exact))
        return 2;
    uint32_t r[65];
    while (fread(r, 4, 65, in) == 65) {
        Gte g = {};
        for (int i = 0; i < 32; i++)
            gte_ctc2(g, i, r[33 + i]);
        for (int i = 0; i < 32; i++)
            if (i != 15 && i != 28 && i != 29)
                gte_mtc2(g, i, r[1 + i]);
        gte_cmd(g, r[0]);
        uint32_t o[64];
        for (int i = 0; i < 32; i++)
            o[i] = gte_mfc2(g, i), o[32 + i] = gte_cfc2(g, i);
        fwrite(o, 4, 64, out);
        if (exact)
            for (const Exact &e : g.exact)
                fwrite(&e.x, 4, 3, exact);
    }
    fclose(in);
    fclose(out);
    if (exact)
        fclose(exact);
}

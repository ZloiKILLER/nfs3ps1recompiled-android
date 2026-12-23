// movie_run <what>: the decoders of runtime/movie.cpp alone. "sound" and "picture" read from stdin and write to stdout.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

#include "movie.h"

int main(int count, char **args)
{
#ifdef _WIN32
    _setmode(0, _O_BINARY), _setmode(1, _O_BINARY);
#endif
    std::vector<uint8_t> in(1 << 20);
    in.resize(fread(in.data(), 1, in.size(), stdin));
    if (count == 2 && !strcmp(args[1], "sound")) {
        XaSound xa;
        std::vector<int16_t> out;
        for (size_t at = 0; at + 2304 <= in.size(); at += 2304)
            xa.sector(&in[at], out);
        fwrite(out.data(), 2, out.size(), stdout);
        return 0;
    }
    if (count == 4 && !strcmp(args[1], "picture")) {
        const int w = atoi(args[2]), h = atoi(args[3]);
        std::vector<uint8_t> rgb((size_t)w * h * 3, 7);
        const bool whole = mdec_picture((const uint16_t *)in.data(), in.size() / 2, w, h, rgb.data());
        fwrite(rgb.data(), 1, rgb.size(), stdout);
        return whole ? 0 : 3;
    }
    return 2;
}

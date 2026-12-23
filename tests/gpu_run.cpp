// Runs a file of operations made by test_gpu.py through gpu.cpp and the software backend, and writes VRAM out.
//   gpu_run <operations> <vram.bin>
// The file is 32-bit words: an operation, then what it needs.
//   1 n words...           gpu_gp0
//   2 address              gpu_list
//   3 address n words...   write to the game's memory
//   4                      save the state, reset the GPU, load the state; prints the 96 bytes
//   5 x y w h              backend read; prints the pixels
//   6 x y w h rgb24 on     present and write the picture to <vram.bin>.png
//   7                      gpu_init again (VRAM stays)
//   8 on                   gpu_exact
//   9 n words... 3n floats gpu_gp0 with an exact point for each word
//   10 address word x y z  a screen point in the game's memory, as SXY() of psx.h leaves it (x, y, z are floats)
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "gpu_soft.h"
#include "psx.h"

u8 g_ram[RAM_SIZE];
u8 g_scratch[0x400];
u8 g_extra[EXTRA_SIZE];
int gte_width = 4096;

void psx_fatal(const Ctx *, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
    exit(3);
}

static SoftGpu gpu;

int main(int argc, char **argv)
{
    if (argc != 3)
        return 2;
    FILE *f = fopen(argv[1], "rb");
    if (!f)
        return 2;
    std::vector<u32> in;
    for (u32 word; fread(&word, 4, 1, f) == 1;)
        in.push_back(word);
    fclose(f);

    gpu_init(&gpu);
    size_t at = 0;
    auto next = [&]() {
        if (at >= in.size())
            psx_fatal(nullptr, "the operations end too soon");
        return in[at++];
    };
    while (at < in.size()) {
        u32 op = next();
        if (op == 1) {
            u32 n = next();
            gpu_gp0(in.data() + at, (int)n);
            at += n;
        } else if (op == 2) {
            gpu_list(next());
        } else if (op == 3) {
            u32 address = next(), n = next();
            for (u32 i = 0; i < n; i++) {
                u32 value = next();
                u8 *host = psx_host(address + 4 * i);
                if (!host)
                    psx_fatal(nullptr, "a write outside memory");
                memcpy(host, &value, 4);
            }
        } else if (op == 4) {
            u8 state[96];
            gpu_save_state(state);
            gpu_init(gpu_backend());
            gpu_load_state(state);
            for (u8 byte : state)
                printf("%02x", byte);
            printf("\n");
        } else if (op == 5) {
            int x = (int)next(), y = (int)next(), w = (int)next(), h = (int)next();
            std::vector<u16> pixels((size_t)w * h);
            gpu_backend()->read(x, y, w, h, pixels.data());
            for (u16 p : pixels)
                printf("%04x ", p);
            printf("\n");
        } else if (op == 6) {
            GpuDisplay d = {};
            d.x = (int)next();
            d.y = (int)next();
            d.w = (int)next();
            d.h = (int)next();
            d.rgb24 = next() != 0;
            d.enabled = next() != 0;
            gpu.present(d);
            std::string path = std::string(argv[2]) + ".png";
            if (!gpu.write_png(path.c_str(), gpu.display))
                return 4;
            printf("frames %d\n", gpu.frames);
        } else if (op == 7) {
            gpu_init(&gpu);
        } else if (op == 8) {
            gpu_exact(next() != 0);
        } else if (op == 9) {
            u32 n = next();
            std::vector<Exact> exact(n);
            for (u32 i = 0; i < n; i++)
                memcpy(&exact[i], in.data() + at + n + 3 * i, 12);
            gpu_gp0(in.data() + at, (int)n, exact.data());
            at += 4 * n;
        } else if (op == 10) {
            u32 address = next(), word = next();
            Exact e;
            memcpy(&e, in.data() + at, 12);
            at += 3;
            u8 *host = psx_host(address);
            if (!host)
                psx_fatal(nullptr, "a point outside memory");
            memcpy(host, &word, 4);
            *psx_point(address) = {word, e};
        } else {
            return 2;
        }
    }
    f = fopen(argv[2], "wb");
    if (!f || fwrite(gpu.vram, 2, 1024 * 512, f) != 1024 * 512)
        return 4;
    fclose(f);
    return 0;
}

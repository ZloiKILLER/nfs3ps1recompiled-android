// The game's movie player: \MOVIES\NAME.XA, 15 pictures a second of 10 sectors each with the sound in between, 150 sectors a second. The
// sectors are read a little ahead; picture and sound go by the game's clock. The game's own code still turns the packed bits into the codes
// for the MDEC chip, the chip's part is in movie.cpp. The slide show of a car's showcase has its pictures packed in the same way.
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "addresses.h"
#include "disc.h"
#include "events.h"
#include "gpu.h"
#include "movie.h"
#include "port.h"
#include "spu.h"

void G_DecodeCodes(Ctx &c);                        // DecDCTvlc (bits, codes)
void G_AskPads(Ctx &c);                        // the pads are asked
void G_PadButtons(Ctx &c);                        // (pad, 0 or 4) its buttons
void G_SetDispMask(Ctx &c);                        // SetDispMask
void G_PutDispEnv(Ctx &c);                        // PutDispEnv
Disc *disc_used();                              // native_disc.cpp

namespace {
constexpr u32 VSYNC_COUNT = at(0x8010DF30);
constexpr u32 NAMES = at(0x80045D34), LAST_PICTURE = at(0x80045D48), ANY_BUTTON = at(0x80045D62);
constexpr u32 CODES = at(0x800463CC), BITS = at(0x800463D8);    // the game has taken 28000h and 10000h bytes for them
constexpr u32 SECTORS = 150, A_PICTURE = 10, AHEAD = 40;
constexpr u32 BITS_SIZE = 0x10000, CODES_SIZE = 0x28000;
constexpr u32 START_BUTTON = 8;
constexpr u32 SLIDE = at(0x800462FC);            // where the game keeps a piece of a slide: width, height, codes
constexpr u32 SLIDE_CODES = 0xC000;

struct Frame { u32 number, chunks, seen; int w, h; std::vector<u8> bits; };

// By libgpu, which remembers what it has set: 256x240 with 24 bits a pixel
void show(Ctx &c, int buffer)
{
    const u32 screen = c.r[29] -= 0x40;         // a DISPENV on the game's stack, above the room for the arguments
    const u32 at = screen + 0x20;
    for (u32 i = 0; i < 20; i += 4)
        SW(at + i, 0);
    SH(at + 2, buffer * 256);
    SH(at + 4, 256), SH(at + 6, 240), SH(at + 14, 240);
    SB(at + 17, 1);
    c.r[4] = at;
    G_PutDispEnv(c);
}
// The codes DecDCTvlc has left at `from`: the number of words, a word for the chip, the codes
std::vector<u16> codes_at(u32 from, u32 most)
{
    std::vector<u16> all(std::min((LW(from) & 0xFFFF) * 2, most / 2 - 2));
    for (u32 i = 0; i < all.size(); i++)
        all[i] = (u16)LH(from + 4 + 2 * i);
    return all;
}
// Into the buffer that is not shown; pictures lower than the screen have black above and below
void draw(int buffer, int w, int h, const std::vector<u8> &rgb)
{
    std::vector<u16> pixels(384 * 240);
    const int top = (240 - h) / 2;
    u8 *to = (u8 *)pixels.data();
    for (int y = 0; y < h; y++)
        memcpy(to + (size_t)(top + y) * 768, &rgb[(size_t)y * w * 3], (size_t)w * 3);
    gpu_backend()->upload(0, buffer * 256, 384, 240, pixels.data());
}

u32 word(const u8 *p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }
}

// (number): 1 if it has been ended by START alone, 0 if by another button or if it has come to its end. Any button ends it.
void N_MoviePlay(Ctx &c)
{
    const u32 number = c.r[4] & 0xFF;
    c.r[2] = 0;
    std::string name;
    for (u32 a = LW(NAMES + 4 * number); LB(a); a++)
        name += (char)LB(a);
    u32 lba = 0, size = 0;
    if (!g_movies || !disc_find(disc_used(), ("MOVIES/" + name + ".XA").c_str(), lba, size)) {
        port_log("movie %d left out", (int)number);
        return;
    }
    const u32 bits = LW(BITS), codes = LW(CODES), sectors = size / 2048, end = LH(LAST_PICTURE + 2 * number);
    const Ctx before = c;
    const u64 start = ev_now();
    std::vector<Frame> waiting;
    std::vector<u8> rgb(256 * 240 * 3);
    std::vector<s16> sound;
    XaSound xa;
    u32 next = 0, result = 0, shown = 0;
    bool sounds = false, over = false;
    int buffer = 0;
    while (!over) {
        const u64 at = (ev_now() - start) * SECTORS / CPU_HZ;
        for (; next < sectors && next < at + AHEAD; next++) {
            u8 raw[2352];
            if (!disc_read_raw(disc_used(), lba + next, raw)) {
                next = sectors;                 // a damaged image: the movie ends here
                break;
            }
            const u8 *d = raw + 24;
            if (raw[18] & 4) {                  // sound
                sound.clear();
                if (!sounds)                    // from the first picture on it is as late as its sector
                    sound.assign((size_t)(next + A_PICTURE) * 37800 / SECTORS * 2, 0);
                sounds = true;
                xa.sector(d, sound);
                spu_movie(sound.data(), sound.size() / 2);
            } else if (d[0] == 0x60 && d[1] == 1 && d[3] == 0x80) {
                const u32 chunk = d[4] | d[5] << 8, chunks = d[6] | d[7] << 8, which = word(d + 8), bytes = word(d + 12);
                const int w = d[16] | d[17] << 8, h = d[18] | d[19] << 8;
                if (chunk >= chunks || chunks > BITS_SIZE / 2016 || bytes > chunks * 2016 || h > 240 || which > sectors / A_PICTURE)
                    continue;
                if (waiting.empty() || waiting.back().number != which)
                    waiting.push_back({which, chunks, 0, w, h, std::vector<u8>(chunks * 2016)});
                if (chunks != waiting.back().chunks)
                    continue;                   // a damaged image
                memcpy(&waiting.back().bits[chunk * 2016], d + 32, 2016);
                waiting.back().seen++;
            }
        }
        // the picture that is due, or the latest if some were missed
        size_t due = 0;
        while (due < waiting.size() && (waiting[due].number + 1) * A_PICTURE <= at + 1)
            due++;
        if (due) {
            const Frame &f = waiting[due - 1];
            if (f.seen == f.chunks && f.w == 256) {         // the first one has some empty ones of another size at its end
                for (u32 i = 0; i < f.bits.size(); i++)
                    SB(bits + i, f.bits[i]);
                c = before;
                c.r[4] = bits, c.r[5] = codes;
                G_DecodeCodes(c);
                const std::vector<u16> all = codes_at(codes, CODES_SIZE);
                mdec_picture(all.data(), all.size(), f.w, f.h, rgb.data());
                buffer ^= 1;
                draw(buffer, f.w, f.h, rgb);
                c = before;
                show(c, buffer);
                if (!shown++) {
                    c.r[4] = 1;
                    G_SetDispMask(c);
                }
            }
            over = f.number + 1 >= end;
            waiting.erase(waiting.begin(), waiting.begin() + (long)due);
        }
        if (next >= sectors && (waiting.empty() || at > sectors + A_PICTURE))
            over = true;
        c = before;
        G_AskPads(c);
        u32 pressed = 0;
        for (u32 pad : {0u, 4u})
            c.r[4] = pad, G_PadButtons(c), pressed |= c.r[2];
        if (pressed & 0xFFFF) {
            result = LB(ANY_BUTTON) || (pressed & 0xFFFF) == START_BUTTON;
            over = true;
        }
        const u32 beat = LW(VSYNC_COUNT);
        while (LW(VSYNC_COUNT) == beat)
            ev_wait(c);
    }
    spu_movie(nullptr, 0);
    port_log("movie %d: %u pictures", (int)number, shown);
    c = before;
    c.r[2] = result;
}

// (x, y in the video memory): the piece whose codes the game has just made, with 15 bits a pixel. The game does all eight pieces again for each
// picture it shows, so what has been unpacked is kept: only its codes are looked at again.
void N_SlidePiece(Ctx &c)
{
    struct Piece { int w, h; std::vector<u16> codes, pixels; };
    static Piece kept[8];
    const u32 piece = LW(SLIDE);
    const int w = (int)LW(piece), h = (int)LW(piece + 4), x = (s16)c.r[4], y = (s16)c.r[5];
    c.r[2] = 1;
    if (w <= 0 || w > 256 || h <= 0 || h > 256)
        return;
    Piece &k = kept[(x >> 8 & 1) | (y >> 6 & 3) << 1];
    std::vector<u16> codes = codes_at(piece + 8, SLIDE_CODES);
    if (k.w != w || k.h != h || k.codes != codes) {
        std::vector<u8> rgb((size_t)(w * h) * 3);
        mdec_picture(codes.data(), codes.size(), w, h, rgb.data());
        k.pixels.assign((size_t)(w * h + 1) & ~(size_t)1, 0);
        for (size_t i = 0; i < (size_t)(w * h); i++)
            k.pixels[i] = (u16)(rgb[i * 3] >> 3 | rgb[i * 3 + 1] >> 3 << 5 | rgb[i * 3 + 2] >> 3 << 10);
        k.w = w, k.h = h, k.codes = std::move(codes);
    }
    gpu_load(x, y, w, h, k.pixels.data());
}

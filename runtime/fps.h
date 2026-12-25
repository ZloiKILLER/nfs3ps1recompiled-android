// The number of pictures a second on the game's screen, as nfs3recompiled shows it: how many went out in the last second, and the plate that the
// number stands on. Neither knows of OpenGL: android_main.cpp counts after each show, FpsPlate in gles_common.h draws.
#pragma once
#include <algorithm>
#include <cstdint>

class FpsCounter {
public:
    // A picture went out at `now`, in ns.
    void picture(int64_t now)
    {
        if (count_ < 0) {
            from_ = now, count_ = 0;
            return;
        }
        count_++;
        const int64_t went = now - from_;
        if (went < 1000000000)
            return;
        shown_ = (int)std::min<int64_t>((count_ * int64_t(1000000000) + went / 2) / went, 999);
        from_ = now, count_ = 0;
    }
    void restart() { count_ = -1; }             // the time to the next picture is not the game's: the application was away
    int shown() const { return shown_; }        // -1 before the first second is over

private:
    int64_t from_ = 0;
    int count_ = -1, shown_ = -1;               // count_: since from_; -1: the next picture begins the second
};

// Three digits of 5 x 7 with a pixel between them; a dark one above and below, two at the sides
constexpr int FPS_W = 21, FPS_H = 9;

// RGBA, the top row first; fps: 0 to 999, in the middle
inline void fps_plate(int fps, uint8_t (&rgba)[FPS_W * FPS_H * 4])
{
    constexpr int W = 5, H = 7;
    // A row of a digit is five bits, the left one highest.
    static constexpr uint8_t digits[10][H] = {
        {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}, {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F},
        {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E}, {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
        {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}, {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E},
        {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}};
    for (int i = 0; i < FPS_W * FPS_H * 4; i++)
        rgba[i] = i % 4 == 3 ? 255 : 16;
    fps = std::min(std::max(fps, 0), 999);
    const int count = fps > 99 ? 3 : fps > 9 ? 2 : 1;
    int left = (FPS_W + count * (W + 1) - 1) / 2 - W;       // the last digit's
    for (int i = 0; i < count; i++, fps /= 10, left -= W + 1)
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++)
                if (digits[fps % 10][y] & 0x10 >> x)
                    std::fill_n(&rgba[((y + 1) * FPS_W + left + x) * 4], 3, uint8_t(235));
}

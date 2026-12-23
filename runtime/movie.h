// The two halves of a PS1 movie that hardware did: the sound of its CD-XA sectors and the picture from the MDEC chip's codes.
#pragma once
#include <cstdint>
#include <vector>

// 4-bit sound at 37800 Hz. A sector is 2016 pairs of samples in stereo.
struct XaSound {
    int32_t last[2] = {}, before_last[2] = {};
    // data: the 2304 bytes after the subheader. Adds left and right by turns to `out`.
    void sector(const uint8_t *data, std::vector<int16_t> &out);
};

// codes: what the chip gets, without its command word: for each of the blocks of 8x8 (colour red, blue, then four of brightness) the scale and
// the first value, then pairs of run and value to FE00h. The blocks make up squares of 16x16, down and then to the right.
// rgb: w * h * 3 bytes, by rows. false: the codes end too early; what is missing is as it was.
bool mdec_picture(const uint16_t *codes, size_t count, int w, int h, uint8_t *rgb);

// SPDX-License-Identifier: GPL-3.0-or-later
#include "adpcm_xbox.hpp"

namespace ngb::platform {

const int16_t kImaStepTable[89] = {
    7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,    23,    25,    28,
    31,    34,    37,    41,    45,    50,    55,    60,    66,    73,    80,    88,    97,    107,   118,
    130,   143,   157,   173,   190,   209,   230,   253,   279,   307,   337,   371,   408,   449,   494,
    544,   598,   658,   724,   796,   876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
    2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,
    9493,  10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
const int8_t kImaIndexTable[8] = {-1, -1, -1, -1, 2, 4, 6, 8};

int16_t ima_decode_nibble(ImaState& s, unsigned nibble) {
    const int step = kImaStepTable[s.index];
    int diff = step >> 3;
    if (nibble & 1) diff += step >> 2;
    if (nibble & 2) diff += step >> 1;
    if (nibble & 4) diff += step;
    if (nibble & 8) diff = -diff;
    int p = s.predictor + diff;
    if (p > 32767) p = 32767;
    if (p < -32768) p = -32768;
    s.predictor = p;
    int idx = s.index + kImaIndexTable[nibble & 7];
    if (idx < 0) idx = 0;
    if (idx > 88) idx = 88;
    s.index = idx;
    return static_cast<int16_t>(p);
}

size_t xadpcm_block_bytes(int channels) { return kXadpcmBlockBytesPerChannel * (channels == 2 ? 2 : 1); }

void xadpcm_decode_block(const uint8_t* block, int channels, int16_t* out) {
    const int nch = channels == 2 ? 2 : 1;
    ImaState st[2];
    for (int c = 0; c < nch; ++c) {
        const uint8_t* h = block + c * 4;
        st[c].predictor = static_cast<int16_t>(static_cast<uint16_t>(h[0] | (h[1] << 8)));
        int idx = h[2];
        st[c].index = idx > 88 ? 88 : idx;  // malformed index: clamp rather than read out of the table
        out[c] = static_cast<int16_t>(st[c].predictor);
    }
    const uint8_t* data = block + 4 * nch;
    // Data: for each group of 8 samples (4 bytes) per channel, channels alternate. 8 groups per channel.
    for (int g = 0; g < 8; ++g) {
        for (int c = 0; c < nch; ++c) {
            const uint8_t* p = data + (g * nch + c) * 4;
            for (int b = 0; b < 4; ++b) {
                for (int half = 0; half < 2; ++half) {
                    const unsigned nib = half == 0 ? (p[b] & 0x0F) : (p[b] >> 4);
                    const int frame = 1 + g * 8 + b * 2 + half;
                    out[frame * nch + c] = ima_decode_nibble(st[c], nib);
                }
            }
        }
    }
}

size_t xadpcm_decode(const uint8_t* data, size_t bytes, int channels, std::vector<int16_t>& out) {
    const int nch = channels == 2 ? 2 : 1;
    const size_t bb = xadpcm_block_bytes(nch);
    const size_t blocks = bytes / bb;
    const size_t base = out.size();
    out.resize(base + blocks * kXadpcmSamplesPerBlock * nch);
    for (size_t b = 0; b < blocks; ++b)
        xadpcm_decode_block(data + b * bb, nch, out.data() + base + b * kXadpcmSamplesPerBlock * nch);
    return blocks * kXadpcmSamplesPerBlock;
}

}  // namespace ngb::platform

// SPDX-License-Identifier: GPL-3.0-or-later
// Xbox ADPCM (WAVE format tag 0x0069) decoder. Implemented from public documentation only:
//  - IMA ADPCM algorithm, step table (89 entries, 7..32767) and index table: the IMA Digital Audio Focus and
//    Technical Working Groups "Recommended Practices for Enhancing Digital Audio Compatibility in Multimedia Systems"
//    (rev 3.00, 1992), as reproduced by https://wiki.multimedia.cx/index.php/IMA_ADPCM (fetched 2026-12; table values
//    cross-checked in tests by monotonicity, bounds and the known endpoints).
//  - Block layout: https://wiki.multimedia.cx/index.php/Microsoft_IMA_ADPCM (4-byte header per channel: s16le
//    predictor, u8 step index, u8 reserved; nibbles low-first; stereo = two headers then 4-byte (8-nibble) groups
//    alternating left, right).
//  - Xbox specifics: https://xboxdevwiki.net/Xbox_ADPCM : format 0x0069, same algorithm and tables as IMA, 64 nibbles
//    per block per channel (fmt extra data 0x0040), block align 36 (mono) / 72 (stereo), so 65 output samples per
//    channel per block (1 header predictor + 64 decoded). The wiki marks its layout tables "FIXME": the stereo layout
//    here follows the Microsoft IMA rule above and is UNVERIFIED against a real Xbox stream until a game asset can be
//    checked locally by the user.
// No code was copied. Tests encode their own synthetic data with an independently written encoder.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace ngb::platform {

constexpr int kXadpcmNibblesPerBlock = 64;
constexpr int kXadpcmSamplesPerBlock = 65;  // per channel
constexpr size_t kXadpcmBlockBytesPerChannel = 36;

extern const int16_t kImaStepTable[89];
extern const int8_t kImaIndexTable[8];

struct ImaState { int predictor = 0; int index = 0; };
// Decode one 4-bit code, updating the state; returns the new sample.
int16_t ima_decode_nibble(ImaState& s, unsigned nibble);

size_t xadpcm_block_bytes(int channels);  // 36 or 72

// Decodes one block (channels 1 or 2) into 65 frames of interleaved s16. `block` must hold xadpcm_block_bytes bytes.
void xadpcm_decode_block(const uint8_t* block, int channels, int16_t* out_interleaved);

// Decodes whole blocks; a trailing partial block is ignored. Returns frames appended to `out` (interleaved).
size_t xadpcm_decode(const uint8_t* data, size_t bytes, int channels, std::vector<int16_t>& out);

}  // namespace ngb::platform

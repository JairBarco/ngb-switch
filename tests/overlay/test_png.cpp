// SPDX-License-Identifier: GPL-3.0-or-later
#define NGB_TEST_NAME "overlay_png"
#include "../platform/check.hpp"

#include <cstring>
#include <string>
#include <vector>

#include "../../src/overlay/png.hpp"

using namespace ngb::overlay;

static Color fixture_px(int x, int y) {
    return Color{static_cast<std::uint8_t>(((x * 37 + y * 11) ^ (x * y)) & 255), static_cast<std::uint8_t>((x * 5 + y * 9) & 255),
                 static_cast<std::uint8_t>((x / 3 * 40 + y / 5 * 20) & 255), static_cast<std::uint8_t>((x + y) % 7 ? 255 : 128)};
}

static bool matches_fixture(const Image& img) {
    if (img.w != 48 || img.h != 48) return false;
    for (int y = 0; y < 48; ++y)
        for (int x = 0; x < 48; ++x)
            if (!(img.at(x, y) == fixture_px(x, y))) return false;
    return true;
}

TEST(checksums_known_vectors) {
    const char* s = "123456789";
    CHECK(crc32(reinterpret_cast<const std::uint8_t*>(s), 9) == 0xCBF43926u);
    const char* w = "Wikipedia";
    CHECK(adler32(reinterpret_cast<const std::uint8_t*>(w), 9) == 0x11E60398u);
    CHECK(adler32(nullptr, 0) == 1);
}

TEST(round_trip_various_sizes) {
    unsigned rng = 7;
    for (auto wh : {std::pair<int, int>{1, 1}, {3, 2}, {17, 5}, {64, 64}, {300, 200}}) {
        Image img(wh.first, wh.second);
        for (int y = 0; y < img.h; ++y)
            for (int x = 0; x < img.w; ++x) {
                rng = rng * 1103515245u + 12345u;
                bool noisy = (x + y) % 3 == 0;
                img.set(x, y, Color{static_cast<std::uint8_t>(noisy ? rng >> 16 : x), static_cast<std::uint8_t>(y),
                                    static_cast<std::uint8_t>(noisy ? rng >> 8 : 7), static_cast<std::uint8_t>(noisy ? 255 : 17)});
            }
        std::vector<std::uint8_t> png = encode_png(img);
        Image back;
        std::string err;
        CHECK(decode_png(png.data(), png.size(), &back, &err));
        CHECK(back.w == img.w && back.h == img.h && back.rgba == img.rgba);
    }
}

TEST(flat_image_compresses_well) {
    Image img(1280, 720, Color{10, 20, 30, 255});
    std::vector<std::uint8_t> png = encode_png(img);
    CHECK(png.size() < 30000);
    Image back;
    CHECK(decode_png(png.data(), png.size(), &back));
    CHECK(back.rgba == img.rgba);
}

TEST(encoder_is_deterministic_and_well_formed) {
    Image img(33, 21);
    for (int y = 0; y < 21; ++y) for (int x = 0; x < 33; ++x) img.set(x, y, fixture_px(x, y));
    auto a = encode_png(img), b = encode_png(img);
    CHECK(a == b);
    static const std::uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    CHECK(std::memcmp(a.data(), sig, 8) == 0);
    CHECK(std::memcmp(a.data() + 12, "IHDR", 4) == 0);
    CHECK(std::memcmp(a.data() + a.size() - 8, "IEND", 4) == 0);
}

TEST(decodes_dynamic_huffman_and_all_filters) {
    // fixture made with a general-purpose zlib at level 9 (dynamic Huffman block), rows use filters 0-4 in turn
    std::vector<std::uint8_t> bytes;
    CHECK(read_file("fixtures/dynamic-huffman.png", &bytes));
    CHECK(bytes.size() > 100);
    Image img;
    std::string err;
    CHECK(decode_png(bytes.data(), bytes.size(), &img, &err));
    CHECK(matches_fixture(img));
}

TEST(decodes_stored_blocks) {
    std::vector<std::uint8_t> bytes;
    CHECK(read_file("fixtures/stored.png", &bytes));
    Image img;
    CHECK(decode_png(bytes.data(), bytes.size(), &img));
    CHECK(matches_fixture(img));
}

TEST(rejects_damage) {
    Image img(16, 16, Color{1, 2, 3, 255});
    std::vector<std::uint8_t> png = encode_png(img);
    Image out;
    std::string err;
    std::vector<std::uint8_t> bad = png;
    bad[0] = 0;
    CHECK(!decode_png(bad.data(), bad.size(), &out, &err));
    bad = png;
    bad[bad.size() / 2] ^= 0x55;  // inside IDAT: CRC fails
    CHECK(!decode_png(bad.data(), bad.size(), &out, &err));
    CHECK(err.find("CRC") != std::string::npos);
    CHECK(!decode_png(png.data(), 20, &out, &err));  // truncated
    CHECK(!decode_png(png.data(), 0, &out, &err));
    CHECK(!decode_png(nullptr, 0, &out, &err));
}

TEST(file_helpers) {
    std::vector<std::uint8_t> data = {1, 2, 3, 250};
    CHECK(write_file("build_test_tmp.bin", data));
    std::vector<std::uint8_t> back;
    CHECK(read_file("build_test_tmp.bin", &back));
    CHECK(back == data);
    std::remove("build_test_tmp.bin");
    CHECK(!read_file("does/not/exist.bin", &back));
}

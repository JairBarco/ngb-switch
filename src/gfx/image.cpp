// SPDX-License-Identifier: GPL-3.0-or-later
// PNG container layout from the PNG specification (W3C, https://www.w3.org/TR/png/) and the zlib/deflate stored
// block format from RFC 1950/1951; written for this project.
#include "image.hpp"

#include "hash.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <sstream>

namespace ngb::gfx {

std::vector<std::uint8_t> encode_pam(const Image& img) {
    std::ostringstream hdr;
    hdr << "P7\nWIDTH " << img.w << "\nHEIGHT " << img.h << "\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n";
    std::string h = hdr.str();
    std::vector<std::uint8_t> out(h.begin(), h.end());
    out.insert(out.end(), img.rgba.begin(), img.rgba.end());
    return out;
}

bool decode_pam(const std::vector<std::uint8_t>& d, Image* out) {
    const std::string end = "ENDHDR\n";
    auto it = std::search(d.begin(), d.end(), end.begin(), end.end());
    if (d.size() < 3 || d[0] != 'P' || d[1] != '7' || it == d.end()) return false;
    std::istringstream is(std::string(d.begin(), it));
    std::string magic, key;
    is >> magic;
    int w = -1, h = -1, depth = -1, maxval = -1;
    std::string tupl;
    while (is >> key) {
        if (key == "WIDTH") is >> w;
        else if (key == "HEIGHT") is >> h;
        else if (key == "DEPTH") is >> depth;
        else if (key == "MAXVAL") is >> maxval;
        else if (key == "TUPLTYPE") is >> tupl;
        else return false;
    }
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384 || depth != 4 || maxval != 255) return false;
    std::size_t off = static_cast<std::size_t>(it - d.begin()) + end.size();
    std::size_t n = static_cast<std::size_t>(w) * h * 4;
    if (d.size() - off != n) return false;
    *out = Image(w, h);
    std::copy(d.begin() + static_cast<std::ptrdiff_t>(off), d.end(), out->rgba.begin());
    return true;
}

namespace {
void be32(std::vector<std::uint8_t>& v, std::uint32_t x) {
    v.push_back(static_cast<std::uint8_t>(x >> 24));
    v.push_back(static_cast<std::uint8_t>(x >> 16));
    v.push_back(static_cast<std::uint8_t>(x >> 8));
    v.push_back(static_cast<std::uint8_t>(x));
}
void chunk(std::vector<std::uint8_t>& png, const char* type, const std::vector<std::uint8_t>& data) {
    be32(png, static_cast<std::uint32_t>(data.size()));
    std::vector<std::uint8_t> td(type, type + 4);
    td.insert(td.end(), data.begin(), data.end());
    png.insert(png.end(), td.begin(), td.end());
    be32(png, crc32(td.data(), td.size()));
}
}  // namespace

std::vector<std::uint8_t> encode_png(const Image& img) {
    std::vector<std::uint8_t> raw;
    raw.reserve(static_cast<std::size_t>(img.h) * (img.w * 4 + 1));
    for (int y = 0; y < img.h; ++y) {
        raw.push_back(0);  // filter: none
        const std::uint8_t* row = img.px(0, y);
        raw.insert(raw.end(), row, row + img.w * 4);
    }
    std::vector<std::uint8_t> z = {0x78, 0x01};
    std::size_t pos = 0;
    do {
        std::size_t n = std::min<std::size_t>(65535, raw.size() - pos);
        bool last = pos + n == raw.size();
        z.push_back(last ? 1 : 0);
        z.push_back(static_cast<std::uint8_t>(n));
        z.push_back(static_cast<std::uint8_t>(n >> 8));
        z.push_back(static_cast<std::uint8_t>(~n));
        z.push_back(static_cast<std::uint8_t>((~n) >> 8));
        z.insert(z.end(), raw.begin() + static_cast<std::ptrdiff_t>(pos), raw.begin() + static_cast<std::ptrdiff_t>(pos + n));
        pos += n;
    } while (pos < raw.size());
    std::uint32_t a = 1, b = 0;
    for (std::uint8_t c : raw) {
        a = (a + c) % 65521;
        b = (b + a) % 65521;
    }
    be32(z, (b << 16) | a);
    std::vector<std::uint8_t> png = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    std::vector<std::uint8_t> ihdr;
    be32(ihdr, static_cast<std::uint32_t>(img.w));
    be32(ihdr, static_cast<std::uint32_t>(img.h));
    ihdr.insert(ihdr.end(), {8, 6, 0, 0, 0});  // 8-bit RGBA
    chunk(png, "IHDR", ihdr);
    chunk(png, "IDAT", z);
    chunk(png, "IEND", {});
    return png;
}

bool write_file_bytes(const std::string& path, const std::vector<std::uint8_t>& data) {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    bool ok = data.empty() || std::fwrite(data.data(), 1, data.size(), f) == data.size();
    return (std::fclose(f) == 0) && ok;
}

bool read_file_bytes(const std::string& path, std::vector<std::uint8_t>* data) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    data->clear();
    std::uint8_t buf[65536];
    std::size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) data->insert(data->end(), buf, buf + n);
    bool ok = !std::ferror(f);
    std::fclose(f);
    return ok;
}

CompareResult compare_images(const Image& a, const Image& b, const std::vector<std::uint8_t>* mask, int tol) {
    CompareResult r;
    if (a.w != b.w || a.h != b.h) {
        r.size_mismatch = true;
        return r;
    }
    double sum = 0;
    for (int y = 0; y < a.h; ++y)
        for (int x = 0; x < a.w; ++x) {
            std::size_t i = static_cast<std::size_t>(y) * a.w + x;
            if (mask && (*mask)[i]) {
                ++r.masked;
                continue;
            }
            ++r.compared;
            int worst = 0;
            for (int c = 0; c < 4; ++c) {
                int d = std::abs(int(a.px(x, y)[c]) - int(b.px(x, y)[c]));
                worst = std::max(worst, d);
                sum += d;
            }
            r.max_delta = std::max(r.max_delta, worst);
            if (worst > tol) ++r.over_tolerance;
        }
    r.mean_delta = r.compared ? sum / (4.0 * r.compared) : 0;
    return r;
}

Image diff_image(const Image& a, const Image& b, const std::vector<std::uint8_t>* mask, int tol) {
    Image d(a.w, a.h);
    if (a.w != b.w || a.h != b.h) return d;
    for (int y = 0; y < a.h; ++y)
        for (int x = 0; x < a.w; ++x) {
            std::uint8_t* o = d.px(x, y);
            std::size_t i = static_cast<std::size_t>(y) * a.w + x;
            o[3] = 255;
            if (mask && (*mask)[i]) {
                o[0] = 0; o[1] = 0; o[2] = 96;
                continue;
            }
            int worst = 0;
            for (int c = 0; c < 3; ++c) {
                int v = std::abs(int(a.px(x, y)[c]) - int(b.px(x, y)[c]));
                worst = std::max(worst, v);
                o[c] = static_cast<std::uint8_t>(std::min(255, v * 8));
            }
            worst = std::max(worst, std::abs(int(a.px(x, y)[3]) - int(b.px(x, y)[3])));
            if (worst > tol) o[0] = 255;
        }
    return d;
}

Image box_downscale(const Image& img, int f) {
    Image o(img.w / f, img.h / f);
    for (int y = 0; y < o.h; ++y)
        for (int x = 0; x < o.w; ++x)
            for (int c = 0; c < 4; ++c) {
                int s = 0;
                for (int j = 0; j < f; ++j)
                    for (int i = 0; i < f; ++i) s += img.px(x * f + i, y * f + j)[c];
                o.px(x, y)[c] = static_cast<std::uint8_t>((s + f * f / 2) / (f * f));
            }
    return o;
}

std::vector<std::uint8_t> box_downscale_mask(const std::vector<std::uint8_t>& m, int w, int h, int f) {
    std::vector<std::uint8_t> o(static_cast<std::size_t>(w / f) * (h / f), 0);
    for (int y = 0; y < h / f; ++y)
        for (int x = 0; x < w / f; ++x)
            for (int j = 0; j < f; ++j)
                for (int i = 0; i < f; ++i)
                    if (m[static_cast<std::size_t>(y * f + j) * w + (x * f + i)]) o[static_cast<std::size_t>(y) * (w / f) + x] = 1;
    return o;
}

}  // namespace ngb::gfx

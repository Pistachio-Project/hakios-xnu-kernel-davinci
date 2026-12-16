// The glyph-chain digest (plugin/glyph_dump.h, boot-arg metal_glyphdump=N): that it reads the texels it says at odd widths and
// at pitches longer than the row, never reads a row's padding, and counts a streak (a column that does not change over the rows)
// as a "const column". Set GDUMP_SHOW=1 to see the lines of the 573-wide planes.
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "test.hpp"

#include "../plugin/glyph_dump.h"

namespace {

struct Lines {
    std::vector<std::string> v;
};

void collect(void* ctx, const char* line) {
    static_cast<Lines*>(ctx)->v.push_back(line);
}

uint16_t toHalf(float f) {   // exact for the small integers the tests use
    if (f == 0) return 0;
    int e;
    const float m = std::frexp(std::fabs(f), &e);   // m in [0.5, 1)
    const unsigned mant = unsigned(std::lround((m * 2 - 1) * 1024));
    return uint16_t((f < 0 ? 0x8000 : 0) | ((e + 14) << 10) | mant);
}

// the quantiser as the test expects it of a value in [lo, hi]
char glyphOf(float v, float lo, float hi) {
    const char* digits = "0123456789abcdefghijklmnopqrstuvwxyz";
    int q = hi > lo ? int((v - lo) / (hi - lo) * 35.999f) : 0;
    return digits[q < 0 ? 0 : q > 35 ? 35 : q];
}

// a plane of W x H texels of BPP bytes at PITCH, its padding poisoned with NaN-looking bytes, each texel set by F(x, y)
template <class F>
std::vector<uint8_t> make(unsigned w, unsigned h, unsigned bpp, uint64_t pitch, F f) {
    std::vector<uint8_t> bytes(pitch * h, 0xff);
    for (unsigned y = 0; y < h; y++) {
        for (unsigned x = 0; x < w; x++) f(&bytes[y * pitch + x * bpp], x, y);
    }
    return bytes;
}

const std::string* findLine(const Lines& l, const std::string& needle) {
    for (const std::string& s : l.v) {
        if (s.find(needle) != std::string::npos) return &s;
    }
    return nullptr;
}

}  // namespace

// RG32Float coverage, green channel: value = x + 1000 * (y % 2 == 0), so the column of a sample says its x, and rows differ
TEST(glyph_dump_reads_the_green_of_an_rg32float_plane_at_odd_widths_and_pitches) {
    for (unsigned w : {566u, 569u, 573u}) {
        for (uint64_t pitch : {uint64_t(w) * 8, uint64_t(w) * 8 + 24, uint64_t(4608)}) {
            const unsigned h = 40;
            // texel (0, 0) is the background 0 in both channels; elsewhere G = x + 1 (the column) and R is poison
            std::vector<uint8_t> bytes = make(w, h, 8, pitch, [](uint8_t* t, unsigned x, unsigned y) {
                const float r = 1e30f, g = (x == 0 && y == 0) ? 0.0f : float(x + 1);
                std::memcpy(t, &r, 4);
                std::memcpy(t + 4, &g, 4);
            });
            gdump_plane p{bytes.data(), pitch, w, h, 8, 105, 1, 0};
            CHECK_EQ(gdump_default_channel(105), 1u);
            // the texel reader itself: the right channel at the right place, none of the padding
            CHECK(gdump_texel(&p, 0, 0) == 0.0f);
            CHECK(gdump_texel(&p, w - 1, h - 1) == float(w));
            CHECK(gdump_texel(&p, 17, 3) == 18.0f);
            Lines out;
            gdump_digest(&p, "t", collect, &out);
            // 1 header + 12 grid rows + 2 column lines + 1 summary
            CHECK_EQ(out.v.size(), size_t(16));
            // every texel past (0,0) differs from the corner: the area is the whole plane except it starts at (1,0)... no:
            // column 0 holds 1 below row 0, so it differs too; the area is x0-(w-1) y0-(h-1)
            CHECK(findLine(out, "area x0-" + std::to_string(w - 1) + " y0-" + std::to_string(h - 1)) != nullptr);
            CHECK(findLine(out, "range 0.." + std::to_string(w)) != nullptr);
            // the grid: row 0 of the area is at y = 40 * 1/24 -> 1; column c at x = (2c+1) * w / 96; its glyph is that x + 1 in 0..w
            const std::string* g0 = findLine(out, " g00 ");
            CHECK(g0 != nullptr);
            if (g0 != nullptr) {
                const std::string cells = g0->substr(g0->size() - GDUMP_COLS);
                for (unsigned c = 0; c < GDUMP_COLS; c++) {
                    const unsigned sx = unsigned((2ull * c + 1) * w / 96);
                    CHECK(cells[c] == glyphOf(float(sx + 1), 0.0f, float(w)));
                }
            }
            // every column is constant over its rows but column 0 (which holds 0 in row 0 and 1 below)
            CHECK(findLine(out, "const columns " + std::to_string(w - 1) + " of " + std::to_string(w)) != nullptr);
        }
    }
}

// a streak: one column of an R16Float distance field that is the same in every row while its neighbours vary by row
TEST(glyph_dump_counts_the_columns_that_do_not_change_over_the_rows) {
    const unsigned w = 569, h = 61, streak = 123;
    const uint64_t pitch = 1152;
    std::vector<uint8_t> bytes = make(w, h, 2, pitch, [&](uint8_t* t, unsigned x, unsigned y) {
        const float v = x == streak ? 7.0f : float(1 + (x + y) % 5);   // 1..5 and the streak 7
        const uint16_t hv = toHalf(v);
        std::memcpy(t, &hv, 2);
    });
    gdump_plane p{bytes.data(), pitch, w, h, 2, 25, 0, 0};
    CHECK(gdump_texel(&p, streak, 5) == 7.0f);
    CHECK(gdump_texel(&p, 4, 9) == float(1 + (4 + 9) % 5));
    Lines out;
    gdump_digest(&p, "cb1 p0 c0", collect, &out);
    CHECK(findLine(out, "cb1 p0 c0 f25 569x61 pitch 1152 bpp 2 ch 0") != nullptr);
    CHECK(findLine(out, "const columns 1 of 569") != nullptr);
    // the pair for the streak column is '(7,7)' on the scale 1..7: 'zz'; its neighbours are (1,5)-ish ranges, never 'zz'
    const std::string* line = findLine(out, "cols 100-199");
    CHECK(line != nullptr);
    if (line != nullptr) {
        const std::string pairs = line->substr(line->size() - 2 * GDUMP_STREAK_LINE);
        const unsigned k = streak - 100;
        CHECK(pairs.substr(2 * k, 2) == "zz");
        CHECK(pairs.substr(2 * (k - 1), 2) != "zz");
        CHECK(pairs.substr(2 * (k + 1), 2) != "zz");
    }
    if (std::getenv("GDUMP_SHOW")) {
        for (const std::string& s : out.v) std::fprintf(stderr, "%s\n", s.c_str());
    }
}

// the stencil plane: S8 rows at the 128-byte pitch, 0 or 1; the digest shows the values themselves
TEST(glyph_dump_reads_an_s8_plane_at_its_128_byte_pitch) {
    for (unsigned w : {566u, 569u, 573u}) {
        const uint64_t pitch = (uint64_t(w) + 127) / 128 * 128;
        const unsigned h = 33;
        std::vector<uint8_t> bytes = make(w, h, 1, pitch, [](uint8_t* t, unsigned x, unsigned y) { *t = (x >= 100 && x < 400 && y >= 8 && y < 24) ? 1 : 0; });
        gdump_plane p{bytes.data(), pitch, w, h, 1, 261, 0, 1};
        Lines out;
        gdump_digest(&p, "s", collect, &out);
        CHECK(findLine(out, "area x100-399 y8-23") != nullptr);
        const std::string* g = findLine(out, " g05 ");
        CHECK(g != nullptr);
        if (g != nullptr) CHECK(g->substr(g->size() - GDUMP_COLS) == std::string(GDUMP_COLS, '1'));
        // 566 + 569 + 573 wide: the columns outside the box are constant 0, the ones inside vary with the rows
        CHECK(findLine(out, "const columns " + std::to_string(w - 300) + " of " + std::to_string(w) + ", 0 of 300") != nullptr);
        if (w == 573 && std::getenv("GDUMP_SHOW")) {
            for (const std::string& s : out.v) std::fprintf(stderr, "%s\n", s.c_str());
        }
    }
}

// RGBA16Float and the 550 row stored as it: alpha, the channel that matters to the colour passes
TEST(glyph_dump_reads_the_alpha_of_an_rgba16float_plane) {
    const unsigned w = 573, h = 20;
    const uint64_t pitch = 4608;
    std::vector<uint8_t> bytes = make(w, h, 8, pitch, [](uint8_t* t, unsigned x, unsigned y) {
        const uint16_t px[4] = {toHalf(1), toHalf(2), toHalf(3), toHalf(float((x + y) % 4))};
        std::memcpy(t, px, 8);
    });
    for (unsigned format : {115u, 550u}) {
        gdump_plane p{bytes.data(), pitch, w, h, 8, format, gdump_default_channel(format), 0};
        CHECK_EQ(p.channel, 3u);
        CHECK(gdump_texel(&p, 572, 19) == float((572 + 19) % 4));
        CHECK(gdump_texel(&p, 0, 0) == 0.0f);
        CHECK(gdump_texel(&p, 1, 0) == 1.0f);
        p.channel = 1;
        CHECK(gdump_texel(&p, 300, 7) == 2.0f);
    }
}

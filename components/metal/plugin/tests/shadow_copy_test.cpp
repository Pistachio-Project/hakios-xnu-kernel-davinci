// The shadow copy's merge back into its surface (plugin/shadow_copy.h): only the bytes the copy changed go back.
#include "test.hpp"

#include "../plugin/shadow_copy.h"

#include <cstring>

namespace {

const size_t kRow = 8, kRows = 4, kBytes = kRow * kRows;

bool same(const uint8_t *a, const uint8_t *b) { return std::memcmp(a, b, kBytes) == 0; }

}  // namespace

TEST(shadow_merge_drawing_goes_into_surface) {
    uint8_t base[kBytes] = {}, now[kBytes] = {}, surface[kBytes] = {}, want[kBytes] = {};
    now[1 * kRow + 3] = 7;   // the drawing: one byte in row 1
    want[1 * kRow + 3] = 7;
    shadow_merge(surface, now, base, kRow, kRows);
    CHECK(same(surface, want));
}

TEST(shadow_merge_other_writers_changes_stay) {
    uint8_t base[kBytes] = {}, now[kBytes] = {}, surface[kBytes] = {}, want[kBytes] = {};
    surface[0 * kRow + 5] = 9;                    // another writer's byte, in row 0
    for (size_t i = 0; i < kRow; i++) surface[2 * kRow + i] = 4;   // and a whole row of another writer's
    now[1 * kRow + 3] = 7;                        // the drawing, in row 1
    want[0 * kRow + 5] = 9;
    for (size_t i = 0; i < kRow; i++) want[2 * kRow + i] = 4;
    want[1 * kRow + 3] = 7;
    shadow_merge(surface, now, base, kRow, kRows);
    CHECK(same(surface, want));
}

TEST(shadow_merge_same_byte_takes_the_drawing) {
    uint8_t base[kBytes] = {}, now[kBytes] = {}, surface[kBytes] = {}, want[kBytes] = {};
    surface[1 * kRow + 3] = 5;   // changed by both: the copy's drawing wins
    now[1 * kRow + 3] = 7;
    want[1 * kRow + 3] = 7;
    shadow_merge(surface, now, base, kRow, kRows);
    CHECK(same(surface, want));
}

TEST(shadow_merge_edges) {
    uint8_t base[kBytes] = {}, now[kBytes] = {}, surface[kBytes] = {}, want[kBytes] = {};
    now[0] = 1;                  // first byte of the first row
    now[kRow - 1] = 2;           // last byte of the first row
    now[2 * kRow - 1] = 3;       // last byte of the second row
    now[kBytes - 1] = 4;         // last byte of the last row
    want[0] = 1;
    want[kRow - 1] = 2;
    want[2 * kRow - 1] = 3;
    want[kBytes - 1] = 4;
    shadow_merge(surface, now, base, kRow, kRows);
    CHECK(same(surface, want));
}

TEST(shadow_merge_nothing_changed_writes_nothing) {
    uint8_t base[kBytes], now[kBytes], surface[kBytes], before[kBytes];
    for (size_t i = 0; i < kBytes; i++) {
        base[i] = now[i] = (uint8_t)(i * 3);
        surface[i] = before[i] = 0xee;   // another writer's bytes, all of them
    }
    shadow_merge(surface, now, base, kRow, kRows);
    CHECK(same(surface, before));
}

// The capability probe's deny list and seen set (plugin/hm_caps.h; metal_caps_deny=, metal_caps_log=).
#include <cstdio>

#include "test.hpp"

#include "../plugin/hm_caps.h"

TEST(caps_deny_matches_image_substring_and_family) {
    hm_caps_deny d;
    hm_caps_deny_parse(&d, "MetalPerformanceShaders:1005,1006,3002;Other:1002");
    CHECK_EQ(d.images, 2u);
    CHECK(hm_caps_denied(&d, "MetalPerformanceShaders", 1006));
    CHECK(hm_caps_denied(&d, "libMetalPerformanceShaders.dylib", 3002));
    CHECK(!hm_caps_denied(&d, "MetalPerformanceShaders", 1002));
    CHECK(hm_caps_denied(&d, "Other", 1002));
    CHECK(!hm_caps_denied(&d, "QuartzCore", 1006));
}

TEST(caps_deny_empty_and_malformed_do_nothing) {
    hm_caps_deny d;
    hm_caps_deny_parse(&d, "");
    CHECK_EQ(d.images, 0u);
    CHECK(!hm_caps_denied(&d, "MetalPerformanceShaders", 1006));
    hm_caps_deny_parse(&d, "nocolon;:1005;Img:;Img2:x,y;Good:7");
    CHECK_EQ(d.images, 1u);
    CHECK(hm_caps_denied(&d, "Good", 7));
    hm_caps_deny_parse(&d, "A:1 B:2");   // stops at the space: the next boot-arg is not ours
    CHECK_EQ(d.images, 1u);
    CHECK(!hm_caps_denied(&d, "B", 2));
}

TEST(caps_deny_is_bounded) {
    hm_caps_deny d;
    hm_caps_deny_parse(&d, "A:1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18;B:99999999999999999999");
    CHECK_EQ(d.entry[0].families, (unsigned)HM_CAPS_DENY_FAMILIES);
    CHECK(!hm_caps_denied(&d, "A", 17));
    CHECK_EQ(d.images, 2u);
    CHECK(hm_caps_denied(&d, "B", 0xffffff));
}

TEST(caps_seen_logs_each_line_once_and_caps) {
    static hm_caps_seen s;
    s = hm_caps_seen{};
    CHECK(hm_caps_seen_add(&s, "MPS supportsFamily 1006 -> 1"));
    CHECK(!hm_caps_seen_add(&s, "MPS supportsFamily 1006 -> 1"));
    CHECK(hm_caps_seen_add(&s, "MPS supportsFamily 1006 -> 0"));
    for (int i = 0; i < 1000; i++) {
        char line[64];
        snprintf(line, sizeof(line), "x %d", i);
        hm_caps_seen_add(&s, line);
    }
    CHECK_EQ(s.count, (unsigned)HM_CAPS_SEEN_MAX);
    CHECK(!hm_caps_seen_add(&s, "one more"));
}

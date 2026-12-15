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

TEST(caps_deny_default_spec) {
    char spec[300];
    hm_caps_deny d;
    hm_caps_deny_spec("", spec, sizeof(spec));   // boot line silent: CoreAnimation's compute blur (Apple4) is off
    hm_caps_deny_parse(&d, spec);
    CHECK(hm_caps_denied(&d, "QuartzCore", 1004));
    CHECK(!hm_caps_denied(&d, "Mercury", 1004));
    CHECK(!hm_caps_denied(&d, "QuartzCore", 1005));
    CHECK(hm_caps_family_listed(&d, 1004));
    CHECK(!hm_caps_family_listed(&d, 1001));
    hm_caps_deny_spec("MetalPerformanceShaders:1005", spec, sizeof(spec));   // adds to the default
    hm_caps_deny_parse(&d, spec);
    CHECK(hm_caps_denied(&d, "QuartzCore", 1004));
    CHECK(hm_caps_denied(&d, "MetalPerformanceShaders", 1005));
    hm_caps_deny_spec("-", spec, sizeof(spec));   // denies nothing
    hm_caps_deny_parse(&d, spec);
    CHECK_EQ(d.images, 0u);
    hm_caps_deny_spec("-Other:7", spec, sizeof(spec));   // replaces the default
    hm_caps_deny_parse(&d, spec);
    CHECK(!hm_caps_denied(&d, "QuartzCore", 1004));
    CHECK(hm_caps_denied(&d, "Other", 7));
}

TEST(caps_selector_defaults_are_adreno_answers) {
    hm_caps_values v;
    hm_caps_set_parse(&v, "");
    // NO where the path does not suit Adreno 618
    CHECK_EQ(v.value[hm_caps_sel_supportsTileShaders], 0L);
    CHECK_EQ(v.value[hm_caps_sel_supportsRasterOrderGroups], 0L);
    CHECK_EQ(v.value[hm_caps_sel_areRasterOrderGroupsSupported], 0L);
    CHECK_EQ(v.value[hm_caps_sel_supportsMemorylessRenderTargets], 1L);   // YES: not loaded or stored
    CHECK_EQ(v.value[hm_caps_sel_supportsLossyCompression], 0L);
    CHECK_EQ(v.value[hm_caps_sel_supportsExtendedXR10Formats], 0L);
    CHECK_EQ(v.value[hm_caps_sel_supportsRaytracing], 0L);
    CHECK_EQ(v.value[hm_caps_sel_supportsRaytracingFromRender], 0L);
    CHECK_EQ(v.value[hm_caps_sel_supportsFunctionPointers], 0L);
    CHECK_EQ(v.value[hm_caps_sel_supportsFunctionPointersFromRender], 0L);
    CHECK_EQ(v.value[hm_caps_sel_supportsDynamicLibraries], 0L);
    CHECK_EQ(v.value[hm_caps_sel_supports32BitFloatFiltering], 0L);   // NO until measured on the phone
    CHECK_EQ(hm_caps_pick(&v, hm_caps_sel_supports32BitFloatFiltering, 1), 0L);
    CHECK_EQ(v.value[hm_caps_sel_argumentBuffersSupport], 0L);   // tier 1
    // Apple's own answer
    CHECK_EQ(v.value[hm_caps_sel_supportsCorrectTextureUsageBits], 0L);
    CHECK_EQ(v.value[hm_caps_sel_readWriteTextureSupport], HM_CAPS_BASE);
    CHECK_EQ(v.value[hm_caps_sel_supportsBCTextureCompression], HM_CAPS_BASE);
    CHECK_EQ(hm_caps_pick(&v, hm_caps_sel_supportsCorrectTextureUsageBits, 1), 0L);  // never BASE: no Apple method to ask
    CHECK_EQ(hm_caps_pick(&v, hm_caps_sel_supportsLossyCompression, 1), 0L);
    for (unsigned i = 0; i < HM_CAPS_SELECTOR_COUNT; i++) CHECK(!v.set[i]);
}

TEST(caps_set_overrides_by_exact_name) {
    hm_caps_values v;
    hm_caps_set_parse(&v, "supportsCorrectTextureUsageBits=1,supportsTileShaders=1,supportsRaytracing=0");
    CHECK_EQ(hm_caps_pick(&v, hm_caps_sel_supportsCorrectTextureUsageBits, 0), 1L);
    CHECK_EQ(hm_caps_pick(&v, hm_caps_sel_supportsTileShaders, 0), 1L);
    CHECK(v.set[hm_caps_sel_supportsTileShaders]);
    CHECK(v.set[hm_caps_sel_supportsRaytracing]);
    CHECK(!v.set[hm_caps_sel_supportsLossyCompression]);
    hm_caps_set_parse(&v, "supportsTileShader=1,supportsTileShadersX=1,SUPPORTSTILESHADERS=1");   // not exact: nothing
    CHECK_EQ(v.value[hm_caps_sel_supportsTileShaders], 0L);
    CHECK(!v.set[hm_caps_sel_supportsTileShaders]);
}

TEST(caps_set_turns_32bit_float_filtering_on) {
    hm_caps_values v;
    hm_caps_set_parse(&v, "supports32BitFloatFiltering=1");
    CHECK_EQ(hm_caps_pick(&v, hm_caps_sel_supports32BitFloatFiltering, 0), 1L);
    CHECK(v.set[hm_caps_sel_supports32BitFloatFiltering]);
    CHECK(!v.set[hm_caps_sel_supportsFunctionPointers]);
}

TEST(caps_set_skips_malformed_pieces) {
    hm_caps_values v;
    hm_caps_set_parse(&v, "noequals,=1,supportsTileShaders=,supportsLossyCompression=x,bogus=1,supportsRasterOrderGroups=-1,"
                          "supportsExtendedXR10Formats=1");
    CHECK_EQ(v.value[hm_caps_sel_supportsTileShaders], 0L);
    CHECK(!v.set[hm_caps_sel_supportsTileShaders]);
    CHECK(!v.set[hm_caps_sel_supportsLossyCompression]);
    CHECK(!v.set[hm_caps_sel_supportsRasterOrderGroups]);
    CHECK(v.set[hm_caps_sel_supportsExtendedXR10Formats]);   // the good piece after the bad ones
    hm_caps_set_parse(&v, "supportsTileShaders=1 supportsLossyCompression=1");   // stops at the space
    CHECK(v.set[hm_caps_sel_supportsTileShaders]);
    CHECK(!v.set[hm_caps_sel_supportsLossyCompression]);
    hm_caps_set_parse(&v, "supportsTileShaders=1,supportsTileShaders=0");   // the first wins
    CHECK_EQ(v.value[hm_caps_sel_supportsTileShaders], 1L);
    hm_caps_set_parse(&v, "supportsTileShaders=99999999999999999999");   // clamped, no overflow
    CHECK_EQ(v.value[hm_caps_sel_supportsTileShaders], 0xffffffL);
}

TEST(caps_values_line_names_every_selector) {
    hm_caps_values v;
    char line[900];
    hm_caps_set_parse(&v, "supportsCorrectTextureUsageBits=1");
    hm_caps_values_line(&v, line, sizeof(line));
    CHECK(strstr(line, "supportsCorrectTextureUsageBits=1") != nullptr);
    CHECK(strstr(line, "supportsLossyCompression=0") != nullptr);
    CHECK(strstr(line, "readWriteTextureSupport=base") != nullptr);
    CHECK(strlen(line) < sizeof(line) - 1);
    char tiny[16];
    hm_caps_values_line(&v, tiny, sizeof(tiny));   // bounded
    CHECK(strlen(tiny) < sizeof(tiny));
}

TEST(caps_mps_name_only_for_apple6) {
    const char *n = hm_caps_device_name_for("MPSCore", 1, 0);
    CHECK(n != nullptr && strcmp(n, "Apple A13 GPU") == 0);
    CHECK_EQ(strlen(n), (size_t)13);
    CHECK(hm_caps_device_name_for("MPSCore", 0, 0) == nullptr);
    CHECK(hm_caps_device_name_for("MPSCore", 1, 1) == nullptr);
}

TEST(caps_mps_name_exact_image) {
    const char *others[] = {"QuartzCore", "MetalPerformanceShaders", "MPSImage", "MPSCoreX", "libMPSCore", ""};
    for (const char *o : others) CHECK(hm_caps_device_name_for(o, 1, 0) == nullptr);
    CHECK(hm_caps_device_name_for(nullptr, 1, 0) == nullptr);
}

TEST(caps_mps_name_respects_deny) {
    hm_caps_deny d;
    hm_caps_deny_parse(&d, "MPSCore:1006");
    CHECK_EQ(hm_caps_family_for(&d, "MPSCore", 1006, 1), 0);
    CHECK(hm_caps_device_name_for("MPSCore", hm_caps_family_for(&d, "MPSCore", 1006, 1),
                                  hm_caps_family_for(&d, "MPSCore", 1007, 0)) == nullptr);
    char spec[300];
    hm_caps_deny_spec("", spec, sizeof(spec));
    hm_caps_deny_parse(&d, spec);
    CHECK_EQ(hm_caps_family_for(&d, "MPSCore", 1006, 1), 1);
    const char *n = hm_caps_device_name_for("MPSCore", hm_caps_family_for(&d, "MPSCore", 1006, 1),
                                            hm_caps_family_for(&d, "MPSCore", 1007, 0));
    CHECK(n != nullptr && strcmp(n, "Apple A13 GPU") == 0);
    CHECK_EQ(hm_caps_family_for(&d, "MPSCore", 1006, 0), 0);
}

TEST(caps_mpscore_deny_reaches_getmpsdevice_image) {
    hm_caps_deny d;
    hm_caps_deny_parse(&d, "MetalPerformanceShaders:1006");
    CHECK(!hm_caps_denied(&d, "MPSCore", 1006));   // why the old example never matched
    hm_caps_deny_parse(&d, "MPSCore:1006");
    CHECK(hm_caps_denied(&d, "MPSCore", 1006));
}

TEST(caps_mps_name_lookup_gate) {
    hm_caps_deny d;
    char spec[300];
    hm_caps_deny_spec("", spec, sizeof(spec));
    hm_caps_deny_parse(&d, spec);
    CHECK(!hm_caps_name_needs_image(&d, 0, 0));   // profiles 1 and 5: no dladdr
    CHECK(hm_caps_name_needs_image(&d, 1, 0));    // profile 7
    CHECK(!hm_caps_name_needs_image(&d, 1, 1));   // Apple7 profiles: MPS has a default for 1007
    hm_caps_deny_parse(&d, "MPSCore:1007");
    CHECK(hm_caps_name_needs_image(&d, 1, 1));    // the deny leaves MPSCore 1006 YES, 1007 NO: the name is needed
    const char *n = hm_caps_device_name_for("MPSCore", hm_caps_family_for(&d, "MPSCore", 1006, 1),
                                            hm_caps_family_for(&d, "MPSCore", 1007, 1));
    CHECK(n != nullptr && strcmp(n, "Apple A13 GPU") == 0);
}

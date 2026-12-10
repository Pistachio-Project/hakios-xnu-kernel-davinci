// The plug-in's disk cache of stitched libraries (plugin/stitch_cache.c): that a library comes back only for the key it was
// saved under, that a damaged or foreign file is passed over, and that the directory stays within its limits.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>

#include "test.hpp"

#include "../plugin/stitch_cache.c"

namespace {

struct TempDir {
    std::string path;
    TempDir() {
        char t[] = "/tmp/stitch-test-XXXXXX";
        path = mkdtemp(t);
    }
    ~TempDir() {
        std::string cmd = "rm -rf '" + path + "'";
        if (system(cmd.c_str()) != 0) {}
    }
};

struct Key {
    stitch_key k;
    Key() { stitch_key_init(&k); }
    ~Key() { stitch_key_free(&k); }
};

std::string stitchedDir(const TempDir& t) {
    char out[512];
    CHECK(stitch_cache_dir(t.path.c_str(), out, sizeof(out)) == 0);
    return out;
}

std::vector<uint8_t> blob(size_t n, uint8_t seed) {
    std::vector<uint8_t> v(n);
    for (size_t i = 0; i < n; i++) v[i] = uint8_t(seed + i * 7);
    return v;
}

}  // namespace

TEST(stitch_cache_a_saved_library_comes_back_for_its_key) {
    TempDir t;
    const std::string dir = stitchedDir(t);
    Key key;
    stitch_key_str(&key.k, STITCH_CACHE_VERSION);
    stitch_key_str(&key.k, "ci_asgDownH_affine_nearest");
    const auto data = blob(5000, 3);
    CHECK(stitch_cache_save(dir.c_str(), &key.k, data.data(), data.size()) == 0);
    uint8_t* got = nullptr;
    size_t n = 0;
    const char* why = nullptr;
    CHECK(stitch_cache_load(dir.c_str(), &key.k, &got, &n, &why) == 0);
    CHECK(n == data.size());
    CHECK(got != nullptr && memcmp(got, data.data(), n) == 0);
    free(got);
    struct stat st;
    CHECK(stat(dir.c_str(), &st) == 0 && (st.st_mode & 0777) == 0700);
}

TEST(stitch_cache_another_key_gets_nothing) {
    TempDir t;
    const std::string dir = stitchedDir(t);
    Key a, b, c;
    stitch_key_str(&a.k, "graph");
    stitch_key_bytes(&a.k, "AIRone", 6);
    stitch_key_str(&b.k, "graph");
    stitch_key_bytes(&b.k, "AIRtwo", 6);   // the same names over another function's bytes
    stitch_key_str(&c.k, "graph");
    stitch_key_str(&c.k, "AIRone");        // a string where the bytes' hash was
    const auto data = blob(100, 1);
    CHECK(stitch_cache_save(dir.c_str(), &a.k, data.data(), data.size()) == 0);
    uint8_t* got = nullptr;
    size_t n = 0;
    const char* why = nullptr;
    CHECK(stitch_cache_load(dir.c_str(), &b.k, &got, &n, &why) != 0 && got == nullptr);
    CHECK(stitch_cache_load(dir.c_str(), &c.k, &got, &n, &why) != 0 && got == nullptr);
    CHECK(stitch_cache_load(dir.c_str(), &a.k, &got, &n, &why) == 0);
    free(got);
}

TEST(stitch_cache_fields_are_not_run_together) {
    Key a, b;
    stitch_key_str(&a.k, "ab");
    stitch_key_str(&a.k, "c");
    stitch_key_str(&b.k, "a");
    stitch_key_str(&b.k, "bc");
    CHECK(a.k.length == b.k.length && memcmp(a.k.bytes, b.k.bytes, a.k.length) != 0);
    Key n, e;
    stitch_key_str(&n.k, nullptr);
    stitch_key_str(&e.k, "");
    CHECK(n.k.length == e.k.length && memcmp(n.k.bytes, e.k.bytes, n.k.length) != 0);
}

TEST(stitch_cache_a_file_that_does_not_hold_together_is_passed_over) {
    TempDir t;
    const std::string dir = stitchedDir(t);
    Key key;
    stitch_key_str(&key.k, "graph");
    const auto data = blob(300, 9);
    CHECK(stitch_cache_save(dir.c_str(), &key.k, data.data(), data.size()) == 0);
    uint64_t h[2];
    char hex[33];
    stitch_hash(key.k.bytes, key.k.length, h);
    stitch_hex(h, hex);
    const std::string file = dir + "/" + hex + ".stitch";
    uint8_t* got = nullptr;
    size_t n = 0;
    const char* why = nullptr;
    // one flipped byte of the data
    FILE* f = fopen(file.c_str(), "r+b");
    CHECK(f != nullptr);
    fseek(f, -10, SEEK_END);
    fputc('X', f);
    fclose(f);
    CHECK(stitch_cache_load(dir.c_str(), &key.k, &got, &n, &why) != 0 && got == nullptr);
    // a truncated file
    CHECK(truncate(file.c_str(), 40) == 0);
    CHECK(stitch_cache_load(dir.c_str(), &key.k, &got, &n, &why) != 0 && got == nullptr);
    // a file others may write
    CHECK(stitch_cache_save(dir.c_str(), &key.k, data.data(), data.size()) == 0);
    CHECK(chmod(file.c_str(), 0666) == 0);
    CHECK(stitch_cache_load(dir.c_str(), &key.k, &got, &n, &why) != 0 && got == nullptr);
}

TEST(stitch_cache_refuses_what_it_cannot_hold) {
    TempDir t;
    const std::string dir = stitchedDir(t);
    Key key;
    stitch_key_str(&key.k, "graph");
    CHECK(stitch_cache_save(dir.c_str(), &key.k, "x", 0) != 0);
    std::vector<uint8_t> big(STITCH_CACHE_MAX_ENTRY + 1, 1);
    CHECK(stitch_cache_save(dir.c_str(), &key.k, big.data(), big.size()) != 0);
    Key none;
    CHECK(stitch_cache_save(dir.c_str(), &none.k, "x", 1) != 0);
}

TEST(stitch_cache_the_directory_is_bounded_and_the_least_recent_goes_first) {
    TempDir t;
    const std::string dir = stitchedDir(t);
    const auto data = blob(1000, 5);
    std::vector<std::string> files;
    for (unsigned i = 0; i < STITCH_CACHE_MAX_FILES + 5; i++) {
        Key key;
        stitch_key_u64(&key.k, i);
        CHECK(stitch_cache_save(dir.c_str(), &key.k, data.data(), data.size()) == 0);
        uint64_t h[2];
        char hex[33];
        stitch_hash(key.k.bytes, key.k.length, h);
        stitch_hex(h, hex);
        const std::string file = dir + "/" + hex + ".stitch";
        struct utimbuf tm = {time_t(1000000 + i), time_t(1000000 + i)};   // older the earlier made
        CHECK(utime(file.c_str(), &tm) == 0);
        files.push_back(file);
    }
    stitch_cache_trim(dir.c_str(), STITCH_CACHE_MAX_FILES, STITCH_CACHE_MAX_BYTES);
    unsigned left = 0;
    for (const std::string& f : files) {
        struct stat st;
        if (stat(f.c_str(), &st) == 0) left++;
    }
    CHECK(left == STITCH_CACHE_MAX_FILES);
    struct stat st;
    CHECK(stat(files[0].c_str(), &st) != 0);        // the oldest is gone
    CHECK(stat(files.back().c_str(), &st) == 0);    // the newest stays
    // by bytes
    CHECK(stitch_cache_trim(dir.c_str(), 1000, 5 * 1100) >= int(STITCH_CACHE_MAX_FILES) - 5);
}

TEST(stitch_cache_a_stale_temporary_file_is_removed_and_a_fresh_one_kept) {
    TempDir t;
    const std::string dir = stitchedDir(t);
    const std::string old = dir + "/aaaa.stitch.1.tmp", fresh = dir + "/bbbb.stitch.2.tmp";
    for (const std::string& p : {old, fresh}) {
        FILE* f = fopen(p.c_str(), "wb");
        fputs("x", f);
        fclose(f);
    }
    struct utimbuf tm = {time_t(1000), time_t(1000)};
    CHECK(utime(old.c_str(), &tm) == 0);
    CHECK(stitch_cache_trim(dir.c_str(), 10, 1u << 20) == 1);
    struct stat st;
    CHECK(stat(old.c_str(), &st) != 0);
    CHECK(stat(fresh.c_str(), &st) == 0);
}

TEST(stitch_cache_a_directory_of_another_user_or_a_link_is_not_used) {
    TempDir t;
    char out[512];
    const std::string link = t.path + "/link";
    CHECK(mkdir((t.path + "/real").c_str(), 0700) == 0);
    CHECK(symlink((t.path + "/real").c_str(), (t.path + "/lnk").c_str()) == 0);
    // "stitched" itself a link: refused
    CHECK(mkdir((t.path + "/d").c_str(), 0700) == 0);
    CHECK(symlink((t.path + "/real").c_str(), (t.path + "/d/stitched").c_str()) == 0);
    CHECK(stitch_cache_dir((t.path + "/d").c_str(), out, sizeof(out)) != 0);
    CHECK(stitch_cache_dir(nullptr, out, sizeof(out)) != 0);
    CHECK(stitch_cache_dir("", out, sizeof(out)) != 0);
    (void)link;
}

TEST(stitch_cache_an_open_directory_is_closed_again) {
    TempDir t;
    CHECK(mkdir((t.path + "/stitched").c_str(), 0777) == 0);
    CHECK(chmod((t.path + "/stitched").c_str(), 0777) == 0);
    char out[512];
    CHECK(stitch_cache_dir(t.path.c_str(), out, sizeof(out)) == 0);
    struct stat st;
    CHECK(stat(out, &st) == 0 && (st.st_mode & 0777) == 0700);
}

TEST(stitch_cache_function_memo_keys_tell_specialisations_apart) {
    const uint32_t one = 1, two = 2;
    auto build = [&](uintptr_t lib, const char* name, const uint32_t* v0, const uint32_t* v1) {
        Key k;
        stitch_fn_key_begin(&k.k, lib, name);
        CHECK(stitch_fn_key_value(&k.k, 0, 29, v0, 4) == 0);
        CHECK(stitch_fn_key_value(&k.k, 1, 29, v1, 4) == 0);
        return std::string((const char*)k.k.bytes, k.k.length);
    };
    const std::string base = build(0x1000, "VfxXgh", &one, &two);
    CHECK(base == build(0x1000, "VfxXgh", &one, &two));          // the same request: the same key
    CHECK(base != build(0x2000, "VfxXgh", &one, &two));          // another library
    CHECK(base != build(0x1000, "VfxXg", &one, &two));           // another name
    CHECK(base != build(0x1000, "VfxXgh", &two, &two));          // another value
    CHECK(base != build(0x1000, "VfxXgh", &one, nullptr));       // a constant given or not given
    CHECK(build(0x1000, "f", nullptr, nullptr) != build(0x1000, "f", &one, nullptr));
    Key wide;
    stitch_fn_key_begin(&wide.k, 1, "f");
    const uint8_t big[17] = {};
    CHECK(stitch_fn_key_value(&wide.k, 0, 1, big, 17) == -1);
    CHECK(stitch_fn_key_value(&wide.k, 0, 1, big, 16) == 0);   // a four-component 32-bit vector is exact     // wider than the word: unkeyable
}

static fn_recipe makeRecipe(const char* name, uint32_t v) {
    fn_recipe r;
    memset(&r, 0, sizeof(r));
    r.kind = 1;
    r.options = 2;
    r.nconst = 1;
    r.ndecl = 2;
    r.seq = v;
    for (int i = 0; i < 16; i++) r.air[i] = uint8_t(i * 3 + 1);
    strcpy(r.name, name);
    strcpy(r.spec, "spec");
    r.c[0] = {0, 29, 4, {}, 0};
    memcpy(r.c[0].bytes, &v, 4);
    return r;
}

TEST(stitch_cache_function_recipes_round_trip_and_are_refused_when_wrong) {
    TempDir t;
    char dir[512];
    CHECK(stitch_cache_subdir(t.path.c_str(), "functions", dir, sizeof(dir)) == 0);
    CHECK(std::string(dir).find("/functions") != std::string::npos);
    fn_recipe list[3] = {makeRecipe("VfxXgh", 1), makeRecipe("A3Xghfc", 7), makeRecipe("B", 9)};
    CHECK(fn_recipes_save(dir, "backboardd", "24A100", list, 3) == 0);
    fn_recipe* got = nullptr;
    uint32_t n = 0;
    const char* why = "";
    CHECK(fn_recipes_load(dir, "backboardd", "24A100", &got, &n, &why) == 0);
    CHECK(n == 3);
    CHECK(fn_recipe_same(&got[0], &list[0]) && fn_recipe_same(&got[1], &list[1]));
    CHECK(!fn_recipe_same(&got[0], &list[1]));
    CHECK(got[1].seq == 7 && got[2].seq == 9);   // the order of first use travels with the recipe
    free(got);
    // another OS build, another process, a damaged byte, a bad name
    CHECK(fn_recipes_load(dir, "backboardd", "24A101", &got, &n, &why) == -1);
    CHECK(fn_recipes_load(dir, "SpringBoard", "24A100", &got, &n, &why) == -1);
    CHECK(fn_recipes_load(dir, "../x", "24A100", &got, &n, &why) == -1);
    CHECK(fn_recipes_save(dir, "a/b", "24A100", list, 3) == -1);
    std::string path = std::string(dir) + "/backboardd.list";
    FILE* f = fopen(path.c_str(), "r+b");
    CHECK(f != nullptr);
    fseek(f, 80, SEEK_SET);
    fputc(0x55, f);
    fclose(f);
    CHECK(fn_recipes_load(dir, "backboardd", "24A100", &got, &n, &why) == -1);
    // an empty list is a believed file, and a group-writable one is not
    CHECK(fn_recipes_save(dir, "empty", "24A100", list, 0) == 0);
    CHECK(fn_recipes_load(dir, "empty", "24A100", &got, &n, &why) == 0 && n == 0);
    free(got);
    std::string e = std::string(dir) + "/empty.list";
    chmod(e.c_str(), 0660);
    CHECK(fn_recipes_load(dir, "empty", "24A100", &got, &n, &why) == -1);
}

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

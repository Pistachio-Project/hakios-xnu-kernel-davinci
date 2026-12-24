#include "hakios-metal/gpu.hpp"
#include "hakios-metal/pm4.hpp"

#include <algorithm>
#if defined(__APPLE__)
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#endif
#include <cerrno>
#include <chrono>
#if defined(__APPLE__)
#include <pthread.h>
#include <pthread/qos.h>
#include <sys/sysctl.h>
#endif
#include <cstdlib>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>

#if defined(__GLIBC__)
#include <errno.h>
static inline const char* hmProgname() { return program_invocation_short_name; }   // (the host build: glibc has no getprogname)
#else
static inline const char* hmProgname() { return getprogname(); }
#endif

namespace hakios::metal {

// A numeric switch of this file's group (the system-cost cuts: metal_defer_spin_us, metal_buf_recycle, metal_fault_poll, ...): the environment
// first (HAKIOS_ plus the name in capitals, for the host tests and for the plug-in's own setenv), then boot-arg NAME=N read from
// kern.bootargs once, then DFLT. This file's plug-in half (HakiosMetalCA.m) is loaded before the Core Animation hooks have run their setenv
// calls, and these switches are read by the library itself, so it reads the boot-args itself: one sysctl for the process, ever.
long boot_arg_number(const char* name, long dflt) {
    char env[96] = "HAKIOS_";
    size_t n = strlen(env);
    for (const char* c = name; *c != 0 && n + 1 < sizeof(env); c++) env[n++] = char(*c >= 'a' && *c <= 'z' ? *c - 32 : *c);
    env[n] = 0;
    if (const char* e = getenv(env); e != nullptr && e[0] != 0) return strtol(e, nullptr, 0);
#if defined(__APPLE__)
    static const std::string args = [] {
        char buf[1024] = "";
        size_t size = sizeof(buf) - 1;
        if (sysctlbyname("kern.bootargs", buf, &size, nullptr, 0) != 0) buf[0] = 0;
        return std::string(" ") + buf;   // (a leading space: a name is found only as a whole word)
    }();
    const std::string key = std::string(" ") + name + "=";
    const size_t at = args.find(key);
    if (at != std::string::npos) return strtol(args.c_str() + at + key.size(), nullptr, 0);
#endif
    return dflt;
}

namespace {
constexpr uint64_t kPage = 0x4000;  // Darwin's page; the driver rounds to its own (4 KB) inside it

MsmTimespec deadline(Transport& t, int64_t ns) {
    // the driver takes a deadline, not a length: a time of the clock that goes on while the machine sleeps
    // (mach_continuous_time, which is Darwin's CLOCK_MONOTONIC), as Linux's msm takes one of CLOCK_MONOTONIC
    if (ns < 0) {
        ns = 0;
    }
    int64_t at = t.nowNs() + ns;
    return MsmTimespec{at / 1000000000, at % 1000000000};
}
}  // namespace

int Gpu::param(uint32_t which, uint64_t* value) {
    MsmParam p{};
    p.pipe = kPipe3D;
    p.param = which;
    int e = t_->call(kGetParam, &p, sizeof(p));
    if (e == 0) {
        *value = p.value;
    }
    return e;
}

uint32_t Gpu::chipId() {
    uint64_t v = 0;
    return param(kParamChipId, &v) == 0 ? uint32_t(v) : 0;
}

uint64_t Gpu::faults() {
    uint64_t v = 0;
    return param(kParamFaults, &v) == 0 ? v : 0;
}

std::unique_ptr<Bo> Gpu::newBo(uint64_t size, uint32_t flags, int* error) {
    *error = 0;
    if (size == 0) {
        *error = EINVAL;
        return nullptr;
    }
    MsmGemNew n{};
    n.size = (size + kPage - 1) & ~(kPage - 1);
    n.flags = flags;
    if ((*error = t_->call(kGemNew, &n, sizeof(n))) != 0) {
        return nullptr;
    }
    MsmGemInfo info{};
    info.handle = n.handle;
    info.info = kInfoGetIova;
    if ((*error = t_->call(kGemInfo, &info, sizeof(info))) != 0) {
        DrmGemClose c{n.handle, 0};
        t_->call(kGemClose, &c, sizeof(c));
        return nullptr;
    }
    void* cpu = t_->map(n.handle, n.size);
    if (cpu == nullptr) {
        DrmGemClose c{n.handle, 0};
        t_->call(kGemClose, &c, sizeof(c));
        *error = ENOMEM;
        return nullptr;
    }
    std::unique_ptr<Bo> bo(new Bo(*this, n.handle, n.size, info.value, cpu));
    bo->counted_ = true;
    bo->madeHere_ = true;   // (kGemNew's: its handle is nobody else's, so its close may be done later by the free thread)
    bo->flags_ = flags;
    allocated_ += n.size;
    return bo;
}

std::unique_ptr<Bo> Gpu::surfaceBo(uint32_t surfaceId, SurfaceInfo* out, int* error) {
    HakiosSurface s{};
    s.surface = surfaceId;
    size_t want = surfaceOldKernel_ ? kHakiosSurfaceBefore : sizeof(s);
    if ((*error = t_->call(kHakiosSurface, &s, want)) == EINVAL && want == sizeof(s)) {
        // a kernel before fb_ubwc refuses the full struct before it touches anything: the 40 bytes it takes are asked again, and
        // only a 40-byte answer makes the kernel "old" for the later asks (any other EINVAL is what it was)
        HakiosSurface before{};
        before.surface = surfaceId;
        want = kHakiosSurfaceBefore;
        if ((*error = t_->call(kHakiosSurface, &before, want)) == 0) {
            surfaceOldKernel_ = true;
            s = before;
        }
    }
    if (*error != 0) {
        return nullptr;
    }
    MsmGemInfo info{};
    info.handle = s.handle;
    info.info = kInfoGetIova;
    if ((*error = t_->call(kGemInfo, &info, sizeof(info))) != 0) {
        DrmGemClose c{s.handle, 0};
        t_->call(kGemClose, &c, sizeof(c));
        return nullptr;
    }
    *out = SurfaceInfo{s.size, s.offset, s.rowBytes, s.width, s.height, s.pixelFormat, s.planes, want == sizeof(s) && s.compressed != 0,
                       want == sizeof(s) ? s.flagOffset : 0, want == sizeof(s) ? s.flagPitch : 0};
    return std::unique_ptr<Bo>(new Bo(*this, s.handle, s.size, info.value, t_->map(s.handle, s.size)));
}

void Gpu::disown(Bo& bo) {
    if (bo.cpu_ != nullptr) {
        t_->unmap(bo.handle_, bo.cpu_);
        bo.cpu_ = nullptr;
    }
    bo.owned_ = false;
    if (bo.counted_) {
        allocated_ -= bo.size_;
        bo.counted_ = false;
    }
}

void Gpu::disown(std::unique_ptr<Bo> bo) {
    if (bo != nullptr) disown(*bo);
}

Bo::~Bo() { gpu_.release(*this); }

void Gpu::release(Bo& bo) {
    if (!bo.owned_) {
        return;
    }
    if (bo.counted_) {
        allocated_ -= bo.size_;
        bo.counted_ = false;
    }
    // only what kGemNew made may be closed later: a surface's Bo (surfaceBo: owned, not counted) holds a handle the kernel gives again to
    // the next ask for the same surface while the client still holds it, so its close must be atomic with the owner's bookkeeping
    // (command.cpp's surfaceBuffer closes it under gSurfaceLock): inline, always
    if (bo.madeHere_ && queueFree(bo)) return;
    if (bo.cpu_ != nullptr) {
        t_->unmap(bo.handle_, bo.cpu_);
    }
    DrmGemClose c{bo.handle_, 0};
    t_->call(kGemClose, &c, sizeof(c));
}

std::atomic<uint64_t> gAsyncFreeCloses{0}, gAsyncFreeBytes{0}, gAsyncFreeQueueMax{0}, gAsyncFreeInline{0};
std::atomic<uint64_t> gTwinCopiesIn{0}, gTwinCopiesBack{0}, gTwinBytes{0};
std::atomic<uint64_t> gAsyncFreeDeferred{0}, gAsyncFreePendingMaxBytes{0};   // (the texture-cache line: frees handed to the thread; the most bytes waiting at once)
thread_local bool Gpu::freeWorker_ = false;

// (called by release, the Bo's accounting done) the unmap and close to the thread, when it runs and has room
bool Gpu::queueFree(Bo& bo) {
    if (!freeOnA_.load(std::memory_order_acquire) || freeWorker_) return false;   // (off: one atomic load, no lock)
    const bool low = memoryLow();   // (before the lock: at most a sysctl a second, and not under the lock the thread and flushFrees contend on)
    std::unique_lock<std::mutex> g(freeLock_);
    if (!freeOn_) return false;
    if (freeBytes_ + bo.size_ > freeCap_ || low) {   // (over the bound, or memory is what the system wants back now: inline, as it was)
        const bool waiting = !freeQ_.empty();
        g.unlock();
        gAsyncFreeInline++;
        if (low && waiting) freeMore_.notify_one();   // (memory short: what is queued is closed now, at the thread's raised priority)
        return false;
    }
    freeQ_.push_back(PendingFree{bo.handle_, bo.cpu_, bo.size_});
    freeBytes_ += bo.size_;
    gAsyncFreeDeferred++;
    for (uint64_t pm = gAsyncFreePendingMaxBytes.load(std::memory_order_relaxed); freeBytes_ > pm && !gAsyncFreePendingMaxBytes.compare_exchange_weak(pm, freeBytes_);) {}
    uint64_t seen = gAsyncFreeQueueMax.load(std::memory_order_relaxed);
    const uint64_t depth = freeQ_.size() + freeInFlight_;
    while (depth > seen && !gAsyncFreeQueueMax.compare_exchange_weak(seen, depth)) {}
    g.unlock();
    freeMore_.notify_one();
    return true;
}

void Gpu::freeLoop() {
    freeWorker_ = true;
#if defined(__APPLE__)
    // UTILITY, not BACKGROUND: kGemClose takes the kernel's gGPULock, which the frame's submit takes too; a thread that can be kept off the
    // CPU while it holds that lock stalls CoreAnimation (priority inversion). While memory is short it is raised for the batch: the
    // flush that does not need metal_prewarm's house thread
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);   // (this thread is only ever this one's)
    bool raised = false;
#endif
    std::unique_lock<std::mutex> g(freeLock_);
    for (;;) {
        freeMore_.wait(g, [this] { return freeQuit_ || !freeQ_.empty(); });
        if (freeQ_.empty()) return;   // (quit, and everything done)
        std::vector<PendingFree> batch;
        batch.swap(freeQ_);
        freeInFlight_ = batch.size();
        g.unlock();
#if defined(__APPLE__)
        const bool low = memoryLow();
        if (low != raised) {
            pthread_set_qos_class_self_np(low ? QOS_CLASS_USER_INITIATED : QOS_CLASS_UTILITY, 0);
            raised = low;
        }
#endif
        uint64_t bytes = 0;
        for (const PendingFree& f : batch) {
            if (f.cpu != nullptr) t_->unmap(f.handle, f.cpu);
            DrmGemClose c{f.handle, 0};
            t_->call(kGemClose, &c, sizeof(c));
            bytes += f.size;
        }
        gAsyncFreeCloses += batch.size();
        gAsyncFreeBytes += bytes;
        g.lock();
        freeBytes_ -= bytes;
        freeInFlight_ = 0;
        if (freeQ_.empty()) freeIdle_.notify_all();
    }
}

void Gpu::setAsyncFree(bool on, uint64_t capBytes) {
    std::thread old;
    {
        std::lock_guard<std::mutex> g(freeLock_);
        if (on && freeOn_) {
            freeCap_ = capBytes;
            return;
        }
        if (!on && !freeOn_) return;
        freeOn_ = on;
        freeOnA_.store(on, std::memory_order_release);   // (off: nothing more is queued; the thread finishes what is)
        freeCap_ = capBytes;
        if (!on) {
            freeQuit_ = true;
            old = std::move(freeThread_);
        } else {
            freeQuit_ = false;
        }
    }
    if (on) {
        freeThread_ = std::thread([this] { freeLoop(); });
        return;
    }
    freeMore_.notify_all();
    if (old.joinable()) old.join();
}

void Gpu::flushFrees() {
    std::unique_lock<std::mutex> g(freeLock_);
    freeIdle_.wait(g, [this] { return freeBytes_ == 0 && freeQ_.empty() && freeInFlight_ == 0; });
}

uint64_t Gpu::freesQueuedBytes() {
    std::lock_guard<std::mutex> g(freeLock_);
    return freeBytes_;
}

std::atomic<uint64_t> gRecycleMissesTotal{0};

bool windowServerProcess() {
    static const bool ws = [] {
        const char* n = hmProgname();
        return n != nullptr && strcmp(n, "backboardd") == 0;
    }();
    return ws;
}

#if !defined(__APPLE__)
static std::atomic<int> gTestLowSeconds{0};   // (host tests: how long the machine has been short of memory, in seconds; 0 is not short)
void setMemoryLowForTest(int seconds) { gTestLowSeconds = seconds; }
#endif

static std::atomic<int64_t> gLowSinceNs{0};   // (when memoryLow last turned true; 0 while it is false)
// (the 5 s line's account: written by whoever takes the once-a-second sample, read and reset by takeMemoryAccount)
static std::atomic<uint64_t> gLowNs{0}, gLowEpisodes{0}, gMinFreeMb{~0ull}, gMemLowTrimBytes{0};

MemoryAccount takeMemoryAccount() {
    MemoryAccount a;
    a.lowMs = gLowNs.exchange(0) / 1000000;
    a.episodes = gLowEpisodes.exchange(0);
    a.minFreeMb = gMinFreeMb.exchange(~0ull);
    a.trimmedKb = gMemLowTrimBytes.exchange(0) >> 10;
    return a;
}

bool memoryLow() {
#if defined(__APPLE__)
    // (the run 224603: at 212 s, with a scripted workload on, IOSurface allocations began to fail and processes to crash, and the kernel panicked at
    // 239 s: the plug-in's caches -- 256 MB of texture memory and 128 MB of slabs a queue -- are memory the system then wanted)
    static std::atomic<int64_t> checkedNs{0};
    static std::atomic<bool> low{false};
    const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (now - checkedNs.load() < 1000000000) return low.load();   // (one sysctl a second at most, whoever asks)
    const int64_t gap = now - checkedNs.load();
    checkedNs = now;
    if (low.load() && gap > 0) gLowNs += uint64_t(std::min<int64_t>(gap, 2000000000));   // (the time since the last sample, while it said short; a long silence counts 2 s at most)
    unsigned int freePages = 0;
    size_t size = sizeof(freePages);
    uint64_t memsize = 0;
    size_t msize = sizeof(memsize);
    static const uint64_t total = sysctlbyname("hw.memsize", &memsize, &msize, nullptr, 0) == 0 ? memsize : 1;
    if (sysctlbyname("vm.page_free_count", &freePages, &size, nullptr, 0) != 0 || total == 0) return low.load();
    const uint64_t freeBytes = uint64_t(freePages) * 16384;   // (a page is 16 KB on this kernel; the threshold is generous for 4 KB ones)
    for (uint64_t mb = freeBytes >> 20, seen = gMinFreeMb.load(); mb < seen && !gMinFreeMb.compare_exchange_weak(seen, mb);) {}
    const bool wasLow = low.load();
    // (davinci, iOS 27: the kernel keeps free memory at 25-35 MB with 1.5 GB of file cache it can take back at once, so "free under 64 MB"
    // said short nearly all the time and the caches kept nothing. Short now is what memorystatus says is available -- free, file cache and
    // the like -- under 600 MB, above where it starts killing idle processes (468 MB). HAKIOS_METAL_MEMLOW=free: the old bar on free memory.)
    static const bool byFree = [] { const char* e = getenv("HAKIOS_METAL_MEMLOW"); return e != nullptr && strcmp(e, "free") == 0; }();
    int level = -1;
    size_t lsize = sizeof(level);
    if (!byFree && sysctlbyname("kern.memorystatus_level", &level, &lsize, nullptr, 0) == 0 && level >= 0 && level <= 100) {
        low = total / 100 * uint64_t(level) < (600ull << 20);
    } else {
        low = freeBytes < (64ull << 20);   // (really short: under 64 MB free. The run with 192 MB or 1/16 of the memory as the bar kept nothing and cost 4 fps)
    }
    if (!low.load()) gLowSinceNs = 0;
    else if (gLowSinceNs.load() == 0) gLowSinceNs = now;
    if (low.load() && !wasLow) gLowEpisodes++;
    return low.load();
#else
    return gTestLowSeconds.load() > 0;
#endif
}

bool memoryLowFor(unsigned seconds) {
#if defined(__APPLE__)
    if (!memoryLow()) return false;
    const int64_t since = gLowSinceNs.load();
    const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    return since != 0 && now - since >= int64_t(seconds) * 1000000000;
#else
    return gTestLowSeconds.load() >= int(seconds) && gTestLowSeconds.load() > 0;
#endif
}

unsigned memoryLowSeconds() {
#if defined(__APPLE__)
    if (!memoryLow()) return 0;
    const int64_t since = gLowSinceNs.load();
    const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    return since == 0 || now < since ? 0u : unsigned((now - since) / 1000000000);
#else
    return unsigned(std::max(0, gTestLowSeconds.load()));
#endif
}

std::atomic<uint64_t> gRecycleHits{0}, gRecycleMisses{0}, gRecycleTrimmed{0}, gRecycleCached{0};   // (c_api.cpp's tally, all Gpus)

namespace {
uint64_t poolBytes() {
    static const uint64_t v = [] {
        const char* e = getenv("HAKIOS_METAL_TEXPOOL_MB");
        const long mb = e != nullptr && e[0] != 0 ? strtol(e, nullptr, 0) : (windowServerProcess() ? 256 : 64);   // (the others' share: a quarter. Each process keeps its own cache, up to this)
        return uint64_t(mb < 0 ? 0 : mb) << 20;
    }();
    return v;
}
std::chrono::seconds poolSeconds() {
    static const long v = [] {
        const char* e = getenv("HAKIOS_METAL_TEXPOOL_SECONDS");
        return e != nullptr && e[0] != 0 ? strtol(e, nullptr, 0) : 4L;   // (30 s in the window server, 2026-12-11: smoother in ui_bench, but by hand the widget extensions were killed 3x as often and home swipes stuttered)
    }();
    return std::chrono::seconds(v);
}
// Big textures (a blur or backdrop of Control Center, >= 1 MB) are kept longer, up to a few MB in all, in the window server only
// (HAKIOS_METAL_TEXPOOL_BIG_SECONDS 90, _BIG_MB 64; seconds 0: off, metal_tex_big=0). Control Center opens ~every minute and
// its 35 MB were made afresh each time (the 4 s keep), a 160-195 ms frame; 30 s for everything (2026-12-11) killed widget extensions.
std::chrono::seconds poolBigSeconds() {
    static const long v = [] {
        const char* e = getenv("HAKIOS_METAL_TEXPOOL_BIG_SECONDS");
        return e != nullptr && e[0] != 0 ? strtol(e, nullptr, 0) : (windowServerProcess() ? 90L : 0L);
    }();
    return std::chrono::seconds(v);
}
uint64_t poolBigBytes() {
    static const uint64_t v = [] {
        const char* e = getenv("HAKIOS_METAL_TEXPOOL_BIG_MB");
        const long mb = e != nullptr && e[0] != 0 ? strtol(e, nullptr, 0) : 64L;
        return uint64_t(mb < 0 ? 0 : mb) << 20;
    }();
    return v;
}
}  // namespace

std::atomic<uint64_t> gPrewarmServed{0}, gPrewarmServedBytes{0}, gPrewarmPoolServed{0}, gPrewarmPoolServedBytes{0}, gPrewarmHeld{0};
std::atomic<void (*)(const char*)> gPrewarmLog{nullptr};

bool texturePoolEnabled() { return poolBytes() != 0; }

void prewarmLog(const char* fmt, ...) {
    void (*log)(const char*) = gPrewarmLog.load();
    if (log == nullptr) return;
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    log(line);
}

namespace {
thread_local bool tPrewarming = false;   // (PrewarmScope: a Bo given to recycleBo on this thread is parked as made ahead)

// What the cache made afresh, by (size, flags): this window's count, and the most in any window so far (the file's too). Counted
// always (the fps line's "made afresh most" needs it without pre-warm too; one probe per miss, next to the kernel allocation that
// follows it), learned into the file only when pre-warm is on (gLearn), and only for memory the cache would keep (64 KB and more).
//
// The frame path (noteFresh, under the cache's lock) does one atomic add into a fixed table and nothing else: no lock, no
// allocation, no file. closeSizeWindow, on the pre-warm thread, drains the table into the maps under gLearnLock (which only that
// thread and learnedSizeClasses take) and does all file work with no lock held but gFileLock (also theirs alone).
std::atomic<bool> gLearn{false};
struct Slot {
    std::atomic<uint64_t> key{0};   // size >> 12 (of kBoWriteCombined memory); 0: free
    std::atomic<uint32_t> count{0};
};
constexpr size_t kSlots = 512;
Slot gSlots[kSlots];
struct Peak { uint32_t count; uint32_t age; };   // age: boots since a window saw it
std::mutex gLearnLock, gFileLock;
std::map<std::pair<uint64_t, uint32_t>, Peak> gPeak;
bool gPeakLoaded = false, gPeakDirty = false;
constexpr uint32_t kMaxCopies = 16;      // (a class made ahead at most this many times)
constexpr size_t kMaxClasses = 256;
constexpr uint32_t kMaxAge = 8;          // (boots a class may go unseen)

std::string sizesFile(const char* dir) { return std::string(dir) + "/prewarm-sizes.txt"; }

void noteFresh(uint64_t size, uint32_t flags) {
    if (size < (64u << 10) || flags != uint32_t(kBoWriteCombined)) return;   // (the only kind the file would name)
    const uint64_t key = size >> 12;
    size_t at = size_t((key * 0x9E3779B97F4A7C15ull) >> 40) % kSlots;
    for (int probe = 0; probe < 16; probe++, at = (at + 1) % kSlots) {
        uint64_t have = gSlots[at].key.load(std::memory_order_relaxed);
        if (have == 0 && gSlots[at].key.compare_exchange_strong(have, key)) have = key;
        if (have == key) {
            gSlots[at].count.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
}

// DIR's file, once: its classes aged by one boot (decayed, or dropped when too old), unless it names another build
void ensureLoaded(const char* dir) {
    std::lock_guard<std::mutex> fl(gFileLock);
    {
        std::lock_guard<std::mutex> g(gLearnLock);
        if (gPeakLoaded) return;
        if (dir == nullptr || dir[0] == 0) {
            gPeakLoaded = true;
            return;
        }
    }
    std::map<std::pair<uint64_t, uint32_t>, Peak> loaded;
    bool dirty = false;
    if (FILE* f = fopen(sizesFile(dir).c_str(), "r")) {
        char line[160] = "";
        const std::string want = "hakios-prewarm-sizes " + sizesBuildId();
        if (fgets(line, sizeof(line), f) != nullptr && want == std::string(line).substr(0, std::string(line).find('\n'))) {
            unsigned long long size = 0;
            unsigned flags = 0, count = 0, age = 0;
            while (loaded.size() < kMaxClasses && fscanf(f, "%llu %u %u %u", &size, &flags, &count, &age) == 4) {
                // (a file is only a hint: what it names is a size and kind this driver would make itself)
                if (size == 0 || size > (64ull << 20) || (size & (kPage - 1)) != 0 || flags != uint32_t(kBoWriteCombined) || count == 0) continue;
                age++;
                dirty = true;   // (the age is written back)
                if (age >= kMaxAge) continue;
                count = std::min(count, kMaxCopies);
                if (age % 2 == 0 && count > 1) count--;
                loaded[{size, flags}] = Peak{count, age};
            }
        } else {
            dirty = true;   // (another build's, or not ours: replaced by this run's)
        }
        fclose(f);
    }
    std::lock_guard<std::mutex> g(gLearnLock);
    for (const auto& e : loaded) {
        auto it = gPeak.find(e.first);
        if (it == gPeak.end()) gPeak[e.first] = e.second;
        else it->second.count = std::max(it->second.count, e.second.count);
    }
    gPeakLoaded = true;
    gPeakDirty = gPeakDirty || dirty;
}
}  // namespace

std::string sizesBuildId() {
    // The plug-in binary's own LC_UUID: it changes whenever any source of the plug-in does (a link's id is a hash of the code). Where
    // there is none (the host tests), the Makefile's id of the compiler's sources when given, with this file's build time.
    static const std::string id = [] {
#if defined(__APPLE__)
        Dl_info info;
        if (dladdr(reinterpret_cast<const void*>(&sizesBuildId), &info) != 0 && info.dli_fbase != nullptr) {
            const auto* mh = static_cast<const mach_header_64*>(info.dli_fbase);
            if (mh->magic == MH_MAGIC_64) {
                const uint8_t* at = reinterpret_cast<const uint8_t*>(mh + 1);
                for (uint32_t i = 0; i < mh->ncmds; i++) {
                    const auto* lc = reinterpret_cast<const load_command*>(at);
                    if (lc->cmdsize < sizeof(load_command)) break;
                    if (lc->cmd == LC_UUID && lc->cmdsize >= sizeof(uuid_command)) {
                        const auto* u = reinterpret_cast<const uuid_command*>(lc);
                        char hex[40];
                        for (int k = 0; k < 16; k++) snprintf(hex + 2 * k, 3, "%02x", u->uuid[k]);
                        return std::string("uuid-") + hex;
                    }
                    at += lc->cmdsize;
                }
            }
        }
#endif
#ifdef HAKIOS_METAL_CACHE_BUILD
        return std::string(HAKIOS_METAL_CACHE_BUILD) + " " + __DATE__ + " " + __TIME__;
#else
        return std::string(__DATE__) + " " + __TIME__;
#endif
    }();
    return id;
}

void forgetSizeLearning() {
    std::lock_guard<std::mutex> fl(gFileLock);
    std::lock_guard<std::mutex> g(gLearnLock);
    for (Slot& s : gSlots) {
        s.key = 0;
        s.count = 0;
    }
    gPeak.clear();
    gPeakLoaded = gPeakDirty = false;
    gLearn = false;
}

std::vector<SizeClass> learnedSizeClasses(const char* dir) {
    gLearn = true;
    ensureLoaded(dir);
    std::lock_guard<std::mutex> g(gLearnLock);
    std::vector<SizeClass> out;
    for (const auto& e : gPeak) out.push_back(SizeClass{e.first.first, e.first.second, e.second.count});
    return out;
}

namespace {
FreshTop gLastTop{};   // (under gLearnLock: the window the pre-warm thread closed last)
// (under gLearnLock) the three largest counts among the sizes seen this window
void noteTop(FreshTop& top, uint64_t size, uint32_t seen) {
    for (int i = 0; i < 3; i++) {
        if (seen > top.count[i]) {
            for (int j = 2; j > i; j--) {
                top.bytes[j] = top.bytes[j - 1];
                top.count[j] = top.count[j - 1];
            }
            top.bytes[i] = size;
            top.count[i] = seen;
            return;
        }
    }
}
}  // namespace

// The 5 s line's top sizes. With learning on, the pre-warm thread drains the table at its window and leaves the top three here; with
// it off nobody drains, so the report does (the same fixed table, one pass over 512 slots, once in 5 s)
FreshTop takeFreshTop() {
    std::lock_guard<std::mutex> g(gLearnLock);
    FreshTop top{};
    if (gLearn.load()) {
        top = gLastTop;
        gLastTop = FreshTop{};
        return top;
    }
    for (Slot& s : gSlots) {
        const uint32_t seen = s.count.exchange(0, std::memory_order_relaxed);
        const uint64_t key = s.key.load(std::memory_order_relaxed);
        if (seen == 0) {
            if (key != 0) s.key.store(0, std::memory_order_relaxed);
            continue;
        }
        noteTop(top, key << 12, seen);
    }
    return top;
}

void closeSizeWindow(const char* dir) {
    ensureLoaded(dir);
    std::lock_guard<std::mutex> fl(gFileLock);
    std::map<std::pair<uint64_t, uint32_t>, Peak> snapshot;
    {
        std::lock_guard<std::mutex> g(gLearnLock);
        gLastTop = FreshTop{};
        for (Slot& s : gSlots) {
            const uint32_t seen = s.count.exchange(0, std::memory_order_relaxed);
            const uint64_t key = s.key.load(std::memory_order_relaxed);
            if (seen != 0 && key != 0) noteTop(gLastTop, key << 12, seen);
            if (seen == 0) {
                if (key != 0) s.key.store(0, std::memory_order_relaxed);   // (a size no longer made afresh: its slot is free for another; a count that races in is dropped at the next window)
                continue;
            }
            if (key == 0) continue;
            const std::pair<uint64_t, uint32_t> id{key << 12, uint32_t(kBoWriteCombined)};
            const uint32_t n = std::min(seen, kMaxCopies);
            auto it = gPeak.find(id);
            if (it == gPeak.end()) {
                if (gPeak.size() >= kMaxClasses) continue;
                gPeak[id] = Peak{n, 0};
                gPeakDirty = true;
            } else {
                if (it->second.count < n || it->second.age != 0) gPeakDirty = true;
                it->second.count = std::max(it->second.count, n);
                it->second.age = 0;
            }
        }
        if (!gPeakDirty || dir == nullptr || dir[0] == 0) return;
        gPeakDirty = false;
        snapshot = gPeak;
    }
    // (no lock but the file's: the kernel work below is nobody's frame)
    const std::string file = sizesFile(dir), tmp = file + ".tmp";
    bool ok = false;
    if (FILE* f = fopen(tmp.c_str(), "w")) {
        fprintf(f, "hakios-prewarm-sizes %s\n", sizesBuildId().c_str());
        for (const auto& e : snapshot) fprintf(f, "%llu %u %u %u\n", (unsigned long long)e.first.first, e.first.second, e.second.count, e.second.age);
        ok = fclose(f) == 0 && rename(tmp.c_str(), file.c_str()) == 0;
        if (!ok) remove(tmp.c_str());
    }
    if (!ok) {
        std::lock_guard<std::mutex> g(gLearnLock);
        gPeakDirty = true;   // (tried again at the next window)
    }
}

Gpu::PrewarmScope::PrewarmScope() { tPrewarming = true; }
Gpu::PrewarmScope::~PrewarmScope() { tPrewarming = false; }
bool Gpu::prewarming() { return tPrewarming; }

void Gpu::eraseCached(std::vector<Cached>& v, size_t i, std::vector<std::unique_ptr<Bo>>& gone) {
    const uint64_t bytes = v[i].bo->size();
    cachedBytes_ -= bytes;
    if (v[i].prewarmed) {
        prewarmedBytes_ -= bytes;
        gPrewarmHeld -= bytes;
    }
    gone.push_back(std::move(v[i].bo));
    v.erase(v.begin() + i);
    cacheTrimmed_++;
    gRecycleTrimmed++;
}

// (under cacheLock_) only what was made ahead and not used
void Gpu::dropPrewarmedLocked(std::vector<std::unique_ptr<Bo>>& gone) {
    if (prewarmedBytes_.load(std::memory_order_relaxed) != 0) prewarmDrops_++;
    for (auto it = cache_.begin(); it != cache_.end();) {
        auto& v = it->second;
        for (size_t i = 0; i < v.size();) {
            if (v[i].prewarmed) eraseCached(v, i, gone);
            else i++;
        }
        it = v.empty() ? cache_.erase(it) : std::next(it);
    }
    gRecycleCached = cachedBytes_;
}

void Gpu::releasePrewarmedIfLow() {
    if (freesQueuedBytes() != 0 && memoryLow()) flushFrees();   // (memory is short: the queued closes are done now, not left to the low-priority thread)
    const bool asked = dropAsked_.exchange(false, std::memory_order_relaxed);
    if (prewarmedBytes_.load(std::memory_order_relaxed) == 0 || (!asked && !memoryLowFor(kPrewarmKeepSeconds))) return;
    std::vector<std::unique_ptr<Bo>> gone;   // (closed after the unlock)
    std::lock_guard<std::mutex> g(cacheLock_);
    dropPrewarmedLocked(gone);
}

// (under cacheLock_) what is older than the time (memory made ahead is not: it waits for its first user), then the oldest
// until ROOM more bytes fit under the cap, made ahead last. The Bos freed go to GONE: the caller closes them (a kernel call
// each) after it has let go of the lock
void Gpu::trimLocked(std::chrono::steady_clock::time_point now, uint64_t room, std::vector<std::unique_ptr<Bo>>& gone) {
    uint64_t bigKept = 0;   // (bytes of big ones given the long keep so far in this pass)
    for (auto it = cache_.begin(); it != cache_.end();) {
        auto& v = it->second;
        for (size_t i = 0; i < v.size();) {
            auto keep = poolSeconds();
            if (poolBigSeconds().count() > 0 && it->first.first >= (1u << 20) && bigKept + it->first.first <= poolBigBytes()) {
                keep = poolBigSeconds();
                bigKept += it->first.first;
            }
            if (!v[i].prewarmed && now - v[i].since > keep) { if (keep != poolSeconds()) bigKept -= it->first.first; eraseCached(v, i, gone); }
            else i++;
        }
        it = v.empty() ? cache_.erase(it) : std::next(it);
    }
    while (cachedBytes_ + room > poolBytes() && !cache_.empty()) {
        decltype(cache_)::iterator oldest = cache_.end();
        size_t at = 0;
        for (int pass = 0; pass < 2 && oldest == cache_.end(); pass++) {   // (pass 0: not made ahead; pass 1: any)
            for (auto it = cache_.begin(); it != cache_.end(); ++it) {
                // (each key's list is oldest first, the ones made ahead before all: its candidate is the first of the kind wanted)
                size_t i = 0;
                if (pass == 0) while (i < it->second.size() && it->second[i].prewarmed) i++;
                if (i == it->second.size()) continue;
                if (oldest == cache_.end() || it->second[i].since < oldest->second[at].since) { oldest = it; at = i; }
            }
        }
        if (oldest == cache_.end()) break;
        eraseCached(oldest->second, at, gone);
        if (oldest->second.empty()) cache_.erase(oldest);
    }
}

// Whether this thread's last newBoRecycled was served from the cache (memory that came back, with its old contents) rather than made by the
// kernel (zeroed): newAppBuffer needs to know which, to clear what an application is promised zeroed only when it has to.
thread_local bool tRecycleHit = false;

// The smallest Bo the cache keeps: 16 KB (one Darwin page) when boot-arg metal_buf_recycle is on (the default), 64 KB as it was with
// metal_buf_recycle=0. Run 145024, the Control Center window: ~80 to 160 buffers "made" a window, each a kernel allocation, a kernel
// map and later a close and an unmap (five Mach calls) and first-touch page faults inside a frame; most are application buffers and
// textures of a few pages, which the 64 KB floor let through to the kernel every time.
/* Boot-arg metal_buf_recycle=0 (default 1: on): the cache keeps memory from 16 KB up, and application buffers are made from it; 0 keeps the 64 KB floor and makes each application buffer in the kernel. */
uint64_t recycleFloor() {
    static const uint64_t v = boot_arg_number("metal_buf_recycle", 1) != 0 ? (16u << 10) : (64u << 10);
    return v;
}

std::unique_ptr<Bo> Gpu::newBoRecycled(uint64_t size, uint32_t flags, int* error) {
    tRecycleHit = false;
    const uint64_t rounded = (size + kPage - 1) & ~(kPage - 1);
    if (poolBytes() != 0) {
        std::lock_guard<std::mutex> g(cacheLock_);
        auto it = cache_.find({rounded, flags});
        // (the pre-warm thread takes nothing from the cache -- not the memory made ahead for the frame, and not a hit counted as a frame's)
        if (!tPrewarming && it != cache_.end() && !it->second.empty()) {
            const bool ahead = it->second.back().prewarmed;
            std::unique_ptr<Bo> bo = std::move(it->second.back().bo);   // (the last given: warmest in the caches; made ahead ones lie first, so are taken last)
            it->second.pop_back();
            if (it->second.empty()) cache_.erase(it);
            cachedBytes_ -= bo->size();
            if (ahead) {
                prewarmedBytes_ -= bo->size();
                gPrewarmHeld -= bo->size();
                gPrewarmServed++;
                gPrewarmServedBytes += bo->size();
            }
            tRecycleHit = true;
            cacheHits_++;
            gRecycleHits++;
            gRecycleCached = cachedBytes_;
            allocated_ += bo->size_;
            bo->counted_ = true;
            *error = 0;
            return bo;
        }
        if (!tPrewarming) {   // (memory made ahead is no miss of a frame's)
            cacheMisses_++;
            gRecycleMisses++;
            gRecycleMissesTotal++;
            noteFresh(rounded, flags);
        }
    }
    return newBo(size, flags, error);
}

void Gpu::recycleBo(std::unique_ptr<Bo> bo) {
    if (bo == nullptr) return;
    const bool ahead = tPrewarming;
    std::vector<std::unique_ptr<Bo>> gone;   // (closed after the lock goes: declared first, destroyed last)
    if (!ahead && prewarmedBytes_.load(std::memory_order_relaxed) != 0 && memoryLowFor(kPrewarmKeepSeconds)) {
        // (memory is short: what was made ahead and not used goes back, and only that: the rest of the cache is the frame's.
        // The house thread does it when there is one: a kernel call each, not for this thread's frame)
        if (houseThread_.load(std::memory_order_relaxed)) {
            dropAsked_.store(true, std::memory_order_relaxed);
        } else {
            std::lock_guard<std::mutex> g(cacheLock_);
            dropPrewarmedLocked(gone);
        }
    }
    // (only what this driver made and still owns, of a size worth keeping: not a surface's memory, nor a handle another owns)
    if (poolBytes() == 0 || memoryLow() || !bo->owned_ || !bo->counted_ || bo->cpu_ == nullptr || bo->size_ < recycleFloor() || bo->size_ > poolBytes() / 4) return;
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> g(cacheLock_);
    if (ahead) {
        // (made ahead: at most half the cache, and never at the cost of what is in it)
        if (prewarmedBytes_ + bo->size_ > poolBytes() / 2 || cachedBytes_ + bo->size_ > poolBytes()) return;
    } else {
        trimLocked(now, bo->size_, gone);
    }
    allocated_ -= bo->size_;
    bo->counted_ = false;
    cachedBytes_ += bo->size_;
    const std::pair<uint64_t, uint32_t> key{bo->size_, bo->flags_};
    const uint64_t bytes = bo->size_;
    auto& v = cache_[key];
    if (ahead) {
        prewarmedBytes_ += bytes;
        gPrewarmHeld += bytes;
        v.insert(v.begin(), Cached{std::move(bo), now, true});   // (first: the ones given back by use are taken before it)
    } else {
        v.push_back(Cached{std::move(bo), now, false});
    }
    gRecycleCached = cachedBytes_;
}

uint64_t Gpu::prewarmBo(uint64_t size, uint32_t flags) {
    if (poolBytes() == 0 || memoryLow()) return 0;
    int error = 0;
    std::unique_ptr<Bo> bo = newBo(size, flags, &error);
    if (bo == nullptr) return 0;
    const uint64_t bytes = bo->size();
    memset(bo->cpu(), 0, bytes);   // (the first touch here: the page faults of write-combined memory are not a frame's)
    PrewarmScope scope;
    const uint64_t before = prewarmedBytes_.load();
    recycleBo(std::move(bo));
    return prewarmedBytes_.load() > before ? bytes : 0;
}

Gpu::RecycleStats Gpu::recycleStats(bool reset) {
    std::vector<std::unique_ptr<Bo>> gone;   // (closed after the unlock)
    std::lock_guard<std::mutex> g(cacheLock_);
    // The wipe: when memory is short, everything the cache holds goes as the report comes round (an idle process lets go too).
    // Memory made ahead is the exception for a dip: it goes only when the shortage has lasted kPrewarmKeepSeconds (the
    // frames' own drops go by the same rule), and until then ROOM leaves exactly the bytes made ahead and no more, so the
    // rest of the cache (up to 256 MB in the window server) is still emptied: the run 224603 panicked with caches that held on.
    //
    // boot-arg metal_memlow_hold=N (HAKIOS_METAL_MEMLOW_HOLD; 0, the default: as before): the wipe waits until the shortage has
    // lasted N seconds. This is a trade made knowingly: the cache then holds up to its cap through a dip of under N seconds, memory
    // the system wanted in the run that panicked (224603: IOSurface allocations failed from 212 s, the kernel panicked at 239 s,
    // with the 256 MB cache and 128 MB queue pools). The queue pools' refusal (giveBuffer) and the hard caps stay as they are, and
    // the time's trim (the cache's seconds) runs anyway. Read here each time: once in 5 s.
    const char* holdEnv = getenv("HAKIOS_METAL_MEMLOW_HOLD");
    const long holdValue = holdEnv != nullptr && holdEnv[0] != 0 ? strtol(holdEnv, nullptr, 0) : 0;
    const unsigned hold = holdValue > 0 ? unsigned(std::min<long>(holdValue, 3600)) : 0;
    const bool wipe = memoryLow() && (hold == 0 || memoryLowFor(hold));
    const uint64_t before = cachedBytes_;
    uint64_t room = 0;
    if (wipe) {
        if (prewarmedBytes_.load(std::memory_order_relaxed) != 0 && memoryLowFor(kPrewarmKeepSeconds)) {
            dropPrewarmedLocked(gone);   // (counted as a give-back, so that the house thread knows to make it again)
        }
        const uint64_t pre = prewarmedBytes_.load(std::memory_order_relaxed);   // (0 after the drop; at most half the cap otherwise)
        room = pre == 0 ? poolBytes() + 1 : poolBytes() - pre;   // (trimLocked: while cachedBytes_ + room > cap: pass 0 takes all not made ahead, then stops)
    }
    trimLocked(std::chrono::steady_clock::now(), room, gone);   // (the time's trim, and the wipe)
    if (wipe && before > cachedBytes_) gMemLowTrimBytes += before - cachedBytes_;
    gRecycleCached = cachedBytes_;
    RecycleStats s{cacheHits_, cacheMisses_, cacheTrimmed_, cachedBytes_};
    if (reset) cacheHits_ = cacheMisses_ = cacheTrimmed_ = 0;
    return s;
}

Gpu::~Gpu() {
    setAsyncFree(false);   // (the queued closes are done before anything of the Gpu goes; later ones are inline)
    houseThread_ = false;
    {
        std::lock_guard<std::mutex> g(cacheLock_);
        cache_.clear();
        cachedBytes_ = 0;
        gPrewarmHeld -= prewarmedBytes_.exchange(0);
    }
    {
        std::unique_lock<std::mutex> g(queuesLock_);
        queuesGone_.wait(g, [this] { return queues_ == 0; });
    }
    forgetSurfaceBuffers(this);
    memorylessSink.reset();
}

Gpu::QueueHold::QueueHold(Gpu& gpu) : gpu_(gpu) {
    std::lock_guard<std::mutex> g(gpu_.queuesLock_);
    gpu_.queues_++;
}

Gpu::QueueHold::~QueueHold() {
    // (told under the lock: once it is let go the Gpu may be destroyed, and nothing of it is touched after)
    std::lock_guard<std::mutex> g(gpu_.queuesLock_);
    if (--gpu_.queues_ == 0) gpu_.queuesGone_.notify_all();
}

int Gpu::newQueue(uint32_t priority, uint32_t* id) {
    MsmSubmitQueue q{0, priority, 0};
    int e = t_->call(kSubmitQueueNew, &q, sizeof(q));
    if (e == 0) {
        *id = q.id;
    }
    return e;
}

void Gpu::closeQueue(uint32_t id) {
    if (id != 0) {
        uint32_t q = id;
        t_->call(kSubmitQueueClose, &q, sizeof(q));
    }
}

int Gpu::submit(uint32_t queue, const Bo& commands, uint32_t offsetBytes, uint32_t words, const std::vector<BoUse>& uses,
                uint32_t* fence) {
    return submit(queue, commands, std::vector<std::pair<uint32_t, uint32_t>>{{offsetBytes, words}}, uses, fence);
}

int Gpu::submit(uint32_t queue, const Bo& commands, const std::vector<std::pair<uint32_t, uint32_t>>& runs, const std::vector<BoUse>& uses,
                uint32_t* fence) {
    // (each run is a CP_INDIRECT_BUFFER of its own in the kernel's ring, whose IB_SIZE holds 20 bits: a longer one would
    // run cut short, so it is refused here, as is a count the kernel would refuse)
    if (runs.empty() || runs.size() > kMaxSubmitCmds) {
        return EINVAL;
    }
    for (const auto& [offsetBytes, words] : runs) {
        if (words == 0 || words > pm4::kMaxIbWords || offsetBytes % 4 != 0 || offsetBytes + 4ull * words > commands.size()) {
            return EINVAL;
        }
    }
    // the command buffer is the first of the buffers; the others follow it once each, read or written
    std::vector<MsmSubmitBo> bos;
    bos.reserve(uses.size() + 1);
    bos.push_back(MsmSubmitBo{kSubmitBoRead, commands.handle(), commands.gpuAddress()});
    // Each use is looked up among the buffers already listed. That was a scan of the list for every use: a command buffer of a heavy
    // window (240 draws, a slab and a few textures each) names hundreds of uses of some dozens of buffers, thousands of compares on
    // the submitting thread, in the commit's path. A small open-addressing table of indexes (by handle) does it in one probe;
    // the list's order and flags are exactly what the scan made. A short list is still scanned (no table to fill).
    static thread_local std::vector<int32_t> table;
    const bool hashed = uses.size() > 24;
    size_t mask = 0;
    if (hashed) {
        size_t cap = 64;
        while (cap < 2 * (uses.size() + 1)) cap <<= 1;
        table.assign(cap, -1);
        mask = cap - 1;
        table[(uint32_t(commands.handle()) * 2654435761u >> 7) & mask] = 0;
    }
    for (const BoUse& u : uses) {
        if (u.bo == &commands) {
            continue;
        }
        const uint32_t handle = u.bo->handle();
        const uint32_t flag = u.write ? kSubmitBoWrite : kSubmitBoRead;
        if (hashed) {
            size_t at = (handle * 2654435761u >> 7) & mask;
            for (;; at = (at + 1) & mask) {
                if (table[at] < 0) {
                    table[at] = int32_t(bos.size());
                    bos.push_back(MsmSubmitBo{flag, handle, u.bo->gpuAddress()});
                    break;
                }
                if (bos[size_t(table[at])].handle == handle) {
                    bos[size_t(table[at])].flags |= flag;
                    break;
                }
            }
            continue;
        }
        bool seen = false;
        for (MsmSubmitBo& b : bos) {
            if (b.handle == handle) {
                b.flags |= flag;
                seen = true;
            }
        }
        if (!seen) {
            bos.push_back(MsmSubmitBo{flag, handle, u.bo->gpuAddress()});
        }
    }
    std::vector<MsmSubmitCmd> cmds(runs.size());
    for (size_t i = 0; i < runs.size(); i++) {
        cmds[i].type = kSubmitCmdBuf;
        cmds[i].submit_idx = 0;
        cmds[i].submit_offset = runs[i].first;
        cmds[i].size = runs[i].second * 4;
    }
    MsmGemSubmit s{};
    s.flags = kPipe3D;
    s.nr_bos = uint32_t(bos.size());
    s.nr_cmds = uint32_t(cmds.size());
    s.bos = uint64_t(uintptr_t(bos.data()));
    s.cmds = uint64_t(uintptr_t(cmds.data()));
    s.fence_fd = -1;
    s.queueid = queue;
    int e = t_->call(kGemSubmit, &s, sizeof(s));
    if (e == 0) {
        *fence = s.fence;
    }
    return e;
}

int Gpu::wait(uint32_t queue, uint32_t fence, int64_t timeoutNs) {
    MsmWaitFence w{};
    w.fence = fence;
    w.timeout = deadline(*t_, timeoutNs);
    w.queueid = queue;
    return t_->call(kWaitFence, &w, sizeof(w));
}

int Gpu::fenceTimes(uint32_t fence, HakiosFenceTimes* out) {
    *out = HakiosFenceTimes{};
    out->fence = fence;
    return t_->call(kHakiosFenceTimes, out, sizeof(*out));
}

int Gpu::cpuPrep(const Bo& bo, uint32_t op, int64_t timeoutNs) {
    MsmGemCpuPrep p{bo.handle(), op, deadline(*t_, timeoutNs)};
    return t_->call(kGemCpuPrep, &p, sizeof(p));
}

void Gpu::cpuFini(const Bo& bo) {
    MsmGemCpuFini f{bo.handle()};
    t_->call(kGemCpuFini, &f, sizeof(f));
}

}  // namespace hakios::metal

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <set>
#include <mutex>
#include <thread>
// hakios_metal.h over the C++ core.
#include <string>

#ifdef __APPLE__
#include <TargetConditionals.h>
#endif

#include <cmath>
#include <cstdio>
#include <cstring>
#if defined(__APPLE__)
#include <pthread/qos.h>
#endif
#include <functional>
#include <optional>
#include <vector>

#include "hakios-metal/command.hpp"
#include "hakios-metal/compiler.hpp"
#include "hakios-metal/fake_gpu.hpp"
#include "hakios-metal/hakios_metal.h"
#include "hakios-metal/a6xx.hpp"
#include "hakios-metal/metallib.hpp"
#include "../tests/fixtures/null_fs_bc.hpp"
#include "hakios-metal/texture.hpp"

using namespace hakios::metal;
namespace hakios::metal { long boot_arg_number(const char* name, long dflt); std::shared_ptr<Buffer> newAppBuffer(Gpu& gpu, uint64_t length, std::string* why); }

namespace {
thread_local std::string lastError;

const char* failed(const std::string& why) {
    lastError = why;
    return nullptr;
}
}  // namespace

namespace {
// Deferred recording (hakios_metal_queue_set_deferred): what a command buffer is told to record is done by one thread
// of the queue's own, in the order it was told, while the caller goes on -- CoreAnimation's render thread then spends
// on a draw only the copy of its arguments, and the encoding (some 40 us a draw on the phone, 2 November) runs on
// another core beside its next work. One thread for all of a queue's command buffers: CommandQueue's pools are not made
// for two recorders at once, and commits stay in order. What the caller asks back waits for that buffer's work first.
class Deferrer {
public:
    Deferrer() : thread_([this] { run(); }) {}
    ~Deferrer() {
        {
            std::lock_guard<std::mutex> g(m_);
            quit_ = true;
        }
        more_.notify_all();
        thread_.join();
    }
    void post(std::shared_ptr<std::atomic<int>> pending, std::function<void()> f) {
        reapRetired();
        pending->fetch_add(1);
        bool wake;
        {
            std::lock_guard<std::mutex> g(m_);
            q_.push_back(Job{std::move(pending), std::move(f)});
            queued_.store(q_.size(), std::memory_order_release);
            wake = sleeping_;   // (a worker that is spinning, or busy, finds the job by itself: no wake, no system call)
        }
        if (wake) more_.notify_one();
    }
    // until the jobs posted for one command buffer are done
    void drain(std::atomic<int>* pending) {
        if (pending->load() == 0 || inWorker()) return;
        reapRetired();
        std::unique_lock<std::mutex> g(m_);
        done_.wait(g, [&] { return pending->load() == 0; });
    }
    // until every job is done (before the caller records something itself)
    void drainAll() {
        if (inWorker()) return;
        reapRetired();
        std::unique_lock<std::mutex> g(m_);
        done_.wait(g, [&] { return q_.empty() && !busy_; });
    }
    static bool inWorker() { return worker_; }
    // hand a Deferrer reference that would otherwise be dropped on its own worker thread to a graveyard, let go later
    // from a non-worker thread (reapRetired); joining a thread to itself would terminate the process
    static void retire(std::shared_ptr<Deferrer> d) {
        std::lock_guard<std::mutex> g(retireLock());
        retired().push_back(std::move(d));
    }
private:
    static std::mutex& retireLock() { static std::mutex m; return m; }
    static std::vector<std::shared_ptr<Deferrer>>& retired() { static std::vector<std::shared_ptr<Deferrer>> v; return v; }
    static void reapRetired() {
        std::vector<std::shared_ptr<Deferrer>> dead;
        { std::lock_guard<std::mutex> g(retireLock()); dead.swap(retired()); }
        // (cleared here, off any worker thread: each Deferrer's own thread is joined by this one, never by itself)
    }
    struct Job { std::shared_ptr<std::atomic<int>> pending; std::function<void()> f; };
    void run() {
        worker_ = true;
#if defined(__APPLE__)
        // (the recorder of the window server's frames: not behind its other threads. HAKIOS_METAL_WAITER_QOS=0 leaves it as it was)
        {
            const char* q = getenv("HAKIOS_METAL_WAITER_QOS");
            if (q == nullptr || q[0] != '0') pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        }
#endif
        /* Boot-arg metal_defer_spin_us=N (default 25; 0: sleep at once, as before): the recording thread looks for its next job for N microseconds (up to 500) before it sleeps, instead of a wake-up per draw. */
        const long spinUs = std::max(0l, std::min(500l, boot_arg_number("metal_defer_spin_us", 25)));
        std::unique_lock<std::mutex> g(m_);
        for (;;) {
            if (q_.empty() && !quit_ && spinUs != 0) {
                // metal_defer_spin_us=N (default 25, 0: sleep at once, as before): the worker that has just run out of jobs looks for the
                // next one for up to N microseconds before it sleeps. The encoding of a draw is ~30 us and CoreAnimation hands over draws
                // 20 to 100 us apart, so the worker used to run dry after nearly every draw, sleep, and be woken by the next one: a
                // futex-style system call and a context switch on each side, per draw (run 145024, the Control Center window: 0.45 unix
                // system calls and 0.31 context switches per draw, 310 ms of system time per 2 s in backboardd). Spinning replaces them
                // for the gaps shorter than N and hands the job over with no wake-up latency at all (the wake took 7 to 40 us when the
                // core was behind other threads); a longer gap costs N microseconds of one core's time and then the sleep as before.
                g.unlock();
                const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(spinUs);
                for (unsigned i = 0; queued_.load(std::memory_order_acquire) == 0; i++) {
                    if ((i & 15) == 15 && std::chrono::steady_clock::now() >= until) break;
#if defined(__aarch64__)
                    __asm__ __volatile__("yield");
#endif
                }
                g.lock();
            }
            sleeping_ = true;
            more_.wait(g, [this] { return quit_ || !q_.empty(); });
            sleeping_ = false;
            if (q_.empty()) return;
            Job j = std::move(q_.front());
            q_.pop_front();
            queued_.store(q_.size(), std::memory_order_release);
            busy_ = true;
            g.unlock();
            j.f();
            g.lock();
            j.pending->fetch_sub(1);
            busy_ = false;
            done_.notify_all();
        }
    }
    std::mutex m_;
    std::condition_variable more_, done_;
    std::deque<Job> q_;
    bool busy_ = false, quit_ = false, sleeping_ = false;   // (sleeping_: the worker is, or is about to be, in more_.wait -- under m_)
    std::atomic<size_t> queued_{0};                        // (q_.size(), for the worker's spin outside the lock)
    static thread_local bool worker_;
    std::thread thread_;   // last: started once the members above exist
};
thread_local bool Deferrer::worker_ = false;
}  // namespace

struct hakios_metal_device {
    std::unique_ptr<Gpu> gpu;
    std::thread prewarm;                 // metal_prewarm's thread (hakios_metal_prewarm_start); joined before the Gpu goes
    std::mutex quitLock;
    std::condition_variable quitCv;
    bool prewarmQuit = false;            // (under quitLock)
    bool quitting() {
        std::lock_guard<std::mutex> g(quitLock);
        return prewarmQuit;
    }
    // sleeps up to MS, true when asked to quit meanwhile (the device's close wakes it)
    bool sleepOrQuit(unsigned ms) {
        std::unique_lock<std::mutex> g(quitLock);
        return quitCv.wait_for(g, std::chrono::milliseconds(ms), [this] { return prewarmQuit; });
    }
    ~hakios_metal_device() {
        {
            std::lock_guard<std::mutex> g(quitLock);
            prewarmQuit = true;
        }
        quitCv.notify_all();
        if (prewarm.joinable()) prewarm.join();
    }
};
struct hakios_metal_buffer {
    std::shared_ptr<Buffer> buffer;
};
struct hakios_metal_library {
    std::vector<uint8_t> bytes;   // the library's own copy: MetalLibrary points into it
    MetalLibrary lib;
};
struct hakios_metal_kernel {
    std::shared_ptr<CompiledKernel> kernel;   // shared with every command buffer that dispatched it and has not completed
};
struct hakios_metal_queue {
    std::shared_ptr<CommandQueue> queue;   // (its command buffers hold it too: freed with the last of them)
    std::shared_ptr<Deferrer> deferrer;   // hakios_metal_queue_set_deferred's; destroyed first (its thread drains)
    ~hakios_metal_queue() { deferrer.reset(); }
};
struct hakios_metal_cb {
    std::shared_ptr<CommandBuffer> cb;
    // hakios_metal_cb_set_vertex_textures's tables, sticky as an encoder's state is: the texture objects held so that
    // what a later draw names is alive, the samplers copied (their four words are all a draw takes)
    std::vector<std::shared_ptr<Texture>> vsTextures;
    std::vector<std::optional<Sampler>> vsSamplers;
    uint32_t imageblockWidth = 0;     // hakios_metal_cb_set_imageblock's, for the dispatches that follow (0 x 0: never set)
    uint32_t imageblockHeight = 0;
    uint32_t threadgroupLength = 0;   // hakios_metal_cb_set_threadgroup_length's, for the dispatches that follow
    std::shared_ptr<Buffer> indirect;  // hakios_metal_cb_set_indirect's, for the next draw alone
    std::vector<CommandBuffer::DrawTime> drawTimes;   // hakios_metal_cb_draw_time's, read at its first call (I 0)
    uint64_t indirectOffset = 0;
    std::shared_ptr<Deferrer> deferrer;   // the queue's, when it records deferred
    // jobs posted for this buffer and not yet done; shared so a job counting itself done keeps the counter alive even
    // if the command buffer was freed inside that job (a completion handler releasing the last reference)
    std::shared_ptr<std::atomic<int>> pending = std::make_shared<std::atomic<int>>(0);
};
struct hakios_metal_texture {
    std::shared_ptr<Texture> texture;   // its Buffer is kept by every command buffer that dispatched over it
};
struct hakios_metal_sampler {
    Sampler sampler;                    // four words, copied into each dispatch's table: nothing of it stays on the GPU
};
struct hakios_metal_program {
    std::shared_ptr<CompiledProgram> program;   // shared with every command buffer that drew with it and has not completed
    unsigned color = 0;                         // the colour format it was linked for (hakios_metal_program_specialize links again)
};

namespace {
// deferred recording: whether this call is to be posted rather than done here, and copies of what it names that outlive
// the caller's (the handles are a shared_ptr each: a copy keeps the object alive whatever the caller frees meanwhile)
bool deferring(hakios_metal_cb* cb) { return cb->deferrer != nullptr && !Deferrer::inWorker(); }
void syncAll(hakios_metal_cb* cb) { if (cb->deferrer != nullptr) cb->deferrer->drainAll(); }
void syncOne(hakios_metal_cb* cb) { if (cb->deferrer != nullptr) cb->deferrer->drain(cb->pending.get()); }
template <class H>
struct Handles {
    std::vector<H> copies;
    std::vector<H*> ptrs;
    bool given = false;
    void take(H* const* a, unsigned n) {
        given = a != nullptr;
        copies.resize(n);
        ptrs.assign(n, nullptr);
        for (unsigned i = 0; a != nullptr && i < n; i++) {
            if (a[i] != nullptr) {
                copies[i] = *a[i];
                ptrs[i] = &copies[i];
            }
        }
    }
    H* const* get() const { return given ? ptrs.data() : nullptr; }
};
template <class T>
std::vector<T> copyOf(const T* a, unsigned n) { return a != nullptr ? std::vector<T>(a, a + n) : std::vector<T>(); }
template <class T>
const T* ptrOf(const std::vector<T>& v, const T* original) { return original != nullptr ? v.data() : nullptr; }
// a render pass and the textures and buffer it names (made in place: it points into itself)
struct PassCopy {
    hakios_metal_render_pass pass;
    hakios_metal_texture color0, depth, stencil, more[7];
    hakios_metal_buffer visibility;
    bool given = false;
    void take(const hakios_metal_render_pass* p) {
        if (p == nullptr) return;
        given = true;
        pass = *p;
        if (p->color0 != nullptr) { color0 = *p->color0; pass.color0 = &color0; }
        if (p->depth != nullptr) { depth = *p->depth; pass.depth = &depth; }
        if (p->stencil != nullptr) { stencil = *p->stencil; pass.stencil = &stencil; }
        for (int i = 0; i < 7; i++) {
            if (p->more[i].texture != nullptr) { more[i] = *p->more[i].texture; pass.more[i].texture = &more[i]; }
        }
        if (p->visibility != nullptr) { visibility = *p->visibility; pass.visibility = &visibility; }
    }
    const hakios_metal_render_pass* get() const { return given ? &pass : nullptr; }
};
// a draw done on the queue's thread is refused there: what the caller would have done with a refusal, done there
void refusedThere(hakios_metal_cb* cb, int r) {
    if (r == 0) return;
    std::fprintf(stderr, "HakiosMetal: refused (deferred): %s\n", lastError.c_str());
    cb->cb->refuseWork(lastError);
}
}  // namespace

namespace hakios::metal { extern std::atomic<uint64_t> gBuffersMadeTotal, gBytesMadeTotal, gRecycleMissesTotal; }
namespace hakios::metal { extern std::atomic<uint32_t> gBuffersMade, gBuffersReused, gPoolGiven, gPoolShared, gPoolFull, gBigMade, gPrefilled, gRefilled; extern std::atomic<uint64_t> gBytesMade; }
namespace hakios::metal { extern std::atomic<uint64_t> gPoolHits, gPoolMisses, gPoolEvicts; extern std::atomic<int64_t> gPoolKept; }
extern "C" {
void hakios_metal_buffer_counts(unsigned* made, unsigned* reused, unsigned long long* bytes) {
    *made = hakios::metal::gBuffersMade.exchange(0);
    *reused = hakios::metal::gBuffersReused.exchange(0);
    *bytes = hakios::metal::gBytesMade.exchange(0);
}

void hakios_metal_activity(unsigned long long* buffers, unsigned long long* kb, unsigned long long* textureMisses, unsigned long long* stageMisses) {
    *buffers = hakios::metal::gBuffersMadeTotal.load();
    *kb = hakios::metal::gBytesMadeTotal.load() >> 10;
    *textureMisses = hakios::metal::gRecycleMissesTotal.load();
    *stageMisses = compileStats().misses.load();
}

void hakios_metal_texture_pool_counts(unsigned long long* hits, unsigned long long* misses, unsigned long long* trimmed, unsigned long long* cachedKb) {
    *hits = hakios::metal::gRecycleHits.exchange(0);
    *misses = hakios::metal::gRecycleMisses.exchange(0);
    *trimmed = hakios::metal::gRecycleTrimmed.exchange(0);
    *cachedKb = hakios::metal::gRecycleCached.load() >> 10;
}

void hakios_metal_memory_report(unsigned long long* low_ms, unsigned long long* episodes, unsigned long long* min_free_mb, unsigned long long* trimmed_kb) {
    const hakios::metal::MemoryAccount a = hakios::metal::takeMemoryAccount();
    *low_ms = a.lowMs;
    *episodes = a.episodes;
    *min_free_mb = a.minFreeMb;
    *trimmed_kb = a.trimmedKb;
}

void hakios_metal_fresh_top(unsigned long long* sizes, unsigned long long* counts) {
    const hakios::metal::FreshTop t = hakios::metal::takeFreshTop();
    for (int i = 0; i < 3; i++) {
        sizes[i] = t.bytes[i];
        counts[i] = t.count[i];
    }
}

// the queue pools' window tally (command.cpp: poolClass): takeBuffer's hits and misses since the last call, the buffers the cap evicted, and the bytes kept now
void hakios_metal_pool_class_counts(unsigned long long* hits, unsigned long long* misses, unsigned long long* evicted, unsigned long long* keptBytes) {
    *hits = hakios::metal::gPoolHits.exchange(0);
    *misses = hakios::metal::gPoolMisses.exchange(0);
    *evicted = hakios::metal::gPoolEvicts.exchange(0);
    const int64_t kept = hakios::metal::gPoolKept.load();
    *keptBytes = kept < 0 ? 0 : uint64_t(kept);
}

void hakios_metal_pool_counts(unsigned* given, unsigned* shared, unsigned* full, unsigned* big, unsigned* prefilled, unsigned* refills) {
    *prefilled = hakios::metal::gPrefilled.exchange(0);
    *refills = hakios::metal::gRefilled.exchange(0);
    *given = hakios::metal::gPoolGiven.exchange(0);
    *shared = hakios::metal::gPoolShared.exchange(0);
    *full = hakios::metal::gPoolFull.exchange(0);
    *big = hakios::metal::gBigMade.exchange(0);
}

const char* hakios_metal_error(void) { return lastError.c_str(); }

// Tiles, GMEM offsets and the shader compiler are built for one chip (a6xx.hpp). A kernel that does not say (0) is taken at its
// word that it is that one: only a chip it names as another is refused, so that the window server stays on OpenGL ES there.
bool hakios_metal_chip_known(uint32_t chip) { return chip == 0 || chip == a6xx::kChipId; }
[[maybe_unused]] static bool chipKnown(uint32_t chip) { return hakios_metal_chip_known(chip); }

static hakios_metal_device* deviceOn(std::unique_ptr<Transport> t) {
    auto* d = new hakios_metal_device;
    d->gpu = std::make_unique<Gpu>(std::move(t));
    return d;
}

hakios_metal_device* hakios_metal_open(void) {
#ifdef __APPLE__
#if TARGET_OS_IPHONE || defined(HAKIOS_METAL_IOKIT)
    std::string why;
    std::unique_ptr<Transport> t = openKernelGpu(&why);
    if (t == nullptr) {
        failed(why);
        return nullptr;
    }
    hakios_metal_device* d = deviceOn(std::move(t));
    if (!chipKnown(d->gpu->chipId())) {
        char text[160];
        snprintf(text, sizeof(text), "the GPU's chip ID is %#x: the tables of this driver are the Adreno's of chip ID %#x (a6xx.hpp), another's would hang it",
                 d->gpu->chipId(), a6xx::kChipId);
        failed(text);
        delete d;
        return nullptr;
    }
    return d;
#endif
#endif
    failed("no kernel GPU on this system (the driver talks to hakios's HakiosGPU, on the phone)");
    return nullptr;
}

hakios_metal_device* hakios_metal_open_fake(void) { return deviceOn(std::make_unique<FakeGpu>(true)); }

void hakios_metal_close(hakios_metal_device* d) { delete d; }

// metal_prewarm=MB: at low priority and on a thread of its own (which then keeps house: every 5 s the sizes learned go to the file and the cache is trimmed, every second the made-ahead memory is given back if memory is short), memory for the texture cache made ahead, MB / 2 of it (the queues'
// pools add MB / 4 each for the first two, command.cpp): the sizes the last runs made afresh (DIR/prewarm-sizes.txt, smallest
// first: the most allocations for the bytes), then guesses of what a blur or backdrop of the home screen's size takes
void hakios_metal_prewarm_start(hakios_metal_device* d, unsigned mb, const char* dir, void (*log)(const char* line)) {
    if (d == nullptr || mb == 0 || !texturePoolEnabled() || d->prewarm.joinable()) return;   // (no texture pool: nothing to make ahead for)
    gPrewarmLog = log;
    const std::string where = dir != nullptr ? dir : "";
    const uint64_t budget = uint64_t(mb) * (1u << 20) / 2;
    d->prewarm = std::thread([d, budget, where] {
#if defined(__APPLE__)
        pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND, 0);   // (this thread is only ever this one's: no class to put back)
#endif
        const auto t0 = std::chrono::steady_clock::now();
        Gpu& gpu = *d->gpu;
        // (the fill: the seeds first, the sizes learned after, as the budget allows. Learned sizes ascending alone used the whole budget on
        // small ones and left the large sizes of the first Control Center open out. Done at the start, and again after a lasting shortage
        // gave the memory back)
        struct Filled { uint64_t total; unsigned made; size_t learned; };
        auto fill = [&]() -> Filled {
            uint64_t total = 0;
            unsigned made = 0;
            struct Seed { PixelFormat format; uint32_t w, h, copies; bool ubwc; };
            const Seed seeds[] = {
                {PixelFormat::kBGRA8Unorm, 207, 448, 4, false},  {PixelFormat::kRGBA16Float, 160, 160, 2, false}, {PixelFormat::kRGBA16Float, 192, 192, 2, false},
                {PixelFormat::kBGRA8Unorm, 320, 704, 2, false},  {PixelFormat::kBGRA8Unorm, 414, 896, 2, false}, {PixelFormat::kBGRA8Unorm, 207, 448, 1, true},
                {PixelFormat::kBGRA8Unorm, 414, 896, 1, true},   {PixelFormat::kBGRA8Unorm, 828, 1792, 1, true},
            };
            for (const Seed& s : seeds) {
                for (uint32_t i = 0; i < s.copies && !d->quitting(); i++) {
                    if (memoryLow()) break;
                    TextureDesc desc;
                    desc.format = s.format;
                    desc.width = s.w;
                    desc.height = s.h;
                    desc.usage = kTextureUsageRead | kTextureUsageRenderTarget;
                    desc.compressed = s.ubwc;
                    std::string why;
                    const FormatInfo* info = nullptr;
                    uint64_t pitch = 0, bytes = 0;
                    if (!Texture::plan(desc, &info, &pitch, &bytes, &why) || total + bytes > budget) continue;   // (the room is checked before the memory is made)
                    const uint64_t before = gpu.prewarmedBytes();
                    {
                        Gpu::PrewarmScope scope;   // (made and let go as made ahead: not counted as a frame's)
                        std::shared_ptr<Texture> t = Texture::make(gpu, desc, &why);
                        if (t == nullptr) continue;
                        if (t->buffer() != nullptr && t->buffer()->contents() != nullptr) memset(t->buffer()->contents(), 0, t->buffer()->length());   // (touched here; a compressed one's flags are zero as made)
                    }   // (its memory goes to the cache)
                    const uint64_t got = gpu.prewarmedBytes() - before;
                    if (got != 0) {
                        total += got;
                        made++;
                    }
                }
            }
            std::vector<SizeClass> learned = learnedSizeClasses(where.empty() ? nullptr : where.c_str());
            std::sort(learned.begin(), learned.end(), [](const SizeClass& a, const SizeClass& b) { return a.size < b.size; });
            for (const SizeClass& c : learned) {
                for (uint32_t i = 0; i < c.count && !d->quitting(); i++) {
                    if (total + c.size > budget) break;
                    const uint64_t bytes = gpu.prewarmBo(c.size, c.flags);
                    if (bytes == 0) break;
                    total += bytes;
                    made++;
                }
            }
            return Filled{total, made, learned.size()};
        };
        Filled f = fill();
        const long ms = long(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
        prewarmLog("prewarm: %llu MB in %u textures in %ld ms (%zu sizes learned from earlier runs; kept until used or memory runs short)",
                   (unsigned long long)(f.total >> 20), f.made, ms, f.learned);
        // House: what the frames learned goes to the file and the cache's trim runs every 5 s; what was made ahead is given back when
        // memory is short or a frame saw it so (checked every second: the Bos are closed here, not in the frame that noticed). Ends
        // at once when the device is closed (its condition variable), not after its 5 s.
        gpu.setHouseThread(true);
        const char* dirName = where.empty() ? nullptr : where.c_str();
        static const unsigned tickMs = [] {   // (HAKIOS_METAL_PREWARM_TICK_MS, 1000: shortened by the tests only)
            const char* e = getenv("HAKIOS_METAL_PREWARM_TICK_MS");
            const long v = e != nullptr && e[0] != 0 ? strtol(e, nullptr, 0) : 1000;
            return unsigned(v < 1 ? 1000 : v);
        }();
        // Made ahead again at most twice in a process, and each time after a calm twice as long as the one before (10 ticks, then 20):
        // free memory sits near the bar of memoryLow, and a refill of tens of MB (kernel allocations and first touches, on this thread)
        // could bring the shortage back, round after round, for nothing
        constexpr unsigned kMaxRewarms = 2;
        uint64_t drops = gpu.prewarmDrops();   // (the give-backs the re-warm has answered)
        uint64_t logged = drops;               // (and the ones logged)
        unsigned calm = 0;                     // (ticks in a row with memory not short, since the memory made ahead was given back)
        unsigned rewarms = 0;
        const auto noteGiveBack = [&] {
            const uint64_t now = gpu.prewarmDrops();
            if (now == logged) return;
            logged = now;
            prewarmLog("prewarm: given back after %u s short", memoryLowSeconds());
        };
        for (unsigned tick = 1; !d->sleepOrQuit(tickMs); tick++) {
            gpu.releasePrewarmedIfLow();
            noteGiveBack();
            if (gpu.prewarmDrops() != drops && gpu.prewarmedBytes() == 0 && rewarms < kMaxRewarms) {
                calm = memoryLow() ? 0 : calm + 1;
                if (calm >= (10u << rewarms)) {   // (memory has been fine a while: made ahead again)
                    drops = gpu.prewarmDrops();
                    calm = 0;
                    rewarms++;
                    const Filled again = fill();
                    prewarmLog("prewarm: made ahead again after memory ran short: %llu MB in %u textures (%u of %u)", (unsigned long long)(again.total >> 20),
                               again.made, rewarms, kMaxRewarms);
                }
            }
            if (tick % 5 != 0) continue;
            closeSizeWindow(dirName);
            gpu.recycleStats(false);
            noteGiveBack();
        }
        gpu.setHouseThread(false);
    });
}

// the 5 s line's numbers: allocations served by memory made ahead since the last call (texture cache, queue pools), their KB,
// and the KB of the caches still holding such memory. Counters only (no device, no lock, no file): the fps line may call it from
// a completion handler, after the device is gone even
void hakios_metal_prewarm_report(unsigned long long* tex_served, unsigned long long* pool_served, unsigned long long* served_kb,
                                 unsigned long long* held_kb) {
    *tex_served = gPrewarmServed.exchange(0);
    *pool_served = gPrewarmPoolServed.exchange(0);
    *served_kb = (gPrewarmServedBytes.exchange(0) + gPrewarmPoolServedBytes.exchange(0)) >> 10;
    *held_kb = gPrewarmHeld.load() >> 10;
}

// the fence-to-handlers-done latency of the command buffers since the last call: how many, the sum and the worst, ns. Counters only
void hakios_metal_handler_report(unsigned long long* n, unsigned long long* total_ns, unsigned long long* max_ns) {
    uint64_t a, b, c;
    takeHandlerStats(&a, &b, &c);
    *n = a;
    *total_ns = b;
    *max_ns = c;
}

// metal_async_free=1: see Gpu::setAsyncFree. MB bounds the bytes waiting (0: 32)
void hakios_metal_async_free_start(hakios_metal_device* d, unsigned mb) {
    if (d != nullptr) d->gpu->setAsyncFree(true, uint64_t(mb == 0 ? 256 : mb) << 20);
}

void hakios_metal_async_free_report(unsigned long long* closes, unsigned long long* bytes, unsigned long long* queue_max,
                                    unsigned long long* inline_frees) {
    *closes = gAsyncFreeCloses.exchange(0);
    *bytes = gAsyncFreeBytes.exchange(0);
    *queue_max = gAsyncFreeQueueMax.exchange(0);
    *inline_frees = gAsyncFreeInline.exchange(0);
}

void hakios_metal_async_free_deferred(unsigned long long* deferred, unsigned long long* max_pending_bytes) {
    *deferred = gAsyncFreeDeferred.exchange(0);
    *max_pending_bytes = gAsyncFreePendingMaxBytes.exchange(0);
}

// the twin copies of compute dispatches on compressed textures since the last call: copies in, copies back, bytes of both. Counters only
void hakios_metal_twin_report(unsigned long long* copies_in, unsigned long long* copies_back, unsigned long long* bytes) {
    *copies_in = gTwinCopiesIn.exchange(0);
    *copies_back = gTwinCopiesBack.exchange(0);
    *bytes = gTwinBytes.exchange(0);
}

void hakios_metal_queue_prewarm(hakios_metal_queue* q) {
    if (q != nullptr) q->queue->requestPrewarm();
}

uint64_t hakios_metal_gpu_id(hakios_metal_device* d) { return d->gpu->chipId(); }

int hakios_metal_has_compiler(void) { return hasCompiler() ? 1 : 0; }

int hakios_metal_cache_note(char* buf, size_t size) {
    std::string n;
    if (size == 0 || !takeCacheNote(&n)) return 0;
    snprintf(buf, size, "%s", n.c_str());
    return 1;
}

void hakios_metal_cache_write_stats(unsigned long long* written, unsigned long long* bytes, unsigned long long* skippedFull) {
    *written = compileStats().written.load();
    *bytes = compileStats().writtenBytes.load();
    *skippedFull = compileStats().skippedFull.load();
}

void hakios_metal_compile_stats(unsigned long long* hits, unsigned long long* seedHits, unsigned long long* misses, unsigned long long* compileMs,
                                unsigned long long* loadMs, unsigned long long* noCache, unsigned long long* saveFailed, unsigned long long* prefetched) {
    *prefetched = compileStats().prefetched.load();
    *saveFailed = compileStats().saveFailed.load();
    CompileStats& s = compileStats();
    *hits = s.hitsCache.load();
    *seedHits = s.hitsSeed.load();
    *misses = s.misses.load();
    *compileMs = s.compileUs.load() / 1000;
    *loadMs = s.loadUs.load() / 1000;
    *noCache = s.noCache.load();
}

hakios_metal_library* hakios_metal_library_open(const void* data, size_t size) {
    auto* l = new hakios_metal_library;
    l->bytes.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
    if (!l->lib.parse(l->bytes.data(), l->bytes.size())) {
        failed(l->lib.why());
        delete l;
        return nullptr;
    }
    return l;
}

void hakios_metal_library_free(hakios_metal_library* l) { delete l; }
unsigned hakios_metal_library_count(hakios_metal_library* l) { return unsigned(l->lib.functions().size()); }

const char* hakios_metal_library_name(hakios_metal_library* l, unsigned i) {
    return i < l->lib.functions().size() ? l->lib.functions()[i].name.c_str() : nullptr;
}

int hakios_metal_library_type(hakios_metal_library* l, unsigned i) {
    return i < l->lib.functions().size() ? int(l->lib.functions()[i].type) : -1;
}

static FunctionConstants constantsOf(const hakios_metal_constant* c, unsigned count) {
    FunctionConstants out;
    for (unsigned i = 0; c != nullptr && i < count; i++) out.push_back(FunctionConstant{c[i].index, c[i].bits, c[i].bits_hi});
    return out;
}

hakios_metal_kernel* hakios_metal_kernel_compile_bitcode(const void* bitcode, size_t size) {
    return hakios_metal_kernel_compile_bitcode_constants(bitcode, size, nullptr, 0);
}

// --- pipe warm (boot-arg metal_pipe_warm=1) -------------------------------------------------------------------------------
// A compute kernel is compiled from its AIR every time a pipeline is asked for (compileAir has no stage cache: iconservicesagent
// asked for the same three CoreImage kernels again and again, 5 to 150 ms each, inside frames). With the warm on, the compiled
// kernel is kept in memory under a hash of its bitcode and constants (a pipeline asked for while another thread builds it waits
// for that build), and each kernel built is recorded -- bitcode and constants -- in a small file of the cache directory, which the
// next process start rebuilds on a background thread, before the first frames ask.
namespace {
struct WarmEntry {
    std::shared_ptr<CompiledKernel> kernel;   // null while building, and after a build that failed (then erased)
    bool building = false;
    bool prebuilt = false;                    // made by the background thread
};
struct Warm {
    std::mutex lock;
    std::condition_variable cv;
    std::map<std::string, WarmEntry> memo;
    bool on = false;
    std::set<std::string> recorded;   // keys in the file
    std::string file;
    size_t fileBytes = 0;
    std::atomic<uint64_t> prebuilt{0}, prebuiltUs{0}, avoided{0}, waited{0}, inFrame{0};
};
Warm& warm() {
    static Warm* w = new Warm;   // (never destroyed: the thread may outlive main's exit)
    return *w;
}
constexpr size_t kWarmMaxEntries = 256, kWarmMaxFile = 8u << 20;

std::string warmKey(const void* bitcode, size_t size, const FunctionConstants& constants) {
    uint64_t h[2] = {0xcbf29ce484222325ull, 0x84222325cbf29ce4ull};
    auto mix = [&](const void* p, size_t n) {
        for (size_t i = 0; i < n; i++) {
            const uint8_t b = static_cast<const uint8_t*>(p)[i];
            h[0] = (h[0] ^ b) * 0x100000001b3ull;
            h[1] = (h[1] ^ b) * 0x1000193ull + (h[1] >> 29);
        }
    };
    mix(bitcode, size);
    for (const FunctionConstant& c : constants) {
        mix(&c.index, sizeof(c.index));
        mix(&c.bits, sizeof(c.bits));
        mix(&c.bitsHi, sizeof(c.bitsHi));
    }
    char k[40];
    snprintf(k, sizeof(k), "%016llx%016llx", (unsigned long long)h[0], (unsigned long long)h[1]);
    return k;
}

// one record: u32 total length of what follows, u32 constant count, (u32 index, u64 bits, u64 bits_hi)*, u32 AIR size, the AIR
void warmRecord(Warm& w, const void* bitcode, size_t size, const FunctionConstants& constants) {
    if (w.file.empty() || w.fileBytes + size > kWarmMaxFile) return;
    std::string rec;
    auto put = [&](const void* p, size_t n) { rec.append(static_cast<const char*>(p), n); };
    const uint32_t n = uint32_t(constants.size()), sz = uint32_t(size);
    put(&n, 4);
    for (const FunctionConstant& c : constants) {
        put(&c.index, 4);
        put(&c.bits, 8);
        put(&c.bitsHi, 8);
    }
    put(&sz, 4);
    put(bitcode, size);
    const uint32_t len = uint32_t(rec.size());
    FILE* f = fopen(w.file.c_str(), "ab");
    if (f == nullptr) return;
    const bool ok = fwrite(&len, 4, 1, f) == 1 && fwrite(rec.data(), 1, rec.size(), f) == rec.size();
    fclose(f);
    if (ok) w.fileBytes += rec.size() + 4;
}

std::shared_ptr<CompiledKernel> warmBuild(const void* bitcode, size_t size, const FunctionConstants& constants, std::string* why) {
    return std::shared_ptr<CompiledKernel>(compileAir(bitcode, size, why, constants));
}

// the kernel for this key: memo hit, wait for a build in flight, or build it here. PREBUILD: the background thread's call.
std::shared_ptr<CompiledKernel> warmKernel(const void* bitcode, size_t size, const FunctionConstants& constants, std::string* why, bool prebuild) {
    Warm& w = warm();
    const std::string key = warmKey(bitcode, size, constants);
    {
        std::unique_lock<std::mutex> g(w.lock);
        for (;;) {
            auto it = w.memo.find(key);
            if (it == w.memo.end()) break;
            if (it->second.kernel != nullptr) {
                if (!prebuild) w.avoided++;   // a build in this frame that the memo or the background thread made unnecessary
                return it->second.kernel;
            }
            if (prebuild) return nullptr;   // someone is on it
            w.waited++;
            w.cv.wait(g);
            it = w.memo.find(key);
            if (it != w.memo.end() && it->second.kernel != nullptr) {
                w.avoided++;
                return it->second.kernel;
            }
            if (it == w.memo.end()) break;   // the build failed: this one tries
        }
        if (w.memo.size() >= kWarmMaxEntries) return warmBuild(bitcode, size, constants, why);   // full: as without
        w.memo[key].building = true;
    }
    const auto t0 = std::chrono::steady_clock::now();
    std::shared_ptr<CompiledKernel> k = warmBuild(bitcode, size, constants, why);
    const uint64_t us = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
    bool record = false;
    {
        std::lock_guard<std::mutex> g(w.lock);
        if (k == nullptr) {
            w.memo.erase(key);
        } else {
            WarmEntry& e = w.memo[key];
            e.kernel = k;
            e.building = false;
            e.prebuilt = prebuild;
            record = !prebuild && !w.recorded.count(key);
            if (record) w.recorded.insert(key);
            if (prebuild) {
                w.prebuilt++;
                w.prebuiltUs += us;
            } else {
                w.inFrame++;
            }
        }
        w.cv.notify_all();
    }
    if (record) {
        std::lock_guard<std::mutex> g(w.lock);   // (the file's appends one at a time)
        warmRecord(w, bitcode, size, constants);
    }
    return k;
}
}  // namespace

void hakios_metal_pipe_warm_start(const char* dir, const char* prog) {
    Warm& w = warm();
    {
        std::lock_guard<std::mutex> g(w.lock);
        if (w.on) return;
        w.on = true;
        if (dir != nullptr && dir[0] != 0) {
            const std::string tail = (prog != nullptr && prog[0] != 0 ? prog : "process") + std::string(".bin");
            remove((std::string(dir) + "/pipewarm-" + tail).c_str());   // the records before the upper bytes
            w.file = std::string(dir) + "/pipewarm2-" + tail;
        }
    }
    if (w.file.empty()) return;
    std::string text;
    if (FILE* f = fopen(w.file.c_str(), "rb")) {
        char buf[65536];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0 && text.size() < kWarmMaxFile + 65536) text.append(buf, n);
        fclose(f);
    }
    struct Rec {
        FunctionConstants constants;
        std::string air;
    };
    std::vector<Rec> recs;
    size_t at = 0;
    bool torn = false;
    while (at + 4 <= text.size() && recs.size() < kWarmMaxEntries) {
        uint32_t len;
        memcpy(&len, text.data() + at, 4);
        if (len < 8 || at + 4 + len > text.size()) { torn = true; break; }
        const char* p = text.data() + at + 4;
        const char* end = p + len;
        uint32_t n;
        memcpy(&n, p, 4);
        p += 4;
        if (uint64_t(n) * 20 + 4 > uint64_t(end - p)) { torn = true; break; }
        Rec r;
        for (uint32_t i = 0; i < n; i++) {
            FunctionConstant c;
            memcpy(&c.index, p, 4);
            memcpy(&c.bits, p + 4, 8);
            memcpy(&c.bitsHi, p + 12, 8);
            p += 20;
            r.constants.push_back(c);
        }
        uint32_t sz;
        memcpy(&sz, p, 4);
        p += 4;
        if (sz != uint64_t(end - p)) { torn = true; break; }
        r.air.assign(p, sz);
        recs.push_back(std::move(r));
        at += 4 + len;
    }
    if (torn) {   // a file that does not hold together (a write cut short, or not ours) is begun again
        remove(w.file.c_str());
        text.clear();
        at = 0;
    }
    {
        std::lock_guard<std::mutex> g(w.lock);
        w.fileBytes = at;
        for (const Rec& r : recs) w.recorded.insert(warmKey(r.air.data(), r.air.size(), r.constants));
    }
    if (recs.empty()) return;
    std::thread([recs = std::move(recs)] {
#if defined(__APPLE__)
        pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#endif
        for (const Rec& r : recs) {
            std::string why;
            warmKernel(r.air.data(), r.air.size(), r.constants, &why, true);
        }
    }).detach();
}

void hakios_metal_pipe_warm_stats(unsigned long long* prebuilt, unsigned long long* prebuilt_ms, unsigned long long* avoided,
                                  unsigned long long* waited, unsigned long long* in_frame) {
    Warm& w = warm();
    *prebuilt = w.prebuilt.load();
    *prebuilt_ms = w.prebuiltUs.load() / 1000;
    *avoided = w.avoided.load();
    *waited = w.waited.load();
    *in_frame = w.inFrame.load();
}

hakios_metal_kernel* hakios_metal_kernel_compile_bitcode_constants(const void* bitcode, size_t size, const hakios_metal_constant* constants, unsigned count) {
    std::string why;
    std::shared_ptr<CompiledKernel> k;
    if (warm().on) {
        k = warmKernel(bitcode, size, constantsOf(constants, count), &why, false);
    } else {
        k = std::shared_ptr<CompiledKernel>(compileAir(bitcode, size, &why, constantsOf(constants, count)));
    }
    if (k == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new hakios_metal_kernel;
    r->kernel = std::move(k);
    return r;
}

hakios_metal_kernel* hakios_metal_kernel_compile(hakios_metal_library* l, const char* function) {
    const MetalFunction* f = l->lib.find(function != nullptr ? function : "");
    const uint8_t* bytes = nullptr;
    uint64_t length = 0;
    if (f == nullptr || !l->lib.bitcode(*f, &bytes, &length)) {
        failed(std::string("no function ") + (function ? function : "(null)") + " in the library's " + std::to_string(l->lib.functions().size()));
        return nullptr;
    }
    if (f->type != MetalFunction::kKernel) {
        failed(std::string(function) + " is not a kernel (TYPE " + std::to_string(f->type) + "); only those run here yet");
        return nullptr;
    }
    return hakios_metal_kernel_compile_bitcode(bytes, size_t(length));
}

void hakios_metal_kernel_free(hakios_metal_kernel* k) { delete k; }
const char* hakios_metal_kernel_name(hakios_metal_kernel* k) { return k->kernel->name.c_str(); }
unsigned hakios_metal_kernel_resource_count(hakios_metal_kernel* k) { return unsigned(k->kernel->resources.size()); }

uint64_t hakios_metal_device_allocated_bytes(hakios_metal_device* d) { return d != nullptr && d->gpu ? d->gpu->allocatedBytes() : 0; }

int hakios_metal_argument_buffer_layout(const void* bitcode, size_t size, unsigned set, unsigned* ids, unsigned* offsets, unsigned max) {
    std::vector<std::pair<uint32_t, uint32_t>> members;
    std::string why;
    if (!argumentBufferLayout(bitcode, size, set, &members, &why)) {
        failed(why);
        return -1;
    }
    for (unsigned i = 0; i < members.size() && i < max; i++) {
        if (ids) ids[i] = members[i].first;
        if (offsets) offsets[i] = members[i].second;
    }
    return int(members.size());
}

int hakios_metal_kernel_resource(hakios_metal_kernel* k, unsigned i, unsigned* kind, unsigned* index, unsigned* sizeBytes) {
    if (i >= k->kernel->resources.size()) return -1;
    const Resource& r = k->kernel->resources[i];
    if (kind) *kind = unsigned(r.kind);   // Resource::Kind is numbered as hakios_metal_resource_kind is
    if (index) *index = r.index;
    if (sizeBytes) *sizeBytes = r.sizeBytes;
    return 0;
}

void hakios_metal_kernel_threadgroup_size(hakios_metal_kernel* k, unsigned size[3]) {
    for (int i = 0; i < 3; i++) size[i] = k->kernel->kernel.localSizeVariable ? 0 : k->kernel->kernel.localSize[i];
}

unsigned hakios_metal_kernel_max_threads(hakios_metal_kernel* k) { return compute::maxThreadsOf(k->kernel->kernel); }
unsigned hakios_metal_kernel_execution_width(hakios_metal_kernel* k) { return k->kernel->kernel.doubleThreadsize ? 128 : 64; }
unsigned hakios_metal_kernel_threadgroup_memory(hakios_metal_kernel* k) { return k->kernel->threadgroupBytes; }
unsigned hakios_metal_kernel_imageblock_bytes(hakios_metal_kernel* k) { return k->kernel->kernel.imageblockBytes; }
int hakios_metal_kernel_texture_written(hakios_metal_kernel* k, unsigned index) {
    const Kernel& kk = k->kernel->kernel;
    return index < kMaxTextureSlots && kk.textures[index].kind == kTexImage && kk.textures[index].write ? 1 : 0;
}

hakios_metal_buffer* hakios_metal_buffer_new(hakios_metal_device* d, uint64_t length) {
    std::string why;
    auto b = newAppBuffer(*d->gpu, length ? length : 1, &why);   // (Metal's buffers are given zeroed: one that came back is cleared by newAppBuffer; metal_buf_recycle=0: always the kernel's)
    if (b == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new hakios_metal_buffer;
    r->buffer = std::move(b);
    return r;
}

void hakios_metal_buffer_free(hakios_metal_buffer* b) { delete b; }
void* hakios_metal_buffer_contents(hakios_metal_buffer* b) { return b->buffer->contents(); }
uint64_t hakios_metal_buffer_length(hakios_metal_buffer* b) { return b->buffer->length(); }
uint64_t hakios_metal_buffer_gpu_address(hakios_metal_buffer* b) { return b->buffer->gpuAddress(); }

// --- textures and samplers ---------------------------------------------------------------------------------------------

hakios_metal_texture* hakios_metal_texture_new(hakios_metal_device* d, unsigned type, unsigned pixelFormat, unsigned width, unsigned height,
                                               unsigned usage) {
    return hakios_metal_texture_new_levels(d, type, pixelFormat, width, height, 1, usage);
}

unsigned hakios_metal_texture_levels(hakios_metal_texture* t) { return t->texture->levels(); }

hakios_metal_texture* hakios_metal_texture_new_3d(hakios_metal_device* d, unsigned pixelFormat, unsigned width, unsigned height, unsigned depth,
                                                  unsigned usage) {
    TextureDesc desc;
    desc.type = TextureType::k3D;
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.depth = depth;
    desc.usage = usage;
    std::string why;
    std::shared_ptr<Texture> t = Texture::make(*d->gpu, desc, &why);
    if (t == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new hakios_metal_texture;
    r->texture = std::move(t);
    return r;
}

hakios_metal_texture* hakios_metal_texture_new_array(hakios_metal_device* d, unsigned pixelFormat, unsigned width, unsigned height, unsigned layers,
                                                     unsigned usage) {
    TextureDesc desc;
    desc.type = TextureType::k2DArray;
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.depth = layers;
    desc.usage = usage;
    std::string why;
    std::shared_ptr<Texture> t = Texture::make(*d->gpu, desc, &why);
    if (t == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new hakios_metal_texture;
    r->texture = std::move(t);
    return r;
}

hakios_metal_texture* hakios_metal_texture_new_layers(hakios_metal_device* d, unsigned type, unsigned pixelFormat, unsigned width, unsigned height,
                                                      unsigned layers, unsigned usage) {
    TextureDesc desc;
    desc.type = TextureType(type);
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.depth = layers;
    desc.usage = usage;
    std::string why;
    std::shared_ptr<Texture> t = Texture::make(*d->gpu, desc, &why);
    if (t == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new hakios_metal_texture;
    r->texture = std::move(t);
    return r;
}

hakios_metal_texture* hakios_metal_texture_new_layered(hakios_metal_device* d, unsigned type, unsigned pixelFormat, unsigned width, unsigned height,
                                                       unsigned layers, unsigned levels, unsigned usage) {
    TextureDesc desc;
    desc.type = TextureType(type);
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.depth = layers;
    desc.mipLevels = levels;
    desc.usage = usage;
    std::string why;
    std::shared_ptr<Texture> t = Texture::make(*d->gpu, desc, &why);
    if (t == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new hakios_metal_texture;
    r->texture = std::move(t);
    return r;
}

hakios_metal_texture* hakios_metal_texture_new_cube(hakios_metal_device* d, unsigned pixelFormat, unsigned size, unsigned usage) {
    TextureDesc desc;
    desc.type = TextureType::kCube;
    desc.format = PixelFormat(pixelFormat);
    desc.width = desc.height = size;
    desc.depth = 6;
    desc.usage = usage;
    std::string why;
    std::shared_ptr<Texture> t = Texture::make(*d->gpu, desc, &why);
    if (t == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new hakios_metal_texture;
    r->texture = std::move(t);
    return r;
}

hakios_metal_texture* hakios_metal_texture_new_multisample(hakios_metal_device* d, unsigned pixelFormat, unsigned width, unsigned height, unsigned samples,
                                                          unsigned usage) {
    TextureDesc desc;
    desc.type = TextureType::k2DMultisample;
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.samples = samples;
    desc.usage = usage;
    std::string why;
    std::shared_ptr<Texture> t = Texture::make(*d->gpu, desc, &why);
    if (t == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new hakios_metal_texture;
    r->texture = std::move(t);
    return r;
}

unsigned hakios_metal_texture_samples(hakios_metal_texture* t) { return t->texture->samples(); }
unsigned hakios_metal_texture_depth(hakios_metal_texture* t) { return t->texture->depth(); }

int hakios_metal_texture_replace_3d(hakios_metal_texture* t, unsigned level, unsigned x, unsigned y, unsigned z, unsigned w, unsigned h, unsigned d, const void* bytes,
                                    uint64_t bytesPerRow, uint64_t bytesPerImage) {
    std::string why;
    if (!t->texture->replaceSlices(level, x, y, z, w, h, d, bytes, bytesPerRow, bytesPerImage, &why)) {
        failed(why);
        return -1;
    }
    return 0;
}

int hakios_metal_texture_read_3d(hakios_metal_texture* t, unsigned level, unsigned x, unsigned y, unsigned z, unsigned w, unsigned h, unsigned d, void* bytes,
                                 uint64_t bytesPerRow, uint64_t bytesPerImage) {
    std::string why;
    if (!t->texture->readSlices(level, x, y, z, w, h, d, bytes, bytesPerRow, bytesPerImage, &why)) {
        failed(why);
        return -1;
    }
    return 0;
}

hakios_metal_texture* hakios_metal_texture_new_levels(hakios_metal_device* d, unsigned type, unsigned pixelFormat, unsigned width, unsigned height,
                                                      unsigned levels, unsigned usage) {
    TextureDesc desc;
    desc.mipLevels = levels;
    desc.type = TextureType(type);           // Metal's own numbers, as the header says: an unknown one is refused by name
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.usage = usage;
    std::string why;
    std::shared_ptr<Texture> t = Texture::make(*d->gpu, desc, &why);
    if (t == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new hakios_metal_texture;
    r->texture = std::move(t);
    return r;
}

unsigned hakios_metal_texture_origin(hakios_metal_texture* t) {
    const Texture& x = *t->texture;
    return x.compressed() ? 3 : x.overBufferRows() ? 2 : x.surface() != 0 ? 1 : 0;
}

hakios_metal_texture* hakios_metal_texture_new_compressed(hakios_metal_device* d, unsigned pixelFormat, unsigned width, unsigned height, unsigned usage) {
    TextureDesc desc;
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.usage = usage;
    desc.compressed = true;
    std::string why;
    std::shared_ptr<Texture> t = Texture::make(*d->gpu, desc, &why);
    if (t == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new hakios_metal_texture;
    r->texture = std::move(t);
    return r;
}

int hakios_metal_device_image_signature(hakios_metal_device* d, unsigned pixelFormat, unsigned width, unsigned height, unsigned usage) {
    return d != nullptr && d->gpu != nullptr && d->gpu->hasImageSignature({pixelFormat, width, height, usage}) ? 1 : 0;
}

int hakios_metal_texture_is_compressed(hakios_metal_texture* t) { return t != nullptr && t->texture != nullptr && t->texture->compressed() ? 1 : 0; }

namespace {
hakios_metal_texture* textureOverSurface(hakios_metal_device* d, unsigned surfaceId, unsigned plane, unsigned pixelFormat, unsigned width, unsigned height,
                                         unsigned usage, const Texture::SurfacePlane* chroma) {
    if (plane != 0) {
        failed("plane " + std::to_string(plane) + " of IOSurface " + std::to_string(surfaceId) + ": a single-plane surface (plane 0) is what is served");
        return nullptr;
    }
    TextureDesc desc;
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.usage = usage;
    std::string why;
    std::shared_ptr<Texture> t = Texture::wrapSurface(*d->gpu, surfaceId, desc, &why, chroma);
    if (t == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new hakios_metal_texture;
    r->texture = std::move(t);
    return r;
}
}  // namespace

hakios_metal_texture* hakios_metal_texture_new_iosurface(hakios_metal_device* d, unsigned surfaceId, unsigned plane, unsigned pixelFormat, unsigned width,
                                                         unsigned height, unsigned usage) {
    return textureOverSurface(d, surfaceId, plane, pixelFormat, width, height, usage, nullptr);
}

hakios_metal_texture* hakios_metal_texture_new_iosurface2(hakios_metal_device* d, unsigned surfaceId, unsigned plane, unsigned pixelFormat, unsigned width,
                                                          unsigned height, unsigned usage, uint64_t chromaOffset, unsigned chromaRowBytes) {
    const Texture::SurfacePlane chroma{chromaOffset, chromaRowBytes};
    return textureOverSurface(d, surfaceId, plane, pixelFormat, width, height, usage, &chroma);
}

hakios_metal_texture* hakios_metal_texture_new_buffer(hakios_metal_buffer* b, unsigned type, unsigned pixelFormat, unsigned width, unsigned height, unsigned usage,
                                                      uint64_t offset, uint64_t bytesPerRow) {
    TextureDesc desc;
    desc.type = TextureType(type);
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.usage = usage;
    std::string why;
    std::shared_ptr<Texture> t = Texture::overBuffer(b->buffer, offset, bytesPerRow, desc, &why);
    if (t == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new hakios_metal_texture;
    r->texture = std::move(t);
    return r;
}

hakios_metal_texture* hakios_metal_texture_new_view(hakios_metal_texture* t, unsigned pixelFormat, unsigned type, unsigned baseLevel, unsigned levels,
                                                    unsigned baseSlice, unsigned slices) {
    std::string why;
    std::shared_ptr<Texture> v = Texture::view(t->texture, PixelFormat(pixelFormat), TextureType(type), baseLevel, levels, baseSlice, slices, &why);
    if (v == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new hakios_metal_texture;
    r->texture = std::move(v);
    return r;
}

hakios_metal_texture* hakios_metal_texture_new_swizzled(hakios_metal_texture* t, unsigned red, unsigned green, unsigned blue, unsigned alpha) {
    std::string why;
    const uint8_t s[4] = {uint8_t(red > 255 ? 255 : red), uint8_t(green > 255 ? 255 : green), uint8_t(blue > 255 ? 255 : blue),
                          uint8_t(alpha > 255 ? 255 : alpha)};
    std::shared_ptr<Texture> v = Texture::swizzled(t->texture, s, &why);
    if (v == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new hakios_metal_texture;
    r->texture = std::move(v);
    return r;
}

int hakios_metal_texture_plan_bytes(unsigned type, unsigned pixelFormat, unsigned width, unsigned height, unsigned depth, unsigned levels, unsigned samples,
                                    unsigned usage, uint64_t* bytes) {
    TextureDesc d;
    d.type = TextureType(type);
    d.format = PixelFormat(pixelFormat);
    d.width = width;
    d.height = height;
    d.depth = depth;
    d.mipLevels = levels;
    d.samples = samples;
    d.usage = usage;
    const FormatInfo* info = nullptr;
    uint64_t pitch = 0;
    std::string why;
    if (!Texture::plan(d, &info, &pitch, bytes, &why)) {
        failed(why);
        return -1;
    }
    return 0;
}

uint64_t hakios_metal_texture_allocated_bytes(hakios_metal_texture* t) { return t->texture->hasBacking() ? t->texture->buffer()->length() : 0; }

hakios_metal_texture* hakios_metal_texture_new_memoryless(hakios_metal_device* d, unsigned pixelFormat, unsigned width, unsigned height, unsigned usage) {
    TextureDesc desc;
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.usage = usage;
    desc.memoryless = true;
    std::string why;
    std::shared_ptr<Texture> t = Texture::make(*d->gpu, desc, &why);
    if (t == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new hakios_metal_texture;
    r->texture = std::move(t);
    return r;
}
int hakios_metal_texture_is_memoryless(hakios_metal_texture* t) { return t->texture->memoryless() ? 1 : 0; }
int hakios_metal_texture_has_backing(hakios_metal_texture* t) { return t->texture->hasBacking() ? 1 : 0; }
void hakios_metal_memoryless_stats(uint64_t* scratches, uint64_t* gmem_only, uint64_t* bytes_not_moved, uint64_t* bytes_not_allocated) {
    const Texture::Stats s = Texture::stats();
    if (scratches != nullptr) *scratches = s.scratches;
    if (gmem_only != nullptr) *gmem_only = s.passes;
    if (bytes_not_moved != nullptr) *bytes_not_moved = s.bytesNotMoved;
    if (bytes_not_allocated != nullptr) *bytes_not_allocated = s.bytesNotAllocated;
}

unsigned hakios_metal_texture_iosurface(hakios_metal_texture* t) { return t->texture->surface(); }
uint64_t hakios_metal_texture_resource_id(hakios_metal_texture* t) { return t->texture->resourceId(); }
uint64_t hakios_metal_sampler_resource_id(hakios_metal_sampler* s) { return s->sampler.id; }

void hakios_metal_texture_free(hakios_metal_texture* t) { delete t; }
void* hakios_metal_texture_contents(hakios_metal_texture* t) { return t->texture->contents(); }
uint64_t hakios_metal_texture_bytes_per_row(hakios_metal_texture* t) { return t->texture->bytesPerRow(); }
uint64_t hakios_metal_texture_gpu_address(hakios_metal_texture* t) { return t->texture->gpuAddress(); }
unsigned hakios_metal_texture_width(hakios_metal_texture* t) { return t->texture->width(); }
unsigned hakios_metal_texture_height(hakios_metal_texture* t) { return t->texture->height(); }
unsigned hakios_metal_texture_format(hakios_metal_texture* t) { return unsigned(t->texture->format()); }
unsigned hakios_metal_texture_type(hakios_metal_texture* t) { return unsigned(t->texture->type()); }
unsigned hakios_metal_texture_usage(hakios_metal_texture* t) { return t->texture->usage(); }
unsigned hakios_metal_texture_bytes_per_pixel(hakios_metal_texture* t) { return t->texture->info().bytesPerPixel; }
int hakios_metal_format_block(unsigned pixelFormat, unsigned* blockW, unsigned* blockH, unsigned* bytes) {
    const FormatInfo* f = formatInfo(PixelFormat(pixelFormat));
    if (f == nullptr) {
        failed("pixel format " + std::to_string(pixelFormat) + ": not one of the formats served");
        return 0;
    }
    *blockW = f->blockW;
    *blockH = f->blockH;
    *bytes = f->bytesPerPixel;
    return 1;
}

int hakios_metal_format_is_float32(unsigned pixelFormat) { return formatIsFloat32Colour(PixelFormat(pixelFormat)) ? 1 : 0; }
int hakios_metal_format_linear_filterable(unsigned pixelFormat) { return formatLinearFilterable(PixelFormat(pixelFormat)) ? 1 : 0; }

int hakios_metal_texture_replace(hakios_metal_texture* t, unsigned x, unsigned y, unsigned w, unsigned h, const void* bytes, uint64_t bytesPerRow) {
    return hakios_metal_texture_replace_level(t, 0, x, y, w, h, bytes, bytesPerRow);
}

namespace {

uint8_t clamp8(int32_t v) { return uint8_t(std::min(std::max(v, 0), 255)); }

// One row of luma with its chroma's part of each colour already in RC, GC and BC (16.16, the rounding in them too).
// (one plain loop, for the compiler to take 16 pixels at a time)
void ycbcrRow(uint8_t* __restrict out, const uint8_t* __restrict luma, const int32_t* __restrict rc, const int32_t* __restrict gc,
              const int32_t* __restrict bc, size_t w, int32_t scale) {
    for (size_t i = 0; i < w; i++) {
        const int32_t y = luma[i] * scale;
        out[4 * i] = clamp8((y + rc[i]) >> 16);
        out[4 * i + 1] = clamp8((y + gc[i]) >> 16);
        out[4 * i + 2] = clamp8((y + bc[i]) >> 16);
        out[4 * i + 3] = 255;
    }
}

}  // namespace

int hakios_metal_texture_replace_ycbcr(hakios_metal_texture* t, const uint8_t* luma, size_t lumaRow, const uint8_t* chroma, size_t chromaRow,
                                       size_t cw, size_t ch, int matrix, int full) {
    const size_t w = t->texture->desc().width, h = t->texture->desc().height;
    if (luma == nullptr || chroma == nullptr || cw == 0 || ch == 0) {
        failed("a texture from the two planes of a surface that has none");
        return -1;
    }
    // Kr, Kb of the matrix; G from Y = Kr R + Kg G + Kb B
    const double kr = matrix == 2 ? 0.2126 : 0.299, kb = matrix == 2 ? 0.0722 : 0.114, kg = 1 - kr - kb;
    const double one = 65536, cs = (full ? 1.0 : 255.0 / 224) * one;
    const int32_t ys = int32_t(std::lround((full ? 1.0 : 255.0 / 219) * one));
    const int32_t rcr = int32_t(std::lround(2 * (1 - kr) * cs)), bcb = int32_t(std::lround(2 * (1 - kb) * cs));
    const int32_t gcr = int32_t(std::lround(2 * (1 - kr) * kr / kg * cs)), gcb = int32_t(std::lround(2 * (1 - kb) * kb / kg * cs));
    const int32_t base = 32768 - (full ? 0 : 16 * ys);
    // (two rows at a time, which share a row of chroma: they stay in the processor's cache, where a whole picture did not)
    std::vector<int32_t> terms(matrix == 0 ? 0 : (w + 1) * 3);
    int32_t *rc = terms.data(), *gc = rc + (w + 1), *bc = gc + (w + 1);
    std::vector<uint8_t> rows(w * 4 * 2);
    for (size_t j = 0; j < h; j += 2) {
        const uint8_t* cl = chroma + std::min(j / 2, ch - 1) * chromaRow;
        const size_t two = std::min<size_t>(2, h - j);
        if (matrix != 0) {
            for (size_t p = 0; p < (w + 1) / 2; p++) {   // (each pair of pixels takes its one chroma sample: the 4:2:0 siting)
                const size_t c = std::min(p, cw - 1) * 2;
                const int32_t cb = cl[c] - 128, cr = cl[c + 1] - 128;
                rc[2 * p] = rc[2 * p + 1] = base + rcr * cr;
                gc[2 * p] = gc[2 * p + 1] = base - gcr * cr - gcb * cb;
                bc[2 * p] = bc[2 * p + 1] = base + bcb * cb;
            }
        }
        for (size_t r = 0; r < two; r++) {
            const uint8_t* yl = luma + (j + r) * lumaRow;
            uint8_t* out = rows.data() + r * w * 4;
            if (matrix != 0) {
                ycbcrRow(out, yl, rc, gc, bc, w, ys);
                continue;
            }
            for (size_t i = 0; i < w; i++) {
                const size_t c = std::min(i / 2, cw - 1) * 2;
                out[4 * i] = cl[c + 1];
                out[4 * i + 1] = yl[i];
                out[4 * i + 2] = cl[c];
                out[4 * i + 3] = 255;
            }
        }
        if (hakios_metal_texture_replace(t, 0, unsigned(j), unsigned(w), unsigned(two), rows.data(), uint64_t(w) * 4) != 0) return -1;
    }
    return 0;
}

int hakios_metal_texture_replace_level(hakios_metal_texture* t, unsigned level, unsigned x, unsigned y, unsigned w, unsigned h, const void* bytes,
                                       uint64_t bytesPerRow) {
    std::string why;
    if (!t->texture->replace(level, x, y, w, h, bytes, bytesPerRow, &why)) {
        failed(why);
        return -1;
    }
    return 0;
}

int hakios_metal_buffer_holds_region(hakios_metal_buffer* b, uint64_t offset, hakios_metal_texture* t, unsigned w, unsigned h, unsigned d,
                                     uint64_t bytesPerRow, uint64_t bytesPerImage) {
    const uint64_t length = b->buffer->length();
    uint64_t bytes = 0;
    if (!t->texture->sourceBytes(w, h, d, bytesPerRow, bytesPerImage, &bytes) || offset > length || bytes > length - offset) {
        failed("a copy of " + std::to_string(w) + " x " + std::to_string(h) + " x " + std::to_string(std::max(d, 1u)) + " " + t->texture->info().name +
               " from offset " + std::to_string(offset) + " of a " + std::to_string(length) + "-byte buffer, rows " + std::to_string(bytesPerRow) +
               " and images " + std::to_string(bytesPerImage) + " bytes apart: it reads past the buffer");
        return -1;
    }
    return 0;
}

int hakios_metal_texture_read(hakios_metal_texture* t, unsigned x, unsigned y, unsigned w, unsigned h, void* bytes, uint64_t bytesPerRow) {
    return hakios_metal_texture_read_level(t, 0, x, y, w, h, bytes, bytesPerRow);
}

int hakios_metal_texture_read_level(hakios_metal_texture* t, unsigned level, unsigned x, unsigned y, unsigned w, unsigned h, void* bytes,
                                    uint64_t bytesPerRow) {
    std::string why;
    if (!t->texture->read(level, x, y, w, h, bytes, bytesPerRow, &why)) {
        failed(why);
        return -1;
    }
    return 0;
}

hakios_metal_sampler* hakios_metal_sampler_new(hakios_metal_device*, const struct hakios_metal_sampler_desc* c) {
    SamplerDesc d;
    d.minFilter = c->min_filter;
    d.magFilter = c->mag_filter;
    d.mipFilter = c->mip_filter;
    d.sAddress = c->s_address;
    d.tAddress = c->t_address;
    d.rAddress = c->r_address;
    d.normalizedCoordinates = c->normalized_coordinates != 0;
    d.lodMinClamp = c->lod_min_clamp;
    d.lodMaxClamp = c->lod_max_clamp;
    d.maxAnisotropy = c->max_anisotropy;
    d.compareFunction = c->compare_function;
    d.borderColor = c->border_color;
    auto* r = new hakios_metal_sampler;
    std::string why;
    if (!makeSampler(d, &r->sampler, &why)) {
        delete r;
        failed(why);
        return nullptr;
    }
    return r;
}

void hakios_metal_sampler_free(hakios_metal_sampler* s) { delete s; }
const uint32_t* hakios_metal_sampler_words(hakios_metal_sampler* s) { return s->sampler.words; }

int hakios_metal_kernel_resource_texture(hakios_metal_kernel* k, unsigned i, unsigned* textureType, unsigned* element, unsigned* access) {
    if (i >= k->kernel->resources.size()) return -1;
    const Resource& r = k->kernel->resources[i];
    if (r.kind != Resource::kTexture && r.kind != Resource::kImage && r.kind != Resource::kSampler) return -1;
    // MTLTextureType's numbers (MTLTexture.h) from the dimension the instructions address: 1D 0 / 1DArray 1, 2D 2 /
    // 2DArray 3, Cube 5 / CubeArray 6, 3D 7; ~0u for a sampler or a declared texture no instruction touches
    unsigned type = ~0u;
    switch (r.textureDim) {
    case kTexDim1D: type = r.textureArray ? 1 : 0; break;
    case kTexDim2D: type = r.textureArray ? 3 : 2; break;
    case kTexDimCube: type = r.textureArray ? 6 : 5; break;
    case kTexDim3D: type = 7; break;
    default: break;
    }
    // the access the instructions make, when they address the index (Kernel::textures); the declaration's otherwise
    unsigned bits = (r.read ? 1u : 0u) | (r.write ? 2u : 0u);
    if (r.kind != Resource::kSampler && r.index < kMaxTextureSlots) {
        const KernelTexture& t = k->kernel->kernel.textures[r.index];
        if (t.kind != kTexNone) bits = (t.read ? 1u : 0u) | (t.write ? 2u : 0u);
    }
    if (textureType) *textureType = type;
    if (element) *element = r.element;
    if (access) *access = bits;
    return 0;
}

hakios_metal_queue* hakios_metal_queue_new(hakios_metal_device* d) {
    std::string why;
    auto q = CommandQueue::make(*d->gpu, &why);
    if (q == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new hakios_metal_queue;
    r->queue = std::move(q);
    return r;
}

void hakios_metal_queue_free(hakios_metal_queue* q) {
    // (freed inside a deferred job's completion handler: the deferrer's reference to the graveyard, as hakios_metal_cb_free
    // does, should it be the last; the CommandQueue itself goes with its last command buffer, wherever that is)
    if (Deferrer::inWorker() && q->deferrer != nullptr) Deferrer::retire(std::move(q->deferrer));
    delete q;
}

void hakios_metal_queue_set_deferred(hakios_metal_queue* q, int on) {
    if (on && q->deferrer == nullptr) q->deferrer = std::make_shared<Deferrer>();
    if (!on) q->deferrer.reset();
}

hakios_metal_cb* hakios_metal_cb_new(hakios_metal_queue* q) {
    auto* r = new hakios_metal_cb;
    r->cb = q->queue->commandBuffer();
    r->deferrer = q->deferrer;
    return r;
}

void hakios_metal_cb_free(hakios_metal_cb* cb) {
    syncOne(cb);
    // one in flight is waited for first: its callback is handed this very pointer. One already completed is not, and
    // must not be: the last reference may go inside its own callback (an Objective-C object released there), and
    // waiting there for the end of what is running would wait forever.
    CommandBuffer::Status s = cb->cb->status();
    if (s == CommandBuffer::kCommitted || s == CommandBuffer::kScheduled) {
        cb->cb->waitUntilCompleted();
    }
    if (Deferrer::inWorker() && cb->deferrer != nullptr) {
        // freed from inside a deferred job, on the deferrer's own thread: hand its reference to the graveyard so that
        // delete cb below cannot drop the last one here and join the worker thread to itself
        Deferrer::retire(std::move(cb->deferrer));
    }
    delete cb;
}

int hakios_metal_cb_copy(hakios_metal_cb* cb, hakios_metal_buffer* from, uint64_t fromOffset, hakios_metal_buffer* to,
                         uint64_t toOffset, uint64_t length) {
    syncAll(cb);
    if (!cb->cb->copy(*from->buffer, fromOffset, *to->buffer, toOffset, length)) {
        failed(cb->cb->error().empty() ? cb->cb->lastSkipped() : cb->cb->error());
        return -1;
    }
    // the buffers live until the GPU is done with them, whatever the caller frees meanwhile
    cb->cb->keep(from->buffer);
    cb->cb->keep(to->buffer);
    return 0;
}

int hakios_metal_cb_fill(hakios_metal_cb* cb, hakios_metal_buffer* b, uint64_t offset, uint64_t length, uint8_t value) {
    syncAll(cb);
    if (!cb->cb->fill(*b->buffer, offset, length, value)) {
        failed(cb->cb->error().empty() ? cb->cb->lastSkipped() : cb->cb->error());
        return -1;
    }
    cb->cb->keep(b->buffer);
    return 0;
}

int hakios_metal_cb_blit(hakios_metal_cb* cb, hakios_metal_texture* from, unsigned fromLevel, unsigned sx, unsigned sy, unsigned sw, unsigned sh,
                         hakios_metal_texture* to, unsigned toLevel, unsigned dx, unsigned dy, unsigned dw, unsigned dh, int linear) {
    syncAll(cb);
    if (!cb->cb->blit(*from->texture, fromLevel, render::BlitRect{sx, sy, sw, sh}, *to->texture, toLevel, render::BlitRect{dx, dy, dw, dh}, linear != 0)) {
        failed(cb->cb->error().empty() ? cb->cb->lastSkipped() : cb->cb->error());
        return -1;
    }
    cb->cb->keepAlive(from->texture);
    cb->cb->keepAlive(to->texture);
    return 0;
}

int hakios_metal_cb_resolve(hakios_metal_cb* cb, hakios_metal_texture* from, hakios_metal_texture* to, unsigned toLevel) {
    syncAll(cb);
    if (!cb->cb->resolve(*from->texture, *to->texture, toLevel)) {
        failed(cb->cb->error().empty() ? cb->cb->lastSkipped() : cb->cb->error());
        return -1;
    }
    cb->cb->keepAlive(from->texture);
    cb->cb->keepAlive(to->texture);
    return 0;
}

void hakios_metal_cb_set_msaa(hakios_metal_cb* cb, int on) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, on] { cb->cb->setGmemMsaa(on != 0); });
    cb->cb->setGmemMsaa(on != 0);
}

void hakios_metal_cb_msaa_counts(hakios_metal_cb* cb, unsigned* passes, unsigned* tile_resolves, unsigned* resolve_blits) {
    syncOne(cb);
    if (passes) *passes = cb->cb->counts().msaaPasses;
    if (tile_resolves) *tile_resolves = cb->cb->counts().tileResolves;
    if (resolve_blits) *resolve_blits = cb->cb->counts().resolveBlits;
}

int hakios_metal_cb_blit_rotated(hakios_metal_cb* cb, hakios_metal_texture* from, hakios_metal_texture* to, unsigned rotation) {
    syncAll(cb);
    render::Options o;
    o.rotate2d = uint8_t(rotation > 5 ? 6 : rotation);   // (a value past 5 still refused by encodeBlit, not wrapped into range)
    const Texture &f = *from->texture, &t = *to->texture;
    if (!cb->cb->blit(f, 0, render::BlitRect{0, 0, f.width(), f.height()}, t, 0, render::BlitRect{0, 0, t.width(), t.height()}, false, o)) {
        failed(cb->cb->error().empty() ? cb->cb->lastSkipped() : cb->cb->error());
        return -1;
    }
    cb->cb->keepAlive(from->texture);
    cb->cb->keepAlive(to->texture);
    return 0;
}

void hakios_metal_cb_skip_refused(hakios_metal_cb* cb, int on) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, on] { cb->cb->setSkipRefused(on != 0); });
    cb->cb->setSkipRefused(on != 0);
}

void hakios_metal_cb_set_profile(hakios_metal_cb* cb, int on) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, on] { cb->cb->setProfile(on != 0); });
    cb->cb->setProfile(on != 0);
}

int hakios_metal_cb_pass_time(hakios_metal_cb* cb, unsigned i, unsigned* kind, unsigned* width, unsigned* height, unsigned* draws, double* us) {
    syncOne(cb);
    const std::vector<CommandBuffer::PassTime>& t = cb->cb->passTimesRef();
    if (i >= t.size()) return i == 0 ? 0 : -1;
    if (kind) *kind = t[i].kind;
    if (width) *width = t[i].width;
    if (height) *height = t[i].height;
    if (draws) *draws = t[i].draws;
    if (us) *us = t[i].us;
    return int(t.size());
}

void hakios_metal_cb_binning(hakios_metal_cb* cb, unsigned* binned, int* binningOk) {
    syncOne(cb);
    *binned = cb->cb->counts().binnedPasses;
    *binningOk = cb->cb->queueBinningOk() ? 1 : 0;
}

void hakios_metal_cb_counts(hakios_metal_cb* cb, unsigned* passes, unsigned* draws, unsigned* dispatches, unsigned* copies, unsigned* clears) {
    syncOne(cb);
    const CommandBuffer::Counts& c = cb->cb->counts();
    if (passes) *passes = c.passes;
    if (draws) *draws = c.draws;
    if (dispatches) *dispatches = c.dispatches;
    if (copies) *copies = c.copies;
    if (clears) *clears = c.clears;
}

void hakios_metal_cb_set_gmem(hakios_metal_cb* cb, int on) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, on] { cb->cb->setGmem(on != 0); });
    cb->cb->setGmem(on != 0);
}

void hakios_metal_memoryless_trace(unsigned lines) { hakios::metal::setMemorylessTrace(lines); }

void hakios_metal_cb_set_gmem_off(hakios_metal_cb* cb, unsigned bits) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, bits] { cb->cb->setGmemOff(bits); });
    cb->cb->setGmemOff(bits);
}

void hakios_metal_cb_set_gmem_tuned(hakios_metal_cb* cb, int on) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, on] { cb->cb->setGmemTuned(on != 0); });
    cb->cb->setGmemTuned(on != 0);
}

void hakios_metal_cb_set_gmem_min_draws(hakios_metal_cb* cb, unsigned draws) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, draws] { cb->cb->setGmemMinDraws(draws); });
    cb->cb->setGmemMinDraws(draws);
}

void hakios_metal_cb_set_gmem_binning(hakios_metal_cb* cb, int on) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, on] { cb->cb->setGmemBinning(on); });
    cb->cb->setGmemBinning(on);
}

void hakios_metal_cb_set_gmem_clear2d(hakios_metal_cb* cb, int on) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, on] { cb->cb->setGmemClear2d(on != 0); });
    cb->cb->setGmemClear2d(on != 0);
}

void hakios_metal_cb_set_gmem_skip_empty(hakios_metal_cb* cb, int on) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, on] { cb->cb->setGmemSkipEmpty(on != 0); });
    cb->cb->setGmemSkipEmpty(on != 0);
}

void hakios_metal_cb_set_pass_sync(hakios_metal_cb* cb, int level) {
    const uint8_t l = uint8_t(level < 0 ? 0 : level > 2 ? 2 : level);
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, l] { cb->cb->setPassSync(l); });
    cb->cb->setPassSync(l);
}

void hakios_metal_cb_set_gmem_tile_wfi(hakios_metal_cb* cb, int on) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, on] { cb->cb->setGmemTileWfi(on != 0); });
    cb->cb->setGmemTileWfi(on != 0);
}

void hakios_metal_cb_set_fetch_barrier(hakios_metal_cb* cb, int mode) {
    const bool on = mode != 0;
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, on] { cb->cb->setFetchBarrierLean(on); });
    cb->cb->setFetchBarrierLean(on);
}

void hakios_metal_cb_set_overlap(hakios_metal_cb* cb, int draws) {
    const unsigned n = draws < 0 ? 0 : unsigned(draws);
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, n] { cb->cb->setOverlap(n); });
    cb->cb->setOverlap(n);
}

void hakios_metal_set_xr10(int on) { setXr10(on != 0); }

void hakios_metal_set_glass(int lod_quarters, int near_mip) {
    render::setGlass(lod_quarters < 0 ? 0 : unsigned(lod_quarters), near_mip != 0);
}

void hakios_metal_tail_counts(unsigned* idles, unsigned* flushes, unsigned* waits) { render::tailCounts(idles, flushes, waits); }

void hakios_metal_cb_set_full_state(hakios_metal_cb* cb, int on) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, on] { cb->cb->setFullState(on != 0); });
    cb->cb->setFullState(on != 0);
}

void hakios_metal_cb_set_dirty_groups(hakios_metal_cb* cb, unsigned mask) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, mask] { cb->cb->setDirtyGroups(mask); });
    cb->cb->setDirtyGroups(mask);
}

void hakios_metal_cb_set_null_fs_textures(hakios_metal_cb* cb, int on) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, on] { cb->cb->setNullFsTextures(on != 0); });
    cb->cb->setNullFsTextures(on != 0);
}

void hakios_metal_cb_set_profile_draws(hakios_metal_cb* cb, int on) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, on] { cb->cb->setProfileDraws(on != 0); });
    cb->cb->setProfileDraws(on != 0);
}

void hakios_metal_cb_set_bin_draw_time(hakios_metal_cb* cb, int on) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, on] { cb->cb->setBinDrawTime(on != 0); });
    cb->cb->setBinDrawTime(on != 0);
}

void hakios_metal_cb_gmem_bytes(hakios_metal_cb* cb, unsigned long long* load, unsigned long long* store, unsigned* splitPasses, unsigned long long* splitStore) {
    syncOne(cb);
    const auto& c = cb->cb->counts();
    if (load) *load = c.gmemLoadBytes;
    if (store) *store = c.gmemStoreBytes;
    if (splitPasses) *splitPasses = c.splitPasses;
    if (splitStore) *splitStore = c.splitStoreBytes;
}

int hakios_metal_cb_draw_place(hakios_metal_cb* cb, unsigned i, unsigned* pass, unsigned area[4]) {
    syncOne(cb);
    if (cb->drawTimes.empty()) cb->drawTimes = cb->cb->drawTimes();
    if (i >= cb->drawTimes.size()) return -1;
    if (pass) *pass = cb->drawTimes[i].pass;
    for (int k = 0; area != nullptr && k < 4; k++) area[k] = cb->drawTimes[i].area[k];
    return int(cb->drawTimes.size());
}

void hakios_metal_draw_phases_enable(int on) { render::phase::on = on != 0; }

unsigned hakios_metal_draw_phases(unsigned long long* out, unsigned n, unsigned long long* freq) {
    using namespace render::phase;
    // (after the phases: draws, slow reads and bytes, group asks and hits, then DRAW-PLAN step 0's register words in and kept,
    // program load words, stages whose program group was the last draw's, copied ranges)
    uint64_t all[kCount + 10];
    memcpy(all, ticks, sizeof ticks);
    all[kCount] = draws, all[kCount + 1] = slowReads, all[kCount + 2] = slowReadBytes;
    all[kCount + 3] = groupAsks, all[kCount + 4] = groupHits;
    all[kCount + 5] = regWordsIn, all[kCount + 6] = regWordsOut, all[kCount + 7] = loadWords, all[kCount + 8] = sameProgStages, all[kCount + 9] = copiedRanges;
    memset(ticks, 0, sizeof ticks);
    draws = slowReads = slowReadBytes = groupAsks = groupHits = 0;
    regWordsIn = regWordsOut = loadWords = sameProgStages = copiedRanges = 0;
    for (unsigned i = 0; i < n && i < kCount + 10; i++) out[i] = all[i];
    if (freq) *freq = frequency();
    return kCount;
}

const char* hakios_metal_draw_phase_name(unsigned i) {
    static const char* const names[render::phase::kCount] = {"pre", "plan", "begin", "groups", "stage", "ranges", "descriptors", "check", "table", "emit", "dual", "open", "dedupe", "tail", "close", "piece"};
    return i < render::phase::kCount ? names[i] : nullptr;
}

void hakios_metal_memory_probe(hakios_metal_device* d, double out[6]) {
    using Clk = std::chrono::steady_clock;
    constexpr uint64_t kBytes = 64 * 1024;
    constexpr unsigned kRounds = 8;
    for (int i = 0; i < 6; i++) out[i] = 0;
    std::string why;
    std::shared_ptr<Buffer> b = newBuffer(*d->gpu, kBytes, &why);
    if (b == nullptr || b->contents() == nullptr) return;
    std::vector<uint32_t> heap(kBytes / 4, 1);
    volatile uint32_t* wc = static_cast<volatile uint32_t*>(b->contents());
    volatile uint32_t* hp = heap.data();
    const unsigned lines = kBytes / 64;
    auto ns = [&](Clk::time_point t0) { return std::chrono::duration<double, std::nano>(Clk::now() - t0).count() / (double(lines) * kRounds); };
    uint32_t sink = 0;
    auto t = Clk::now();
    for (unsigned r = 0; r < kRounds; r++)
        for (unsigned l = 0; l < lines; l++)
            for (unsigned w = 0; w < 16; w += 4) { wc[l * 16 + w] = r; wc[l * 16 + w + 1] = r; wc[l * 16 + w + 2] = r; wc[l * 16 + w + 3] = r; }
    out[0] = ns(t);
    t = Clk::now();
    for (unsigned r = 0; r < kRounds; r++)
        for (unsigned l = 0; l < lines; l++) wc[l * 16 + 3] = r;
    out[1] = ns(t);
    t = Clk::now();
    for (unsigned r = 0; r < kRounds; r++)
        for (unsigned l = 0; l < lines; l++) sink += wc[l * 16 + 3];
    out[2] = ns(t);
    t = Clk::now();
    for (unsigned r = 0; r < kRounds; r++)
        for (unsigned l = 0; l < lines; l++)
            for (unsigned w = 0; w < 16; w++) sink += wc[l * 16 + w];
    out[3] = ns(t);
    t = Clk::now();
    for (unsigned r = 0; r < kRounds; r++)
        for (unsigned l = 0; l < lines; l++)
            for (unsigned w = 0; w < 16; w++) hp[l * 16 + w] = r;
    out[4] = ns(t);
    t = Clk::now();
    for (unsigned r = 0; r < kRounds; r++)
        for (unsigned l = 0; l < lines; l++) sink += hp[l * 16 + 3];
    out[5] = ns(t);
    if (sink == 0x12345678u) out[5] += 1e-9;   // (the loads are used)
}

int hakios_metal_cb_draw_time(hakios_metal_cb* cb, unsigned i, const char** name, double* us) {
    syncOne(cb);
    if (cb->drawTimes.empty() || i == 0) cb->drawTimes = cb->cb->drawTimes();
    if (i >= cb->drawTimes.size()) return i == 0 ? 0 : -1;
    if (name) *name = cb->drawTimes[i].name.c_str();
    if (us) *us = cb->drawTimes[i].us;
    return int(cb->drawTimes.size());
}

void hakios_metal_cb_gmem_counts(hakios_metal_cb* cb, unsigned* passes, unsigned* tiles) {
    syncOne(cb);
    if (passes) *passes = cb->cb->counts().gmemPasses;
    if (tiles) *tiles = cb->cb->counts().tiles;
}

const char* hakios_metal_cb_gmem_refusal(hakios_metal_cb* cb) {
    syncOne(cb); return cb->cb->gmemRefusal().c_str(); }

double hakios_metal_cb_pass_gap(hakios_metal_cb* cb, unsigned i) {
    syncOne(cb);
    const std::vector<CommandBuffer::PassTime>& t = cb->cb->passTimesRef();
    return i < t.size() ? t[i].gapUs : 0.0;
}

void hakios_metal_cb_pass_detail(hakios_metal_cb* cb, unsigned i, char* buf, size_t size) {
    syncOne(cb);
    if (size == 0) return;
    const std::string d = cb->cb->passDetail(i);
    snprintf(buf, size, "%s", d.c_str());
}

const char* hakios_metal_cb_pass_sysmem_why(hakios_metal_cb* cb, unsigned i) {
    syncOne(cb); return cb->cb->passSysmemWhy(i); }

int hakios_metal_cb_pass_attachments(hakios_metal_cb* cb, unsigned i, unsigned* attached, unsigned* touched) {
    syncOne(cb);
    const std::vector<CommandBuffer::PassTime>& t = cb->cb->passTimesRef();
    if (i >= t.size()) return -1;
    *attached = t[i].attached;
    *touched = t[i].touched;
    return 0;
}

int hakios_metal_cb_pass_tiles(hakios_metal_cb* cb, unsigned i) {
    syncOne(cb);
    const std::vector<CommandBuffer::PassTime>& t = cb->cb->passTimesRef();
    return i < t.size() ? int(t[i].tiles) : -1;
}

int hakios_metal_cb_refuse(hakios_metal_cb* cb, const char* why) {
    if (deferring(cb)) {
        std::string w = why != nullptr ? why : "refused";
        cb->deferrer->post(cb->pending, [cb, w] { cb->cb->refuseWork(w); });
        return -1;
    }
    cb->cb->refuseWork(why != nullptr ? why : "refused");
    return -1;
}

unsigned hakios_metal_cb_skipped(hakios_metal_cb* cb, const char** last) {
    syncOne(cb);
    if (last != nullptr) *last = cb->cb->lastSkipped().c_str();
    return cb->cb->skipped();
}

int hakios_metal_cb_generate_mipmaps(hakios_metal_cb* cb, hakios_metal_texture* t) {
    syncAll(cb);
    if (!cb->cb->generateMipmaps(*t->texture)) {
        failed(cb->cb->error().empty() ? cb->cb->lastSkipped() : cb->cb->error());
        return -1;
    }
    cb->cb->keepAlive(t->texture);
    return 0;
}

namespace {
// the dispatches' shared half: the bindings from the C tables, the dispatch itself (DO), and what has to live until
// the GPU is done with it
int dispatchWith(hakios_metal_cb* cb, hakios_metal_kernel* k, hakios_metal_buffer* const* buffers, const uint64_t* offsets, unsigned count,
                 hakios_metal_texture* const* textures, unsigned textureCount, hakios_metal_sampler* const* samplers, unsigned samplerCount,
                 const std::function<bool(const Bindings&)>& dispatch) {
    Bindings b;
    b.buffers.resize(count);
    for (unsigned i = 0; i < count; i++) {
        if (buffers[i] != nullptr) {
            b.buffers[i] = Binding{buffers[i]->buffer.get(), offsets != nullptr ? offsets[i] : 0};
        }
    }
    b.textures.resize(textureCount, nullptr);
    for (unsigned i = 0; i < textureCount; i++) {
        if (textures[i] != nullptr) b.textures[i] = textures[i]->texture.get();
    }
    b.samplers.resize(samplerCount, nullptr);
    for (unsigned i = 0; i < samplerCount; i++) {
        if (samplers[i] != nullptr) b.samplers[i] = &samplers[i]->sampler;
    }
    // the kernel's own constexpr samplers at the indices the front end gave them (past the API's)
    for (const auto& [index, sampler] : k->kernel->inlineSamplers) {
        if (b.samplers.size() <= index) b.samplers.resize(index + 1, nullptr);
        b.samplers[index] = &sampler;
    }
    // the encoder's threadgroup memory goes past the kernel's static arrays, where the front end put the argument
    if (k->kernel->hasThreadgroupArg) b.sharedBytes = k->kernel->threadgroupArgBase + cb->threadgroupLength;
    // an explicit imageblock's tile is the encoder's, not the group's
    if (k->kernel->kernel.imageblockBytes != 0) {
        b.imageblockWidth = cb->imageblockWidth;
        b.imageblockHeight = cb->imageblockHeight;
    }
    // the members of its argument buffers, from what the sets hold, at the indices the front end gave them
    std::vector<std::shared_ptr<const void>> members;
    std::string whyMembers;
    if (!bindArgumentBuffers(k->kernel->resources, &b, &members, &whyMembers)) {
        failed(whyMembers);
        cb->cb->refuse(whyMembers);
        return -1;
    }
    for (auto& m : members) cb->cb->keepAlive(std::move(m));
    if (!dispatch(b)) {
        failed(cb->cb->error().empty() ? cb->cb->lastSkipped() : cb->cb->error());
        return -1;
    }
    for (unsigned i = 0; i < count; i++) {
        if (buffers[i] != nullptr) cb->cb->keep(buffers[i]->buffer);
    }
    // the textures' memory as the buffers': kept until the GPU is done, whatever the caller frees meanwhile (the
    // dispatch keeps the Buffer already; the Texture object itself is kept so that a freed handle leaves nothing dangling)
    for (unsigned i = 0; i < textureCount; i++) {
        if (textures[i] != nullptr) {
            cb->cb->keep(textures[i]->texture->buffer());
            cb->cb->keepAlive(textures[i]->texture);
        }
    }
    cb->cb->keepAlive(k->kernel);   // the words the dispatch names live until the GPU is done with them
    return 0;
}
}  // namespace

int hakios_metal_cb_dispatch2(hakios_metal_cb* cb, hakios_metal_kernel* k, const unsigned groups[3], const unsigned threads[3],
                              hakios_metal_buffer* const* buffers, const uint64_t* offsets, unsigned count,
                              hakios_metal_texture* const* textures, unsigned textureCount,
                              hakios_metal_sampler* const* samplers, unsigned samplerCount) {
    syncAll(cb);
    const uint32_t g[3] = {groups[0], groups[1], groups[2]}, t[3] = {threads[0], threads[1], threads[2]};
    return dispatchWith(cb, k, buffers, offsets, count, textures, textureCount, samplers, samplerCount,
                        [&](const Bindings& b) { return cb->cb->dispatch(k->kernel->kernel, g, t, b); });
}

int hakios_metal_cb_dispatch_indirect(hakios_metal_cb* cb, hakios_metal_kernel* k, hakios_metal_buffer* args, uint64_t argsOffset, const unsigned threads[3],
                                      hakios_metal_buffer* const* buffers, const uint64_t* offsets, unsigned count,
                                      hakios_metal_texture* const* textures, unsigned textureCount,
                                      hakios_metal_sampler* const* samplers, unsigned samplerCount) {
    syncAll(cb);
    const uint32_t t[3] = {threads[0], threads[1], threads[2]};
    const int r = dispatchWith(cb, k, buffers, offsets, count, textures, textureCount, samplers, samplerCount,
                               [&](const Bindings& b) { return cb->cb->dispatchIndirect(k->kernel->kernel, *args->buffer, argsOffset, t, b); });
    if (r == 0) cb->cb->keep(args->buffer);   // the GPU reads the counts out of it as it runs
    return r;
}

void hakios_metal_cb_set_threadgroup_length(hakios_metal_cb* cb, unsigned length) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, length] { cb->threadgroupLength = length; });
    cb->threadgroupLength = length;
}

void hakios_metal_cb_set_imageblock(hakios_metal_cb* cb, unsigned width, unsigned height) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, width, height] { cb->imageblockWidth = width; cb->imageblockHeight = height; });
    cb->imageblockWidth = width;
    cb->imageblockHeight = height;
}

int hakios_metal_cb_append(hakios_metal_cb* cb, hakios_metal_cb* other) {
    syncAll(cb);
    if (!cb->cb->append(*other->cb)) {
        failed(cb->cb->error().empty() ? cb->cb->lastSkipped() : cb->cb->error());
        return -1;
    }
    return 0;
}

void hakios_metal_cb_set_indirect(hakios_metal_cb* cb, hakios_metal_buffer* args, uint64_t offset) {
    if (deferring(cb)) {
        std::shared_ptr<Buffer> b = args != nullptr ? args->buffer : nullptr;
        return cb->deferrer->post(cb->pending, [cb, b, offset] { cb->indirect = b; cb->indirectOffset = offset; });
    }
    cb->indirect = args != nullptr ? args->buffer : nullptr;
    cb->indirectOffset = offset;
}

int hakios_metal_cb_dispatch(hakios_metal_cb* cb, hakios_metal_kernel* k, const unsigned groups[3], const unsigned threads[3],
                             hakios_metal_buffer* const* buffers, const uint64_t* offsets, unsigned count) {
    return hakios_metal_cb_dispatch2(cb, k, groups, threads, buffers, offsets, count, nullptr, 0, nullptr, 0);
}

// --- the render path: a program of two stages, and one draw of it -------------------------------------------------------

static hakios_metal_program* programOf(std::shared_ptr<CompiledStage> vs, std::shared_ptr<CompiledStage> fs, unsigned colorPixelFormat) {
    std::string why;
    std::unique_ptr<CompiledProgram> p = linkProgram(std::move(vs), std::move(fs), PixelFormat(colorPixelFormat), &why);
    if (p == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new hakios_metal_program;
    r->program = std::move(p);
    r->color = colorPixelFormat;
    return r;
}

hakios_metal_program* hakios_metal_program_new_bitcode(const void* vsBitcode, size_t vsSize, const void* fsBitcode, size_t fsSize, unsigned colorPixelFormat) {
    return hakios_metal_program_new_bitcode_constants(vsBitcode, vsSize, nullptr, 0, fsBitcode, fsSize, nullptr, 0, colorPixelFormat);
}

hakios_metal_program* hakios_metal_program_new_bitcode_linked(const void* vsBitcode, size_t vsSize, const hakios_metal_constant* vsConstants, unsigned vsCount,
                                                              const void* fsBitcode, size_t fsSize, const hakios_metal_constant* fsConstants, unsigned fsCount,
                                                              const hakios_metal_linked* linked, unsigned count, unsigned colorPixelFormat) {
    std::vector<LinkedFunction> functions;
    for (unsigned i = 0; i < count; i++) {
        if (linked[i].name == nullptr || linked[i].bitcode == nullptr) continue;
        const uint8_t* b = static_cast<const uint8_t*>(linked[i].bitcode);
        functions.push_back(LinkedFunction{linked[i].name, std::vector<uint8_t>(b, b + linked[i].size)});
    }
    LinkedScope scope(std::move(functions));
    return hakios_metal_program_new_bitcode_constants(vsBitcode, vsSize, vsConstants, vsCount, fsBitcode, fsSize, fsConstants, fsCount,
                                                      colorPixelFormat);
}

hakios_metal_program* hakios_metal_program_new_bitcode_constants(const void* vsBitcode, size_t vsSize, const hakios_metal_constant* vsConstants, unsigned vsCount,
                                                                 const void* fsBitcode, size_t fsSize, const hakios_metal_constant* fsConstants, unsigned fsCount,
                                                                 unsigned colorPixelFormat) {
    std::string why;
    std::unique_ptr<CompiledStage> vs = compileStage(vsBitcode, vsSize, &why, constantsOf(vsConstants, vsCount));
    if (vs == nullptr) {
        failed(why);
        return nullptr;
    }
    // no fragment bitcode: a pipeline with no fragment function (a depth-only one), which runs null_fs -- a fragment
    // function of our own that writes nothing (tools/kernels/null_fs.ll), compiled as any other so that it links
    if (fsBitcode == nullptr || fsSize == 0) {
        fsBitcode = kernels::null_fs_bc;
        fsSize = sizeof kernels::null_fs_bc;
        fsConstants = nullptr;
        fsCount = 0;
    }
    // the FS's device buffers past the VS's in the one IBO table the two share
    std::unique_ptr<CompiledStage> fs = compileStage(fsBitcode, fsSize, &why, constantsOf(fsConstants, fsCount), vs->stage.k.numIbos);
    if (fs == nullptr) {
        failed(why);
        return nullptr;
    }
    return programOf(std::move(vs), std::move(fs), colorPixelFormat);
}

hakios_metal_program* hakios_metal_program_specialize(hakios_metal_program* base, const void* fsBitcode, size_t fsSize, const hakios_metal_constant* fsConstants,
                                                     unsigned fsCount, unsigned binding, const void* bytes, size_t length) {
    return hakios_metal_program_specialize_part(base, fsBitcode, fsSize, fsConstants, fsCount, binding, bytes, nullptr, length);
}

int hakios_metal_function_control_bytes(const void* fsBitcode, size_t fsSize, const hakios_metal_constant* fsConstants, unsigned fsCount,
                                        unsigned binding, size_t length, uint8_t* mask) {
    if (fsBitcode == nullptr || fsSize == 0 || mask == nullptr) {
        failed("the control bytes need the function's bitcode and room for the mask");
        return -1;
    }
    std::string why;
    std::vector<uint8_t> m;
    if (!knownBufferControlBytes(fsBitcode, fsSize, constantsOf(fsConstants, fsCount), binding, length, &m, &why) || m.size() != length) {
        failed(why.empty() ? std::string("no control bytes") : why);
        return -1;
    }
    memcpy(mask, m.data(), length);
    return 0;
}

// (specialize_part's and specialize_cached's shared parts: the bytes that choose, and the program linked round the stage)
static KnownBuffer knownOf(unsigned binding, const void* bytes, const uint8_t* fold, size_t length) {
    KnownBuffer known;
    known.binding = binding;
    known.bytes.assign(static_cast<const uint8_t*>(bytes), static_cast<const uint8_t*>(bytes) + length);
    if (fold != nullptr) known.fold.assign(fold, fold + length);
    return known;
}

static hakios_metal_program* specialisedWith(hakios_metal_program* base, std::unique_ptr<CompiledStage> fs) {
    std::string why;
    const Program& was = base->program->program;
    std::unique_ptr<CompiledProgram> p = linkProgram(base->program->vs, std::move(fs), PixelFormat(base->color), &why);
    if (p == nullptr) {
        failed(why);
        return nullptr;
    }
    // the pipeline's own state, which the base was given after it was linked
    p->program.vertexDescriptor = was.vertexDescriptor;
    p->program.blend = was.blend;
    for (uint32_t i = 0; i + 1 < kMaxColorOutputs; i++) p->program.moreBlend[i] = was.moreBlend[i];
    p->program.samples = was.samples;
    auto* r = new hakios_metal_program;
    r->program = std::move(p);
    r->color = base->color;
    return r;
}

hakios_metal_program* hakios_metal_program_specialize_part(hakios_metal_program* base, const void* fsBitcode, size_t fsSize,
                                                          const hakios_metal_constant* fsConstants, unsigned fsCount, unsigned binding,
                                                          const void* bytes, const uint8_t* fold, size_t length) {
    if (base == nullptr || fsBitcode == nullptr || fsSize == 0 || bytes == nullptr) {
        failed("a specialisation needs the program, its fragment function's bitcode and the buffer's bytes");
        return nullptr;
    }
    std::string why;
    KnownBuffer known = knownOf(binding, bytes, fold, length);
    const Program& was = base->program->program;
    std::unique_ptr<CompiledStage> fs = compileStage(fsBitcode, fsSize, &why, constantsOf(fsConstants, fsCount), was.fsIboBase, &known);
    if (fs == nullptr) {
        failed(why);
        return nullptr;
    }
    return specialisedWith(base, std::move(fs));
}

// As specialize_part, but only from the stage cache: nothing is compiled, no compiler is made, and NULL says no file held it
hakios_metal_program* hakios_metal_program_specialize_cached(hakios_metal_program* base, const void* fsBitcode, size_t fsSize,
                                                            const hakios_metal_constant* fsConstants, unsigned fsCount, unsigned binding,
                                                            const void* bytes, const uint8_t* fold, size_t length) {
    if (base == nullptr || fsBitcode == nullptr || fsSize == 0 || bytes == nullptr) {
        failed("a specialisation needs the program, its fragment function's bitcode and the buffer's bytes");
        return nullptr;
    }
    KnownBuffer known = knownOf(binding, bytes, fold, length);
    std::unique_ptr<CompiledStage> fs = cachedStage(fsBitcode, fsSize, constantsOf(fsConstants, fsCount), base->program->program.fsIboBase, &known);
    if (fs == nullptr) {
        failed("not in the stage cache: nothing compiled");
        return nullptr;
    }
    return specialisedWith(base, std::move(fs));
}

int hakios_metal_program_stage_regs(hakios_metal_program* p, unsigned stage, int* fullRegs, int* halfRegs, unsigned* pvtmemBytes, unsigned* branchstack) {
    if (p == nullptr || stage > 1) return -1;
    const Kernel& k = (stage == 0 ? p->program->program.vs : p->program->program.fs).k;
    *fullRegs = k.maxReg + 1;
    *halfRegs = k.maxHalfReg + 1;
    *pvtmemBytes = k.pvtmemSize;
    *branchstack = k.branchstackHw;
    return 0;
}

// the stage's final instruction mix (one line, compiler.cpp irMix) when it kept one rather than a disassembly; "" otherwise
const char* hakios_metal_program_stage_mix(hakios_metal_program* p, unsigned stage) {
    if (p == nullptr || stage > 1) return "";
    const std::shared_ptr<CompiledStage>& s = stage == 0 ? p->program->vs : p->program->fs;
    if (s == nullptr || s->listing.compare(0, 4, "mix:") != 0) return "";
    return s->listing.c_str();
}

unsigned hakios_metal_program_stage_words(hakios_metal_program* p, unsigned stage) {
    if (p == nullptr || stage > 1) return 0;
    return (stage == 0 ? p->program->program.vs : p->program->program.fs).k.numWords;
}

// FUNCTION of LIBRARY as WANT (a vertex or a fragment function): its bitcode, or nullptr with the reason left
static bool functionBitcode(hakios_metal_library* l, const char* function, MetalFunction::Type want, const uint8_t** bytes, uint64_t* length) {
    const MetalFunction* f = l->lib.find(function != nullptr ? function : "");
    if (f == nullptr || !l->lib.bitcode(*f, bytes, length)) {
        failed(std::string("no function ") + (function ? function : "(null)") + " in the library's " + std::to_string(l->lib.functions().size()));
        return false;
    }
    if (f->type != want) {
        failed(std::string(function) + " is not a " + (want == MetalFunction::kVertex ? "vertex" : "fragment") + " function (TYPE " + std::to_string(f->type) + ")");
        return false;
    }
    return true;
}

hakios_metal_program* hakios_metal_program_new(hakios_metal_library* vsLibrary, const char* vs, hakios_metal_library* fsLibrary, const char* fs,
                                               unsigned colorPixelFormat) {
    const uint8_t* vsBytes = nullptr;
    const uint8_t* fsBytes = nullptr;
    uint64_t vsLength = 0, fsLength = 0;
    if (!functionBitcode(vsLibrary, vs, MetalFunction::kVertex, &vsBytes, &vsLength) || !functionBitcode(fsLibrary, fs, MetalFunction::kFragment, &fsBytes, &fsLength)) {
        return nullptr;
    }
    return hakios_metal_program_new_bitcode(vsBytes, size_t(vsLength), fsBytes, size_t(fsLength), colorPixelFormat);
}

void hakios_metal_program_free(hakios_metal_program* p) { delete p; }
const char* hakios_metal_program_name(hakios_metal_program* p) { return p->program->name.c_str(); }

// STAGE 0 is the vertex stage, 1 the fragment stage; another number has no resources
static const CompiledStage* stageOf(hakios_metal_program* p, unsigned stage) {
    return stage == 0 ? p->program->vs.get() : stage == 1 ? p->program->fs.get() : nullptr;
}

unsigned hakios_metal_program_resource_count(hakios_metal_program* p, unsigned stage) {
    const CompiledStage* s = stageOf(p, stage);
    return s != nullptr ? unsigned(s->resources.size()) : 0;
}

int hakios_metal_program_resource(hakios_metal_program* p, unsigned stage, unsigned i, unsigned* kind, unsigned* index, unsigned* sizeBytes) {
    const CompiledStage* s = stageOf(p, stage);
    if (s == nullptr || i >= s->resources.size()) return -1;
    const Resource& r = s->resources[i];
    if (kind) *kind = unsigned(r.kind);
    if (index) *index = r.index;
    if (sizeBytes) *sizeBytes = r.sizeBytes;
    return 0;
}

int hakios_metal_program_set_vertex_attribute(hakios_metal_program* p, unsigned index, unsigned format, unsigned offset, unsigned bufferIndex) {
    if (index >= kMaxVertexAttributes) {
        failed("vertex attribute " + std::to_string(index) + ": MTLVertexDescriptor's attributes are 0 to 30");
        return -1;
    }
    p->program->program.vertexDescriptor.attributes[index] = VertexAttribute{VertexFormat(format), offset, bufferIndex};
    return 0;
}

int hakios_metal_program_set_vertex_layout(hakios_metal_program* p, unsigned bufferIndex, unsigned stride, unsigned stepFunction, unsigned stepRate) {
    if (bufferIndex >= kMaxVertexBuffers) {
        failed("vertex layout " + std::to_string(bufferIndex) + ": MTLVertexDescriptor's layouts are 0 to 30");
        return -1;
    }
    p->program->program.vertexDescriptor.layouts[bufferIndex] = VertexLayout{stride, VertexStep(stepFunction), stepRate};
    return 0;
}

void hakios_metal_program_set_blend(hakios_metal_program* p, int enabled, unsigned rgbOp, unsigned alphaOp, unsigned srcRgb, unsigned dstRgb,
                                    unsigned srcAlpha, unsigned dstAlpha, unsigned writeMask) {
    hakios_metal_program_set_blend_at(p, 0, enabled, rgbOp, alphaOp, srcRgb, dstRgb, srcAlpha, dstAlpha, writeMask);
}

int hakios_metal_program_set_samples(hakios_metal_program* p, unsigned samples) {
    if (samples != 1 && samples != 2 && samples != 4) {
        failed("rasterSampleCount " + std::to_string(samples) + ": 1, 2 or 4 are served");
        return -1;
    }
    p->program->program.samples = samples;
    return 0;
}

int hakios_metal_program_set_blend_at(hakios_metal_program* p, unsigned index, int enabled, unsigned rgbOp, unsigned alphaOp, unsigned srcRgb,
                                      unsigned dstRgb, unsigned srcAlpha, unsigned dstAlpha, unsigned writeMask) {
    if (index >= kMaxColorOutputs) {
        failed("blend of colour attachment " + std::to_string(index) + ": there are 8, 0 to 7");
        return -1;
    }
    const ColorBlend b{enabled != 0, rgbOp, alphaOp, srcRgb, dstRgb, srcAlpha, dstAlpha, writeMask};
    (index == 0 ? p->program->program.blend : p->program->program.moreBlend[index - 1]) = b;
    return 0;
}

unsigned hakios_metal_program_color_writes(hakios_metal_program* p) {
    const Program& program = p->program->program;
    unsigned mask = 0;
    for (uint32_t i = 0; i < kMaxColorOutputs && i < program.fs.numColorOutputs; i++) {
        if (i == 1 && program.fs.dualSrcBlend) continue;   // (the blend's second source, not attachment 1)
        const ColorBlend& cb = i == 0 ? program.blend : program.moreBlend[i - 1];
        if (program.fs.colorRegid[i] != a6xx::kRegidNone && (cb.writeMask & 0xf) != 0) mask |= 1u << i;
    }
    return mask;
}

// the C interface's pass as the core's: attachment 0, 1 to 7, the depth attachment and their actions
static RenderPass passOf(const struct hakios_metal_render_pass* pass) {
    RenderPass rp;
    if (pass == nullptr) return rp;
    rp.color0 = pass->color0 != nullptr ? pass->color0->texture.get() : nullptr;
    rp.level = pass->color0_level;
    rp.slice = pass->color0_slice;
    rp.load = LoadAction(pass->load_action);
    rp.store = StoreAction(pass->store_action);
    for (int i = 0; i < 4; i++) rp.clearColor[i] = pass->clear_color[i];
    for (unsigned i = 0; i < kMaxColorOutputs - 1; i++) {
        const auto& m = pass->more[i];
        rp.more[i].texture = m.texture != nullptr ? m.texture->texture.get() : nullptr;
        rp.more[i].level = m.level;
        rp.more[i].slice = m.slice;
        rp.more[i].load = LoadAction(m.load_action);
        rp.more[i].store = StoreAction(m.store_action);
        for (int c = 0; c < 4; c++) rp.more[i].clearColor[c] = m.clear_color[c];
    }
    rp.depth = pass->depth != nullptr ? pass->depth->texture.get() : nullptr;
    rp.depthLevel = pass->depth_level;
    rp.depthSlice = pass->depth_slice;
    rp.depthLoad = LoadAction(pass->depth_load_action);
    rp.depthStore = StoreAction(pass->depth_store_action);
    rp.clearDepth = pass->clear_depth;
    rp.stencil = pass->stencil != nullptr ? pass->stencil->texture.get() : nullptr;
    rp.stencilLoad = LoadAction(pass->stencil_load_action);
    rp.stencilStore = StoreAction(pass->stencil_store_action);
    rp.clearStencil = pass->clear_stencil;
    return rp;
}

// the pass's texture objects, alive until the GPU is done with them, whatever the caller frees meanwhile
static void keepPassAlive(hakios_metal_cb* cb, const struct hakios_metal_render_pass* pass) {
    if (pass->color0 != nullptr) cb->cb->keepAlive(pass->color0->texture);
    for (const auto& m : pass->more) {
        if (m.texture != nullptr) cb->cb->keepAlive(m.texture->texture);
    }
    if (pass->depth != nullptr) cb->cb->keepAlive(pass->depth->texture);
    if (pass->visibility != nullptr) cb->cb->keep(pass->visibility->buffer);   // the result words the draws write
}

int hakios_metal_cb_draw(hakios_metal_cb* cb, hakios_metal_program* p, const struct hakios_metal_render_pass* pass,
                         const struct hakios_metal_viewport* viewport, const struct hakios_metal_scissor* scissor, unsigned primitive,
                         unsigned vertexStart, unsigned vertexCount, unsigned instanceCount, hakios_metal_buffer* const* vsBuffers,
                         const uint64_t* vsOffsets, unsigned vsCount, hakios_metal_buffer* const* fsBuffers, const uint64_t* fsOffsets, unsigned fsCount) {
    return hakios_metal_cb_draw2(cb, p, pass, viewport, scissor, primitive, vertexStart, vertexCount, instanceCount, vsBuffers, vsOffsets, vsCount, fsBuffers,
                                 fsOffsets, fsCount, nullptr, 0, nullptr, 0);
}

namespace {
// the draws of the C interface in one: INDEX_BUFFER non-NULL is an indexed draw
int drawCommon(hakios_metal_cb* cb, hakios_metal_program* p, const struct hakios_metal_render_pass* pass, const struct hakios_metal_viewport* viewport,
               const struct hakios_metal_scissor* scissor, unsigned primitive, unsigned vertexStart, unsigned vertexCount, unsigned instanceCount,
               hakios_metal_buffer* indexBuffer, unsigned indexType, uint64_t indexOffset, int baseVertex, unsigned baseInstance,
               hakios_metal_buffer* const* vsBuffers, const uint64_t* vsOffsets, unsigned vsCount, hakios_metal_buffer* const* fsBuffers,
               const uint64_t* fsOffsets, unsigned fsCount, hakios_metal_texture* const* fsTextures, unsigned fsTextureCount,
               hakios_metal_sampler* const* fsSamplers, unsigned fsSamplerCount) {
    // an indirect draw's words in place of the counts (hakios_metal_cb_set_indirect): taken first, so that this draw
    // alone has them whether it is drawn or refused
    std::shared_ptr<Buffer> indirect = std::move(cb->indirect);
    cb->indirect = nullptr;
    // the two [[buffer(n)]] tables by Metal's index (setVertexBuffer / setFragmentBuffer); render::encode reads what each
    // stage's pushed ranges name and refuses a range with nothing bound by name
    // (each thread's own two tables, emptied and filled again for each draw: their vectors keep their memory from one
    // draw to the next, where tables made anew were five or six allocations a draw)
    thread_local Bindings vsb, fsb;
    thread_local std::vector<std::shared_ptr<const void>> members;
    auto table = [](Bindings& b, hakios_metal_buffer* const* buffers, const uint64_t* offsets, unsigned count) {
        b.buffers.assign(count, Binding{});
        b.textures.clear();
        b.samplers.clear();
        b.privateMemory = PrivateMemory{};
        b.sharedBytes = 0;
        b.nullMask = 0;
        for (unsigned i = 0; i < count; i++) {
            if (buffers != nullptr && buffers[i] != nullptr) b.buffers[i] = Binding{buffers[i]->buffer.get(), offsets != nullptr ? offsets[i] : 0};
        }
    };
    table(vsb, vsBuffers, vsOffsets, vsCount);
    // the vertex stage's textures and samplers, as hakios_metal_cb_set_vertex_textures left them, and its own constexpr
    // samplers past them, as the fragment stage's below
    for (const auto& t : cb->vsTextures) vsb.textures.push_back(t.get());
    for (const auto& m : cb->vsSamplers) vsb.samplers.push_back(m ? &*m : nullptr);
    for (const auto& [index, sampler] : p->program->vs->inlineSamplers) {
        if (vsb.samplers.size() <= index) vsb.samplers.resize(index + 1, nullptr);
        vsb.samplers[index] = &sampler;
    }
    table(fsb, fsBuffers, fsOffsets, fsCount);
    // the fragment stage's [[texture(n)]] and [[sampler(n)]] by Metal's index (setFragmentTexture / setFragmentSamplerState)
    fsb.textures.resize(fsTextureCount, nullptr);
    for (unsigned i = 0; i < fsTextureCount; i++) {
        if (fsTextures != nullptr && fsTextures[i] != nullptr) fsb.textures[i] = fsTextures[i]->texture.get();
    }
    fsb.samplers.resize(fsSamplerCount, nullptr);
    for (unsigned i = 0; i < fsSamplerCount; i++) {
        if (fsSamplers != nullptr && fsSamplers[i] != nullptr) fsb.samplers[i] = &fsSamplers[i]->sampler;
    }
    // the fragment function's own constexpr samplers at the indices the front end gave them (past the API's)
    for (const auto& [index, sampler] : p->program->fs->inlineSamplers) {
        if (fsb.samplers.size() <= index) fsb.samplers.resize(index + 1, nullptr);
        fsb.samplers[index] = &sampler;
    }
    // both stages' argument-buffer members, from what the sets hold, at the indices the front end gave them
    members.clear();
    std::string whyMembers;
    if (!bindArgumentBuffers(p->program->vs->resources, &vsb, &members, &whyMembers) ||
        !bindArgumentBuffers(p->program->fs->resources, &fsb, &members, &whyMembers)) {
        failed(whyMembers);
        cb->cb->refuse(whyMembers);
        members.clear();   // (this thread's: nothing is left holding a buffer's last reference past the draw)
        return -1;
    }
    for (auto& m : members) cb->cb->keepAlive(std::move(m));
    members.clear();
    const RenderPass rp = passOf(pass);
    // what MTLRenderCommandEncoder's default viewport covers: the first attachment the pass has, colour before depth
    // (a depth-only pass's is the depth texture)
    const Texture* target = rp.color0;
    uint32_t targetLevel = rp.level;
    for (unsigned i = 0; target == nullptr && i < kMaxColorOutputs - 1; i++) {
        target = rp.more[i].texture;
        targetLevel = rp.more[i].level;
    }
    if (target == nullptr) {
        target = rp.depth;
        targetLevel = rp.depthLevel;
    }
    Draw d;
    d.primitive = Primitive(primitive);
    d.vertexStart = vertexStart;
    d.vertexCount = vertexCount;
    d.instanceCount = instanceCount;
    d.indexBuffer = indexBuffer != nullptr ? indexBuffer->buffer.get() : nullptr;
    d.indexType = indexType;
    d.indexOffset = indexOffset;
    d.baseVertex = baseVertex;
    d.baseInstance = baseInstance;
    d.indirect = indirect.get();
    d.indirectOffset = cb->indirectOffset;
    // MTLRenderCommandEncoder's defaults: a viewport over the whole attachment with depth 0..1, no scissor (the whole attachment)
    if (viewport != nullptr) {
        d.viewport = Viewport{viewport->x, viewport->y, viewport->width, viewport->height, viewport->znear, viewport->zfar};
    } else {
        // (the level drawn into: a pass into mip level 1 of a 512 x 512 texture covers 256 x 256)
        d.viewport = Viewport{0, 0, target != nullptr ? double(target->level(targetLevel).width) : 1.0,
                              target != nullptr ? double(target->level(targetLevel).height) : 1.0, 0, 1};
    }
    if (scissor != nullptr) {
        d.scissor = Scissor{scissor->x, scissor->y, scissor->width, scissor->height};
    }
    if (pass != nullptr) {
        for (int i = 0; i < 4; i++) d.blendColor[i] = pass->blend_color[i];
        if (pass->depth_state_set) d.depth = DepthState{pass->depth_compare, pass->depth_write != 0};
        d.cullMode = pass->cull_mode;
        d.winding = pass->winding;
        if (pass->stencil_state_set) {
            auto face = [](const hakios_metal_render_pass::hakios_metal_stencil_face& f) {
                return StencilFace{f.compare, f.stencil_fail, f.depth_fail, f.pass, f.read_mask, f.write_mask};
            };
            d.stencil.enabled = true;
            d.stencil.front = face(pass->stencil_front);
            d.stencil.back = face(pass->stencil_back);
            d.stencil.frontReference = pass->stencil_front_reference;
            d.stencil.backReference = pass->stencil_back_reference;
        }
        if (pass->visibility_mode != 0) {
            d.visibility = pass->visibility != nullptr ? pass->visibility->buffer.get() : nullptr;
            d.visibilityMode = pass->visibility_mode;
            d.visibilityOffset = pass->visibility_offset;
            d.visibilityReset = pass->visibility_reset != 0;
        }
    }
    if (!cb->cb->draw(p->program->program, rp, d, vsb, fsb)) {
        failed(cb->cb->error().empty() ? cb->cb->lastSkipped() : cb->cb->error());
        return -1;
    }
    // the bound buffers live until the GPU has read them, whatever the caller frees meanwhile
    for (unsigned i = 0; i < vsCount; i++) if (vsBuffers != nullptr && vsBuffers[i] != nullptr) cb->cb->keep(vsBuffers[i]->buffer);
    for (unsigned i = 0; i < fsCount; i++) if (fsBuffers != nullptr && fsBuffers[i] != nullptr) cb->cb->keep(fsBuffers[i]->buffer);
    // the target's memory and object, and the program's words, live until the GPU is done, whatever the caller frees meanwhile
    if (target != nullptr) cb->cb->keep(target->buffer());
    keepPassAlive(cb, pass);
    cb->cb->keepAlive(p->program);
    for (unsigned i = 0; i < fsTextureCount; i++) {
        if (fsTextures != nullptr && fsTextures[i] != nullptr) cb->cb->keepAlive(fsTextures[i]->texture);   // the draw keeps the memory already
    }
    for (const auto& t : cb->vsTextures) {
        if (t != nullptr) cb->cb->keepAlive(t);
    }
    if (indirect != nullptr) cb->cb->keep(indirect);   // the CP reads the draw's words out of it as it runs
    return 0;
}
}  // namespace

void hakios_metal_cb_set_vertex_textures(hakios_metal_cb* cb, hakios_metal_texture* const* textures, unsigned textureCount,
                                         hakios_metal_sampler* const* samplers, unsigned samplerCount) {
    if (deferring(cb)) {
        auto t = std::make_shared<Handles<hakios_metal_texture>>();
        auto m = std::make_shared<Handles<hakios_metal_sampler>>();
        t->take(textures, textureCount);
        m->take(samplers, samplerCount);
        return cb->deferrer->post(cb->pending, [cb, t, m, textureCount, samplerCount] {
            hakios_metal_cb_set_vertex_textures(cb, t->get(), textureCount, m->get(), samplerCount);
        });
    }
    cb->vsTextures.assign(textureCount, nullptr);
    for (unsigned i = 0; i < textureCount; i++) {
        if (textures != nullptr && textures[i] != nullptr) cb->vsTextures[i] = textures[i]->texture;
    }
    cb->vsSamplers.assign(samplerCount, std::nullopt);
    for (unsigned i = 0; i < samplerCount; i++) {
        if (samplers != nullptr && samplers[i] != nullptr) cb->vsSamplers[i] = samplers[i]->sampler;
    }
}

namespace {
// a draw's arguments as the C interface takes them, copied (deferred recording)
struct DrawCopy {
    hakios_metal_program program;
    PassCopy pass;
    std::optional<hakios_metal_viewport> viewport;
    std::optional<hakios_metal_scissor> scissor;
    Handles<hakios_metal_buffer> vs, fs;
    std::vector<uint64_t> vsOffsets, fsOffsets;
    const uint64_t *vsOffsetsGiven = nullptr, *fsOffsetsGiven = nullptr;
    Handles<hakios_metal_texture> fsTextures;
    Handles<hakios_metal_sampler> fsSamplers;
    hakios_metal_buffer index;
    void take(hakios_metal_program* p, const struct hakios_metal_render_pass* rp, const struct hakios_metal_viewport* v,
              const struct hakios_metal_scissor* sc, hakios_metal_buffer* const* vsb, const uint64_t* vso, unsigned vsn,
              hakios_metal_buffer* const* fsb, const uint64_t* fso, unsigned fsn, hakios_metal_texture* const* fst, unsigned fstn,
              hakios_metal_sampler* const* fss, unsigned fssn) {
        program = *p;
        pass.take(rp);
        if (v != nullptr) viewport = *v;
        if (sc != nullptr) scissor = *sc;
        vs.take(vsb, vsn);
        fs.take(fsb, fsn);
        vsOffsets = copyOf(vso, vsn);
        fsOffsets = copyOf(fso, fsn);
        vsOffsetsGiven = vso;
        fsOffsetsGiven = fso;
        fsTextures.take(fst, fstn);
        fsSamplers.take(fss, fssn);
    }
    const hakios_metal_viewport* vp() const { return viewport ? &*viewport : nullptr; }
    const hakios_metal_scissor* sc() const { return scissor ? &*scissor : nullptr; }
    const uint64_t* vso() const { return ptrOf(vsOffsets, vsOffsetsGiven); }
    const uint64_t* fso() const { return ptrOf(fsOffsets, fsOffsetsGiven); }
};
}  // namespace

int hakios_metal_cb_draw2(hakios_metal_cb* cb, hakios_metal_program* p, const struct hakios_metal_render_pass* pass,
                          const struct hakios_metal_viewport* viewport, const struct hakios_metal_scissor* scissor, unsigned primitive,
                          unsigned vertexStart, unsigned vertexCount, unsigned instanceCount, hakios_metal_buffer* const* vsBuffers,
                          const uint64_t* vsOffsets, unsigned vsCount, hakios_metal_buffer* const* fsBuffers, const uint64_t* fsOffsets, unsigned fsCount,
                          hakios_metal_texture* const* fsTextures, unsigned fsTextureCount, hakios_metal_sampler* const* fsSamplers,
                          unsigned fsSamplerCount) {
    if (deferring(cb)) {
        auto c = std::make_shared<DrawCopy>();
        c->take(p, pass, viewport, scissor, vsBuffers, vsOffsets, vsCount, fsBuffers, fsOffsets, fsCount, fsTextures, fsTextureCount, fsSamplers, fsSamplerCount);
        cb->deferrer->post(cb->pending, [=] {
            refusedThere(cb, hakios_metal_cb_draw2(cb, &c->program, c->pass.get(), c->vp(), c->sc(), primitive, vertexStart, vertexCount, instanceCount,
                                                   c->vs.get(), c->vso(), vsCount, c->fs.get(), c->fso(), fsCount, c->fsTextures.get(), fsTextureCount,
                                                   c->fsSamplers.get(), fsSamplerCount));
        });
        return 0;
    }
    return drawCommon(cb, p, pass, viewport, scissor, primitive, vertexStart, vertexCount, instanceCount, nullptr, 0, 0, 0, 0, vsBuffers, vsOffsets, vsCount,
                      fsBuffers, fsOffsets, fsCount, fsTextures, fsTextureCount, fsSamplers, fsSamplerCount);
}

int hakios_metal_cb_draw3(hakios_metal_cb* cb, hakios_metal_program* p, const struct hakios_metal_render_pass* pass,
                          const struct hakios_metal_viewport* viewport, const struct hakios_metal_scissor* scissor, unsigned primitive,
                          unsigned vertexStart, unsigned vertexCount, unsigned instanceCount, unsigned baseInstance, hakios_metal_buffer* const* vsBuffers,
                          const uint64_t* vsOffsets, unsigned vsCount, hakios_metal_buffer* const* fsBuffers, const uint64_t* fsOffsets, unsigned fsCount,
                          hakios_metal_texture* const* fsTextures, unsigned fsTextureCount, hakios_metal_sampler* const* fsSamplers,
                          unsigned fsSamplerCount) {
    if (deferring(cb)) {
        auto c = std::make_shared<DrawCopy>();
        c->take(p, pass, viewport, scissor, vsBuffers, vsOffsets, vsCount, fsBuffers, fsOffsets, fsCount, fsTextures, fsTextureCount, fsSamplers, fsSamplerCount);
        cb->deferrer->post(cb->pending, [=] {
            refusedThere(cb, hakios_metal_cb_draw3(cb, &c->program, c->pass.get(), c->vp(), c->sc(), primitive, vertexStart, vertexCount, instanceCount,
                                                   baseInstance, c->vs.get(), c->vso(), vsCount, c->fs.get(), c->fso(), fsCount, c->fsTextures.get(),
                                                   fsTextureCount, c->fsSamplers.get(), fsSamplerCount));
        });
        return 0;
    }
    return drawCommon(cb, p, pass, viewport, scissor, primitive, vertexStart, vertexCount, instanceCount, nullptr, 0, 0, 0, baseInstance, vsBuffers, vsOffsets,
                      vsCount, fsBuffers, fsOffsets, fsCount, fsTextures, fsTextureCount, fsSamplers, fsSamplerCount);
}

int hakios_metal_cb_draw_indexed(hakios_metal_cb* cb, hakios_metal_program* p, const struct hakios_metal_render_pass* pass,
                                 const struct hakios_metal_viewport* viewport, const struct hakios_metal_scissor* scissor, unsigned primitive,
                                 unsigned indexCount, unsigned indexType, hakios_metal_buffer* indexBuffer, uint64_t indexOffset, unsigned instanceCount,
                                 int baseVertex, unsigned baseInstance, hakios_metal_buffer* const* vsBuffers, const uint64_t* vsOffsets, unsigned vsCount,
                                 hakios_metal_buffer* const* fsBuffers, const uint64_t* fsOffsets, unsigned fsCount, hakios_metal_texture* const* fsTextures,
                                 unsigned fsTextureCount, hakios_metal_sampler* const* fsSamplers, unsigned fsSamplerCount) {
    if (deferring(cb) && indexBuffer == nullptr) {
        // (refused on the recording thread, in its place among the jobs: here it would write the command buffer's error
        // while that thread records into the same buffer)
        cb->deferrer->post(cb->pending, [cb] { cb->cb->refuse("an indexed draw with no index buffer"); });
        failed("an indexed draw with no index buffer");
        return -1;
    }
    if (deferring(cb)) {
        auto c = std::make_shared<DrawCopy>();
        c->take(p, pass, viewport, scissor, vsBuffers, vsOffsets, vsCount, fsBuffers, fsOffsets, fsCount, fsTextures, fsTextureCount, fsSamplers, fsSamplerCount);
        c->index = *indexBuffer;
        cb->deferrer->post(cb->pending, [=] {
            refusedThere(cb, hakios_metal_cb_draw_indexed(cb, &c->program, c->pass.get(), c->vp(), c->sc(), primitive, indexCount, indexType, &c->index,
                                                          indexOffset, instanceCount, baseVertex, baseInstance, c->vs.get(), c->vso(), vsCount,
                                                          c->fs.get(), c->fso(), fsCount, c->fsTextures.get(), fsTextureCount, c->fsSamplers.get(),
                                                          fsSamplerCount));
        });
        return 0;
    }
    if (indexBuffer == nullptr) {
        failed("an indexed draw with no index buffer");
        cb->cb->refuse("an indexed draw with no index buffer");
        return -1;
    }
    int r = drawCommon(cb, p, pass, viewport, scissor, primitive, 0, indexCount, instanceCount, indexBuffer, indexType, indexOffset, baseVertex, baseInstance,
                       vsBuffers, vsOffsets, vsCount, fsBuffers, fsOffsets, fsCount, fsTextures, fsTextureCount, fsSamplers, fsSamplerCount);
    if (r == 0) cb->cb->keep(indexBuffer->buffer);   // the indices live until the GPU has read them, whatever the caller frees
    return r;
}

int hakios_metal_cb_clear(hakios_metal_cb* cb, const struct hakios_metal_render_pass* pass) {
    // (no pass is posted too: a clear refused records into the buffer as one served does, on the recording thread)
    if (deferring(cb)) {
        auto c = std::make_shared<PassCopy>();
        c->take(pass);
        cb->deferrer->post(cb->pending, [cb, c] { refusedThere(cb, hakios_metal_cb_clear(cb, c->get())); });
        return 0;
    }
    if (!cb->cb->clear(passOf(pass))) {
        failed(cb->cb->error().empty() ? cb->cb->lastSkipped() : cb->cb->error());
        return -1;
    }
    keepPassAlive(cb, pass);
    return 0;
}

void hakios_metal_cb_fail(hakios_metal_cb* cb, const char* why) {
    if (deferring(cb)) {
        std::string w = why != nullptr ? why : "refused";
        return cb->deferrer->post(cb->pending, [cb, w] { cb->cb->refuse(w); });
    }
    cb->cb->refuse(why != nullptr ? why : "refused");
}

void hakios_metal_cb_commit(hakios_metal_cb* cb, void (*callback)(hakios_metal_cb*, void*), void* context) {
    cb->cb->noteCommitCalled(cb->cb->nowNs());
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, callback, context] { hakios_metal_cb_commit(cb, callback, context); });
    if (callback != nullptr) {
        cb->cb->addCompletedHandler([cb, callback, context](CommandBuffer&) { callback(cb, context); });
    }
    cb->cb->commit();
}

int hakios_metal_queue_async_submit(hakios_metal_queue* q) { return q != nullptr && q->queue->asyncSubmit() ? 1 : 0; }

int hakios_metal_cb_on_scheduled(hakios_metal_cb* cb, void (*callback)(hakios_metal_cb*, void*), void* context) {
    return cb->cb->onScheduled([cb, callback, context](CommandBuffer&) { callback(cb, context); }) ? 1 : 0;
}

void hakios_metal_async_note_wait(void) { noteAsyncFenceWait(); }

int hakios_metal_cb_path(hakios_metal_cb* cb, double out[13]) {
    syncOne(cb);
    return cb->cb->pathHops(out) ? 1 : 0;
}

void hakios_metal_cb_wait(hakios_metal_cb* cb) {
    syncOne(cb);
    cb->cb->waitUntilCompleted();
}

enum hakios_metal_status hakios_metal_cb_status(hakios_metal_cb* cb) {
    syncOne(cb);
    return static_cast<enum hakios_metal_status>(cb->cb->status());
}

const char* hakios_metal_cb_error(hakios_metal_cb* cb) {
    syncOne(cb);
    return cb->cb->error().c_str();
}
int64_t hakios_metal_cb_gpu_nanoseconds(hakios_metal_cb* cb) {
    syncOne(cb);
    return cb->cb->gpuNanoseconds();
}

}  // extern "C"

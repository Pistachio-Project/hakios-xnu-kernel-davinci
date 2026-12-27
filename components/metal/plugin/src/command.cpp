#include "hakios-metal/command.hpp"
#include "hakios-metal/texture.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>
#include <cstring>
#if defined(__APPLE__)
#include <mach/mach.h>
#include <pthread/qos.h>
#endif

namespace hakios::metal {

namespace {
constexpr size_t kCommandBo = 64 * 1024;           // one command buffer's packets, at most (grown when needed)
constexpr size_t kSparePasses = 2;                  // passes' records (their streams, shadows and group caches) a queue keeps for the next buffers
constexpr size_t kSpareStreams = 4;                 // command buffers' stream memory a queue keeps for the next ones
constexpr int64_t kPatienceNs = 5000000000;        // a fence not passed in 5 s: the GPU is hung, the buffer is an error
constexpr uint32_t kFillHead = 64;                 // words written by CP_MEM_WRITE before the copies double them
// The most one CP_MEMCPY moves. On the phone (27 October) 125 000 words in one packet took 4.2 ms, and 4 Mi words (16 MB)
// in one packet hung the GPU ("no answer" from the kernel's driver, and the system after it). Cut into packets of this
// size, each waited for before the next, the same copy is a row of small ones.
constexpr uint32_t kMemcpyMax = 64 * 1024;
}  // namespace

void appendStream(pm4::Stream& to, const pm4::Stream& from);   // render.cpp's: a pass of its own onto the buffer's stream

namespace {
std::mutex gAddressLock;
std::map<uint64_t, std::weak_ptr<Buffer>> gByAddress;   // by gpuAddress, every Buffer newBuffer made and still alive

std::shared_ptr<Buffer> addressed(Buffer* raw) {
    const uint64_t at = raw->gpuAddress();
    std::shared_ptr<Buffer> b(raw, [at](Buffer* x) {
        {
            std::lock_guard<std::mutex> g(gAddressLock);
            auto it = gByAddress.find(at);
            if (it != gByAddress.end() && it->second.expired()) gByAddress.erase(it);
        }
        delete x;
    });
    std::lock_guard<std::mutex> g(gAddressLock);
    gByAddress[at] = b;
    return b;
}
}  // namespace

std::shared_ptr<Buffer> bufferAt(uint64_t address, uint64_t* offset) {
    std::lock_guard<std::mutex> g(gAddressLock);
    auto it = gByAddress.upper_bound(address);
    if (it == gByAddress.begin()) return nullptr;
    --it;
    std::shared_ptr<Buffer> b = it->second.lock();
    if (b == nullptr || address - it->first >= b->length()) return nullptr;
    *offset = address - it->first;
    return b;
}

std::atomic<uint32_t> gBuffersMade{0}, gBuffersReused{0};
std::atomic<uint64_t> gBytesMade{0};
// the pool's tally for the plug-in's buffers line: buffers given back, refused as still held by another owner, refused
// because the pool was full, and the made ones of 1 MB or more (a GMEM pass's bodies, the binning streams)
std::atomic<uint64_t> gBuffersMadeTotal{0}, gBytesMadeTotal{0};   // (never reset: the hitch lines' before and after)
std::atomic<uint32_t> gPrefilled{0}, gRefilled{0};
std::atomic<uint32_t> gPoolGiven{0}, gPoolShared{0}, gPoolFull{0}, gBigMade{0};
// the queue pools' window tally (hakios_metal_pool_class_counts): takeBuffer served from a free list or made, given-back buffers evicted
// to fit the cap, and the bytes kept in the free lists of every queue now (under each pool's poolLock_)
std::atomic<uint64_t> gPoolHits{0}, gPoolMisses{0}, gPoolEvicts{0};
std::atomic<int64_t> gPoolKept{0};

extern thread_local bool tRecycleHit;   // (gpu.cpp: the last newBoRecycled on this thread came from the cache)

std::shared_ptr<Buffer> newBuffer(Gpu& gpu, uint64_t length, std::string* why, bool recycle) {
    int error = 0;
    std::unique_ptr<Bo> bo = recycle ? gpu.newBoRecycled(length, kBoWriteCombined, &error) : gpu.newBo(length, kBoWriteCombined, &error);
    // (the buffers line's "made" is what went to the kernel: a texture's memory that came back from the Gpu's cache is "taken again", as
    // newAppBuffer counts its own. It used to be counted "made" before the allocation, so every recycled texture hit was a "made" too.
    // Counter only, no behaviour: no boot-arg; the hitch lines' totals now match the kernel calls they name)
    const bool hit = recycle && tRecycleHit;
    if (!Gpu::prewarming()) {   // (memory made ahead, metal_prewarm, is not made inside a frame)
        if (hit) {
            gBuffersReused++;
        } else {
            gBuffersMade++;
            gBytesMade += length;
            gBuffersMadeTotal++;
            gBytesMadeTotal += length;
            if (length >= (1u << 20)) gBigMade++;
        }
    }
    if (bo == nullptr) {
        *why = "the driver gave no buffer of " + std::to_string(length) + " bytes: " + strerror(error);
        return nullptr;
    }
    Buffer* raw = new Buffer(std::move(bo), length);
    if (recycle) raw->setRecyclable();
    return addressed(raw);
}

long boot_arg_number(const char* name, long dflt);   // (gpu.cpp)

// A buffer an application asked for (MTLDevice newBufferWithLength: and the blit staging buffers): the memory of one given back by an earlier
// one when there is one of its size class, not a new kernel object. Boot-arg metal_buf_recycle=0 (default 1) makes each a kernel allocation
// again, as it was. Metal promises such a buffer zeroed, so a recycled one is cleared here (the LENGTH bytes the caller can see, no
// more; one made by the kernel is zero already and is left alone). Run 145024, backboardd in the Control Center window: 100 to 160
// buffers "made" every 2 s (46 to 89 MB), each three Mach calls to make (allocate, ask for the address, map), two to free (close, unmap)
// and a page fault for every 4 KB the first draw touched. Written to memory that is write-combined, clearing 280 KB costs some
// 0.1 ms; the page faults it replaces cost about as much and the kernel calls come on top, and they were taken by the frame's own
// thread. The size is rounded up to a class (a multiple of 16 KB to 128 KB, then steps of an eighth of the power of two) so that a
// buffer of 100 KB finds the one of 97 KB that went before it: the cache is looked up by exact size, and an application's lengths
// drift (about 12 % of memory at the most, kept for a few seconds -- the cache's own cap and memory-short rules apply).
/* Boot-arg metal_buf_recycle=0 (default 1: on): an application's buffers (newBufferWithLength:, blit staging) are made from memory an earlier one gave back, cleared here; 0 asks the kernel for each, as before. */
std::shared_ptr<Buffer> newAppBuffer(Gpu& gpu, uint64_t length, std::string* why) {
    static const bool on = boot_arg_number("metal_buf_recycle", 1) != 0;
    if (!on) return newBuffer(gpu, length, why);
    uint64_t cls = (std::max<uint64_t>(length, 1) + 0x3fff) & ~uint64_t(0x3fff);
    if (cls > (128u << 10)) {
        uint64_t step = 1;
        while ((step << 3) < cls) step <<= 1;   // (the power of two at or above cls/8)
        step = std::max<uint64_t>(step >> 1, 0x4000);
        cls = (cls + step - 1) & ~(step - 1);
    }
    std::string reason;
    const bool counted = !Gpu::prewarming();
    int error = 0;
    std::unique_ptr<Bo> bo = gpu.newBoRecycled(cls, kBoWriteCombined, &error);
    const bool hit = tRecycleHit;
    if (bo == nullptr) {
        *why = "the driver gave no buffer of " + std::to_string(length) + " bytes: " + strerror(error);
        return nullptr;
    }
    if (counted && !hit) {   // (the buffers line's "made": what went to the kernel)
        gBuffersMade++;
        gBytesMade += cls;
        gBuffersMadeTotal++;
        gBytesMadeTotal += cls;
        if (cls >= (1u << 20)) gBigMade++;
    } else if (counted) {
        gBuffersReused++;
    }
    if (hit) memset(bo->cpu(), 0, std::min<uint64_t>(length, bo->size()));
    Buffer* raw = new Buffer(std::move(bo), length);
    raw->setRecyclable();
    return addressed(raw);
}

namespace {
// One slab is 32 draw tables. Pieces are cut at 256 bytes, which is more than anything in them wants (128 for a
// program's preload and the border colour, 64 for a texture descriptor), and a piece of a page or more starts on a
// page, so that a table lies in memory as it did in a buffer of its own.
constexpr uint64_t kSlabBytes = 256 * 1024;
constexpr uint64_t kPieceAlign = 256;
constexpr uint64_t kPageAlign = 4096;
}  // namespace

bool CommandBuffer::piece(uint64_t bytes, Piece* out, std::string* why, bool zero) {
    bytes = (std::max<uint64_t>(bytes, 1) + kPieceAlign - 1) & ~(kPieceAlign - 1);
    const uint64_t align = bytes >= kPageAlign ? kPageAlign : kPieceAlign;
    if (slab_ != nullptr) {
        slabUsed_ = std::min(kSlabBytes, (slabUsed_ + align - 1) & ~(align - 1));
    }
    if (bytes > kSlabBytes / 4) {
        // (a piece this large in a slab would leave most of the slab unused when the next one did not fit)
        out->buffer = queue_.takeBuffer(bytes, why);
        out->offset = 0;
        if (out->buffer != nullptr) slabs_.push_back(out->buffer);
    } else {
        if (slab_ == nullptr || kSlabBytes - slabUsed_ < bytes) {
            slab_ = queue_.takeSlab(kSlabBytes, why, &slabFresh_);
            slabUsed_ = 0;
            if (slab_ != nullptr) slabs_.push_back(slab_);
        }
        out->buffer = slab_;
        out->offset = slabUsed_;
        if (slab_ != nullptr) {
            // (a slab from the pool is not zeroed whole when it is taken, as it was -- 256 KB of write-combined memory
            // written for the 31 draws it holds -- but a piece of it when it is handed out, unless its user writes every
            // word it reads: a draw's table does, and was 8 KB of zeros a draw that nothing read)
            if (zero && !slabFresh_) memset(static_cast<uint8_t*>(slab_->contents()) + slabUsed_, 0, bytes);
            slabUsed_ += bytes;
        }
    }
    if (out->buffer == nullptr) {
        return false;
    }
    if (out->offset == 0) {
        use(*out->buffer, true);
        keep(out->buffer);
    }
    return true;
}

bool envFullState() {
    static const bool on = [] { const char* e = getenv("HAKIOS_METAL_FULL_STATE"); return e != nullptr && e[0] != '0' && e[0] != 0; }();
    return on;
}

uint32_t envDirtyGroups() {
    static const uint32_t mask = [] {
        const char* e = getenv("HAKIOS_METAL_DIRTY_GROUPS");
        return e == nullptr || e[0] == 0 ? render::kAllGroups : uint32_t(strtoul(e, nullptr, 0)) & (render::kAllGroups | render::kTrackBinned);
    }();
    return mask;
}

uint64_t CommandBuffer::programAddress(const Kernel& k, std::string* why) {
    auto mix = [](uint64_t h, uint64_t v) -> uint64_t {
        h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
        return h;
    };
    uint64_t h1 = 0xcbf29ce484222325ull ^ k.numWords;
    uint64_t h2 = 0x84222325cbf29ce4ull ^ (uint64_t(k.numWords) << 32);
    for (uint32_t i = 0; i < k.numWords; i += 64) {
        const uint32_t w = k.words[i];
        h1 = (h1 ^ w) * 0x100000001b3ull;
        h2 = mix(h2, w);
    }
    if (k.numWords != 0) {
        const uint32_t lastW = k.words[k.numWords - 1];
        h1 = (h1 ^ lastW) * 0x100000001b3ull;
        h2 = mix(h2, lastW);
    }
    const auto [first, last] = uploaded_.equal_range(k.words);
    for (auto it = first; it != last; ++it) {
        const Uploaded& u = it->second;
        if (u.numWords == k.numWords && u.sampleHash1 == h1 && u.sampleHash2 == h2) return u.gpuAddress;
    }
    CommandQueue::ProgramSlice s = queue_.programSlice(k, why);
    if (s.buffer == nullptr) return 0;
    use(*s.buffer, false);
    keep(s.buffer);
    uploaded_.emplace(k.words, Uploaded{k.numWords, h1, h2, s.gpuAddress});
    return s.gpuAddress;
}

namespace {
uint64_t sizeClass(uint64_t bytes) {
    uint64_t c = 4096;
    while (c < bytes) c <<= 1;
    return c;
}
}  // namespace

/* Boot-arg metal_pool_class=0 (default 1: on): the queue pools' buffers are in the size classes of newAppBuffer (16 KB steps up to 128 KB, then eighths of a power of two) instead of powers of two, so that a 5 MB piece finds the 5 MB buffer an earlier one gave back and does not take an 8 MB one, and a buffer given back over the cap evicts the oldest of the fullest class (never the 64 slabs the warmer keeps); 0 keeps the powers of two from 4 KB and lets the given buffer go, as before. */
bool poolClassOn() {
    static const bool on = boot_arg_number("metal_pool_class", 1) != 0;
    return on;
}

uint64_t poolClass(uint64_t bytes) {
    if (!poolClassOn()) return sizeClass(bytes);
    uint64_t cls = std::max<uint64_t>(bytes, 1);
    if (cls <= 4096) return 4096;
    cls = (cls + 0x3fff) & ~uint64_t(0x3fff);
    if (cls > (128u << 10)) {
        uint64_t step = 1;
        while ((step << 3) < cls) step <<= 1;   // (the power of two at or above cls/8)
        step = std::max<uint64_t>(step >> 1, 0x4000);
        cls = (cls + step - 1) & ~(step - 1);
    }
    return cls;
}

std::shared_ptr<Buffer> CommandQueue::takeBuffer(uint64_t bytes, std::string* why, bool zero, bool* fresh) {
    const uint64_t size = poolClass(bytes);
    std::shared_ptr<Buffer> b;
    bool low = false;
    {
        std::lock_guard<std::mutex> g(poolLock_);
        auto it = freeBuffers_.find(size);
        if (it != freeBuffers_.end() && !it->second.empty()) {
            b = std::move(it->second.back());
            it->second.pop_back();
            freeBytes_ -= size;
            gPoolKept -= int64_t(size);
            gPoolHits++;
            low = size == kSlabBytes && it->second.size() < 64;
            // (made ahead lie first: this one was, when no more than that many were in the pool before it was taken)
            auto w = warmed_.find(size);
            if (w != warmed_.end() && w->second != 0 && it->second.size() + 1 <= w->second) {
                if (--w->second == 0) warmed_.erase(w);
                if (warmed_.empty()) warmedAny_ = false;
                gPrewarmPoolServed++;
                gPrewarmPoolServedBytes += size;
            }
        }
    }
    if (low) {
        gRefilled += 64;
        wantSlabs(64);
    }
    if (fresh != nullptr) *fresh = b == nullptr;
    if (b == nullptr) {
        gPoolMisses++;
        return newBuffer(gpu_, size, why);
    }
    gBuffersReused++;
    if (zero) memset(b->contents(), 0, size);   // (as a new one comes from the kernel)
    return b;
}

// the pool's size, HAKIOS_METAL_POOL_MB, 128 when not given: a heavy scene made 191 buffers, 116 MB, in 2 s against
// the 32 MB this was, each fresh one a kernel call and first-touch page faults inside a draw call
static uint64_t poolCapBytes() {
    static const uint64_t cap = [] {
        const char* e = getenv("HAKIOS_METAL_POOL_MB");
        const long mb = e != nullptr && e[0] != 0 ? strtol(e, nullptr, 0) : (windowServerProcess() ? 128 : 32);   // (a quarter for the processes that are not the window server)
        return uint64_t(mb < 0 ? 0 : mb) << 20;
    }();
    return cap;
}

void CommandQueue::dropWarmedLocked(std::vector<std::shared_ptr<Buffer>>& gone) {
    for (auto& w : warmed_) {
        auto it = freeBuffers_.find(w.first);
        if (it == freeBuffers_.end()) continue;
        const size_t n = std::min<size_t>(w.second, it->second.size());
        for (size_t i = 0; i < n; i++) gone.push_back(std::move(it->second[i]));
        it->second.erase(it->second.begin(), it->second.begin() + n);
        freeBytes_ -= n * w.first;
        gPoolKept -= int64_t(n * w.first);
    }
    warmed_.clear();
    warmedAny_ = false;
}

void CommandQueue::releaseWarmedIfLow() {
    std::vector<std::shared_ptr<Buffer>> gone;
    std::lock_guard<std::mutex> g(poolLock_);
    if (!warmed_.empty() && memoryLowFor(kPrewarmKeepSeconds)) dropWarmedLocked(gone);
}   // (GONE is freed here, after the lock)

void CommandQueue::giveBuffer(std::shared_ptr<Buffer> b) {
    // (only one no one else holds, of a size takeBuffer makes: a piece's buffer kept elsewhere is still someone's)
    if (b == nullptr || b->contents() == nullptr || b->length() != poolClass(b->length())) return;
    if (b.use_count() != 1) {
        gPoolShared++;
        return;
    }
    // (the buffers the cap pushes out are let go after the lock, as the warmed ones are: each is a kernel call)
    std::vector<std::shared_ptr<Buffer>> gone;
    {
        std::lock_guard<std::mutex> g(poolLock_);
        if (!warmed_.empty() && memoryLowFor(kPrewarmKeepSeconds)) {   // (memory is short: what was made ahead and not used goes back to the system, by the pool's thread: each is a kernel call)
            releaseAsked_ = true;
            warmCv_.notify_one();
        }
        const uint64_t len = b->length();
        // (the slabs the warmer keeps topped up, 64 of them (takeBuffer: wantSlabs), are not evicted: one evicted under that is
        // made again by the warmer at once, a kernel call and 64 page faults, and the warmer fills to 128 MB whatever the cap)
        const auto slabs = freeBuffers_.find(kSlabBytes);
        const uint64_t keptSlabs = slabs == freeBuffers_.end() ? 0 : std::min<uint64_t>(slabs->second.size(), 64) * kSlabBytes;
        // (metal_pool_class=0: no eviction either, a buffer over the cap is let go as before)
        const uint64_t floor = poolClassOn() ? keptSlabs : freeBytes_;
        if (memoryLow() || len > poolCapBytes() || floor + len > poolCapBytes()) {
            gPoolFull++;
            return;
        }
        // (over the cap: the oldest buffer of the size class that keeps the most bytes goes instead, so that a buffer of this
        // one's class is kept; the front of a class is its oldest, takeBuffer taking from the back)
        while (freeBytes_ + len > poolCapBytes()) {
            auto big = freeBuffers_.end();
            for (auto it = freeBuffers_.begin(); it != freeBuffers_.end(); ++it) {
                if (it->second.empty() || (it->first == kSlabBytes && it->second.size() <= 64)) continue;
                if (big == freeBuffers_.end() || it->first * it->second.size() > big->first * big->second.size()) big = it;
            }
            if (big == freeBuffers_.end()) break;
            const uint64_t s = big->first;
            gone.push_back(std::move(big->second.front()));
            big->second.erase(big->second.begin());
            freeBytes_ -= s;
            gPoolKept -= int64_t(s);
            gPoolEvicts++;
            auto w = warmed_.find(s);
            if (w != warmed_.end() && w->second != 0) {
                if (--w->second == 0) warmed_.erase(w);
                if (warmed_.empty()) warmedAny_ = false;
            }
        }
        gPoolGiven++;
        freeBytes_ += len;
        gPoolKept += int64_t(len);
        freeBuffers_[len].push_back(std::move(b));
    }
    gone.clear();   // (let go here, after the lock)
}

std::shared_ptr<Buffer> CommandQueue::takeSlab(uint64_t bytes, std::string* why, bool* fresh) { return takeBuffer(bytes, why, false, fresh); }

size_t CommandQueue::quarantinedCount() {
    std::lock_guard<std::mutex> g(lock_);
    return quarantined_.size();
}

void CommandQueue::giveSlabs(std::vector<std::shared_ptr<Buffer>>* slabs) {
    for (auto& b : *slabs) giveBuffer(std::move(b));
    slabs->clear();
}

namespace {
std::pair<uint64_t, uint64_t> hashKernelWords(const uint32_t* words, uint32_t numWords) {
    auto mix = [](uint64_t h, uint64_t v) -> uint64_t {
        h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
        return h;
    };
    uint64_t h1 = 0xcbf29ce484222325ull ^ numWords;
    uint64_t h2 = 0x84222325cbf29ce4ull ^ (uint64_t(numWords) << 32);
    for (uint32_t i = 0; i < numWords; i++) {
        const uint32_t w = words[i];
        h1 = (h1 ^ w) * 0x100000001b3ull;
        h2 = mix(h2, w);
    }
    return {h1, h2};
}

constexpr uint64_t kProgramAlign = 128;   // SP_xx_OBJ_START alignment required by A6xx HLSQ preload
uint64_t programAllocBytes(uint32_t numWords) {
    const uint64_t raw = 4ull * std::max<uint32_t>(numWords, 1);
    return (raw + kProgramAlign - 1) & ~(kProgramAlign - 1);
}
}  // namespace

CommandQueue::ProgramSlice CommandQueue::programSlice(const Kernel& k, std::string* why) {
    const auto [h1, h2] = hashKernelWords(k.words, k.numWords);
    const uint64_t allocBytes = programAllocBytes(k.numWords);
    auto lookupLocked = [&]() -> ProgramSlice {
        const auto [first, last] = resident_.equal_range(k.words);
        for (auto it = first; it != last;) {
            const Resident& r = it->second;
            if (r.numWords == k.numWords && r.hash1 == h1 && r.hash2 == h2) return r.slice;
            const uint64_t oldBytes = programAllocBytes(r.numWords);
            residentBytes_ = residentBytes_ >= oldBytes ? residentBytes_ - oldBytes : 0;
            it = resident_.erase(it);   // (the pointer's words have changed: a freed program's)
        }
        return {};
    };
    std::unique_lock<std::mutex> g(programLock_);
    if (ProgramSlice hit = lookupLocked(); hit.buffer != nullptr) return hit;
    // (past 64 MB of programs, the ones kept are let go: a command buffer in flight keeps its own)
    if (residentBytes_ > (64ull << 20)) {
        resident_.clear();
        programSlab_.reset();
        programSlabUsed_ = 0;
        residentBytes_ = 0;
    }
    if (allocBytes <= kSlabBytes) {
        for (;;) {
            if (programSlab_ != nullptr && programSlabUsed_ + allocBytes <= programSlab_->length()) {
                const uint64_t off = programSlabUsed_;
                programSlabUsed_ += allocBytes;
                if (k.numWords != 0) memcpy(static_cast<uint8_t*>(programSlab_->contents()) + off, k.words, 4ull * k.numWords);
                ProgramSlice slice{programSlab_, programSlab_->gpuAddress() + off};
                resident_.emplace(k.words, Resident{k.numWords, h1, h2, slice});
                residentBytes_ += allocBytes;
                return slice;
            }
            g.unlock();
            std::shared_ptr<Buffer> slab = takeSlab(kSlabBytes, why, nullptr);
            if (slab == nullptr || slab->contents() == nullptr) return {};
            g.lock();
            if (ProgramSlice hit = lookupLocked(); hit.buffer != nullptr) {
                g.unlock();
                giveBuffer(std::move(slab));
                return hit;
            }
            if (programSlab_ != nullptr && programSlabUsed_ + allocBytes <= programSlab_->length()) {
                g.unlock();
                giveBuffer(std::move(slab));
                g.lock();
                continue;
            }
            programSlab_ = std::move(slab);
            programSlabUsed_ = 0;
        }
    }
    g.unlock();
    std::shared_ptr<Buffer> b = takeBuffer(allocBytes, why, false);
    if (b == nullptr || b->contents() == nullptr) return {};
    g.lock();
    if (ProgramSlice hit = lookupLocked(); hit.buffer != nullptr) {
        g.unlock();
        giveBuffer(std::move(b));
        return hit;
    }
    if (k.numWords != 0) memcpy(b->contents(), k.words, 4ull * k.numWords);
    ProgramSlice slice{b, b->gpuAddress()};
    resident_.emplace(k.words, Resident{k.numWords, h1, h2, slice});
    residentBytes_ += allocBytes;
    return slice;
}

namespace {
// the live surface buffers, by (GPU, kernel handle): the kernel gives this client one handle per surface, so two
// Buffers over it would close it twice. The deleter takes the lock too, so that a handle the kernel hands out again
// cannot be met by a Buffer still being destroyed.
std::mutex gSurfaceLock;
// the weak reference, and a raw pointer good only while that Buffer still exists: when the weak one is expired but the
// entry is still here (under gSurfaceLock), the Buffer's deleter is blocked on this lock and has not run yet, so raw
// still points to it and its Bo still owns the handle -- enough to take the handle over before it closes it
struct SurfaceWeak {
    std::weak_ptr<Buffer> weak;
    Buffer* raw = nullptr;
};
std::map<std::pair<const Gpu*, uint32_t>, SurfaceWeak> gSurfaceBuffers;
// ... and by (GPU, surface ID), with what the kernel said of the surface: a surface wrapped again while its buffer lives
// is answered from here, no call to the kernel. The window server wraps its display's page in a texture anew for every
// frame and lets go of it after: each frame opened the surface's buffer in the kernel and closed it again, the close
// waiting for the GPU's lock beside the threads that wait for the GPU, and the next frame's wrap waiting on this lock
// for the close (waitstack=1 on the phone: 1051 samples of the render thread here, logs/072837-run.log). So the last
// kRecentSurfaces buffers wrapped are kept past their last user. A kept buffer holds its surface in the kernel, whose
// ID is not given to another surface meanwhile (MiniIOSurface: the slot frees with the surface's last holder).
struct SurfaceEntry {
    std::weak_ptr<Buffer> buffer;
    SurfaceInfo info;
};
std::map<std::pair<const Gpu*, uint32_t>, SurfaceEntry> gSurfaceIds;
// the number kept: HAKIOS_METAL_RECENT_SURFACES (boot-arg metal_recent_surfaces), 4 when not given, 1 to 64. Upstream's HakiOS
// (oosexgang, 71710d62) made it 16; here it is to be measured with the hit rate line before it is raised.
static size_t recentSurfaceLimit() {
    static const size_t n = [] {
        const char* e = getenv("HAKIOS_METAL_RECENT_SURFACES");
        const long v = e != nullptr && e[0] != 0 ? strtol(e, nullptr, 0) : 4;
        return size_t(v < 1 ? 1 : v > 64 ? 64 : v);
    }();
    return n;
}
std::vector<std::pair<const Gpu*, std::shared_ptr<Buffer>>> gRecentSurfaces;   // (the last one wrapped at the back)
// the hit rate of surfaceBuffer(), with the lock held; a line every 256 calls when the number was asked for
struct SurfaceStats { uint64_t fast = 0, live = 0, fresh = 0, calls = 0; };
SurfaceStats gSurfStats;
void noteSurface(uint64_t SurfaceStats::*which) {
    static const bool asked = getenv("HAKIOS_METAL_RECENT_SURFACES") != nullptr;   // (looked up once: not on every wrap)
    gSurfStats.*which += 1;
    if (++gSurfStats.calls % 256 != 0 || !asked) return;
    const SurfaceStats& s = gSurfStats;
    fprintf(stderr, "HakiosMetal: recent surfaces: keep %zu, %llu wraps: %llu hit (%.1f %%), %llu live buffer, %llu fresh from the kernel (kept now %zu)\n",
            recentSurfaceLimit(), (unsigned long long)s.calls, (unsigned long long)s.fast, 100.0 * double(s.fast) / double(s.calls),
            (unsigned long long)s.live, (unsigned long long)s.fresh, gRecentSurfaces.size());
}

// with the lock held: B wrapped just now; what falls out of the recent ones goes to *DROPPED, let go by the caller after
// the lock (its deleter takes the lock)
void keepRecent(const Gpu* gpu, const std::shared_ptr<Buffer>& b, std::vector<std::shared_ptr<Buffer>>* dropped) {
    for (auto it = gRecentSurfaces.begin(); it != gRecentSurfaces.end(); ++it) {
        if (it->second == b) {
            gRecentSurfaces.erase(it);
            break;
        }
    }
    gRecentSurfaces.emplace_back(gpu, b);
    while (gRecentSurfaces.size() > recentSurfaceLimit()) {
        dropped->push_back(std::move(gRecentSurfaces.front().second));
        gRecentSurfaces.erase(gRecentSurfaces.begin());
    }
}
}  // namespace

void forgetSurfaceBuffers(const Gpu* gpu) {
    std::vector<std::shared_ptr<Buffer>> dropped;
    {
        std::lock_guard<std::mutex> g(gSurfaceLock);
        for (auto it = gRecentSurfaces.begin(); it != gRecentSurfaces.end();) {
            if (it->first == gpu) {
                dropped.push_back(std::move(it->second));
                it = gRecentSurfaces.erase(it);
            } else {
                ++it;
            }
        }
    }
    dropped.clear();   // (the deleters, each under the lock, after it)
    std::lock_guard<std::mutex> g(gSurfaceLock);
    for (auto it = gSurfaceIds.begin(); it != gSurfaceIds.end();) it = it->first.first == gpu ? gSurfaceIds.erase(it) : std::next(it);
}

void forgetSurfaceBuffer(const Gpu* gpu, const std::shared_ptr<Buffer>& b) {
    std::shared_ptr<Buffer> dropped;   // (let go after the lock)
    std::lock_guard<std::mutex> g(gSurfaceLock);
    for (auto it = gRecentSurfaces.begin(); it != gRecentSurfaces.end(); ++it) {
        if (it->first == gpu && it->second == b) {
            dropped = std::move(it->second);
            gRecentSurfaces.erase(it);
            break;
        }
    }
}

std::shared_ptr<Buffer> surfaceBuffer(Gpu& gpu, uint32_t surfaceId, SurfaceInfo* info, std::string* why) {
    std::vector<std::shared_ptr<Buffer>> dropped;   // (let go after the lock: declared before it)
    std::lock_guard<std::mutex> g(gSurfaceLock);
    const auto id = std::make_pair(static_cast<const Gpu*>(&gpu), surfaceId);
    auto known = gSurfaceIds.find(id);
    if (known != gSurfaceIds.end()) {
        if (std::shared_ptr<Buffer> b = known->second.buffer.lock()) {
            *info = known->second.info;
            keepRecent(&gpu, b, &dropped);
            noteSurface(&SurfaceStats::fast);
            return b;
        }
        gSurfaceIds.erase(known);
    }
    int error = 0;
    std::unique_ptr<Bo> bo = gpu.surfaceBo(surfaceId, info, &error);
    if (bo == nullptr) {
        *why = "IOSurface " + std::to_string(surfaceId) + ": the driver gave no buffer for it: " +
               (error == ENOENT ? std::string("no such surface") : error == ENOTSUP ? std::string("a surface around a program's own memory is not one the GPU takes") : strerror(error));
        return nullptr;
    }
    const auto key = std::make_pair(static_cast<const Gpu*>(&gpu), bo->handle());
    auto live = gSurfaceBuffers.find(key);
    if (live != gSurfaceBuffers.end()) {
        if (std::shared_ptr<Buffer> b = live->second.weak.lock()) {
            gpu.disown(std::move(bo));   // the same handle as the live Buffer's Bo: closed once, by that Bo
            gSurfaceIds[id] = SurfaceEntry{b, *info};
            keepRecent(&gpu, b, &dropped);
            noteSurface(&SurfaceStats::live);
            return b;
        }
        // the entry is here but its Buffer is being destroyed (its deleter waits on this lock, its Bo still owns the
        // kernel handle the driver just gave us again). Neuter that Bo so its ~Bo closes nothing: our new Bo takes the
        // handle over as its one owner, instead of a second Bo being built over it and the handle closed twice.
        if (live->second.raw != nullptr) {
            gpu.disown(live->second.raw->bo());
        }
    }
    const uint64_t length = bo->size();
    std::shared_ptr<Buffer> b(new Buffer(std::move(bo), length), [key, id](Buffer* x) {
        std::lock_guard<std::mutex> g(gSurfaceLock);
        auto it = gSurfaceBuffers.find(key);
        if (it != gSurfaceBuffers.end() && it->second.weak.expired()) gSurfaceBuffers.erase(it);
        auto known = gSurfaceIds.find(id);
        if (known != gSurfaceIds.end() && known->second.buffer.expired()) gSurfaceIds.erase(known);
        delete x;
    });
    gSurfaceBuffers[key] = SurfaceWeak{b, b.get()};
    gSurfaceIds[id] = SurfaceEntry{b, *info};
    keepRecent(&gpu, b, &dropped);
    noteSurface(&SurfaceStats::fresh);
    return b;
}

// --- CommandBuffer ----------------------------------------------------------------------------------------------

bool CommandBuffer::fail(const std::string& why) {
    if (error_.empty()) {
        error_ = why;
    }
    return false;
}

void CommandBuffer::stamp(uint32_t slot) {
    if (profileStamps_ == nullptr) {
        std::string why;
        profileStamps_ = queue_.takeBuffer(16 * kMaxProfiled, &why);
        if (profileStamps_ == nullptr) {
            profile_ = tuning_ = false;
            return;
        }
        memset(profileStamps_->contents(), 0, 16 * kMaxProfiled);
        keep(profileStamps_);
    }
    const uint64_t at = profileStamps_->gpuAddress() + 8ull * slot;
    const uint32_t w[3] = {a6xx::CP_REG_TO_MEM_0_REG(0x0980) | a6xx::CP_REG_TO_MEM_0_CNT(2) | a6xx::CP_REG_TO_MEM_0_64B, uint32_t(at),
                           uint32_t(at >> 32)};
    stream_.packet(a6xx::CP_REG_TO_MEM, w, 3);
    use(*profileStamps_, true);
}

std::shared_ptr<Buffer> CommandQueue::vscBuffer(std::string* why) {
    std::lock_guard<std::mutex> g(lock_);
    if (vsc_ == nullptr) vsc_ = newBuffer(gpu_, render::vscBytes(), why);
    return vsc_;
}

void CommandQueue::checkVsc() {
    std::lock_guard<std::mutex> g(lock_);
    if (vsc_ == nullptr || vsc_->contents() == nullptr) return;
    const uint32_t word = *reinterpret_cast<const volatile uint32_t*>(static_cast<const uint8_t*>(vsc_->contents()) + 32ull * render::kVscDrawPitch + render::kVscOverflowAt);
    if (word != 0) vscOverflowed_ = true;
}

bool CommandQueue::preferGmem(uint64_t key) {
    std::lock_guard<std::mutex> g(lock_);
    Tune& t = tune_[key];
    t.passes++;
    // (sysmem first: a kind of pass seen once may not come again, and an untried GMEM pass is the dearer gamble -- 5 ms
    // against 0.13 for a light one)
    if (t.runs[0] == 0) return false;
    if (t.runs[1] == 0) return true;
    const bool better = t.us[1] < t.us[0];
    // (the other mode again now and then, what a pass costs drifting: every 16th pass, or every 64th when the one is
    // dearer by half -- a light pass of CoreAnimation took 5 ms in GMEM against 0.13 in sysmem)
    const double ratio = better ? t.us[0] / t.us[1] : t.us[1] / t.us[0];
    return t.passes % (ratio > 1.5 ? 64 : 16) == 0 ? !better : better;
}

namespace {
uint64_t kindKey(uint64_t kind, uint32_t ordinal) { return kind * 0x100000001b3ull ^ ordinal; }
}  // namespace

uint32_t CommandQueue::lastDraws(uint64_t kind, uint32_t ordinal) {
    std::lock_guard<std::mutex> g(lock_);
    auto it = lastDraws_.find(kindKey(kind, ordinal));
    return it == lastDraws_.end() ? 0 : it->second;
}

namespace {
// boot-arg metal_costfloor (HAKIOS_METAL_COSTFLOOR, set by the plug-in; default 1, 0: the pass-cost average and the draw peak's hold as before)
bool costFloorOn() {
    static const bool on = [] { const char* e = getenv("HAKIOS_METAL_COSTFLOOR"); return e == nullptr || e[0] != '0'; }();
    return on;
}
// boot-arg metal_spareuses (HAKIOS_METAL_SPAREUSES, default 1, 0: every command buffer's list of used buffers grows from nothing and is freed)
bool spareUsesOn() {
    static const bool on = [] { const char* e = getenv("HAKIOS_METAL_SPAREUSES"); return e == nullptr || e[0] != '0'; }();
    return on;
}
// The lists of buffers command buffers used (CommandBuffer::use), their memory kept for the next (origin/gpu-redwood 8aa0667c):
// a list grew from nothing every frame, every doubling a copy and every large free a madvise. Command buffers are made and
// destroyed on any thread (the app's, the waiter's, the handler thread's), so one process-wide lock, a few lists at most.
struct SpareUses {
    std::mutex lock;
    std::vector<std::vector<BoUse>> kept;
};
SpareUses& spareUses() {
    static SpareUses* s = new SpareUses;   // (never destroyed: a buffer may be destroyed as the process exits)
    return *s;
}
constexpr size_t kSpareUses = 4;
}  // namespace

void CommandQueue::noteDraws(uint64_t kind, uint32_t ordinal, uint32_t draws) {
    std::lock_guard<std::mutex> g(lock_);
    lastDraws_[kindKey(kind, ordinal)] = draws;
    Peak& p = peakDraws_[kindKey(kind, ordinal)];
    // (the peak let go after 24 times below it, 16 with metal_costfloor=0: origin/common de37529f)
    if (draws >= p.draws || ++p.below >= (costFloorOn() ? 24u : 16u)) p.draws = draws, p.below = 0;
}

uint32_t CommandQueue::everRead(uint64_t kind, uint32_t ordinal) {
    std::lock_guard<std::mutex> g(lock_);
    auto it = touched_.find(kindKey(kind, ordinal));
    return it == touched_.end() || it->second.times == 0 ? ~0u : it->second.everRead;
}

void CommandQueue::noteRead(uint64_t kind, uint32_t ordinal, uint32_t read) {
    std::lock_guard<std::mutex> g(lock_);
    touched_[kindKey(kind, ordinal)].everRead |= read;
}

uint32_t CommandQueue::likelyTouched(uint64_t kind, uint32_t ordinal) {
    std::lock_guard<std::mutex> g(lock_);
    auto it = touched_.find(kindKey(kind, ordinal));
    if (it == touched_.end() || it->second.times == 0) return ~0u;
    uint32_t mask = 0;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if (it->second.at[i] != 0 && it->second.times - it->second.at[i] < kLikelyTimes) mask |= 1u << i;
    }
    return mask;
}

void CommandQueue::noteTouched(uint64_t kind, uint32_t ordinal, uint32_t touched) {
    std::lock_guard<std::mutex> g(lock_);
    Touched& t = touched_[kindKey(kind, ordinal)];
    t.times++;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if ((touched >> i) & 1) t.at[i] = t.times;
    }
}

uint32_t CommandQueue::peakDraws(uint64_t kind, uint32_t ordinal) {
    std::lock_guard<std::mutex> g(lock_);
    auto it = peakDraws_.find(kindKey(kind, ordinal));
    return it == peakDraws_.end() ? 0 : it->second.draws;
}

void CommandQueue::tuned(uint64_t key, bool gmem, double us) {
    if (!(us > 0)) return;
    std::lock_guard<std::mutex> g(lock_);
    Tune& t = tune_[key];
    double& avg = t.us[gmem ? 1 : 0];
    // (boot-arg metal_costfloor, default on, =0: the plain average as before. A time under half the average takes its place:
    // what a pass costs has a floor and its odd times lie above it -- origin/common de37529f: the wallpaper's 11 draws into
    // 832x1856 took 173 ms their one time in tiles, against 10.5 in sysmem, and a quarter's weight on the next times kept
    // them in sysmem for good)
    const bool first = t.runs[gmem ? 1 : 0]++ == 0;
    avg = first || (costFloorOn() && us < 0.5 * avg) ? us : 0.75 * avg + 0.25 * us;
}

void CommandBuffer::stampStart(PassKind kind, uint32_t width, uint32_t height) {
    if (!(profile_ || tuning_) || profiled_.size() >= kMaxProfiled) return;
    { PassTime t{}; t.kind = kind, t.width = width, t.height = height; profiled_.push_back(std::move(t)); }
    stamp(uint32_t(2 * (profiled_.size() - 1)));
}

void CommandBuffer::stampEnd() {
    if (!(profile_ || tuning_) || profiled_.empty()) return;
    stamp(uint32_t(2 * (profiled_.size() - 1) + 1));
}

void CommandBuffer::ensureDrawStamps() {
    if (drawStamps_ == nullptr) {
        std::string why;
        drawStamps_ = queue_.takeBuffer(16 * kMaxProfiledDraws, &why);
        if (drawStamps_ == nullptr) {
            profileDraws_ = false;
            return;
        }
        memset(drawStamps_->contents(), 0, 16 * kMaxProfiledDraws);
        keep(drawStamps_);
    }
}

void CommandBuffer::drawStamp(uint32_t slot) {
    ensureDrawStamps();
    if (drawStamps_ == nullptr) return;
    const uint64_t at = drawStamps_->gpuAddress() + 8ull * slot;
    stream_.waitForIdle();
    const uint32_t w[3] = {a6xx::CP_REG_TO_MEM_0_REG(0x0980) | a6xx::CP_REG_TO_MEM_0_CNT(2) | a6xx::CP_REG_TO_MEM_0_64B, uint32_t(at),
                           uint32_t(at >> 32)};
    stream_.packet(a6xx::CP_REG_TO_MEM, w, 3);
    use(*drawStamps_, true);
}

std::vector<CommandBuffer::DrawTime> CommandBuffer::drawTimes() const {
    std::vector<DrawTime> out = drawsProfiled_;
    if (drawStamps_ == nullptr) return out;   // (none timed: every one drawn in tiles, its time 0)
    const auto* t = static_cast<const uint64_t*>(drawStamps_->contents());
    for (size_t i = 0; i < out.size(); i++) {
        const int32_t s = out[i].slot;
        out[i].us = s >= 0 && t[2 * s + 1] > t[2 * s] ? double(t[2 * s + 1] - t[2 * s]) / 19.2 : 0.0;
    }
    return out;
}

std::string CommandBuffer::passDetail(size_t i) const {
    if (i >= profiled_.size()) return {};
    const std::vector<PassTime>& timed = passTimesRef();
    const PassTime& t = timed.size() > i ? timed[i] : profiled_[i];
    std::string out = t.head;
    if (t.gapUs != 0) out += " [" + std::to_string(int(t.gapUs)) + " us after the pass before]";
    out += " " + std::to_string(t.draws) + " draws";
    if (t.blended != 0) out += " (" + std::to_string(t.blended) + " blended)";
    out += ", fs up to " + std::to_string(t.maxFsWords) + " words";
    if (t.sampled != 0) {
        out += ", " + std::to_string(t.sampled) + " texture reads of " + std::to_string(t.sampledPixels / 1000000) + " Mpx in all (largest " +
               std::to_string(t.maxSampledW) + "x" + std::to_string(t.maxSampledH) + ", " + std::to_string(t.sampledMips) + " mipped)";
    }
    out += ":";
    for (const auto& n : t.names) out += " " + n.first + "x" + std::to_string(n.second);
    return out;
}

const std::vector<CommandBuffer::PassTime>& CommandBuffer::passTimesRef() const {
    if (!timedCached_) {
        timedCache_ = passTimes();
        timedCached_ = !timedCache_.empty();
    }
    return timedCache_;
}

std::vector<CommandBuffer::PassTime> CommandBuffer::passTimes() const {
    std::vector<PassTime> out = profiled_;
    if (profileStamps_ == nullptr) return {};
    const auto* t = static_cast<const uint64_t*>(profileStamps_->contents());
    for (size_t i = 0; i < out.size(); i++) {
        out[i].us = t[2 * i + 1] > t[2 * i] ? double(t[2 * i + 1] - t[2 * i]) / 19.2 : 0.0;
        out[i].gapUs = i > 0 && t[2 * i] > t[2 * i - 1] && t[2 * i - 1] != 0 ? double(t[2 * i] - t[2 * i - 1]) / 19.2 : 0.0;
    }
    return out;
}

bool CommandBuffer::refuseWork(const std::string& why) {
    if (!skipRefused_) {
        return fail(why);
    }
    skipped_++;
    lastSkipped_ = why;
    return false;
}

void CommandBuffer::addCompletedHandler(std::function<void(CommandBuffer&)> handler) {
    if (status_ <= kEnqueued) {
        handlers_.push_back(std::move(handler));
    }
}

void CommandBuffer::enqueue() {
    Status expected = kNotEnqueued;
    status_.compare_exchange_strong(expected, kEnqueued);
}

void CommandBuffer::commit() {
    if (status_ > kEnqueued) {
        return;  // Metal asserts here; committing twice does nothing at all in this driver
    }
    queue_.submit(shared_from_this());
}

bool CommandBuffer::onScheduled(std::function<void(CommandBuffer&)> handler) {
    std::lock_guard<std::mutex> g(lock_);
    if (scheduled_) return false;
    scheduledHandler_ = std::move(handler);
    return true;
}

void CommandBuffer::markScheduled() {
    std::function<void(CommandBuffer&)> h;
    {
        std::lock_guard<std::mutex> g(lock_);
        if (scheduled_) return;
        scheduled_ = true;
        h = std::move(scheduledHandler_);
        scheduledHandler_ = nullptr;
        if (h) { schedRunning_ = true; schedThread_ = std::this_thread::get_id(); }
    }
    done_.notify_all();
    if (h) {
        h(*this);
        {
            std::lock_guard<std::mutex> g(lock_);
            schedRunning_ = false;
        }
        done_.notify_all();
    }
}

// finish(): the scheduled handler is over before any completion handler starts, even when it is still running on the submitter's thread
// (the stage is marked before the buffer is visible to the waiter in async mode; this covers the synchronous path and the error paths)
void CommandBuffer::waitScheduledHandler() {
    std::unique_lock<std::mutex> g(lock_);
    if (schedRunning_ && schedThread_ != std::this_thread::get_id()) done_.wait(g, [this] { return !schedRunning_; });
}

bool CommandBuffer::waitUntilScheduled(int64_t timeoutNs) {
    std::unique_lock<std::mutex> g(lock_);
    if (scheduled_ || status_ <= kEnqueued) return true;
    noteAsyncFenceWait();
    return done_.wait_for(g, std::chrono::nanoseconds(timeoutNs), [this] { return scheduled_ || status_ <= kEnqueued; });
}

void CommandBuffer::waitUntilCompleted() {
    std::unique_lock<std::mutex> g(lock_);
    // (a buffer never committed is not waited for: Metal would wait forever, which helps nobody)
    done_.wait(g, [this] { return finished_ || status_ <= kEnqueued; });
}

void CommandBuffer::setOverlap(unsigned draws) {
    // (not with slices at commit, which cut by the same passEnds_; not once something was given already and the answer is 0 now)
    if (draws != 0 && queue_.splitDraws_ != 0) draws = 0;
    overlapDraws_ = draws;
    overlapSeq_ = queue_.commitSeq_.load();
}

void CommandQueue::drainEarly(std::unique_lock<std::mutex>& g) {
    if (earlyThread_.get_id() != std::this_thread::get_id()) {
        changed_.wait(g, [this] { return quit_ || earlyPending_ == 0; });
    }
}

void CommandQueue::waitEarly(CommandBuffer& cb) {
    uint32_t fence = 0;
    {
        std::unique_lock<std::mutex> g(lock_);
        drainEarly(g);
        if (cb.earlySubmitted_) fence = cb.fence_;
    }
    if (fence != 0) gpu_.wait(id_, fence, kPatienceNs);
}

static void setThreadPriority(const char* what, bool allowFixed);

void CommandQueue::earlySubmitter(const std::shared_ptr<bool>& orphaned) {
    setThreadPriority("the early submitter", true);
    std::unique_lock<std::mutex> g(lock_);
    for (;;) {
        earlyCv_.wait(g, [this] { return quit_ || !earlyQueue_.empty(); });
        if (earlyQueue_.empty()) return;
        EarlySlice s = std::move(earlyQueue_.front());
        earlyQueue_.pop_front();
        std::shared_ptr<CommandQueue> self = s.cb->owner_;
        uint32_t fence = s.cb->fence_;
        g.unlock();
        const int e = gpu_.submit(id_, *s.bo, s.runs, s.uses, &fence);
        g.lock();
        if (e == 0) {
            s.cb->fence_ = fence;
            s.cb->earlyBos_.push_back(std::move(s.bo));
        } else {
            idle_.push_back(std::move(s.bo));
            if (s.cb->earlyError_.empty()) s.cb->earlyError_ = std::string("early slice submit failed: ") + strerror(e);
        }
        earlyPending_--;
        if (earlyPending_ == 0) changed_.notify_all();
        g.unlock();
        s = EarlySlice{};
        self.reset();
        if (*orphaned) return;
        g.lock();
    }
}

void CommandQueue::submitEarly(CommandBuffer& cb) {
    if (cb.overlapDraws_ == 0 || !cb.error_.empty() || cb.status_ > CommandBuffer::kEnqueued) return;
    const std::vector<uint32_t>& w = cb.stream_.words();
    if (cb.passEnds_.empty() || cb.passEnds_.back().words != w.size() || w.size() <= cb.sentWords_) return;
    if (cb.passEnds_.back().draws - cb.earlyDraws_ < cb.overlapDraws_) return;
    if (commitSeq_.load() != cb.overlapSeq_) { cb.overlapDraws_ = 0; return; }   // (another buffer was committed meanwhile: its order is kept)
    {
        // (metal_async_submit: a buffer committed before this one began may still be waiting for the submitter: a slice given now would pass it)
        std::lock_guard<std::mutex> g(lock_);
        if (pendingSubmits_ != 0 || !cb.earlyError_.empty()) { cb.overlapDraws_ = 0; return; }
    }
    std::vector<uint32_t> sub(w.begin() + cb.sentWords_, w.end());
    std::vector<std::pair<uint32_t, uint32_t>> runs = pm4::ibRuns(sub);
    if (runs.empty() || runs.size() > Gpu::kMaxSubmitCmds) { cb.overlapDraws_ = 0; return; }
    for (auto& r : runs) r.first *= 4;
    int error = 0;
    std::unique_ptr<Bo> bo = takeCommandBo(4 * sub.size(), &error);
    if (bo == nullptr) { cb.overlapDraws_ = 0; return; }
    memcpy(bo->cpu(), sub.data(), 4 * sub.size());
    std::lock_guard<std::mutex> g(lock_);
    if (pendingSubmits_ != 0 || commitSeq_.load() != cb.overlapSeq_ || !cb.earlyError_.empty()) {
        // (metal_async_submit / commitSeq checked again: lock_ was let go of since the test above)
        idle_.push_back(std::move(bo));
        cb.overlapDraws_ = 0;
        return;
    }
    if (overlapAsync_) {
        if (!earlyThread_.joinable()) {
            earlyThread_ = std::thread([p = this, orphaned = orphanedEarly_] { p->earlySubmitter(orphaned); });
        }
        std::vector<BoUse> uses = cb.uses_;
        earlyPending_++;
        cb.earlySubmitted_ = true;
        cb.sentWords_ = uint32_t(w.size());
        cb.earlyDraws_ = cb.passEnds_.back().draws;
        earlyQueue_.push_back(EarlySlice{cb.shared_from_this(), std::move(bo), std::move(runs), std::move(uses)});
        earlyCv_.notify_one();
        return;
    }
    uint32_t fence = cb.fence_;
    // (the buffers it uses so far: the later passes' are given with the later slices)
    const int e = gpu_.submit(id_, *bo, runs, cb.uses_, &fence);
    if (e != 0) {   // (nothing of it went in: the words stay for the commit, which gives them all and says what is wrong if it still is)
        idle_.push_back(std::move(bo));
        cb.overlapDraws_ = 0;
        return;
    }
    cb.fence_ = fence;
    cb.earlySubmitted_ = true;
    cb.sentWords_ = uint32_t(w.size());
    cb.earlyDraws_ = cb.passEnds_.back().draws;
    cb.earlyBos_.push_back(std::move(bo));
}

CommandBuffer::~CommandBuffer() {
    // (early slices still on the GPU of a buffer dropped before its commit or after an error: waited for before its memory goes)
    if (earlySubmitted_ && !finished_ && status_ <= kEnqueued) queue_.waitEarly(*this);
    // (a buffer never completed may be destroyed with the GPU still on it -- an error -- and its stamps are then not
    // given back; one that completed has had its readers. Nor are a quarantined one's, which has let go of its queue:
    // the GPU may still write them, and the queue may be gone)
    if (finished_ && owner_ != nullptr) {
        queue_.giveBuffer(std::move(profileStamps_));
        queue_.giveBuffer(std::move(drawStamps_));
    }
    // its list of the buffers it used, memory and all, for the next buffer's (CommandQueue::commandBuffer)
    if (uses_.capacity() != 0 && spareUsesOn()) {
        SpareUses& u = spareUses();
        std::lock_guard<std::mutex> g(u.lock);
        if (u.kept.size() < kSpareUses) {
            uses_.clear();
            u.kept.push_back(std::move(uses_));
        }
    }
}

// The end of a buffer, in two parts. completeGpu is what the GPU's end of it needs at once (the status, the slabs, the stamps, the tuning):
// on the queue's waiter, a few microseconds. runHandlers is the completion handlers (arbitrary CPU work of the application's) and, after
// them, the waiters' wake. finish() is both in a row, the waiter's own turn (HAKIOS_METAL_HANDLER_THREAD off, the refused commit, the
// deferrer's); with the handler thread on, the waiter does the first and hands the buffer to the queue's handler thread for the second.
void CommandBuffer::finish(Status s, bool recycle) {
    // (the queue kept alive to the end of this, whatever the handlers let go of: on the waiter's thread the waiter
    // holds it too, but a refused commit finishes on the committing thread, a deferred one on the Deferrer's)
    const std::shared_ptr<CommandQueue> queue = owner_;
    completeGpu(s, recycle);
    runHandlers();
}

void CommandBuffer::completeGpu(Status s, bool recycle) {
    markScheduled();   // (a buffer that failed or finished without the mark, an error before the driver call: the scheduled stage is over too, first)
    waitScheduledHandler();   // (and its handler, if another thread is still in it: scheduled handlers before completed ones. Here and not on
                              // the handler thread, so that status_ is not written under a scheduled handler that reads it)
    status_ = s;
    if (s == kCompleted && counts_.binnedPasses != 0) queue_.checkVsc();
    if (s == kCompleted && tuning_) {
        for (const PassTime& t : passTimes()) {
            if (t.tuneKey != 0) queue_.tuned(t.tuneKey, t.tiles != 0, t.us);
        }
    }
    if (recycle) {
        // the GPU has finished with this buffer, or never had it: its slabs and the memory it kept go back, before the
        // handlers, which touch nothing of them (the stamps they may read are held apart) and may let go of the queue
        kept_.clear();
        forgetRecent();
        slab_.reset();
        queue_.giveSlabs(&slabs_);
        keptAny_.clear();
    }
    // (when !recycle -- a wait that timed out with no reset -- kept_, slab_, slabs_ and keptAny_ stay referenced so none
    // of their memory is freed or pooled while the GPU may still be reading it; the queue quarantines the whole buffer)
}

void CommandBuffer::runHandlers() {
    handlersAt_ = queue_.gpuClockNs();
    for (auto& h : handlers_) {
        h(*this);
    }
    handlers_.clear();
    handlersDoneAt_ = queue_.gpuClockNs();
    // (the fence to the end of the handlers, for the fps line: with the handler thread on, what the handlers waited for behind the others')
    if (completedAt_ != 0) noteHandlerLatency(handlersDoneAt_ - completedAt_);
    // (finished_ and the waiters after the handlers, in either mode: waitUntilCompleted returns when the handlers have run, as
    // Metal's does, and what a handler leaves behind is there to be seen by whoever waited for it)
    {
        std::lock_guard<std::mutex> g(lock_);
        finished_ = true;
    }
    done_.notify_all();
}

bool CommandBuffer::copy(const Buffer& from, uint64_t fromOffset, const Buffer& to, uint64_t toOffset, uint64_t length) {
    closePass();
    if (status_ > kEnqueued) {
        return fail("copy after commit");
    }
    if (fromOffset > from.length() || length > from.length() - fromOffset || toOffset > to.length() ||
        length > to.length() - toOffset) {
        return fail("copy outside a buffer");
    }
    if (length == 0) {
        return true;
    }
    if (fromOffset % 4 || toOffset % 4 || length % 4) {
        // the command processor moves words; a copy of bytes goes through the 2D engine instead (a pass of its own).
        // MapKit's snapshot service copies rows of 2 bytes into its textures.
        std::string why;
        Piece table;
        if (!piece(render::kTableBytes, &table, &why)) {
            return fail(std::string("no memory for the copy's table: ") + why);
        }
        pm4::Stream added;
        render::encodeBytes(added, from.gpuAddress() + fromOffset, to.gpuAddress() + toOffset, length, table.gpuAddress(), table.contents());
        appendStream(stream_, added);
        use(from, false);
        use(to, true);
        return true;
    }
    uint64_t words = length / 4, done = 0;
    while (done < words) {
        uint32_t n = uint32_t(std::min<uint64_t>(words - done, kMemcpyMax));
        stream_.memcpy(to.gpuAddress() + toOffset + 4 * done, from.gpuAddress() + fromOffset + 4 * done, n);
        // what comes after may read what this wrote: the copy lands before the next packet is taken
        stream_.waitMemWrites();
        stream_.waitForMe();
        done += n;
    }
    use(from, false);
    use(to, true);
    return true;
}

bool CommandBuffer::fill(const Buffer& b, uint64_t offset, uint64_t length, uint8_t value) {
    closePass();
    if (status_ > kEnqueued) {
        return fail("fill after commit");
    }
    if (offset % 4 || length % 4) {
        return fail("fill of " + std::to_string(length) + " bytes at " + std::to_string(offset) +
                    ": the command processor writes words, so both must be multiples of 4");
    }
    if (offset > b.length() || length > b.length() - offset) {
        return fail("fill outside the buffer");
    }
    if (length == 0) {
        return true;
    }
    uint32_t word = uint32_t(value) * 0x01010101u;
    uint64_t words = length / 4, base = b.gpuAddress() + offset;
    // the first words written as they are, ...
    uint32_t head = uint32_t(std::min<uint64_t>(words, kFillHead));
    std::vector<uint32_t> pattern(head, word);
    stream_.memWrite(base, pattern.data(), head);
    stream_.waitMemWrites();
    stream_.waitForMe();
    // ... and the rest copied from what is already filled, twice as much each time
    uint64_t have = head;
    while (have < words) {
        uint32_t n = uint32_t(std::min<uint64_t>(std::min<uint64_t>(have, words - have), kMemcpyMax));
        stream_.memcpy(base + 4 * have, base, n);
        stream_.waitMemWrites();
        stream_.waitForMe();
        have += n;
    }
    use(b, true);
    return true;
}



#if defined(__APPLE__)
// The priority of a thread of the queue that CoreAnimation waits for: at the window server's own (HAKIOS_METAL_WAITER_QOS=0 leaves it as it
// was). Woken by the core's interrupt the waiter waited 7 to 40 ms for a core behind the window server's own busy threads; the submitter
// (metal_async_submit) is on the render thread's critical path in the same way. Always USER_INTERACTIVE explicitly, never the class of the
// first thread that happened to commit (which may be a deferrer's or a GCD queue's), and metal_wprio=N (the same fixed priority) applies to both.
static void setThreadPriority(const char* what, bool allowFixed = true) {
    const char* q = getenv("HAKIOS_METAL_WAITER_QOS");
    const char* wp = getenv("HAKIOS_METAL_WAITER_PRIO");
    const int prio = allowFixed && wp != nullptr && wp[0] != 0 ? atoi(wp) : 0;
    bool fixed = false;
    if (prio > 0) {
        // (metal_wprio=N) A fixed priority N, as CoreAnimation's render threads have theirs (54, 55). The class below
        // does not give it to a daemon: the kernel lowers USER_INTERACTIVE to USER_INITIATED there, priority 37, which
        // the cores' busy stretches leave without a core for 40 ms to seconds. thread_policy (the kernel's
        // thread_set_mode_and_absolute_pri) drops the thread's QoS, sets the mode to fixed (no decay) and the
        // importance that makes N of the task's base priority; the QoS call is made only if that failed.
        mach_port_t self = mach_thread_self();
        policy_rr_base_data_t base;
        base.base_priority = prio;
        fixed = thread_policy(self, POLICY_RR, reinterpret_cast<policy_base_t>(&base), POLICY_RR_BASE_COUNT, FALSE) == KERN_SUCCESS;
        policy_rr_info_data_t info;
        mach_msg_type_number_t n = POLICY_RR_INFO_COUNT;
        const bool got = fixed && thread_info(self, THREAD_SCHED_RR_INFO, reinterpret_cast<thread_info_t>(&info), &n) == KERN_SUCCESS;
        fprintf(stderr, "HakiosMetal: %s asked for fixed priority %d: %s; its base priority is %d\n", what, prio,
                fixed ? "set" : "refused, it keeps its class", got ? int(info.base_priority) : -1);
        mach_port_deallocate(mach_task_self(), self);
    }
    if (!fixed && (q == nullptr || q[0] != '0')) pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
}
#else
static void setThreadPriority(const char*, bool = true) {}
#endif

// metal_async_submit's account, one for the process: a line every 5 s it was used
struct AsyncStats {
    std::mutex m;
    // (the window starts at the first event after a report, so an idle stretch is not averaged into the next line)
    int64_t since = 0, n = 0, handoffTotal = 0, handoffMax = 0, pickups = 0, pickupTotal = 0, pickupMax = 0, busyNs = 0, fenceWaits = 0;
    int submitterThreads = 0;
    static AsyncStats& get() { static AsyncStats s; return s; }
    static int64_t clock() {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    void submitters(int d) { std::lock_guard<std::mutex> g(m); submitterThreads += d; }
    void handoff(int64_t ns) {   // the push and the wake on the committing thread
        std::lock_guard<std::mutex> g(m);
        start();
        n++;
        handoffTotal += ns;
        handoffMax = std::max(handoffMax, ns);
    }
    void pickup(int64_t ns) {   // from the push to the submitter's turn: the FIFO and the wake
        std::lock_guard<std::mutex> g(m);
        start();
        pickups++;
        pickupTotal += ns;
        pickupMax = std::max(pickupMax, ns);
    }
    void busy(int64_t ns) {
        std::lock_guard<std::mutex> g(m);
        start();
        busyNs += ns;
        report(false);
    }
    void wait() {
        std::lock_guard<std::mutex> g(m);
        start();
        fenceWaits++;
    }
    void start() { if (since == 0) since = clock(); }   // (under m)
    void report(bool force) {   // (under m)
        const int64_t now = clock();
        if (now - since < 5000000000ll && !force) return;
        if (n != 0) {
            // (busy: the submitters' time in the driver call and what follows, of the window, a thread's average: 100 % is every submitter
            // of the process busy all the time. The waits are those the plug-in and the core made for a stage not yet reached.)
            fprintf(stderr, "HakiosMetal: async submit: %lld submissions, handoff (push+wake, committing thread) avg/max %.1f/%.1f us, pickup (to the submitter's turn) avg/max %.1f/%.1f us, submitter busy %.1f %% of %d thread(s), waits for a fence %lld\n",
                    (long long)n, double(handoffTotal) / double(n) / 1e3, double(handoffMax) / 1e3,
                    pickups != 0 ? double(pickupTotal) / double(pickups) / 1e3 : 0.0, double(pickupMax) / 1e3,
                    100.0 * double(busyNs) / double(std::max<int64_t>(now - since, 1)) / double(std::max(submitterThreads, 1)),
                    std::max(submitterThreads, 1), (long long)fenceWaits);
        }
        since = 0;
        n = handoffTotal = handoffMax = pickups = pickupTotal = pickupMax = busyNs = fenceWaits = 0;
    }
};

void noteAsyncFenceWait() { AsyncStats::get().wait(); }

// the fence-to-handlers-done account of the fps line: all the buffers of the process since the last report
static std::atomic<uint64_t> gHandlerN{0}, gHandlerTotalNs{0}, gHandlerMaxNs{0};

void noteHandlerLatency(int64_t ns) {
    if (ns < 0) ns = 0;
    gHandlerN++;
    gHandlerTotalNs += uint64_t(ns);
    uint64_t m = gHandlerMaxNs.load();
    while (uint64_t(ns) > m && !gHandlerMaxNs.compare_exchange_weak(m, uint64_t(ns))) {}
}

void takeHandlerStats(uint64_t* n, uint64_t* totalNs, uint64_t* maxNs) {
    *n = gHandlerN.exchange(0);
    *totalNs = gHandlerTotalNs.exchange(0);
    *maxNs = gHandlerMaxNs.exchange(0);
}

// HAKIOS_METAL_HANDLER_THREAD=1/0; unset: on when the waiter has a fixed priority (metal_wprio), off otherwise
static bool handlerThreadWanted() {
    const char* e = getenv("HAKIOS_METAL_HANDLER_THREAD");
    if (e != nullptr && e[0] != 0) return e[0] != '0';
    const char* wp = getenv("HAKIOS_METAL_WAITER_PRIO");
    return wp != nullptr && wp[0] != 0 && atoi(wp) > 0;
}

static void logHandlerThreadOnce() {
    static std::atomic<bool> said{false};
    if (said.exchange(true)) return;
    const char* wp = getenv("HAKIOS_METAL_WAITER_PRIO");
    const int prio = wp != nullptr && wp[0] != 0 ? atoi(wp) : 0;
    const char* q = getenv("HAKIOS_METAL_WAITER_QOS");
    const char* qos = q != nullptr && q[0] == '0' ? "unchanged" : "USER_INTERACTIVE (the class, never the fixed priority)";
    char waiter[96];
    if (prio > 0) snprintf(waiter, sizeof(waiter), "fixed priority %d", prio);
    else snprintf(waiter, sizeof(waiter), "QoS %s", q != nullptr && q[0] == '0' ? "unchanged" : "USER_INTERACTIVE");
    fprintf(stderr, "HakiosMetal: handler thread: on (waiter at %s, handlers at QoS %s)\n", waiter, qos);
}

void CommandQueue::handlerLoop(std::shared_ptr<HandlerState> hs) {
    setThreadPriority("the completion handler thread", false);
    std::unique_lock<std::mutex> g(hs->m);
    for (;;) {
        hs->cv.wait(g, [&] { return hs->quit || !hs->q.empty(); });
        if (hs->q.empty()) return;   // quitting, and nothing left to run: the queue's destructor, after the waiter's end
        HandlerItem it = std::move(hs->q.front());
        hs->q.pop_front();
        g.unlock();
        it.cb->runHandlers();
        // The buffer let go of first, then the queue: it may be the last reference, and the queue's destructor then runs on this
        // thread, which it cannot join (it detaches it). HS is ours, so nothing of the queue is read after this.
        it.cb.reset();
        it.self.reset();
        g.lock();
    }
}

static bool overlapAsyncWanted() {
    const char* e = getenv("HAKIOS_METAL_OVERLAP_ASYNC");
    if (e != nullptr && e[0] != 0) return e[0] != '0';
    return boot_arg_number("metal_overlap_async", 1) != 0;
}

// --- CommandQueue -----------------------------------------------------------------------------------------------

std::shared_ptr<CommandQueue> CommandQueue::make(Gpu& gpu, std::string* why) {
    uint32_t id = 0;
    int e = gpu.newQueue(0, &id);
    if (e != 0) {
        *why = std::string("the driver gave no submission queue: ") + strerror(e);
        return nullptr;
    }
    std::shared_ptr<CommandQueue> q(new CommandQueue(gpu, id));
    {
        const char* in = getenv("HAKIOS_METAL_INFLIGHT");
        q->inflightLimit_ = in != nullptr && in[0] != 0 ? unsigned(strtoul(in, nullptr, 0)) : 0;
    }
    {
        const char* sp = getenv("HAKIOS_METAL_SPLIT_DRAWS");
        q->splitDraws_ = sp != nullptr && sp[0] != 0 ? unsigned(strtoul(sp, nullptr, 0)) : 0;
    }
    {
        const char* as = getenv("HAKIOS_METAL_ASYNC_SUBMIT");   // (the plug-in's boot-arg metal_async_submit=1)
        q->asyncSubmit_ = as != nullptr && as[0] != 0 && as[0] != '0';
    }
    if (overlapAsyncWanted() && windowServerProcess()) {
        q->overlapAsync_ = true;
        static std::atomic<bool> said{false};
        if (!said.exchange(true)) {
            fprintf(stderr, "HakiosMetal: overlap async: on (early slices on dedicated thread)\n");
        }
    }
    if (handlerThreadWanted()) {
        logHandlerThreadOnce();
        q->hs_ = std::make_shared<HandlerState>();
        q->handlerThread_ = std::thread([hs = q->hs_] { CommandQueue::handlerLoop(hs); });
    }
    q->thread_ = std::thread([p = q.get(), orphaned = q->orphaned_] { p->waiter(orphaned); });
    const char* pre = getenv("HAKIOS_METAL_PREFILL");
    // (on only when asked for -- the plug-in asks, unless boot-arg metal_pool_prefill=0: the host tests compare draws by the
    // addresses of their memory, which a thread making slabs of its own would change from run to run)
    if (pre != nullptr && pre[0] != '0' && pre[0] != 0) {
        const char* mb = getenv("HAKIOS_METAL_PREFILL_MB");
        const long want = mb != nullptr && mb[0] != 0 ? strtol(mb, nullptr, 0) : 24;
        q->warm_ = std::thread([p = q.get()] { p->warmer(); });
        q->wantSlabs(unsigned(want <= 0 ? 0 : want * 4));   // (256 KB slabs: 4 to the MB)
    }
    return q;
}

void CommandQueue::wantSlabs(unsigned n) {
    if (!warm_.joinable() || n == 0) return;
    {
        std::lock_guard<std::mutex> g(warmLock_);
        warmWant_ += n;
    }
    warmCv_.notify_one();
}

void CommandQueue::requestPrewarm() {
    if (!warm_.joinable() || prewarmAsked_.load(std::memory_order_relaxed) || prewarmAsked_.exchange(true)) return;
    const char* pw = getenv("HAKIOS_METAL_PREWARM_MB");
    const long mbw = pw != nullptr && pw[0] != 0 && windowServerProcess() ? strtol(pw, nullptr, 0) : 0;
    static std::atomic<int> asked{0};
    if (mbw <= 0 || asked++ >= 2) return;
    {
        std::lock_guard<std::mutex> g(warmLock_);
        prewarmBytes_ = uint64_t(mbw) * (1u << 20) / 4;
    }
    warmCv_.notify_one();   // (also when HAKIOS_METAL_PREFILL_MB=0 asked for no slabs: wantSlabs does not wake it then)
}

void CommandQueue::warmer() {
    for (;;) {
        unsigned n;
        uint64_t ahead;
        {
            std::unique_lock<std::mutex> g(warmLock_);
            auto ready = [this] { return warmQuit_ || warmWant_ != 0 || prewarmBytes_ != 0 || releaseAsked_.load(); };
            if (warmedAny_) {
                // (holding buffers made ahead: wakes every few seconds to give them back when memory runs short, and at once when
                // giveBuffer saw it run short)
                warmCv_.wait_for(g, std::chrono::seconds(5), ready);
            } else {
                warmCv_.wait(g, ready);
            }
            if (warmQuit_) return;
            if (releaseAsked_.exchange(false) || (warmWant_ == 0 && prewarmBytes_ == 0)) {
                g.unlock();
                releaseWarmedIfLow();
                continue;
            }
            n = warmWant_;
            warmWant_ = 0;
            ahead = n == 0 ? prewarmBytes_ : 0;   // (the prefill first: this goes round again for the rest)
            if (ahead != 0) prewarmBytes_ = 0;
        }
        for (unsigned i = 0; i < n; i++) {
            {
                std::lock_guard<std::mutex> g(warmLock_);
                if (warmQuit_) return;
            }
            {
                std::lock_guard<std::mutex> g(poolLock_);
                if (freeBytes_ + kSlabBytes > (32ull << 20) * 4) break;   // (the pool's own cap is giveBuffer's)
            }
            int error = 0;
            std::unique_ptr<Bo> bo = gpu_.newBo(kSlabBytes, kBoWriteCombined, &error);
            if (bo == nullptr) break;
            std::memset(bo->cpu(), 0, kSlabBytes);   // (the first touch, here: a page fault each 4 KB, off the frame)
            std::shared_ptr<Buffer> b = addressed(new Buffer(std::move(bo), kSlabBytes));
            std::lock_guard<std::mutex> g(poolLock_);
            freeBuffers_[kSlabBytes].push_back(std::move(b));
            freeBytes_ += kSlabBytes;
            gPoolKept += int64_t(kSlabBytes);
            gPrefilled++;
        }
        if (ahead != 0) prewarm(ahead);
    }
}

// metal_prewarm: AHEAD bytes of buffers the pool is likely to be asked for in a frame, made at low priority and parked at the
// front of their size's list (the ones given back by use are taken first): 256 KB slabs for three quarters, the rest bigger
// buffers (1 MB, 512 KB, 2 MB: a GMEM pass's bodies and the binning streams). The pool's cap and memory pressure still rule.
void CommandQueue::prewarm(uint64_t ahead) {
    // (on a thread of its own, joined here, at background QoS: the warmer goes on refilling the pool afterwards at its own class, which is never touched)
    std::thread worker([this, ahead] {
#if defined(__APPLE__)
        pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND, 0);
#endif
        prewarmWork(ahead);
    });
    worker.join();
}

void CommandQueue::prewarmWork(uint64_t ahead) {
    const auto t0 = std::chrono::steady_clock::now();
    struct Step { uint64_t size; uint64_t bytes; };
    const uint64_t slabs = ahead / 4 * 3;
    const Step steps[] = {{kSlabBytes, slabs}, {1u << 20, std::min<uint64_t>(4u << 20, (ahead - slabs) * 1 / 2)},
                          {512u << 10, std::min<uint64_t>(2u << 20, (ahead - slabs) / 4)}, {2u << 20, (ahead - slabs) / 4}};
    uint64_t total = 0;
    unsigned made = 0;
    for (const Step& st : steps) {
        for (uint64_t done = 0; done + st.size <= st.bytes; done += st.size) {
            {
                std::lock_guard<std::mutex> g(warmLock_);
                if (warmQuit_) return;
            }
            if (memoryLow()) goto finished;
            {
                std::lock_guard<std::mutex> g(poolLock_);
                if (freeBytes_ + st.size > poolCapBytes()) goto finished;
            }
            int error = 0;
            std::unique_ptr<Bo> bo = gpu_.newBo(st.size, kBoWriteCombined, &error);
            if (bo == nullptr) goto finished;
            std::memset(bo->cpu(), 0, st.size);
            std::shared_ptr<Buffer> b = addressed(new Buffer(std::move(bo), st.size));
            bool kept = false;
            {
                std::lock_guard<std::mutex> g(poolLock_);
                if (freeBytes_ + st.size <= poolCapBytes()) {   // (checked again: the pool may have filled meanwhile, and this is not to cost what is in it)
                    auto& v = freeBuffers_[st.size];
                    v.insert(v.begin(), std::move(b));
                    warmed_[st.size]++;
                    warmedAny_ = true;
                    freeBytes_ += st.size;
                    gPoolKept += int64_t(st.size);
                    kept = true;
                }
            }
            if (!kept) goto finished;   // (b, still held, is freed as this leaves, after the unlock)
            total += st.size;
            made++;
        }
    }
finished:
    const long ms = long(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
    prewarmLog("prewarm: queue pool: %llu MB in %u buffers in %ld ms", (unsigned long long)(total >> 20), made, ms);
}

namespace {
// The GPU's reset count, asked of the kernel (one Mach call: kGetParam) at every commit and again at every completion, to tell a submission
// the kernel gave up on after a reset ("given up, not run") from one that ran. Run 145024: ~80 command buffers per 2 s window, so 160
// calls a window on the committing thread and the waiter for a number that has not moved in the whole run. With boot-arg metal_fault_poll=1
// (default 0 since the review below: 0 asks at every commit and completion as before) the count is remembered per queue and asked again only when a reset could
// have happened:
//   - a wait for a fence of more than kSlowWaitNs (a reset follows a hang, and the kernel's hang check takes hundreds of milliseconds, so
//     the hung submission's own wait is always a long one, and the ones behind it complete after it, in order, on the same waiter);
//   - for kSlowHold after such a wait (the buffers that were behind it, and the ones committed meanwhile);
//   - a wait that failed;
//   - at most every kHeartbeatNs otherwise, for a reset nobody's wait showed (another process's hang).
// A commit takes the count as last read, which can be older than the truth only by a reset that no wait has shown yet: the buffers
// committed in that gap and completed with a count read after the reset are "given up" (more than they were committed with), the
// conservative side.
struct FaultState {
    uint64_t seen = 0;
    bool known = false;
    int64_t readAt = 0, slowUntil = 0;
};
constexpr int64_t kSlowWaitNs = 20 * 1000 * 1000;
constexpr int64_t kSlowHoldNs = 2000ll * 1000 * 1000;
constexpr int64_t kHeartbeatNs = 250ll * 1000 * 1000;
std::mutex gFaultLock;
std::map<const CommandQueue*, FaultState> gFaults;
// Default 0 (review, 2026-12-12): the saving is ~160 Mach calls per 2 s window (well under 0.1 ms a buffer), and the lazy read
// has one window in which it is wrong -- a buffer committed after a reset that no wait has shown yet carries the old count and is
// then reported "given up" although it ran -- and the other way, a reset no long wait shows before the 250 ms heartbeat leaves a
// given-up buffer reported as run (stale pixels on screen). A wrong frame is worse than a slow one, so this waits for a device run
// that forces a GPU reset (a hang test) and shows both cases handled.
/* Boot-arg metal_fault_poll=1 (default 0: off): the GPU's reset count is asked of the kernel only after a long wait and now and then; 0 asks at every commit and completion, as before. */
bool faultPollLazy() {
    static const bool on = boot_arg_number("metal_fault_poll", 0) != 0;
    return on;
}
}  // namespace

static uint64_t readFaults(const CommandQueue* q, Gpu& gpu) {
    const uint64_t v = gpu.faults();
    const int64_t now = gpu.transport().nowNs();
    std::lock_guard<std::mutex> g(gFaultLock);
    FaultState& f = gFaults[q];
    f.seen = v;
    f.known = true;
    f.readAt = now;
    return v;
}

static uint64_t faultsAtCommit(const CommandQueue* q, Gpu& gpu) {
    if (!faultPollLazy()) return gpu.faults();
    {
        std::lock_guard<std::mutex> g(gFaultLock);
        auto it = gFaults.find(q);
        if (it != gFaults.end() && it->second.known) return it->second.seen;
    }
    return readFaults(q, gpu);
}

static bool faultCheckWanted(const CommandQueue* q, Gpu& gpu, int64_t waitedNs, int e) {
    if (!faultPollLazy() || e != 0) return true;
    const int64_t now = gpu.transport().nowNs();
    std::lock_guard<std::mutex> g(gFaultLock);
    FaultState& f = gFaults[q];
    if (waitedNs > kSlowWaitNs) f.slowUntil = now + kSlowHoldNs;
    return !f.known || waitedNs > kSlowWaitNs || now < f.slowUntil || now - f.readAt > kHeartbeatNs;
}

CommandQueue::~CommandQueue() {
    {
        std::lock_guard<std::mutex> g(gFaultLock);
        gFaults.erase(this);
    }
    {
        std::lock_guard<std::mutex> g(warmLock_);
        warmQuit_ = true;
    }
    warmCv_.notify_all();
    if (warm_.joinable()) warm_.join();
    {
        std::lock_guard<std::mutex> g(lock_);
        quit_ = true;
    }
    changed_.notify_all();
    submitCv_.notify_all();
    earlyCv_.notify_all();
    if (earlyThread_.get_id() == std::this_thread::get_id()) {
        *orphanedEarly_ = true;
        earlyThread_.detach();
    } else if (earlyThread_.joinable()) {
        earlyThread_.join();
    }
    if (submitThread_.get_id() == std::this_thread::get_id()) {
        // (the same on the submitter's thread: nothing is pending, each buffer pending holds the queue)
        *orphanedSubmit_ = true;
        submitThread_.detach();
    } else if (submitThread_.joinable()) {
        submitThread_.join();
    }
    if (thread_.get_id() == std::this_thread::get_id()) {
        // the last reference went on the waiter's own thread, after a completed handler let go of the caller's: the
        // thread cannot join itself (std::terminate). Nothing is in flight (each one in flight holds the queue), and the
        // waiter returns as soon as this does, touching nothing of the queue.
        *orphaned_ = true;
        thread_.detach();
    } else if (thread_.joinable()) {
        thread_.join();
    }
    if (hs_ != nullptr) {
        // (the waiter is over: nothing more is pushed. What is still queued runs first -- each such buffer holds the queue, so
        // this is only reached with the queue empty, but the thread would drain it all the same)
        {
            std::lock_guard<std::mutex> g(hs_->m);
            hs_->quit = true;
        }
        hs_->cv.notify_all();
        if (handlerThread_.get_id() == std::this_thread::get_id()) {
            // the last reference went inside a completion handler, on the handler thread: it cannot join itself; it returns
            // once the handler that is running does, reading only HS_ (which it holds)
            handlerThread_.detach();
        } else if (handlerThread_.joinable()) {
            handlerThread_.join();
        }
    }
    idle_.clear();
    gpu_.closeQueue(id_);
}

std::shared_ptr<CommandBuffer> CommandQueue::commandBuffer() {
    std::shared_ptr<CommandBuffer> cb(new CommandBuffer(shared_from_this()));
    if (spareUsesOn()) {
        SpareUses& u = spareUses();
        std::lock_guard<std::mutex> g(u.lock);
        if (!u.kept.empty()) {
            cb->uses_ = std::move(u.kept.back());
            u.kept.pop_back();
            cb->uses_.clear();
        }
    }
    std::lock_guard<std::mutex> g(lock_);
    if (!spareStreams_.empty()) {
        cb->stream_.adopt(std::move(spareStreams_.back()));
        spareStreams_.pop_back();
    }
    if (haveSpareNew_) {
        cb->newBody_.swap(spareNewBody_);
        cb->newSys_.swap(spareNewSys_);
        haveSpareNew_ = false;
    }
    return cb;
}

std::shared_ptr<Texture> CommandQueue::nullTexture(std::string* why) {
    std::lock_guard<std::mutex> g(lock_);
    if (null_ == nullptr) {
        TextureDesc d;
        d.format = PixelFormat::kRGBA8Unorm;
        std::shared_ptr<Texture> t = Texture::make(gpu_, d, why);
        // (written, not taken as the kernel's fresh zeros: the zero is the claim, so it is put there in so many words)
        const uint32_t zero = 0;
        if (t == nullptr || !t->replace(0, 0, 1, 1, &zero, 4, why)) return nullptr;
        null_ = std::move(t);
    }
    return null_;
}

namespace {
// the A635's SP cores and fibers an SP (freedreno_devices.py, the 7c+ Gen 3 entry: num_ccu 2, fibers_per_sp 128 * 2 * 16)
constexpr uint32_t kSpCores = 2;
constexpr uint32_t kFibersPerSp = 128 * 2 * 16;
}  // namespace

std::shared_ptr<Buffer> CommandQueue::privateMemory(uint32_t bytes, bool perWave, PrivateMemory* out, std::string* why) {
    std::lock_guard<std::mutex> g(lock_);
    const int l = perWave ? 1 : 0;
    if (privatePerFiber_[l] < bytes) {
        uint32_t perFiber = 512;
        while (perFiber < bytes) perFiber *= 2;
        const uint64_t perSp = (uint64_t(perFiber) * kFibersPerSp + 4095) & ~uint64_t(4095);
        std::shared_ptr<Buffer> b = newBuffer(gpu_, perSp * kSpCores, why);
        if (b == nullptr) return nullptr;
        private_[l].push_back(std::move(b));
        privatePerFiber_[l] = perFiber;
    }
    const uint32_t perFiber = privatePerFiber_[l];
    out->address = private_[l].back()->gpuAddress();
    out->perFiber = perFiber;
    out->perSp = uint32_t((uint64_t(perFiber) * kFibersPerSp + 4095) & ~uint64_t(4095));
    out->perWave = perWave;
    return private_[l].back();
}

size_t CommandQueue::idleCommandBuffers() {
    std::lock_guard<std::mutex> g(lock_);
    return idle_.size();
}

std::unique_ptr<Bo> CommandQueue::takeCommandBo(size_t bytes, int* error) {
    {
        std::lock_guard<std::mutex> g(lock_);
        for (auto it = idle_.begin(); it != idle_.end(); ++it) {
            if ((*it)->size() >= bytes) {
                std::unique_ptr<Bo> bo = std::move(*it);
                idle_.erase(it);
                return bo;
            }
        }
    }
    return gpu_.newBo(std::max(bytes, kCommandBo), kBoGpuReadOnly | kBoWriteCombined, error);
}

void CommandQueue::submit(std::shared_ptr<CommandBuffer> cb) {
    cb->committedAt_ = gpu_.transport().nowNs();
    cb->overlapDraws_ = 0;   // (the last pass is not given early: it goes with the commit)
    if (!cb->error_.empty()) {
        waitEarly(*cb);
        cb->finish(CommandBuffer::kError);   // a blit that was refused: nothing of it reaches the GPU (but early slices, waited for above)
        return;
    }
    cb->closePass();   // the last pass's tail
    // every command buffer ends with the GPU idle: what Metal's completion promises, that the work is done
    cb->stream_.waitMemWrites();
    cb->stream_.waitForIdle();
    if (!cb->error_.empty()) {   // (the last pass's tail failed)
        waitEarly(*cb);
        cb->finish(CommandBuffer::kError);
        return;
    }
    const std::vector<uint32_t>& w = cb->stream_.words();
    const uint32_t from = cb->sentWords_;   // (metal_overlap: the words before were given by early slices)
    // the stream as runs the GPU's IB_SIZE can count, cut between packets: one IB1 a run, run in order (a stream of
    // more than 2^20 words -- some thousands of draws in one command buffer -- was handed over as one, and the command
    // processor ran its size modulo 2^20)
    // Slices (HAKIOS_METAL_SPLIT_DRAWS, for a program that is not the window server): where the passes closed, a cut every N draws, each slice
    // its own submission. The kernel lets such a program's submission into the ring only when the ring is nearly empty (gpu_prio), so the
    // window server's next frame goes in between the slices and not behind the whole buffer. Fences complete in order: the last one is the buffer's.
    std::vector<std::pair<uint32_t, uint32_t>> cuts;   // [from, to) in words
    if (cb->queue_.splitDraws_ != 0) {
        uint32_t from = 0, drawsThen = 0;
        for (const CommandBuffer::PassEnd& e : cb->passEnds_) {
            if (e.draws - drawsThen >= cb->queue_.splitDraws_ && e.words > from && e.words < w.size()) {
                cuts.emplace_back(from, e.words);
                from = e.words;
                drawsThen = e.draws;
            }
        }
        if (!cuts.empty()) cuts.emplace_back(from, uint32_t(w.size()));
    }
    std::vector<std::pair<uint32_t, uint32_t>> runs;
    if (cuts.empty()) {
        if (from == 0) {
            runs = pm4::ibRuns(w);
        } else {
            runs = pm4::ibRuns(std::vector<uint32_t>(w.begin() + from, w.end()));
        }
    }
    std::vector<std::vector<std::pair<uint32_t, uint32_t>>> sliceRuns;
    for (const auto& c : cuts) {
        std::vector<uint32_t> sub(w.begin() + c.first, w.begin() + c.second);
        auto r = pm4::ibRuns(sub);
        for (auto& x : r) x.first += c.first;   // (words into the whole stream)
        for (auto& x : r) x.first *= 4;
        sliceRuns.push_back(std::move(r));
    }
    if (runs.size() > Gpu::kMaxSubmitCmds) {
        cb->error_ = "a command stream of " + std::to_string(w.size()) + " words: more than the " + std::to_string(Gpu::kMaxSubmitCmds) +
                     " indirect buffers of " + std::to_string(pm4::kMaxIbWords) + " words one submission takes";
        waitEarly(*cb);
        cb->finish(CommandBuffer::kError);
        return;
    }
    for (auto& r : runs) r.first *= 4;   // (in bytes into the command buffer's memory)
    for (const auto& sr : sliceRuns) {
        if (sr.size() > Gpu::kMaxSubmitCmds) { sliceRuns.clear(); runs = pm4::ibRuns(from == 0 ? w : std::vector<uint32_t>(w.begin() + from, w.end())); for (auto& r : runs) r.first *= 4; break; }   // (too many in a slice: one submission as before)
    }
    int error = 0;
    cb->commands_ = takeCommandBo(4 * (w.size() - from), &error);
    if (cb->commands_ == nullptr) {
        cb->error_ = std::string("no memory for the command stream: ") + strerror(error);
        waitEarly(*cb);
        cb->finish(CommandBuffer::kError);
        return;
    }
    // the stream is written in order, as write-combined memory wants it, and read back by nobody
    memcpy(cb->commands_->cpu(), w.data() + from, 4 * (w.size() - from));
    std::unique_lock<std::mutex> g(lock_);  // the fences of one queue are handed out in commit order
    drainEarly(g);
    if (!cb->earlyError_.empty()) {
        cb->error_ = cb->earlyError_;
        idle_.push_back(std::move(cb->commands_));
        g.unlock();
        waitEarly(*cb);
        cb->finish(CommandBuffer::kError);
        return;
    }
    const bool async = asyncSubmit_;
    const bool onOwnThreads = thread_.get_id() == std::this_thread::get_id() || submitThread_.get_id() == std::this_thread::get_id() ||
                              handlerThread_.get_id() == std::this_thread::get_id();
    if (inflightLimit_ != 0 && !onOwnThreads) {   // (not on the waiter's, the handler thread's or the submitter's own thread: a handler's commit)
        // (back-pressure: the waiter notifies as each buffer completes. A buffer waited for 2 s is given anyway.)
        changed_.wait_for(g, std::chrono::seconds(2), [this] { return quit_ || inFlight_.size() + pendingSubmits_ < inflightLimit_; });
    }
    if (!async && pendingSubmits_ != 0 && !onOwnThreads) {
        // (metal_async_submit switched off with submissions still pending: they go first, the order of the commits kept)
        changed_.wait(g, [this] { return quit_ || pendingSubmits_ == 0; });
    }
    // (its words are in the GPU's buffer now: the memory goes to the next command buffer, a few kept at most)
    if (spareStreams_.size() < kSpareStreams) spareStreams_.push_back(cb->stream_.release());
    if (cb->sparePass_ != nullptr && sparePasses_.size() < kSparePasses) sparePasses_.push_back(std::move(cb->sparePass_));
    if (!haveSpareNew_) {
        cb->newBody_.reset();
        cb->newSys_.reset();
        cb->newBody_.swap(spareNewBody_);
        cb->newSys_.swap(spareNewSys_);
        haveSpareNew_ = true;
    }
    commitSeq_++;
    cb->status_ = CommandBuffer::kCommitted;
    if (async) {   // (also from a handler on the submitter's own thread: pushed behind what is pending, the order kept)
        // metal_async_submit: the driver call is made by the queue's submitter thread, in commit order (one FIFO a queue), and this thread is
        // done. Everything that needs the fence waits for the submission: the waiter takes a buffer only once it is in inFlight_, and the
        // scheduled stage (waitUntilScheduled, the scheduled handlers) is marked after the call (markScheduled).
        if (!submitThread_.joinable()) {
            submitThread_ = std::thread([p = this, orphaned = orphanedSubmit_] { p->submitter(orphaned); });
        }
        const int64_t t0 = gpu_.transport().nowNs();
        pendingSubmits_++;
        pending_.push_back(Pending{std::move(cb), std::move(runs), std::move(sliceRuns), t0});
        submitCv_.notify_one();
        // (the handoff: the push and the wake, not the encoding, the copy or the back-pressure wait above; the wait for the submitter is "pickup")
        AsyncStats::get().handoff(gpu_.transport().nowNs() - t0);
        return;
    }
    issue(std::move(cb), g, runs, sliceRuns, false);
}

void CommandQueue::issue(std::shared_ptr<CommandBuffer> cb, std::unique_lock<std::mutex>& g, const std::vector<std::pair<uint32_t, uint32_t>>& runs,
                         const std::vector<std::vector<std::pair<uint32_t, uint32_t>>>& sliceRuns, bool async) {
    cb->faultsAtCommit_ = faultsAtCommit(this, gpu_);
    cb->submitCallAt_ = gpu_.transport().nowNs();
    int e = 0;
    // (async: the queue's lock is not held across the driver call, which is what the committing threads' other calls into the queue
    // would wait for; the order of the calls is the submitter's own, and submitEarly keeps out while anything is pending)
    if (async) g.unlock();
    if (sliceRuns.empty()) {
        e = gpu_.submit(id_, *cb->commands_, runs, cb->uses_, &cb->fence_);
    } else {
        // (the slices one after another, the queue's lock held: their fences are consecutive. A slice refused after others went in: those are
        // waited for before the memory goes anywhere.)
        for (size_t i = 0; i < sliceRuns.size() && e == 0; i++) {
            e = gpu_.submit(id_, *cb->commands_, sliceRuns[i], cb->uses_, &cb->fence_);
            if (e != 0 && i != 0) gpu_.wait(id_, cb->fence_, kPatienceNs);
        }
    }
    cb->submitReturnAt_ = gpu_.transport().nowNs();
    if (async) g.lock();
    if (e != 0) {
        cb->error_ = std::string("the driver refused the submission: ") + strerror(e);
        idle_.push_back(std::move(cb->commands_));
        if (async) { pendingSubmits_--; changed_.notify_all(); }
        g.unlock();                         // (the handlers may commit more: not under the queue's lock)
        waitEarly(*cb);
        cb->finish(CommandBuffer::kError);  // (marks the scheduled stage first)
        return;
    }
    cb->status_ = CommandBuffer::kScheduled;
    if (async) {
        // The scheduled stage is marked BEFORE the buffer is in inFlight_, where the waiter can find it: the scheduled handler has returned by
        // the time any completion handler can run (the order the header promises). Only this thread takes buffers off pending_, and commits
        // pushed meanwhile queue behind, so the order in inFlight_ is that of the fences. pendingSubmits_ still counts this buffer, so
        // submitEarly and a synchronous commit keep out.
        const std::shared_ptr<CommandBuffer> keep = cb;
        g.unlock();
        keep->markScheduled();
        g.lock();
        inFlight_.push_back(std::move(cb));
        pendingSubmits_--;
        changed_.notify_all();
        g.unlock();
        return;
    }
    const std::shared_ptr<CommandBuffer> keep = cb;   // (the waiter may finish and drop the buffer before the mark below)
    inFlight_.push_back(std::move(cb));
    changed_.notify_all();
    g.unlock();
    keep->markScheduled();   // (a sync queue: held across the call, so the order of inFlight_ is the fences'; finish() waits for a handler running here)
}

void CommandQueue::submitter(const std::shared_ptr<bool>& orphaned) {
    setThreadPriority("the submitter");
    AsyncStats::get().submitters(1);
    std::unique_lock<std::mutex> g(lock_);
    for (;;) {
        submitCv_.wait(g, [this] { return quit_ || !pending_.empty(); });
        if (pending_.empty()) { AsyncStats::get().submitters(-1); return; }   // quitting, nothing left to give
        Pending p = std::move(pending_.front());
        pending_.pop_front();
        std::shared_ptr<CommandQueue> self = p.cb->owner_;   // (as the waiter: the queue is held to the end of this turn)
        const int64_t began = gpu_.transport().nowNs();
        AsyncStats::get().pickup(began - p.pushedAt);
        issue(std::move(p.cb), g, p.runs, p.sliceRuns, true);   // (returns with the lock released)
        AsyncStats::get().busy(gpu_.transport().nowNs() - began);
        p = Pending{};
        // (the last reference may go here, and the queue's destructor then runs on this thread and says so through ORPHANED)
        self.reset();
        if (*orphaned) { AsyncStats::get().submitters(-1); return; }
        g.lock();
    }
}

void CommandQueue::waiter(const std::shared_ptr<bool>& orphaned) {
    setThreadPriority("the completion waiter");
    std::unique_lock<std::mutex> g(lock_);
    for (;;) {
        changed_.wait(g, [this] { return quit_ || !inFlight_.empty(); });
        if (inFlight_.empty()) {
            return;  // quitting, and nothing left in flight
        }
        std::shared_ptr<CommandBuffer> cb = inFlight_.front();
        // (the queue held while this one is finished and put away: its handlers may let go of every other reference)
        std::shared_ptr<CommandQueue> self = cb->owner_;
        g.unlock();
        const int64_t waitFrom = gpu_.transport().nowNs();
        int e = gpu_.wait(id_, cb->fence_, kPatienceNs);
        cb->completedAt_ = gpu_.transport().nowNs();
        const int64_t waitedNs = cb->completedAt_ - waitFrom;
        cb->prevFinishFrom_ = finishFrom_;
        cb->prevFinishTo_ = finishTo_;
        static const int64_t slowNs = getenv("HAKIOS_METAL_SPIKE") != nullptr ? 16600000 : 50000000;   // (boot-arg metal_spike=1)
        if (cb->completedAt_ - cb->committedAt_ > slowNs && e == 0) {
            // (a slow one: the kernel's account of where the time went, asked for here, off the handlers' path)
            cb->haveKernelTimes_ = gpu_.fenceTimes(cb->fence_, &cb->kernelTimes_) == 0;
        }
        // A fence that passed is not yet a submission that ran. When the kernel resets a hung GPU (gpu_recover=1) it
        // gives up everything the GPU had been given, the hung submission and those behind it in the ring, by setting
        // the fence word to the last submission's number -- so their waits end as if they had run (hakios_gpu_recover:
        // "submissions up to N are given up as done"). FAULTS counts the resets; one more since the commit says so.
        uint64_t faults = cb->faultsAtCommit_;
        if (faultCheckWanted(this, gpu_, waitedNs, e)) faults = readFaults(this, gpu_);
        bool givenUp = faults > cb->faultsAtCommit_;
        if (e == 0 && givenUp) {
            cb->error_ = "given up by a reset of the GPU (it hung on this submission or on one before it): not run";
            e = EIO;
        } else if (e == ETIMEDOUT) {
            cb->error_ = givenUp ? "the GPU did not finish it in 5 s: it hung, and the kernel has reset it (reset " +
                                       std::to_string(faults) + " of this run)"
                                 : "the GPU did not finish it in 5 s and is not answering; without gpu_recover=1 the "
                                   "kernel waits for nothing again in this run";
        } else if (e != 0) {
            cb->error_ = std::string("waiting for it failed: ") + strerror(e);
        }
        // a timeout with no reset means the GPU is still able to be running this submission: its command BO, slabs and
        // stamp buffers must not be reused or freed under it
        const bool poisoned = (e == ETIMEDOUT && !givenUp);
        if (poisoned) {
            // held for the queue's life; its commands_ and buffers are never touched again. Put there before its
            // handlers run and its waiters wake, so that what they ask of the queue then says so (quarantinedCount
            // read after waitUntilCompleted found it not there yet, now and then)
            g.lock();
            quarantined_.push_back(cb);
            g.unlock();
        }
        finishFrom_ = gpu_.transport().nowNs();
        const bool split = hs_ != nullptr;
        if (split) cb->completeGpu(e == 0 ? CommandBuffer::kCompleted : CommandBuffer::kError, !poisoned);   // (the handlers: the handler thread's)
        else cb->finish(e == 0 ? CommandBuffer::kCompleted : CommandBuffer::kError, !poisoned);
        finishTo_ = gpu_.transport().nowNs();
        g.lock();
        inFlight_.pop_front();
        changed_.notify_all();
        if (poisoned) {
            cb->owner_.reset();           // (self holds the queue to the end of this turn)
        } else if (cb->commands_ != nullptr) {
            idle_.push_back(std::move(cb->commands_));
        }
        if (!poisoned) {
            for (auto& bo : cb->earlyBos_) idle_.push_back(std::move(bo));   // (metal_overlap's slices: the GPU is done with them)
            cb->earlyBos_.clear();
        }
        g.unlock();
        if (split) {
            // to the handler thread, in the order of the fences (this is the only pusher), each holding its buffer and the queue; the
            // waiter touches nothing of the buffer from here
            {
                std::lock_guard<std::mutex> hg(hs_->m);
                hs_->q.push_back(HandlerItem{cb, self});
            }
            hs_->cv.notify_one();
        }
        // The buffer let go of first (its stamps go back to the queue's pool, which SELF keeps), then the queue: SELF
        // may be the last reference, and the queue's destructor then runs here, on this thread, and says so through
        // ORPHANED -- after which nothing of the queue may be touched.
        cb.reset();
        self.reset();
        if (*orphaned) return;
        g.lock();
    }
}

bool CommandBuffer::pathHops(double out[13]) const {
    auto ms = [](int64_t a, int64_t b) { return a != 0 && b != 0 ? double(b - a) / 1e6 : -1.0; };
    const HakiosFenceTimes& k = kernelTimes_;
    auto kms = [](uint64_t a, uint64_t b) { return a != 0 && b != 0 && b >= a ? double(b - a) / 1e6 : -1.0; };
    out[0] = ms(commitCalledAt_, committedAt_);
    out[1] = ms(committedAt_, submitCallAt_);
    out[2] = ms(submitCallAt_, submitReturnAt_);
    out[3] = haveKernelTimes_ ? kms(k.enterNs, k.lockedNs) : -1.0;
    out[4] = haveKernelTimes_ ? kms(k.lockedNs, k.ringNs) : -1.0;
    out[5] = haveKernelTimes_ ? kms(k.ringNs, k.startNs) : -1.0;
    out[6] = haveKernelTimes_ ? kms(k.startNs, k.endNs) : -1.0;
    out[7] = haveKernelTimes_ ? kms(k.endNs, k.irqNs) : -1.0;
    // (the kernel's clock and this one are the same while the machine has not slept)
    out[8] = haveKernelTimes_ && k.irqNs != 0 ? ms(int64_t(k.irqNs), completedAt_) : -1.0;
    out[9] = ms(completedAt_, handlersAt_);
    // how much of the interrupt-to-waiter time the waiter spent in the buffer before this one's finish()
    if (haveKernelTimes_ && k.irqNs != 0 && prevFinishTo_ != 0) {
        const int64_t from = std::max<int64_t>(int64_t(k.irqNs), prevFinishFrom_), to = std::min<int64_t>(completedAt_, prevFinishTo_);
        out[12] = to > from ? double(to - from) / 1e6 : 0.0;
    } else {
        out[12] = -1.0;
    }
    out[10] = haveKernelTimes_ ? double(k.ahead) : -1.0;
    out[11] = haveKernelTimes_ ? double(k.aheadOther) : -1.0;
    return haveKernelTimes_;
}

bool CommandBuffer::queueBinningOk() const { return queue_.binningOk(); }

int64_t CommandBuffer::nowNs() const { return queue_.gpuClockNs(); }

}  // namespace hakios::metal

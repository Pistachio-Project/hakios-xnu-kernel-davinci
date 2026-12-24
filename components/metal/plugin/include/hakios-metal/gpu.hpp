// The GPU as the kernel's driver (HakiosGPU, drivers/gpu/hakios.gpu.cpp in hakios) offers it: Linux's msm DRM requests
// (include/uapi/drm/msm_drm.h), each one a call of the driver's IOKit user client whose selector is the request's
// number and whose structure goes in and comes back as it is. freedreno reaches the same driver the same way, through
// hakios's stand-in for libdrm (tools/mesa/hakios-drm); this is the Metal driver's own way there, without Mesa.
//
// What it does: buffers (GEM objects) with their GPU address and a CPU mapping, submissions of command streams, and
// waits on the fences the driver hands back. The Transport under it is the only part that knows IOKit, so that the
// rest is tested on any machine against a fake GPU (fake_gpu.hpp).
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <set>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace hakios::metal {

// --- the requests, as the kernel's driver numbers and lays them out ---------------------------------------------------

enum Request : uint32_t {
    kGemClose = 0x09,
    kGetParam = 0x40,
    kGemNew = 0x42,
    kGemInfo = 0x43,
    kGemCpuPrep = 0x44,
    kGemCpuFini = 0x45,
    kGemSubmit = 0x46,
    kWaitFence = 0x47,
    kHakiosFenceTimes = 0x7a,   // hakios's own: the path of a submission (when it came in, the ring, the core's start and end, the interrupt)
    kSubmitQueueNew = 0x4a,
    kSubmitQueueClose = 0x4b,
    kHakiosSurface = 0x7e,   // hakios's own (hakios.gpu.cpp surfaceBuffer): an IOSurface's memory as a buffer, by the surface's ID
};

// kHakiosFenceTimes: the kernel's clock (mach_absolute_time, ns); 0: not known
struct HakiosFenceTimes { uint32_t fence, pad; uint64_t enterNs, lockedNs, ringNs, startNs, endNs, irqNs; uint32_t ahead, aheadOther, pid, pad2; };
struct MsmTimespec { int64_t seconds, nanoseconds; };
struct MsmParam { uint32_t pipe, param; uint64_t value; uint32_t len, pad; };
struct MsmGemNew { uint64_t size; uint32_t flags, handle; };
struct MsmGemInfo { uint32_t handle, info; uint64_t value; uint32_t len, pad; };
struct MsmGemCpuPrep { uint32_t handle, op; MsmTimespec timeout; };
struct MsmGemCpuFini { uint32_t handle; };
struct MsmSubmitCmd { uint32_t type, submit_idx, submit_offset, size, pad, nr_relocs; uint64_t relocs; };
struct MsmSubmitBo { uint32_t flags, handle; uint64_t presumed; };
struct MsmGemSubmit {
    uint32_t flags, fence, nr_bos, nr_cmds;
    uint64_t bos, cmds;
    int32_t fence_fd;
    uint32_t queueid;
    uint64_t in_syncobjs, out_syncobjs;
    uint32_t nr_in_syncobjs, nr_out_syncobjs, syncobj_stride, pad;
};
struct MsmWaitFence { uint32_t fence, flags; MsmTimespec timeout; uint32_t queueid; };
struct MsmSubmitQueue { uint32_t flags, prio, id; };
struct DrmGemClose { uint32_t handle, pad; };
// struct hakios_surface (hakios.gpu.cpp): SURFACE the IOSurface's ID in; HANDLE kHakiosDescribe for a description alone,
// else back the buffer (the same handle again while this client holds the surface's buffer); SIZE the buffer's bytes
// (whole pages), OFFSET where the pixels start in it, ROW_BYTES, and the surface's WIDTH, HEIGHT, PIXEL_FORMAT (a
// FourCC, 'BGRA' and so on) and PLANES. COMPRESSED (1 for the screen's own UBWC surface, fb_ubwc): its flag plane lies
// FLAG_OFFSET bytes past the pixels' start and is FLAG_PITCH bytes a row; both 0 for a plain one. The first 40 bytes are
// the struct before these three: a kernel without them refuses the whole, and Gpu::surfaceBo asks again with 40
struct HakiosSurface { uint32_t surface, handle; uint64_t size; uint32_t offset, rowBytes, width, height, pixelFormat, planes;
                       uint32_t compressed, flagOffset, flagPitch; };
constexpr uint32_t kHakiosDescribe = 0xffffffffu;
constexpr size_t kHakiosSurfaceBefore = 40;   // offsetof(HakiosSurface, compressed): the request of a kernel before fb_ubwc

static_assert(sizeof(MsmParam) == 24 && sizeof(MsmGemNew) == 16 && sizeof(MsmGemInfo) == 24, "msm_drm.h layout");
static_assert(sizeof(MsmSubmitCmd) == 32 && sizeof(MsmSubmitBo) == 16 && sizeof(MsmGemSubmit) == 72, "msm_drm.h layout");
static_assert(sizeof(MsmWaitFence) == 32, "msm_drm.h layout");
static_assert(offsetof(HakiosSurface, compressed) == kHakiosSurfaceBefore && sizeof(HakiosSurface) == 56, "hakios.gpu.cpp layout");

// what the kernel says of an IOSurface whose memory became a buffer (COMPRESSED, FLAG_OFFSET, FLAG_PITCH: HakiosSurface's)
struct SurfaceInfo {
    uint64_t size = 0;
    uint32_t offset = 0, rowBytes = 0, width = 0, height = 0, pixelFormat = 0, planes = 0;
    bool compressed = false;
    uint32_t flagOffset = 0, flagPitch = 0;
};

// GET_PARAM's numbers (msm_drm.h's MSM_PARAM_*), the ones the kernel answers. GPU_ID is 0 there: the chip id says
// what the GPU is, 0x06030500 (dt qcom,chipid, an A635-family part, "Adreno 7c+ Gen 3" to Mesa) with the phone's
// speed bin in the word above it. FAULTS counts the GPU's resets after hangs (boot-arg gpu_recover=1): a submission
// that completes after the count rose was given up by a reset, not run (command.cpp uses it that way).
enum : uint32_t {
    kPipe3D = 1,
    kParamGpuId = 1,
    kParamGmemSize = 2,
    kParamChipId = 3,
    kParamMaxFreq = 4,
    kParamTimestamp = 5,
    kParamGmemBase = 6,
    kParamPriorities = 7,
    kParamPpPgtable = 8,
    kParamFaults = 9,
    kParamSuspends = 10,
    kParamHighestBankBit = 0x10,
    kParamRaytracing = 0x11,
    kParamUbwcSwizzle = 0x12,
    kParamMacrotileMode = 0x13,
    kInfoGetOffset = 0,
    kInfoGetIova = 1,
    kBoGpuReadOnly = 0x2,
    kBoWriteCombined = 0x00020000,
    kSubmitBoRead = 0x1,
    kSubmitBoWrite = 0x2,
    kSubmitCmdBuf = 1,
};

// --- under it: the one part that talks to the kernel --------------------------------------------------------------------

class Transport {
public:
    virtual ~Transport() = default;
    // the request with its structure in and out; 0, or an errno (ENOMEM, EINVAL, ETIMEDOUT, ...)
    virtual int call(uint32_t request, void* data, size_t size) = 0;
    // the buffer's memory in this process (the driver's client memory of the type that is the handle); nullptr if not
    virtual void* map(uint32_t handle, uint64_t size) = 0;
    virtual void unmap(uint32_t handle, void* address) = 0;
    // now, in nanoseconds of the clock the driver's deadlines are in (mach_continuous_time on the phone)
    virtual int64_t nowNs() = 0;
};

// HakiosGPU's user client (Darwin only: src/iokit_transport.cpp). nullptr when there is no such service: no gpu=1,
// no firmware, QEMU, or not the phone.
std::unique_ptr<Transport> openKernelGpu(std::string* why);

// --- the GPU --------------------------------------------------------------------------------------------------------

// whether the machine is short of memory (checked once a second at most): the caches of memory the plug-in keeps for reuse then keep nothing
bool memoryLow();
// whether it has been short for SECONDS in a row (memory made ahead is given back only for a lasting shortage, not a dip)
bool memoryLowFor(unsigned seconds);
unsigned memoryLowSeconds();   // how long it has been short, in whole seconds (0: it is not)
constexpr unsigned kPrewarmKeepSeconds = 3;
// the 5 s line's account of memory (read and reset by the report): the milliseconds memoryLow() was true, the episodes of it that began,
// the fewest free MB seen (~0: no sample), and the KB the memory-short trim of the texture cache threw away
struct MemoryAccount { uint64_t lowMs, episodes, minFreeMb, trimmedKb; };
MemoryAccount takeMemoryAccount();
// the three sizes the texture cache made afresh most in the window (bytes 0: fewer than three), with how many times each
struct FreshTop { uint64_t bytes[3]; uint32_t count[3]; };
FreshTop takeFreshTop();
#if !defined(__APPLE__)
void setMemoryLowForTest(int seconds);   // (host tests: the shortage's length so far; 0 is none)
#endif
// whether this process is the window server (backboardd), which draws every frame and keeps the full caches; the others (SpringBoard, iconservicesagent, apps) keep a quarter of them unless the HAKIOS_METAL_*_MB variables say otherwise
bool windowServerProcess();
class Gpu;
extern std::atomic<uint64_t> gRecycleHits, gRecycleMisses, gRecycleTrimmed, gRecycleCached;
// pre-warm (boot-arg metal_prewarm=N): the texture memory cache's hits that were served by memory made ahead, and its bytes; kept apart from gRecycleHits (which they are part of)
extern std::atomic<uint64_t> gPrewarmServed, gPrewarmServedBytes;
// the same for the command queues' buffer pools (command.cpp), and the plug-in's line writer for pre-warm (null: none)
extern std::atomic<uint64_t> gPrewarmPoolServed, gPrewarmPoolServedBytes;
extern std::atomic<uint64_t> gPrewarmHeld;   // the bytes of every Gpu's texture cache made ahead and not yet used
extern std::atomic<void (*)(const char*)> gPrewarmLog;
// boot-arg metal_async_free=1 (Gpu::setAsyncFree): the Bos that are let go and cannot be recycled have their unmap and close done by a
// thread of the Gpu's, not by the thread that dropped them. The tally since the last call, any thread, counters only:
// closes done there, their bytes, the most Bos waiting at once, and the ones done inline (queue full by bytes, memory short)
extern std::atomic<uint64_t> gAsyncFreeCloses, gAsyncFreeBytes, gAsyncFreeQueueMax, gAsyncFreeInline, gAsyncFreeDeferred, gAsyncFreePendingMaxBytes;
// compute dispatches on a compressed texture's linear twin (compute.cpp): copies of the compressed texture into the twin, copies of
// a written twin back, and the bytes of both (width * height * bytes per pixel each); counters only, any thread
extern std::atomic<uint64_t> gTwinCopiesIn, gTwinCopiesBack, gTwinBytes;
void prewarmLog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
// the (size, flags) of memory the texture cache had to make afresh, as many at once as a 5 s window saw at most, kept in a file
// (DIR/prewarm-sizes.txt) so that the next boot can make them ahead: what the first open of Control Center needed. The file is
// tied to this build (a line with its id: another build's is not read) and decays: a class not seen for 8 boots is dropped, and
// its count falls by one every second boot. The frame path only bumps atomic counters (noteFresh); the file is read and written,
// and the window folded in, by closeSizeWindow on the pre-warm thread, never under a lock the frame path takes.
struct SizeClass { uint64_t size; uint32_t flags; uint32_t count; };
std::vector<SizeClass> learnedSizeClasses(const char* dir);   // the file's (merged into this run's tally)
void closeSizeWindow(const char* dir);                          // the window's peaks into the tally, and the file when they changed
std::string sizesBuildId();                                     // the first line's id of the file: this build's
void forgetSizeLearning();                                      // (tests) the tally and the window, the file read again next time
bool texturePoolEnabled();                                      // the texture cache has room at all (HAKIOS_METAL_TEXPOOL_MB is not 0)

// One GEM object. It is the GPU's for as long as it lives; the destructor gives it back.
class Bo {
public:
    ~Bo();
    Bo(const Bo&) = delete;
    Bo& operator=(const Bo&) = delete;

    uint32_t handle() const { return handle_; }
    uint64_t size() const { return size_; }
    uint64_t gpuAddress() const { return iova_; }
    void* cpu() const { return cpu_; }      // write-combined: write it in order, read it rarely
    Gpu& gpu() const { return gpu_; }

private:
    friend class Gpu;
    Bo(Gpu& gpu, uint32_t handle, uint64_t size, uint64_t iova, void* cpu)
        : gpu_(gpu), handle_(handle), size_(size), iova_(iova), cpu_(cpu) {}
    Gpu& gpu_;
    uint32_t handle_;
    uint64_t size_;
    uint64_t iova_;
    void* cpu_;
    uint32_t flags_ = 0;
    bool owned_ = true;   // false: another Bo owns the handle (Gpu::disown)
    bool madeHere_ = false;   // made by Gpu::newBo (kGemNew): the only Bos whose close may be queued (Gpu::setAsyncFree), never a surface's
    bool counted_ = false;   // in Gpu::allocatedBytes: memory this driver asked for (not an IOSurface's)
};

struct BoUse {
    const Bo* bo;
    bool write;
};

// the surface buffers command.cpp's surfaceBuffer keeps past their last user for GPU, let go (before GPU itself goes)
void forgetSurfaceBuffers(const class Gpu* gpu);

class Gpu {
public:
    explicit Gpu(std::unique_ptr<Transport> transport) : t_(std::move(transport)) {}
    // (after every CommandQueue over it is gone: QueueHold)
    ~Gpu();   // (finishes the queued closes first)

    // A CommandQueue's hold on its Gpu, its first member and so the last of it let go: the destructor waits for every
    // one. A queue lives as long as its last command buffer, and the last one may go on a thread of the driver's own
    // (the queue's waiter, a deferred commit's recorder) while the owner is closing the device: that queue's pools and
    // command memory are still going back to this Gpu then, and a Gpu freed under them corrupted the heap.
    class QueueHold {
    public:
        explicit QueueHold(Gpu& gpu);
        ~QueueHold();
        QueueHold(const QueueHold&) = delete;
        QueueHold& operator=(const QueueHold&) = delete;

    private:
        Gpu& gpu_;
    };

    // what the driver says about the GPU (kParam...): 0 and *value, or an errno
    int param(uint32_t which, uint64_t* value);
    // the chip id without the speed bin above it: 0x06030500 on the phone, 0 if the driver does not say
    uint32_t chipId();
    // how many times the kernel has reset a hung GPU in this run (0 when it cannot say)
    uint64_t faults();

    // a buffer of SIZE bytes (rounded up to a page), its GPU address and its mapping; nullptr with *error set
    std::unique_ptr<Bo> newBo(uint64_t size, uint32_t flags, int* error);
    // newBo, but from the Bos given back to recycleBo when one of this size and kind is there (not cleared: what the last owner
    // wrote is in it, as the kernel's own kept buffers are given again), and made as newBo does when not
    std::unique_ptr<Bo> newBoRecycled(uint64_t size, uint32_t flags, int* error);
    // BO for the next newBoRecycled of its size, kept at most HAKIOS_METAL_TEXPOOL_MB (256; 0: none kept) and none for more than
    // HAKIOS_METAL_TEXPOOL_SECONDS (4) -- CoreAnimation makes a texture for a blur or a backdrop each frame and lets it go
    // a few frames later, each made fresh 0.4 to 1.5 ms in the kernel (the 5 s line of HakiosGPU) in the window server's frame
    void recycleBo(std::unique_ptr<Bo> bo);
    // BYTES of memory (SIZE, FLAGS as newBo) made and touched now and parked in the cache for the next newBoRecycled of that
    // size, kept past the cache's seconds (until used, trimmed for memory pressure or a full cache), at most half the cache's
    // bytes in all. For a thread of its own (metal_prewarm=N). The bytes made, 0 when refused (memory short, no room).
    uint64_t prewarmBo(uint64_t size, uint32_t flags);
    // the same for a Bo another path made (a Texture's memory dropped under this scope is parked as a prewarmed one)
    struct PrewarmScope { PrewarmScope(); ~PrewarmScope(); };
    static bool prewarming();   // inside a PrewarmScope on this thread (its allocations are not counted as the frame's)
    // a thread of its own (metal_prewarm's) is keeping house: the made-ahead memory that memory pressure gives back is released by its
    // releasePrewarmedIfLow (a few times a second), not inside the frame that noticed the pressure. Off again as that thread ends
    void setHouseThread(bool on) { houseThread_.store(on); }
    // metal_async_free: ON starts a thread (utility QoS, raised while memory is short) that unmaps and closes the Bos given up by ~Bo, which are queued, at most
    // CAP_BYTES of them waiting (more, or memory short: done inline as before). OFF (and ~Gpu) finishes the queue first and ends
    // the thread. A Bo is let go only after its last user -- command buffers keep what they use until the fence has passed -- and
    // the close comes later still, so the kernel never sees it before the last use. allocatedBytes falls at ~Bo, as before.
    void setAsyncFree(bool on, uint64_t capBytes = 256ull << 20);
    // until every queued close is done (the caller's thread waits)
    void flushFrees();
    uint64_t freesQueuedBytes();   // bytes of Bos queued or being closed now
    void releasePrewarmedIfLow();   // what was made ahead and not used goes back to the system when memory is short or a frame asked
    uint64_t prewarmDrops() const { return prewarmDrops_.load(std::memory_order_relaxed); }   // (times what was made ahead was given back)
    uint64_t prewarmedBytes() const { return prewarmedBytes_.load(std::memory_order_relaxed); }
    // The descriptor signatures (format, width, height, usage) of compressed textures a kernel addressed as an image (a
    // linear twin was needed: Texture::linearCopy). Later textures of a signature that is in the set are made linear in the
    // first place (hakios_metal_device_image_signature, the plug-in's compression policy): CoreAnimation re-creates its
    // backdrop textures every frame at the same few sizes. Bounded: at most kImageSignatures, then none are added.
    static constexpr size_t kImageSignatures = 64;
    using ImageSignature = std::tuple<uint32_t, uint32_t, uint32_t, uint32_t>;
    // true when it was new (and room was left to keep it)
    bool noteImageSignature(const ImageSignature& s) {
        std::lock_guard<std::mutex> g(imageSignaturesLock_);
        return imageSignatures_.size() < kImageSignatures && imageSignatures_.insert(s).second;
    }
    bool hasImageSignature(const ImageSignature& s) {
        std::lock_guard<std::mutex> g(imageSignaturesLock_);
        return imageSignatures_.count(s) != 0;
    }
    struct RecycleStats { uint64_t hits, misses, trimmed, cachedBytes; };
    RecycleStats recycleStats(bool reset);
    // the bytes of every Bo newBo made and that is still the GPU's: MTLDevice's currentAllocatedSize, which a game
    // sizes what it keeps resident by (Resident Evil 4 asks)
    uint64_t allocatedBytes() const { return allocated_.load(std::memory_order_relaxed); }
    // the memory of IOSurface SURFACE_ID as a buffer (the kernel holds the surface while the buffer lives), *INFO what
    // the kernel says of it; the mapping is the driver's view of the same pages, nullptr when it gives none. The kernel
    // answers a surface this client holds already with the same handle: the caller must keep one Bo per handle
    // (command.cpp: surfaceBuffer). nullptr with *error: ENOENT no such surface, ENOTSUP a surface around a program's
    // own memory, ENOMEM.
    std::unique_ptr<Bo> surfaceBo(uint32_t surfaceId, SurfaceInfo* info, int* error);
    // a Bo whose handle another Bo already owns (surfaceBo's second answer for a surface): its mapping undone, the
    // handle left open for the owner to close
    void disown(std::unique_ptr<Bo> bo);
    // the same, for a Bo a live object still holds (a surface handle taken over from a Buffer being destroyed): its
    // mapping undone and ownership dropped in place, so its ~Bo closes nothing
    void disown(Bo& bo);

    // a submission queue of its own (the driver keeps an order per queue); 0 is the default one
    int newQueue(uint32_t priority, uint32_t* id);
    void closeQueue(uint32_t id);

    // the words [offset, offset + words) of COMMANDS run by the GPU, with the buffers it reads and writes;
    // 0 and the fence, or an errno
    int submit(uint32_t queue, const Bo& commands, uint32_t offsetBytes, uint32_t words, const std::vector<BoUse>& uses,
               uint32_t* fence);
    // ...and as several runs of COMMANDS, (offset in bytes, words) each, one after another in one submission: one
    // CP_INDIRECT_BUFFER a run in the kernel's ring, so each at most pm4::kMaxIbWords, and kMaxSubmitCmds of them
    int submit(uint32_t queue, const Bo& commands, const std::vector<std::pair<uint32_t, uint32_t>>& runs, const std::vector<BoUse>& uses,
               uint32_t* fence);
    static constexpr size_t kMaxSubmitCmds = 128;   // the kernel's GPU_SUBMIT_CMDS (drivers/iokit/BoardGPU.cpp)

    // until the fence has passed, or TIMEOUT_NS: 0, ETIMEDOUT, or another errno
    int wait(uint32_t queue, uint32_t fence, int64_t timeoutNs);
    // the path of a submission as the kernel timed it (hakios's own request; an errno where the driver has none)
    int fenceTimes(uint32_t fence, HakiosFenceTimes* out);

    // until the GPU is done with the buffer (as Metal's -waitUntilCompleted needs for a buffer the CPU reads next)
    int cpuPrep(const Bo& bo, uint32_t op, int64_t timeoutNs);
    void cpuFini(const Bo& bo);

    Transport& transport() { return *t_; }

    // the buffer a GMEM pass's registers name for a memoryless attachment that has no memory (Texture::sink): one a Gpu, as large as the
    // largest asked for, held by whatever recorded an address in it (a Buffer, kept as void here: gpu.hpp does not know the type)
    std::shared_ptr<void> memorylessSink;
    std::mutex memorylessSinkLock;

private:
    friend class Bo;
    std::mutex queuesLock_;
    std::condition_variable queuesGone_;
    uint32_t queues_ = 0;   // (under queuesLock_) QueueHolds alive
    std::atomic<uint64_t> allocated_{0};
    bool surfaceOldKernel_ = false;   // kHakiosSurface refused the full struct and took the 40 bytes before fb_ubwc (surfaceBo; under the surface lock)
    struct Cached { std::unique_ptr<Bo> bo; std::chrono::steady_clock::time_point since; bool prewarmed = false; };
    std::atomic<bool> houseThread_{false}, dropAsked_{false};
    std::atomic<uint64_t> prewarmDrops_{0};
    std::atomic<uint64_t> prewarmedBytes_{0};   // (cachedBytes_ of the prewarmed ones)
    std::mutex imageSignaturesLock_;
    std::set<ImageSignature> imageSignatures_;
    std::mutex cacheLock_;
    std::map<std::pair<uint64_t, uint32_t>, std::vector<Cached>> cache_;   // by size and flags
    uint64_t cachedBytes_ = 0;
    uint64_t cacheHits_ = 0, cacheMisses_ = 0, cacheTrimmed_ = 0;
    void trimLocked(std::chrono::steady_clock::time_point now, uint64_t room, std::vector<std::unique_ptr<Bo>>& gone);
    void eraseCached(std::vector<Cached>& v, size_t i, std::vector<std::unique_ptr<Bo>>& gone);   // (under cacheLock_)
    void dropPrewarmedLocked(std::vector<std::unique_ptr<Bo>>& gone);   // (under cacheLock_) the made-ahead ones only
    void release(Bo& bo);
    struct PendingFree { uint32_t handle; void* cpu; uint64_t size; };
    void freeLoop();
    bool queueFree(Bo& bo);   // true when taken by the thread
    std::mutex freeLock_;
    std::condition_variable freeMore_, freeIdle_;
    std::vector<PendingFree> freeQ_;
    uint64_t freeBytes_ = 0, freeCap_ = 0, freeInFlight_ = 0;   // (under freeLock_) bytes queued and being closed, the cap, Bos being closed
    bool freeOn_ = false, freeQuit_ = false;
    std::atomic<bool> freeOnA_{false};   // freeOn_ for the fast path of release: no lock when off
    std::thread freeThread_;
    static thread_local bool freeWorker_;
    std::unique_ptr<Transport> t_;
};

}  // namespace hakios::metal

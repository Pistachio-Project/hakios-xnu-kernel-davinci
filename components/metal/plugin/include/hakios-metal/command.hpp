// Metal's command model on the GPU: a queue, the command buffers committed to it in order, and the blit work the
// command processor can do on its own. It is what MTLCommandQueue, MTLCommandBuffer and MTLBlitCommandEncoder are
// in the plug-in (objc/), and it is testable without them.
//
//   CommandQueue        a submission queue of the driver's own; its command buffers complete in commit order, and
//                       a thread of its own waits for their fences and runs their completed handlers in that order
//   CommandBuffer       Metal's states (not enqueued, enqueued, committed, scheduled, completed, error); its
//                       packets go into a buffer of the queue's (returned to the queue once the GPU is done with it)
//   BlitEncoder         copy and fill of buffers, by the command processor: CP_MEMCPY and CP_MEM_WRITE (pm4.hpp).
//                       Offsets and lengths are in bytes and must be multiples of 4: the command processor moves
//                       words. Metal on macOS asks the same of copies; a blit that is not aligned is refused with
//                       the reason, and the command buffer ends in the error state, as Metal's does on a bad blit.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <algorithm>
#include <unordered_map>
#include <vector>

#include "hakios-metal/compute.hpp"
#include "hakios-metal/render.hpp"
#include "hakios-metal/gpu.hpp"
#include "hakios-metal/pm4.hpp"

namespace hakios::metal {
// metal_mltrace=N: the first N closed passes that hold a memoryless attachment say how they went (render.cpp: closePass); 0: none
void setMemorylessTrace(unsigned lines);

// HAKIOS_METAL_FULL_STATE=1 in the environment: CommandBuffer::setFullState from the start (read once)
bool envFullState();
// HAKIOS_METAL_DIRTY_GROUPS=MASK (decimal or 0x hex): CommandBuffer::setDirtyGroups from the start (read once); all groups when unset
uint32_t envDirtyGroups();

class CommandQueue;
class Texture;

// a buffer a program sees: a GEM object with its length (MTLBuffer's -length may be less than the object's size)
class Buffer {
public:
    Buffer(std::unique_ptr<Bo> bo, uint64_t length) : bo_(std::move(bo)), length_(length) {}
    ~Buffer() {
        // a buffer newBuffer made for recycling (not one a program asked for: Metal gives those zeroed) goes to its Gpu's cache
        if (recyclable_ && bo_ != nullptr) {
            Gpu& gpu = bo_->gpu();
            gpu.recycleBo(std::move(bo_));
        }
    }
    void setRecyclable() { recyclable_ = true; }
    uint64_t length() const { return length_; }
    void* contents() const { return bo_->cpu(); }
    uint64_t gpuAddress() const { return bo_->gpuAddress(); }
    const Bo& bo() const { return *bo_; }
    Bo& bo() { return *bo_; }

private:
    std::unique_ptr<Bo> bo_;
    uint64_t length_;
    bool recyclable_ = false;
};

// the size a queue pool's buffer of BYTES is made at and kept under (metal_pool_class: newAppBuffer's classes, or powers of two)
uint64_t poolClass(uint64_t bytes);
bool poolClassOn();   // (metal_pool_class, default 1)
std::shared_ptr<Buffer> newBuffer(Gpu& gpu, uint64_t length, std::string* why, bool recycle = false);   // RECYCLE: a texture's memory, given back to its Gpu's cache (gpu.hpp: recycleBo) -- not zeroed when it comes again
// the live Buffer whose memory holds GPU address ADDRESS, and *OFFSET its offset in it; nullptr when none does. An
// argument buffer names a buffer member by the address it was encoded with (setBuffer:offset:atIndex:, or the
// gpuAddress an application writes itself), and this is how the draw finds the Buffer to bind and keep.
std::shared_ptr<Buffer> bufferAt(uint64_t address, uint64_t* offset);
// IOSurface SURFACE_ID's memory as a Buffer, *INFO what the kernel says of the surface. One Buffer per surface while it
// lives: a second ask for the same surface gets the same Buffer (the kernel's handle for it is one), so that the
// handle is closed once, by the last owner. The last four wrapped are kept past their last user, a surface wrapped
// again then answered without the kernel (the window server wraps its display's page anew every frame). nullptr with *why.
std::shared_ptr<Buffer> surfaceBuffer(Gpu& gpu, uint32_t surfaceId, SurfaceInfo* info, std::string* why);
// B, which surfaceBuffer gave for a texture that was then refused, not kept for the next wrap
void forgetSurfaceBuffer(const Gpu* gpu, const std::shared_ptr<Buffer>& b);

class CommandBuffer : public std::enable_shared_from_this<CommandBuffer> {
public:
    enum Status { kNotEnqueued, kEnqueued, kCommitted, kScheduled, kCompleted, kError };

    Status status() const { return status_.load(); }
    const std::string& error() const { return error_; }

    // run after completion (or error), on the queue's thread, in the order of commit; only before commit
    void addCompletedHandler(std::function<void(CommandBuffer&)> handler);
    void enqueue();
    void commit();
    void waitUntilCompleted();
    // The scheduled stage: the submission is in the kernel (fence known, the kernel knows what it draws), or the buffer ended without one.
    // Reached inside commit() when the queue submits synchronously; later, on the submitter's thread, with metal_async_submit.
    // onScheduled: HANDLER runs once, on whichever thread reaches the stage (before the completion handlers); false when it already has
    // (the caller does what the handler would). waitUntilScheduled: false when the time ran out first.
    bool onScheduled(std::function<void(CommandBuffer&)> handler);
    bool waitUntilScheduled(int64_t timeoutNs);
    bool scheduled() { std::lock_guard<std::mutex> g(lock_); return scheduled_; }
    // how long the GPU had it: from commit to the fence, in nanoseconds (Metal's GPUStartTime..GPUEndTime, roughly)
    int64_t gpuNanoseconds() const { return completedAt_ - committedAt_; }

    // --- the blit encoder's work, recorded into this command buffer ---
    bool copy(const Buffer& from, uint64_t fromOffset, const Buffer& to, uint64_t toOffset, uint64_t length);
    bool fill(const Buffer& buffer, uint64_t offset, uint64_t length, uint8_t value);
    // --- the compute encoder's work (compute.hpp): KERNEL over GROUPS work groups of LOCAL threads each (nullptr:
    // the kernel's own size), BUFFERS bound by index, IMMEDIATES in place of the kernel's constants (nullptr: its own).
    // The program and the descriptors go into buffers of their own that live until this completes.
    bool dispatch(const Kernel& kernel, const uint32_t groups[3], const uint32_t* local, const std::vector<Binding>& buffers,
                  const uint32_t* immediates = nullptr, const compute::Options& options = compute::Options{});
    // the same with textures and samplers (compute.hpp: Bindings); the textures' memory is used and kept as buffers are
    bool dispatch(const Kernel& kernel, const uint32_t groups[3], const uint32_t* local, const Bindings& bindings,
                  const uint32_t* immediates = nullptr, const compute::Options& options = compute::Options{});
    // the group counts three 32-bit words in ARGS at OFFSET (a multiple of 4), read when the GPU runs it
    bool dispatchIndirect(const Kernel& kernel, const Buffer& args, uint64_t offset, const uint32_t* local, const Bindings& bindings,
                          const uint32_t* immediates = nullptr, const compute::Options& options = compute::Options{});
    // --- the render encoder's work (render.hpp): one draw of PROGRAM into PASS's colour target, one complete pass per
    // call (begin, state, draw, end). The two programs' words and the pass's table go into buffers of their own that live
    // until this completes; the target's memory is used for write and kept. False with the reason recorded (render::encode's).
    bool draw(const Program& program, const RenderPass& pass, const Draw& draw, const Bindings& vsBindings, const Bindings& fsBindings,
              const render::Options& options = render::Options{});
private:
    bool drawWith(const Program& program, const RenderPass& pass, const Draw& draw, const Bindings& vsBindings, const Bindings& fsBindings,
                  const render::Options& options);
public:
    // a pass with no draw whose load action is Clear (render::encodeClear): the target filled with the clear colour, a
    // complete pass of its own. What an encoder that recorded no draw needs at its end; anything else is refused.
    bool clear(const RenderPass& pass, const render::Options& options = render::Options{});
    // -copyFromTexture:...toTexture:... and the scaled copies under it: rectangle S of SRC's mip level SL into rectangle D
    // of DST's level DL by the 2D engine, a pass of its own (render::encodeBlit says what it takes)
    bool blit(const Texture& src, uint32_t srcLevel, render::BlitRect s, const Texture& dst, uint32_t dstLevel, render::BlitRect d, bool linear,
              const render::Options& options = render::Options{});
    // the compressed textures among B's sampled ones made current (Texture::staging); a draw and a dispatch do it first
    bool freshen(const Bindings& b, const render::Options& options = {});
private:
    bool blitInto(const Texture& src, uint32_t srcLevel, render::BlitRect s, const Texture& dst, uint32_t dstLevel, render::BlitRect d, bool linear,
                  const render::Options& options);
public:
    // -generateMipmapsForTexture:: every level past 0 made from the one above it, halved with linear filtering, in order
    bool generateMipmaps(const Texture& texture, const render::Options& options = render::Options{});
    // a blit the caller could not record (a buffer not in the GPU's memory, say): the buffer ends in the error state
    void refuse(const std::string& why) { fail(why); }
    // a buffer it uses, kept alive until it completes (the owner may let go of it before that)
    // (not again for one of the last eight it kept: a draw keeps its target, its program and its buffers, which the draw
    // before it kept too, and each is an atomic count up here and down when the buffer completes)
    template <class T> void keep(const std::shared_ptr<T>& b) {
        if (!recentlyKept(keptRecent_, keptNext_, b.get())) kept_.push_back(b);
    }
    // anything else it uses (a compiled kernel's words), the same way
    template <class T> void keepAlive(const std::shared_ptr<T>& p) {
        if (!recentlyKept(keptAnyRecent_, keptAnyNext_, p.get())) keptAny_.push_back(p);
    }
    // OTHER's recorded work after this one's, as if it had been recorded here: its packets, what it names and what it
    // keeps alive -- a parallel render encoder's sub-encoders each record into a command buffer of their own, from any
    // thread in any order, and are appended in the order they were made. OTHER is left empty and is not committed; an
    // error it ended in is this one's. False after commit (of either).
    bool append(CommandBuffer& other);
    // What becomes of a draw, dispatch, copy or clear the encoder refuses (a binding it cannot serve, a shape it does not
    // take): by default the command buffer ends in error with the reason, as every test here expects; with skipRefused
    // that one piece of work is left out, counted and its reason kept, and the rest of the buffer still runs. Apple's
    // driver validates nothing and runs a frame whatever is wrong in it; a game whose every frame has one dispatch this
    // does not serve otherwise shows nothing at all (Resident Evil 4). Running out of memory, or work after commit,
    // still fails the buffer either way.
    void setSkipRefused(bool on) { skipRefused_ = on; }
    uint32_t skipped() const { return skipped_; }
    const std::string& lastSkipped() const { return lastSkipped_; }
    // the encoder's refusal of one piece of work, by the rule above: false either way
    bool refuseWork(const std::string& why);
    // What the buffer holds, counted as it is recorded: passes opened (each a pass start, its flushes and the wait for
    // idle at its tail, which is a fixed cost whatever is drawn), the draws in them, and dispatches, copies and clears
    // (each a pass of its own). What a frame's GPU time goes to is read off these beside the time (metal_fps).
    struct Counts { uint64_t gmemLoadBytes = 0, gmemStoreBytes = 0, splitStoreBytes = 0; uint32_t splitPasses = 0, continuedStores = 0, zeroSplits = 0; uint32_t passes = 0, draws = 0, dispatches = 0, copies = 0, clears = 0, gmemPasses = 0, tiles = 0, binnedPasses = 0, msaaPasses = 0, tileResolves = 0, resolveBlits = 0; };   // (msaaPasses: multisample GMEM passes; tileResolves: attachments resolved by their tiles; resolveBlits: by the 2D engine after the pass; gmemPasses of the passes drawn in tiles, binnedPasses of those binned; zeroSplits: sysmem passes ended for a draw that read a memoryless attachment nothing wrote, render.cpp drawWith)
    bool queueBinningOk() const;
    const Counts& counts() const { return counts_; }
    // With profiling on, the command processor writes its always-on counter (CP_ALWAYS_ON_COUNTER, 19.2 MHz) at the start
    // of each pass and after its tail -- whose wait for idle makes the end the end -- for the first kMaxProfiled passes:
    // what each costs, beside what it was (a draw pass with its target's size and its draws, a copy, a clear, a
    // dispatch). Read once the buffer has completed. metal_fps names a frame's slowest passes with it.
    enum PassKind : uint32_t { kPassDraw = 0, kPassCopy = 1, kPassClear = 2, kPassDispatch = 3 };
    struct PassTime { PassKind kind; uint32_t width, height, draws; double us; uint32_t tiles = 0; uint64_t tuneKey = 0; uint8_t attached = 0, touched = 0; std::string sysmemWhy;
        // what the pass is, for the slowest-passes line: its target, loads and stores, and its draws' programs (names, counts) and sampling
        std::string head;
        std::vector<std::pair<std::string, uint32_t>> names;   // the first 6 programs, draws each
        uint32_t sampled = 0, sampledMips = 0, blended = 0, maxFsWords = 0;
        uint64_t sampledPixels = 0;
        uint32_t maxSampledW = 0, maxSampledH = 0;
        double gapUs = 0;   // from the end of the pass before (in this command buffer) to the start of this one: what ran between, or nothing
    };   // ATTACHED / TOUCHED: the colour attachments set, and those its draws wrote or read (a GMEM pass's)   // tiles 0: in sysmem; tuneKey: CommandQueue::preferGmem's
    static constexpr uint32_t kMaxProfiled = 64;
    void setProfile(bool on) { profile_ = on; }
    // ...and each draw of a sysmem pass on its own, the first kMaxProfiledDraws: a wait for idle before it and after it,
    // the counter at both (so the draws no longer overlap: what each costs alone), with its program's name. Which
    // draws of a heavy frame are heavy is read off these (metal_fps=draws).
    // PASS: its pass among passTimes'; AREA render::drawArea's; SLOT its stamps' (-1: a draw in tiles, listed and not timed)
    struct DrawTime { std::string name; double us; uint32_t pass = 0, area[4] = {}; int32_t slot = -1; };
    static constexpr uint32_t kMaxProfiledDraws = 512;
    void setProfileDraws(bool on) { profileDraws_ = on; }
    // With profileDraws on as well: each draw of a GMEM pass timed inside ONE bin (the middle one: a wait for idle and the
    // counter before and after each draw of that tile, the other tiles untouched), its DrawTime named "[bin K/M] ..."
    // with that bin's microseconds. metal_draw_time=N of the plug-in
    void setBinDrawTime(bool on) { binTime_ = on; }
    std::vector<DrawTime> drawTimes() const;
    // render::Options::gmem for this buffer's draws besides each draw's own (both must allow it): the C API's switch
    void setGmem(bool on) { gmem_ = on; }
    // GMEM's refinements off, for a bisect on the phone: kGmemWholeArea tiles the whole window whatever the draws touch,
    // kGmemEveryAttachment loads and stores every attachment, kGmemFetchBarrier orders a fetch by the barrier;
    // kGmemFetchNoBarrier leaves a tile's fetch to the rasterizer's ordering alone, kGmemOrderAll puts every draw of a
    // GMEM pass in that ordering and leaves the barrier out (both measurements: their pictures may be wrong)
    // kGmemFetchWeight: a pass's fetching draws count once, as any other draw, against setGmemMinDraws (gmemWeight)
    // kGmemHeavyBarrier: a tile's fetch barrier with a wait for idle before its CACHE_INVALIDATE as well
    // (render::Options::fbReadBarrierLight off)
    // kGmemFetchNoWait: a tile's fetch barrier as the CACHE_INVALIDATE alone, without its wait for idle (fd6_draw.cc's form) -- now
    // the default, the bit still accepted; kGmemFetchWait: the barrier's wait for idle after the event as before (run 001017: the
    // event alone, 44.3 fps against 41.2/41.8, 14.5 ms GPU a frame against 15.8, and a person watching saw no wrong picture on the
    // home screen's icons, the app switcher, Control Center or Spotlight); with kGmemFetchNoBarrier or kGmemOrderAll neither changes anything
    // kGmemSysmemUnordered: a fetching draw in sysmem with the barrier alone, its own primitives unordered
    // (render::Options::fbReadOrderedSysmem off: a wrong picture wherever one draw's primitives overlap)
    // kGmemAlwaysDual: a pass whose like cleared the bar last time recorded both ways all the same, as before
    // kGmemNoLikely: GMEM shared among all of a pass's attachments as it opens, not those its like touched, as before
    // (render::gmemPlan's LIKELY)
    enum : uint32_t { kGmemWholeArea = 1, kGmemEveryAttachment = 2, kGmemFetchBarrier = 4, kGmemFetchNoBarrier = 64, kGmemOrderAll = 128,
                      kGmemFetchWeight = 512, kGmemHeavyBarrier = 1024, kGmemNoShare = 8192, kGmemSysmemUnordered = 16384,
                      kGmemAlwaysDual = 32768, kGmemNoLikely = 65536,
                      kGmemFetchNoWait = 131072, kGmemFetchWait = 262144,
                      kGmemFillUnkept = 1048576,
                      // (render::Options::gmemCondDraws off: a tile no primitive reaches runs its draws' words, as before; the plug-in's metal_conddraws=0)
                      kGmemUncondDraws = 1u << 24,
                      // (an attachment the pass neither stores nor reads, written all the same, keeps its bin and its writes, as before:
                      // GmemPlan::dead; the plug-in's metal_deadmrt=0)
                      kGmemKeepDead = 1u << 31,
                      // (a memoryless attachment of a GMEM pass bound scratch and stored with what the tiles wrote, as real memory is; the plug-in's metal_memoryless=2)
                      kGmemMemorylessReal = 1u << 30 };   // (with gmem_clear2d: the Clears of unkept, untouched attachments done as before, not left)
    void setGmemOff(uint32_t bits) { gmemOff_ = bits; }
    // GMEM or sysmem for each pass by CommandQueue::preferGmem (each pass stamped for it) rather than GMEM whenever a
    // pass can have it: what the plug-in asks; off by default, so that a test gets the mode it asks for
    void setGmemTuned(bool on) { tuning_ = on; }
    // GMEM for a pass of at least DRAWS draws, sysmem for one of fewer; 0: not by the draws. The draws are counted as
    // they come, so the pass is recorded both ways until it closes. SpringBoard's passes of 63 to 161 draws took 13 to
    // 22 ms in GMEM against 17 to 31 in sysmem, its passes of 45 to 49 draws 8 to 10 against 6 to 8, its light ones 5
    // against 0.13.
    void setGmemMinDraws(uint32_t draws) { gmemMinDraws_ = draws; }
    // what a pass weighs against that bar: its draws, and kFetchWeight more for each that reads its attachments -- in
    // sysmem each such draw waits for the colour cache's flush and reads the target from memory (render::encodeInPass's
    // barrier), in GMEM it reads the tile. CoreAnimation's paths, path_blit cut to its mask (ca_paths.h), left 47 draws
    // and 12 fetches in the home screen's main pass: 19 ms in sysmem while the page moved (logs/080158-run.log). And a
    // pass with any fetch weighs the bar at least: the rasterized wallpaper drawn again into its 896x1856 texture as an
    // app opened, its stripes by the path renderer -- 9 draws, 2 of them fetches, weighing 25 -- took 293 ms in sysmem,
    // a frame of a third of a second (logs/113822-run.log).
    static constexpr uint32_t kFetchWeight = 8;
    uint32_t gmemWeight(uint32_t draws, uint32_t fetches) const {
        if ((gmemOff_ & kGmemFetchWeight) || fetches == 0) return draws;
        return std::max(draws + kFetchWeight * fetches, gmemMinDraws_);
    }
    // render::Options::gmemBinning for this buffer's draws besides each draw's own (either asks for it)
    void setGmemBinning(int level) { gmemBinning_ = level != 0; gmemBinCorners_ = level >= 2; }
    // an attachment a pass only clears (no draw of its like writes or reads it) is left out of GMEM and cleared by the 2D engine's fill (metal_gmem_clear2d=1):
    // CoreAnimation's main pass clears two colour attachments it never draws into, which cost it 56 bins and 17 MB of stores where one attachment is 14 bins
    void setGmemClear2d(bool on) { gmemClear2d_ = on; }
    // metal_msaa=2|4: a pass of 2 or 4 samples may be drawn in GMEM (render::gmemPlan's MSAA) and its resolves (resolve, below) are
    // done by the tiles where the event blit can (render::eventResolvable); off, a multisample pass is sysmem and resolve is blit
    void setGmemMsaa(bool on) { gmemMsaa_ = on; }
    bool gmemMsaa() const { return gmemMsaa_; }
    // The end of an encoder's pass that resolves a multisample attachment FROM into TO's TOLEVEL (MTLStoreActionMultisampleResolve):
    // with setGmemMsaa the open pass takes it (sealed against more draws) and its tiles resolve it as they store the bin,
    // so the samples need never reach memory; a pass in sysmem, one whose format the event blit cannot resolve, or no open pass
    // on FROM has it done by the 2D engine from the samples in memory (a store is forced for the tiles' sake): CommandBuffer::blit,
    // after the pass. Without setGmemMsaa this is the blit, as before.
    bool resolve(const Texture& from, const Texture& to, uint32_t toLevel);
    // metal_gmem_skip_empty (render::Options::gmemSkipEmpty): binned passes skip the load and store blits of bins no primitive reaches
    void setGmemSkipEmpty(bool on) { gmemSkipEmpty_ = on; }
    // metal_pass_sync (render::Options::tailSync): 0 the full flush and wait for idle after each pass, 1 and 2 less
    void setPassSync(uint8_t level) { passSync_ = level; }
    // metal_fetch_barrier=1 (render::Options::fbReadBarrierLean): the sysmem framebuffer-fetch barrier without its leading WFI and wait on the flush word
    void setFetchBarrierLean(bool on) { fetchBarrierLean_ = on; }
    // metal_gmem_tile_wfi (render::Options::gmemTileWfi): 0 leaves out the wait for idle after each GMEM tile's stores (default on)
    void setGmemTileWfi(bool on) { gmemTileWfi_ = on; }
    // metal_overlap=N: a closed pass is given to the GPU as the buffer is still being encoded, once N draws have closed since the last
    // slice, so the core runs this frame's early passes while the CPU encodes its later ones (0: all at commit, as before). Off for a
    // buffer another buffer of the queue was committed in front of while this one was encoded, or one that waits for an event.
    void setOverlap(unsigned draws);
    // every fragment texture the null texture (1x1, always in the texture cache): wrong pictures, but a draw's time then
    // says what its shader costs without its texture reads -- a measurement switch, as setGmemOff is a bisect's
    void setNullFsTextures(bool on) { nullFsTextures_ = on; }
    // every draw encodes all of its register state and leaves out what the registers already hold, as before the dirty-state
    // tracking of render::GroupCache (the debug switch: boot-arg metal_full_state=1, or HAKIOS_METAL_FULL_STATE=1 on a host);
    // the two make the same state at every draw
    void setFullState(bool on) { fullState_ = on; }
    // which register groups are tracked (render::Group's bits, render.hpp): a group with its bit clear is encoded whole every draw, as
    // with setFullState; boot-arg metal_dirty_groups=MASK, for bisecting on the phone. All by default.
    void setDirtyGroups(uint32_t mask) { dirtyGroups_ = mask & (render::kAllGroups | render::kTrackBinned); }
    // why the last pass that could not be drawn in GMEM was not (gmemPlan's or gmemDrawOk's reason), empty when none was refused
    const std::string& gmemRefusal() const { return gmemWhy_; }
    // the words recorded so far (what the command processor will read)
    size_t streamWords() const { return stream_.words().size(); }
    const std::vector<uint32_t>& streamForTest() const { return stream_.words(); }
    size_t streamCapacity() const { return stream_.capacity(); }   // (words it holds room for: the queue's memory, takePass)
    std::vector<PassTime> passTimes() const;
    // the same, made once and kept (the plug-in's completion handler asks pass by pass: a copy each with the detail strings was the handler's
    // time, and the next buffer's completion was noticed after it). Only after completion: the stamps are final then.
    const std::vector<PassTime>& passTimesRef() const;
    // why profiled pass I of a draw was drawn in sysmem ("" for a GMEM pass, or one not profiled); valid while the buffer lives
    // PassTime's what-is-in-it as one line ("" past the passes)
    std::string passDetail(size_t i) const;
    const char* passSysmemWhy(size_t i) const { return i < profiled_.size() ? profiled_[i].sysmemWhy.c_str() : ""; }

private:
    friend class CommandQueue;
    explicit CommandBuffer(std::shared_ptr<CommandQueue> queue) : owner_(std::move(queue)), queue_(*owner_) {}
public:
    ~CommandBuffer();   // (its stamp buffers back to the queue: read until the last reader lets go, which is now)
private:
    bool fail(const std::string& why);
    bool skipRefused_ = false;
    Counts counts_;
    bool profile_ = false;
    bool tuning_ = false;     // setGmemTuned's (cleared by a failed stamp buffer too)
    bool profileDraws_ = false;
    bool binTime_ = false;
    void ensureDrawStamps();
    std::vector<DrawTime> drawsProfiled_;
    std::vector<size_t> binDraws_;   // drawsProfiled_ indexes of bin-timed draws not yet named by their bin
    uint32_t timedDraws_ = 0;   // (drawsProfiled_ with stamps: the next one's slot)
    std::shared_ptr<Buffer> drawStamps_;
    void drawStamp(uint32_t slot);
    bool gmem_ = true;
    uint32_t gmemOff_ = 0;
    bool gmemSkipEmpty_ = false;
    uint32_t gmemMinDraws_ = 0;
    bool gmemBinning_ = false;
    bool fetchBarrierLean_ = false;
    bool gmemBinCorners_ = false;   // (setGmemBinning(2): corner passes binned too)
    uint8_t passSync_ = 0;
    bool gmemTileWfi_ = true;
    bool gmemClear2d_ = false;
    bool gmemMsaa_ = false;
    bool nullFsTextures_ = false;
    bool fullState_ = envFullState();
    uint32_t dirtyGroups_ = envDirtyGroups();
    uint32_t gmemClears_ = 0, gmemClearWords_[kMaxColorOutputs][4] = {};   // (draw's, for the pass it opens)
    // The Clears the pass opened last left undone (gmem_clear2d: a DontCare store, no bin) and that pass, kept here rather than on the
    // open pass: a pass closed in the middle of an encoder (freshen's copy, a dispatch) is gone before the draw that goes on would see
    // them. The next pass opened takes them -- does them in its head if it Loads those attachments -- and they are dropped then.
    RenderPass pendingFillPass_;
    uint32_t pendingFill_ = 0;
    std::string gmemWhy_;
    std::unordered_map<uint64_t, uint32_t> ordinals_;   // passes opened so far into each kind of target
    mutable std::vector<PassTime> timedCache_;
    mutable bool timedCached_ = false;
    std::vector<PassTime> profiled_;   // as recorded; us filled in by passTimes from the stamps
    std::shared_ptr<Buffer> profileStamps_;
    // the counter into stamp slot SLOT (two a pass: start, end), when profiling and there is room
    void stamp(uint32_t slot);
    void stampStart(PassKind kind, uint32_t width, uint32_t height);
    void stampEnd();
    uint32_t skipped_ = 0;
    std::string lastSkipped_;
    // dispatch and dispatchIndirect: GROUPS, or (GROUPS null) the counts at OFFSET of ARGS
    bool dispatchAny(const Kernel& kernel, const uint32_t* groups, const Buffer* args, uint64_t offset, const uint32_t* local, const Bindings& bindings,
                     const uint32_t* immediates, const compute::Options& options);
    // the end of it, however it ends: the status, the handlers (which see that status), and only then the waiters
    void finish(Status s, bool recycle = true);
    // finish's two halves (see command.cpp): the GPU's end of the buffer, and the completion handlers followed by the waiters' wake
    void completeGpu(Status s, bool recycle);
    void runHandlers();
    // (a buffer used twice in a row, as a draw's target and tables are, once: Gpu::submit merges a buffer's uses)
    void use(const Buffer& b, bool write) {
        const Bo* bo = &b.bo();
        for (const BoUse& u : usesRecent_) {
            if (u.bo == bo && u.write == write) return;
        }
        usesRecent_[usesNext_++ & 7] = BoUse{bo, write};
        uses_.push_back(BoUse{bo, write});
    }
    static bool recentlyKept(const void* (&ring)[8], uint8_t& next, const void* p) {
        for (const void* r : ring) {
            if (r == p) return true;
        }
        ring[next++ & 7] = p;
        return false;
    }
    // what uses_, kept_ and keptAny_ have just been given, forgotten when they are emptied (a buffer's address may come
    // back, for another)
    void forgetRecent() {
        for (const void*& r : keptRecent_) r = nullptr;
        for (const void*& r : keptAnyRecent_) r = nullptr;
        for (BoUse& u : usesRecent_) u = BoUse{nullptr, false};
    }
public:
    // What each register written in a pass holds, for appendDeduped: a draw writes some 500 of them and almost all
    // hold their value already, so each is looked up once. A register is a page of 256 and a slot in it: two loads
    // and a bit, no hash (registers a draw writes lie close together, a few dozen pages in all, so a pass touches a few
    // cache lines of them where a hash scattered each one; the open-addressed table before this was a quarter of a
    // draw's time on the phone, and std::unordered_map's find and insert before it most of 20 us)
    class RegShadow {
    public:
        // whether REG held VALUE; it holds VALUE from now on
        bool hold(uint32_t reg, uint32_t value) {
            const uint32_t pageNo = reg >> kPageBits;
            Page* p = pageNo < pages_.size() ? pages_[pageNo].get() : nullptr;
            if (p == nullptr) p = newPage(pageNo);
            if (!p->listed) {
                p->listed = true;
                touched_.push_back(p);
            }
            const uint32_t slot = reg & (kPageSize - 1);
            const uint64_t bit = uint64_t(1) << (slot & 63);
            uint64_t& valid = p->valid[slot >> 6];
            const bool same = (valid & bit) != 0 && p->values[slot] == value;
            valid |= bit;
            p->values[slot] = value;
            return same;
        }
        void clear() {
            for (Page* p : touched_) {
                for (uint64_t& v : p->valid) v = 0;
                p->listed = false;
            }
            touched_.clear();
        }
    private:
        static constexpr uint32_t kPageBits = 8, kPageSize = 1u << kPageBits;
        struct Page {
            uint32_t values[kPageSize];
            uint64_t valid[kPageSize / 64];
            bool listed;
        };
        Page* newPage(uint32_t pageNo) {
            if (pageNo >= pages_.size()) pages_.resize(pageNo + 1);
            if (pages_[pageNo] == nullptr) {
                pages_[pageNo].reset(new Page());
            }
            return pages_[pageNo].get();
        }
        std::vector<std::unique_ptr<Page>> pages_;
        std::vector<Page*> touched_;
    };

private:
    // the pass draws are joining (render.cpp: draw), closed by its tail before anything else is recorded or it is submitted
    struct OpenPass {
        RenderPass pass;
        render::Options options;
        uint64_t table;   // the GPU address of the pass's table: a piece (below), kept by the command buffer
        RegShadow regs;   // what each register written in the pass holds (render.cpp: appendDeduped)
        render::GroupCache groups;   // the register groups' state in what REGS covers (render.hpp GroupCache; render.cpp: draw)
        // A pass drawn in GMEM (gmemPlan and every draw gmemDrawOk) is recorded rather than streamed: its draws gather
        // in BODIES, deduplicated among themselves from nothing (BODY_REGS) since each tile replays them after the
        // tile's own register writes, and closePass puts them in the tiles.
        bool gmem = false;
        render::GmemPlan plan;
        pm4::Stream bodies;
        RegShadow bodyRegs;
        render::GroupCache bodyGroups;   // ...in what BODY_REGS covers
        // what the draws touch: the render area (X0 Y0 X1 Y1, the union of render::drawArea's) and the attachments they
        // write and read (a framebuffer fetch), as masks -- what closePass tiles, loads and stores
        uint32_t area[4] = {~0u, ~0u, 0, 0};
        uint32_t written = 0, read = 0;
        // closed for a draw the tiles cannot replay, and the same pass going on in sysmem after it: what the tiles wrote
        // is stored whatever the store action, as the rest of the pass draws on over it (a DontCare or memoryless
        // attachment is undefined after the pass, not in the middle of it: CoreAnimation's path mask)
        bool goesOn = false;
        // Both ways at once (setGmemMinDraws): the draws gathered for tiles in BODIES and, beside them, as a sysmem pass in
        // SYS_STREAM (its head included, deduplicated through REGS), the GMEM head held in HEAD_GMEM; closePass takes the
        // one the pass's draws call for, now that they are known
        bool dual = false;
        pm4::Stream sysStream, headGmem;
        uint32_t clears = 0;        // the attachments a GMEM pass clears in its tiles (render::gmemClearWords), and their words
        uint32_t clearWords[kMaxColorOutputs][4] = {};
        uint64_t kind = 0;          // render::tuneKeyOf the pass and its ordinal in the buffer among passes of that kind
        uint32_t ordinal = 0, draws = 0;
        std::vector<std::pair<uint32_t, int32_t>> marks;   // metal_draw_time: the bodies word each timed draw starts at, and its stamp slot
        uint32_t fetches = 0;       // its draws that read their attachments (a framebuffer fetch): gmemWeight
        uint32_t missed = 0;        // attachments a draw needed that the plan had no bin for (GmemPlan::unplanned): it ended here
        // the resolves the encoder asked for at its end (resolve): attachment I's samples into RESOLVE_TO[I]'s level, by the tiles (RESOLVE_TILE,
        // a mask) or by the 2D engine after the pass; SEALED: no draw joins the pass any more
        bool sealed = false;
        uint32_t resolves = 0, resolveTile = 0;
        const Texture* resolveTo[kMaxColorOutputs] = {};
        uint32_t resolveLevel[kMaxColorOutputs] = {};
        bool lastFetched = false;   // the last draw read its attachments (render::encodeInPass's AFTER_FETCH for the next)
        // the attachments (ORIGIN_DEAD, a mask) this pass goes on over from an earlier one of its encoder that had them dead (GmemPlan::dead),
        // and that one's like: a fetch of one here is noted there (CommandQueue::noteRead), as its own draws' fetches are (render.cpp: drawWith)
        uint64_t originKind = 0;
        uint32_t originOrdinal = 0, originDead = 0;
        // Its memoryless attachments a draw may read in memory (sysmem): valid as it began, cleared or zeroed by its head (ZEROED), or written
        // by a draw since (render.cpp: drawWith, whose draw that reads another begins a pass of its own); and, for metal_mltrace, the
        // attachments every draw wrote and read, whichever way the pass is recorded
        uint32_t mlDefined = 0, zeroed = 0, sysWritten = 0, sysRead = 0;
    };
    void closePass();
    // A linear twin's copies of a compressed render target (dispatchAny) are by the 2D engine and read or written by the
    // kernel through the IBO/texture pipe: before each, what was written before it is flushed (WFI, CACHE_FLUSH_TS, waited
    // for) and the texture caches invalidated, as a draw after a dispatch and a sampled read after a render are.
    bool twinHandOff();
    // the twins this buffer holds (Texture::linearCopy's leases are in keptAny_ until it completes): by compressed texture
    std::vector<std::pair<const Texture*, std::shared_ptr<Texture>>> twinsHeld_;
    // A pass's record, the one closed last kept with its streams' and shadows' memory for the next pass of this buffer:
    // made anew for every pass, its streams grew from nothing to a pass's size each time, and the frees of the large ones
    // went back to the system -- madvise was 8-13% of the window server's time inside draw calls (metal_fps=sample,
    // logs/204443-run.log)
    std::unique_ptr<OpenPass> takePass();
    void retirePass();
    std::unique_ptr<OpenPass> sparePass_;
    // GMEM_ONLY: the pass is tiles alone, so a memoryless attachment with no memory bound has none to use
    void useAttachments(const RenderPass& pass, bool gmemOnly = false);
    std::unique_ptr<OpenPass> open_;
    // A piece of a larger buffer, for a draw's or a dispatch's table and a program's words. A buffer of its own for each
    // was three requests to the kernel for every draw, which on the phone cost about 200 us a draw (probe 9r) while the
    // GPU spent 3 us on it. A piece is the command buffer's: written once, used for writing, kept until completion.
    struct Piece {
        std::shared_ptr<Buffer> buffer;
        uint64_t offset = 0;
        uint64_t gpuAddress() const { return buffer->gpuAddress() + offset; }
        uint8_t* contents() const { return static_cast<uint8_t*>(buffer->contents()) + offset; }
    };
    // ZERO: the bytes are zeros when handed out; false for a user that writes every word the GPU reads of it
    bool piece(uint64_t bytes, Piece* out, std::string* why, bool zero = true);
    std::shared_ptr<Buffer> slab_;
    uint64_t slabUsed_ = 0;
    bool slabFresh_ = true;   // slab_ is new from the kernel (zeros), not one the pool gave back
    std::vector<std::shared_ptr<Buffer>> slabs_;   // every slab this buffer took, given back to the queue when it is done
    // A program's words where they are already in this command buffer, so that every draw with the program does not
    // upload them again. Found by the caller's pointer, but taken only when the words still look the same: the pointer
    // is the caller's to free and reuse. They are compared at every 64th word and the last, not all: the whole compare,
    // once a draw, was 7-10 us of a draw's 50 on the phone, and CoreAnimation's uber shader is 31 000 words. (The copy
    // compared is a CPU one: reading the piece back is uncached memory.)
    struct Uploaded {
        uint32_t numWords;
        uint64_t sampleHash1;
        uint64_t sampleHash2;
        uint64_t gpuAddress;
    };
    // the GPU address of K's words in this buffer, uploading them when they are not there; 0 with *WHY when out of memory
    uint64_t programAddress(const Kernel& k, std::string* why);
    std::unordered_multimap<const uint32_t*, Uploaded> uploaded_;

    // The queue, kept alive by every command buffer of it: the last reference to a queue may go inside a completed
    // handler (the plug-in's command buffer releasing its queue there), and the buffer still gives its memory back to
    // the queue after that. Let go (by the waiter, under the queue's lock) when the buffer is quarantined: the queue
    // holds those for its life, and the two holding each other would outlive everyone.
    std::shared_ptr<CommandQueue> owner_;
    CommandQueue& queue_;
    std::atomic<Status> status_{kNotEnqueued};
    std::string error_;
    pm4::Stream stream_;
    // a draw's own words before they join the pass (render.cpp: draw), kept from one draw to the next: made anew for
    // every draw, each grew from nothing a word at a time -- nine allocations for a draw's 350 words, and the phone's
    // allocator hands large frees back to the system (madvise), which the samples of a draw call showed beside them
    pm4::Stream drawBody_, drawBodySys_;
    pm4::Stream closeTail_;                // (a pass's tail, closePass)
    pm4::Stream drawHead_, drawHeadSys_;   // (a new pass's head, the batch start and the pass begin: kept like the bodies, cleared by each draw)
    std::vector<uint8_t> drawKey_;   // render.cpp: draw's program key, built here so that its memory is kept
    render::GroupCache newBody_, newSys_;   // a pass's first draw's groups, until the pass's record is taken
    std::vector<BoUse> uses_;
    BoUse usesRecent_[8] = {};
    const void* keptRecent_[8] = {};
    const void* keptAnyRecent_[8] = {};
    uint8_t usesNext_ = 0, keptNext_ = 0, keptAnyNext_ = 0;
    std::vector<std::shared_ptr<const Buffer>> kept_;   // the buffers it uses stay alive until it completes
    std::vector<std::shared_ptr<const void>> keptAny_;
    std::vector<std::function<void(CommandBuffer&)>> handlers_;
    std::mutex lock_;
    std::condition_variable done_;
    bool scheduled_ = false;                            // (under lock_) markScheduled has run
    std::function<void(CommandBuffer&)> scheduledHandler_;   // (under lock_)
    void markScheduled();
    void waitScheduledHandler();
    bool schedRunning_ = false;                         // (under lock_) the scheduled handler is being run, by schedThread_
    std::thread::id schedThread_;
    bool finished_ = false;                             // (under lock_) the handlers have run: waitUntilCompleted returns
    uint32_t fence_ = 0;
    uint64_t faultsAtCommit_ = 0;                       // the GPU's reset count then: one more by completion = given up, not run
    std::unique_ptr<Bo> commands_;
    int64_t committedAt_ = 0, completedAt_ = 0;
    // the buffer's path, for a slow one (microsecond hops; see pathHops): when the caller asked to commit, the submission left (before
    // and after the driver's call), the handlers began; and the kernel's own times for the fence
    int64_t commitCalledAt_ = 0, submitCallAt_ = 0, submitReturnAt_ = 0, handlersAt_ = 0, handlersDoneAt_ = 0;
    HakiosFenceTimes kernelTimes_{};
    int64_t prevFinishFrom_ = 0, prevFinishTo_ = 0;   // when the waiter was busy finishing the buffer before this one (handlers, slabs)
    struct PassEnd { uint32_t words, draws; };
    unsigned overlapDraws_ = 0, earlyDraws_ = 0;     // metal_overlap: draws per early slice, and the draws up to the last one cut
    uint32_t sentWords_ = 0;                         // the words of stream_ already given to the GPU by early slices
    uint64_t overlapSeq_ = 0;                        // the queue's commit count when this buffer began (a commit since = no early slices)
    bool earlySubmitted_ = false;
    std::string earlyError_;                         // (under queue_.lock_) async early-slice submit failure
    std::vector<std::unique_ptr<Bo>> earlyBos_;      // the early slices' memory, until the buffer completes
    std::vector<PassEnd> passEnds_;                  // where each closed pass ends in stream_, and the draws up to there (submit's slices)
    bool haveKernelTimes_ = false;
public:
    int64_t nowNs() const;   // the driver's clock, ns
    void noteCommitCalled(int64_t ns) { if (commitCalledAt_ == 0) commitCalledAt_ = ns; }
    // ms: commit call to the submission's entry; entry to the driver call (the stream copied); the driver call; in the kernel before
    // the ring write (lock and cache flush); the ring write; ring to the core's start; the core's time; the core's end to the interrupt;
    // the interrupt to the waiter's return; the waiter to the handlers. 10 numbers; false when the kernel's times are not known
    bool pathHops(double out[13]) const;   // (10 hops, then the submissions ahead in the ring and of those another program's)
private:
};

// the fence-to-handlers-done latency of every buffer, for the fps line (hakios_metal_handler_report): counters only, any thread
void noteHandlerLatency(int64_t ns);
void takeHandlerStats(uint64_t* n, uint64_t* totalNs, uint64_t* maxNs);

// (metal_async_submit: a wait for a fence that was not yet there, counted for the 5 s line)
void noteAsyncFenceWait();

class CommandQueue : public std::enable_shared_from_this<CommandQueue> {
public:
    // a queue of its own with the driver; nullptr with *why when the driver has none to give. Shared: each of its
    // command buffers holds it too, so it lives until the caller and its last command buffer have let go of it.
    static std::shared_ptr<CommandQueue> make(Gpu& gpu, std::string* why);
    ~CommandQueue();

    std::shared_ptr<CommandBuffer> commandBuffer();
    // boot-arg metal_prewarm (HAKIOS_METAL_PREWARM_MB, window server only): asked by the plug-in when a command buffer of this queue
    // commits a pass into an IOSurface-backed texture -- the queue CoreAnimation renders on, which no label names (its drawables are never
    // presented through -presentDrawable:) -- for the first two queues that do: the pool's
    // thread makes MB / 4 of buffers ahead. Once a queue; a cheap call
    void requestPrewarm();
    // the number of command buffers held in quarantine: ones whose wait timed out with the GPU neither finishing nor
    // reset, their memory never reused (for tests and diagnostics)
    size_t quarantinedCount();
    // at most N buffers of this queue given to the GPU at once (HAKIOS_METAL_INFLIGHT, 0: no limit): a commit past that waits on the
    // queue's thread for the oldest to complete -- latency over depth: a buffer queued behind two others is a frame shown that much late
    void setInflightLimit(unsigned n) { inflightLimit_ = n; }
    int64_t gpuClockNs() { return gpu_.transport().nowNs(); }
    Gpu& gpu() { return gpu_; }
    // the buffers kept for command streams, idle (to see that they are given back and used again)
    size_t idleCommandBuffers();
    // What a draw binds at the slot the front end reserves for Metal's null texture (Kernel: KernelTexture::isNull): a
    // 1x1 RGBA8Unorm texture of zeros, made at the first ask, the same for every draw of the queue. Zero is an
    // assumption, not a reading -- nothing reachable says what Apple's null texture samples as (nir_air.h) -- and this
    // is the one place it lives; a probe may write the texel to see which instructions read it. nullptr with *why.
    std::shared_ptr<Texture> nullTexture(std::string* why);
    // Private memory for a stage that wants BYTES a fiber in the PERWAVE layout: one buffer for every program of the
    // queue, as turnip keeps one a device (tu_setup_pvtmem, tu_shader.cc:2132-2190) -- a buffer a pipeline is 4 MiB for
    // 512 bytes a fiber on this GPU -- grown to the next power of two when a program wants more. A grown-out buffer is
    // kept as long as the queue: a draw recorded against it may still be in flight. The buffer and *OUT its layout;
    // nullptr with *why.
    std::shared_ptr<Buffer> privateMemory(uint32_t bytes, bool perWave, PrivateMemory* out, std::string* why);
    // GMEM or sysmem for a pass into the target at KEY (its memory's address), by what the GPU spent on such passes:
    // each mode's time kept as a running average from the passes' own counter stamps (tuned), the cheaper one taken,
    // the other tried again now and then, sysmem tried first and GMEM next -- turnip's autotune, by time instead of samples.
    // GMEM is no gain for a pass that touches a corner of the screen (its tiles load and store the whole target: 23
    // draws of CoreAnimation took 5 ms so, 0.1 ms in sysmem), nor for one of framebuffer fetches (the texture unit
    // reads GMEM at a quarter of the rate it reads memory: probe "full-screen cost").
    // the visibility streams' memory binned GMEM passes share (render::vscBytes): one is enough, the GPU running one
    // submission at a time and each pass's binning before its tiles; nullptr with *why
    std::shared_ptr<Buffer> vscBuffer(std::string* why);
    // K's words in a buffer of their own (sub-allocated from a 256 KB slab when they fit, 128-byte aligned as the HLSQ
    // preload unit expects), made the first time a command buffer of this queue draws with them and kept for the next:
    // copying them into each command buffer was most of a draw's first cost (CoreAnimation's uber shader is 124 KB, into
    // write-combined memory). Found by the words' pointer and taken only when the full 128-bit hash of the words matches --
    // a freed program's pointer may come back with other words, and then its entry goes. Empty slice with *why.
    struct ProgramSlice { std::shared_ptr<Buffer> buffer; uint64_t gpuAddress = 0; };
    ProgramSlice programSlice(const Kernel& k, std::string* why);
    // A slab for draw tables (CommandBuffer::piece): one a completed command buffer gave back, zeroed as a new one comes,
    // or a new one. The kernel's making of a 256 KB buffer, once every 32 draws, was most of a draw's CPU time on the
    // phone (40 us a draw on a fast core, where the same encoding on the host takes 5).
    // (a slab is not zeroed: CommandBuffer::piece zeroes what it hands out, FRESH says it came new from the kernel)
    std::shared_ptr<Buffer> takeSlab(uint64_t bytes, std::string* why, bool* fresh);
    void giveSlabs(std::vector<std::shared_ptr<Buffer>>* slabs);
    // ...and any other buffer a command buffer makes for itself (a large piece, its counter stamps): BYTES rounded up to
    // a power of two from 4 KB, zeroed; given back the same way, 32 MB of them kept at most
    std::shared_ptr<Buffer> takeBuffer(uint64_t bytes, std::string* why, bool zero = true, bool* fresh = nullptr);
    void giveBuffer(std::shared_ptr<Buffer> b);
    // whether GMEM passes may still be binned: no pass's visibility streams have overrun their pitch (render::kVscOverflowAt,
    // read by checkVsc once a buffer with a binned pass has completed)
    bool binningOk() const { return !vscOverflowed_.load(); }
    void checkVsc();
    bool preferGmem(uint64_t key);
    void tuned(uint64_t key, bool gmem, double us);
    // What tells passes into one kind of target apart: the draws the pass at that place in a command buffer (the Nth into
    // this kind of target) had the last time, which preferGmem's key takes in as a class (a frame of CoreAnimation is
    // the same passes in the same order as the one before it, light or heavy). 0 when not seen yet.
    uint32_t lastDraws(uint64_t kind, uint32_t ordinal);
    // ...and the most it had in the times since its peak, the peak let go after 16 times below it: a pass that is heavy
    // only now and then (CoreAnimation's: light frames between the heavy ones of an animation) counts as heavy
    uint32_t peakDraws(uint64_t kind, uint32_t ordinal);
    void noteDraws(uint64_t kind, uint32_t ordinal, uint32_t draws);
    // ...and the attachments it touched (a mask) in any of its last kLikelyTimes times drawn for tiles: those its GMEM is
    // shared among as it opens (render::gmemPlan's LIKELY). ~0u when not seen yet: all of them. An attachment touched
    // now and then keeps its bin, and one touched for the first time ends its pass there once (GmemPlan::unplanned).
    static constexpr uint32_t kLikelyTimes = 16;
    uint32_t likelyTouched(uint64_t kind, uint32_t ordinal);
    void noteTouched(uint64_t kind, uint32_t ordinal, uint32_t touched);
    // ...and the attachments a draw of it has ever read (a framebuffer fetch): ~0u when not seen yet. One never read and
    // never stored is written for nothing (GmemPlan::dead); once read, it never is again.
    uint32_t everRead(uint64_t kind, uint32_t ordinal);
    void noteRead(uint64_t kind, uint32_t ordinal, uint32_t read);


private:
    friend class CommandBuffer;
    CommandQueue(Gpu& gpu, uint32_t id) : hold_(gpu), gpu_(gpu), id_(id) {}
    // The pool kept stocked with 256 KB slabs by a thread of its own (HAKIOS_METAL_PREFILL=0 turns it off): a slab made in a draw
    // call was a kernel allocation and first-touch faults of write-combined memory inside the window server's frame; made here
    // they are touched before anyone needs them. Asked to add WANT more when the pool runs low.
    void warmer();
    void prewarm(uint64_t bytes);       // (the warmer's: runs prewarmWork on a thread of its own at background QoS and joins it)
    void prewarmWork(uint64_t bytes);
    void releaseWarmedIfLow();   // (the warmer's, every few seconds while it holds buffers made ahead)
    void dropWarmedLocked(std::vector<std::shared_ptr<Buffer>>& gone);   // (under poolLock_) made-ahead buffers moved to GONE, to be freed after the unlock
    void wantSlabs(unsigned n);
    void submit(std::shared_ptr<CommandBuffer> cb);
    void waitEarly(CommandBuffer& cb);   // a buffer that fails after early slices: the GPU is done with them before anything is freed
    void waiter(const std::shared_ptr<bool>& orphaned);
    // metal_async_submit (HAKIOS_METAL_ASYNC_SUBMIT, default off): commit hands the buffer to the queue's submitter thread, which makes the
    // driver calls in commit order; issue is what a commit does from the driver call on, on the committing thread or the submitter's
    struct Pending { std::shared_ptr<CommandBuffer> cb; std::vector<std::pair<uint32_t, uint32_t>> runs; std::vector<std::vector<std::pair<uint32_t, uint32_t>>> sliceRuns; int64_t pushedAt = 0; };
    void submitter(const std::shared_ptr<bool>& orphaned);
    void issue(std::shared_ptr<CommandBuffer> cb, std::unique_lock<std::mutex>& g, const std::vector<std::pair<uint32_t, uint32_t>>& runs,
               const std::vector<std::vector<std::pair<uint32_t, uint32_t>>>& sliceRuns, bool async);
    bool asyncSubmit_ = false;
    std::deque<Pending> pending_;        // (under lock_) committed, not yet in the driver
    size_t pendingSubmits_ = 0;          // (under lock_) those and the one being submitted
    std::condition_variable submitCv_;
    std::shared_ptr<bool> orphanedSubmit_ = std::make_shared<bool>(false);
    std::thread submitThread_;
public:
    // Off again: returns when everything pending has gone to the driver, and a synchronous commit waits for those too, so the order of the
    // commits is kept across the switch. Not from the submitter's own thread (a handler of the core: it would wait for itself).
    void setAsyncSubmit(bool on) {
        std::unique_lock<std::mutex> g(lock_);
        asyncSubmit_ = on;
        if (!on && submitThread_.get_id() != std::this_thread::get_id()) changed_.wait(g, [this] { return quit_ || pendingSubmits_ == 0; });
    }
    bool asyncSubmit() { std::lock_guard<std::mutex> g(lock_); return asyncSubmit_; }
    void setOverlapAsync(bool on) { std::lock_guard<std::mutex> g(lock_); overlapAsync_ = on; }
private:
    struct EarlySlice {
        std::shared_ptr<CommandBuffer> cb;
        std::unique_ptr<Bo> bo;
        std::vector<std::pair<uint32_t, uint32_t>> runs;
        std::vector<BoUse> uses;
    };
    void earlySubmitter(const std::shared_ptr<bool>& orphaned);
    void drainEarly(std::unique_lock<std::mutex>& g);
    bool overlapAsync_ = false;
    std::deque<EarlySlice> earlyQueue_;
    size_t earlyPending_ = 0;
    std::condition_variable earlyCv_;
    std::shared_ptr<bool> orphanedEarly_ = std::make_shared<bool>(false);
    std::thread earlyThread_;
    std::unique_ptr<Bo> takeCommandBo(size_t bytes, int* error);

    Gpu::QueueHold hold_;   // first: let go after every other member, the last of them to touch the Gpu
    Gpu& gpu_;
    std::shared_ptr<Texture> null_;   // (under lock_) nullTexture's
    std::shared_ptr<Buffer> vsc_;     // (under lock_) vscBuffer's
    // (under poolLock_, a lock of its own: a command buffer gives its stamps back as it is destroyed, which can be under
    // lock_ -- the queue letting go of the last one in flight -- and lock_ there was the window server hung at boot)
    std::mutex poolLock_;
    std::thread warm_;
    std::mutex warmLock_;
    std::condition_variable warmCv_;
    unsigned warmWant_ = 0;
    uint64_t prewarmBytes_ = 0;   // (under warmLock_) metal_prewarm: bytes of slabs and bigger buffers the warmer is to make ahead, once
    std::unordered_map<uint64_t, unsigned> warmed_;   // (under poolLock_) by size: how many of the first entries of freeBuffers_[size] were made ahead (not yet used)
    bool warmQuit_ = false;
    std::atomic<bool> prewarmAsked_{false}, warmedAny_{false}, releaseAsked_{false};   // (warmedAny_: warmed_ is not empty, set under poolLock_)
    std::unordered_map<uint64_t, std::vector<std::shared_ptr<Buffer>>> freeBuffers_;   // by size: giveSlabs', giveBuffer's
    uint64_t freeBytes_ = 0;
    unsigned inflightLimit_ = 0;
    std::atomic<uint64_t> commitSeq_{0};       // commits so far (under lock_ when raised): early slices keep the queue's commit order
    void submitEarly(CommandBuffer& cb);       // a closed pass's words given to the GPU before the commit (metal_overlap)
    unsigned splitDraws_ = 0;                  // HAKIOS_METAL_SPLIT_DRAWS: a buffer's passes given to the GPU in slices of about this many draws
    int64_t finishFrom_ = 0, finishTo_ = 0;    // the waiter's last finish() (the next buffer's notice waits behind it)
    struct Resident { uint32_t numWords = 0; uint64_t hash1 = 0; uint64_t hash2 = 0; ProgramSlice slice; };
    std::mutex programLock_;
    std::shared_ptr<Buffer> programSlab_;
    uint64_t programSlabUsed_ = 0;
    std::unordered_multimap<const uint32_t*, Resident> resident_;   // (under programLock_) programSlice's
    uint64_t residentBytes_ = 0;
    std::atomic<bool> vscOverflowed_{false};
    std::vector<std::shared_ptr<Buffer>> private_[2];   // (under lock_) privateMemory's, by layout, the last the current one
    uint32_t privatePerFiber_[2] = {0, 0};
    uint32_t id_;
    std::mutex lock_;
    struct Tune { double us[2] = {0, 0}; uint32_t runs[2] = {0, 0}; uint32_t passes = 0; };
    std::unordered_map<uint64_t, Tune> tune_;   // (under lock_) preferGmem's, by target
    std::unordered_map<uint64_t, uint32_t> lastDraws_;   // (under lock_) noteDraws', by kind and ordinal
    struct Peak { uint32_t draws = 0, below = 0; };
    std::unordered_map<uint64_t, Peak> peakDraws_;        // (under lock_) noteDraws' too: peakDraws'
    // (under lock_) noteTouched's, by kind and ordinal: how many times noted, and for each attachment the count at the
    // last time it was touched (0: never)
    struct Touched { uint32_t times = 0; uint32_t at[kMaxColorOutputs] = {}; uint32_t everRead = 0; };
    std::unordered_map<uint64_t, Touched> touched_;
    std::condition_variable changed_;
    std::deque<std::shared_ptr<CommandBuffer>> inFlight_;
    // (under lock_) command buffers whose wait timed out with the GPU neither finishing nor reset: it may still be
    // reading their memory, so they are held here for the queue's life -- never freed, never returned to a pool
    std::vector<std::shared_ptr<CommandBuffer>> quarantined_;
    std::vector<std::unique_ptr<Bo>> idle_;
    // (under lock_) command buffers' streams' memory, given back at submit for the next command buffer (pm4::Stream::release)
    std::vector<std::vector<uint32_t>> spareStreams_;
    // (under lock_) the passes' records the committed command buffers kept with their streams', shadows' and group caches' memory
    // (CommandBuffer::retirePass), for the next buffers' passes: the first pass of every buffer made all of it anew
    std::vector<std::unique_ptr<CommandBuffer::OpenPass>> sparePasses_;
    // (under lock_) the group caches of a pass's first draw (CommandBuffer::newBody_, newSys_) of a committed buffer, with their entries
    render::GroupCache spareNewBody_, spareNewSys_;
    bool haveSpareNew_ = false;
    std::unique_ptr<CommandBuffer::OpenPass> takeSparePass() {
        std::lock_guard<std::mutex> g(lock_);
        if (sparePasses_.empty()) return nullptr;
        std::unique_ptr<CommandBuffer::OpenPass> p = std::move(sparePasses_.back());
        sparePasses_.pop_back();
        return p;
    }
    bool quit_ = false;
    // set by the destructor when it runs on the waiter's own thread (the last reference let go there), which it cannot
    // join: the thread is detached and the waiter, which holds this flag and not the queue, returns at once
    std::shared_ptr<bool> orphaned_ = std::make_shared<bool>(false);
    std::thread thread_;
    // HAKIOS_METAL_HANDLER_THREAD (boot-arg metal_handler_thread; default on when metal_wprio is set): the waiter hands a completed buffer
    // to this thread, which runs its completion handlers in commit order, and the waiter does not wait for them. Everything the
    // thread uses is in HS_, which it holds itself: it never touches the queue except through the buffers it was given (each holds
    // the queue), so a queue freed inside its last handler -- on this thread -- has nothing of its own left to read here.
    struct HandlerItem { std::shared_ptr<CommandBuffer> cb; std::shared_ptr<CommandQueue> self; };
    struct HandlerState {
        std::mutex m;
        std::condition_variable cv;
        std::deque<HandlerItem> q;
        bool quit = false;
    };
    static void handlerLoop(std::shared_ptr<HandlerState> hs);
    std::shared_ptr<HandlerState> hs_;   // null: the waiter runs the handlers itself
    std::thread handlerThread_;
};

}  // namespace hakios::metal

// The Metal model against the fake GPU, which runs the packets: what a blit leaves in memory, the order of
// completion, the states, and the refusals.
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <random>
#include <set>
#include <thread>

#include "hakios-metal/a6xx.hpp"
#include "hakios-metal/command.hpp"
#include "hakios-metal/fake_gpu.hpp"
#include "test.hpp"

using namespace hakios::metal;

namespace {
struct Rig {
    explicit Rig(bool async = false, uint32_t delayUs = 0, bool recovers = true) {
        auto f = std::make_unique<FakeGpu>(async, delayUs, recovers);
        fake = f.get();
        gpu = std::make_unique<Gpu>(std::move(f));
        std::string why;
        queue = CommandQueue::make(*gpu, &why);
    }
    ~Rig() {
        queue.reset();
    }
    FakeGpu* fake;
    std::unique_ptr<Gpu> gpu;
    std::shared_ptr<CommandQueue> queue;
};

std::shared_ptr<Buffer> buffer(Rig& r, uint64_t n) {
    std::string why;
    auto b = newBuffer(*r.gpu, n, &why);
    CHECK(b != nullptr);
    return b;
}
}  // namespace

TEST(gpu_params) {
    // what the kernel answers (hakios: bsd/dev/hakios.adreno.c, hakios_gpu_parameter), written here from that source by
    // hand, so that the fake and this test are two readings of it and not one
    Rig r;
    uint64_t v = 0;
    CHECK_EQ(r.gpu->param(kParamGpuId, &v), 0);
    CHECK_EQ(v, 0ull);                                      // "GPU_ID: none, the chip ID says it"
    CHECK_EQ(r.gpu->param(kParamChipId, &v), 0);
    CHECK_EQ(uint32_t(v), a6xx::kChipId);                   // GPU_CHIP_ID (dt qcom,chipid) ...
    CHECK_EQ(v >> 32, FakeGpu::kSpeedBin);                  // ... "with the speed bin above it"
    CHECK_EQ(r.gpu->chipId(), a6xx::kChipId);
    CHECK_EQ(r.gpu->param(kParamGmemSize, &v), 0);
    CHECK_EQ(v, 512ull * 1024);
    CHECK_EQ(r.gpu->param(kParamMaxFreq, &v), 0);
    CHECK_EQ(v, 550000000ull);                              // core_khz * 1000, the default clock
    CHECK_EQ(r.gpu->param(kParamFaults, &v), 0);
    CHECK_EQ(v, 0ull);
    CHECK_EQ(r.gpu->param(kParamPriorities, &v), 0);
    CHECK_EQ(v, 1ull);
    CHECK_EQ(r.gpu->param(kParamHighestBankBit, &v), 0);
    CHECK_EQ(v, 14ull);
    CHECK_EQ(r.gpu->param(kParamUbwcSwizzle, &v), 0);
    CHECK_EQ(v, 6ull);
    CHECK_EQ(r.gpu->param(kParamMacrotileMode, &v), 0);
    CHECK_EQ(v, (a6xx::kA618 ? 0ull : 1ull));                 // Mesa's macrotile_mode: 0 on the A618 (freedreno_devices.py), 1 on the A635
    CHECK_EQ(r.gpu->param(0x0e, &v), EINVAL);               // VA_START: "addresses are ours to give"
    CHECK_EQ(r.gpu->param(0x0f, &v), EINVAL);               // VA_SIZE
    CHECK_EQ(r.gpu->param(0x99, &v), EINVAL);
}

TEST(copy_moves_the_bytes) {
    Rig r;
    auto a = buffer(r, 1 << 20), b = buffer(r, 1 << 20);
    std::mt19937 rng(7);
    auto* pa = static_cast<uint32_t*>(a->contents());
    for (size_t i = 0; i < (1 << 18); i++) pa[i] = rng();
    memset(b->contents(), 0, 1 << 20);
    auto cb = r.queue->commandBuffer();
    CHECK(cb->copy(*a, 4096, *b, 8192, 500000));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    CHECK(memcmp(static_cast<uint8_t*>(b->contents()) + 8192, static_cast<uint8_t*>(a->contents()) + 4096, 500000) == 0);
    // nothing before or after the copied range was touched
    auto* pb = static_cast<uint8_t*>(b->contents());
    bool clean = true;
    for (size_t i = 0; i < 8192; i++) clean = clean && pb[i] == 0;
    for (size_t i = 8192 + 500000; i < (1 << 20); i++) clean = clean && pb[i] == 0;
    CHECK(clean);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

TEST(fill_any_length) {
    Rig r;
    auto b = buffer(r, 1 << 20);
    for (uint64_t len : {4ull, 64ull, 256ull, 260ull, 4096ull, 65540ull, 999996ull}) {
        memset(b->contents(), 0x11, 1 << 20);
        auto cb = r.queue->commandBuffer();
        CHECK(cb->fill(*b, 16, len, 0xa5));
        cb->commit();
        cb->waitUntilCompleted();
        auto* p = static_cast<uint8_t*>(b->contents());
        bool ok = p[15] == 0x11 && p[16 + len] == 0x11;
        for (uint64_t i = 16; i < 16 + len; i++) ok = ok && p[i] == 0xa5;
        CHECK(ok);
    }
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// A command buffer of more words than one CP_INDIRECT_BUFFER counts (IB_SIZE: 20 bits, 0xfffff words): 180 000 fills
// of a word each, six words of stream apiece, some 1.08 million words. Handed over as one IB, the command processor ran
// its size modulo 2^20 (the fake faults such an IB, as the GPU would cut it); as IBs cut between packets every fill
// lands. The control: the words before the first fill's and after the last one's are left as they were.
TEST(a_command_buffer_longer_than_one_indirect_buffer_runs_whole) {
    Rig r;
    constexpr uint32_t kFills = 180000;
    auto b = buffer(r, 4ull * (kFills + 2));
    memset(b->contents(), 0x11, 4ull * (kFills + 2));
    auto cb = r.queue->commandBuffer();
    bool recorded = true;
    for (uint32_t i = 0; i < kFills; i++) recorded = cb->fill(*b, 4ull * (i + 1), 4, uint8_t(i % 251 + 1)) && recorded;
    CHECK(recorded);
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
    const auto* p = static_cast<const uint8_t*>(b->contents());
    uint32_t wrong = 0;
    for (uint32_t i = 0; i < kFills; i++) wrong += p[4ull * (i + 1)] != uint8_t(i % 251 + 1) || p[4ull * (i + 1) + 3] != uint8_t(i % 251 + 1);
    CHECK_EQ(wrong, 0u);
    CHECK(p[0] == 0x11 && p[3] == 0x11 && p[4ull * (kFills + 1)] == 0x11);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

TEST(copy_then_fill_in_one_buffer_keeps_order) {
    Rig r;
    auto a = buffer(r, 4096), b = buffer(r, 4096);
    memset(a->contents(), 0x5a, 4096);
    auto cb = r.queue->commandBuffer();
    CHECK(cb->fill(*b, 0, 4096, 0x00));
    CHECK(cb->copy(*a, 0, *b, 1024, 1024));
    CHECK(cb->fill(*b, 1536, 256, 0xff));
    cb->commit();
    cb->waitUntilCompleted();
    auto* p = static_cast<uint8_t*>(b->contents());
    CHECK_EQ(p[1023], 0x00);
    CHECK_EQ(p[1024], 0x5a);
    CHECK_EQ(p[1535], 0x5a);
    CHECK_EQ(p[1536], 0xff);
    CHECK_EQ(p[1791], 0xff);
    CHECK_EQ(p[1792], 0x5a);
    CHECK_EQ(p[2048], 0x00);
}

TEST(unaligned_copies_go_through_the_2d_engine_byte_for_byte) {
    Rig r;
    auto a = buffer(r, 65536), b = buffer(r, 65536);
    auto* pa = static_cast<uint8_t*>(a->contents());
    auto* pb = static_cast<uint8_t*>(b->contents());
    // every byte of the source its own (a period of 251, prime, so no shift of a few bytes lands on the same values)
    for (uint32_t i = 0; i < 65536; i++) pa[i] = uint8_t(i % 251 + 1);
    memset(pb, 0xee, 65536);
    auto cb = r.queue->commandBuffer();
    CHECK(cb->copy(*a, 1, *b, 70, 37));          // across a 64-byte line, source and destination at different offsets in it
    CHECK(cb->copy(*a, 3, *b, 1029, 20000));     // longer than one row of the engine (0x4000 texels)
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    CHECK_EQ(r.fake->stats().faults, 0u);
    CHECK(memcmp(pb + 70, pa + 1, 37) == 0);
    CHECK(memcmp(pb + 1029, pa + 3, 20000) == 0);
    // the bytes on either side of each range are what they were
    CHECK_EQ(pb[69], 0xee);
    CHECK_EQ(pb[107], 0xee);
    CHECK_EQ(pb[1028], 0xee);
    CHECK_EQ(pb[21029], 0xee);
}

TEST(copies_outside_a_buffer_and_unaligned_fills_are_refused) {
    Rig r;
    auto a = buffer(r, 4096), b = buffer(r, 4096);
    auto cb = r.queue->commandBuffer();
    CHECK(!cb->copy(*a, 0, *b, 4000, 200));  // past the end
    std::atomic<int> handled{0};
    cb->addCompletedHandler([&](CommandBuffer& c) { handled += c.status() == CommandBuffer::kError ? 1 : 100; });
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kError);
    CHECK(!cb->error().empty());
    CHECK_EQ(handled.load(), 1);
    CHECK_EQ(r.fake->stats().submits, 0u);    // nothing of it reached the GPU
    auto cb2 = r.queue->commandBuffer();
    CHECK(!cb2->fill(*b, 2, 4, 0));
}

TEST(handlers_run_in_commit_order_while_the_gpu_is_behind) {
    Rig r(true, 200);
    auto b = buffer(r, 65536);
    std::vector<int> order;
    std::mutex m;
    std::vector<std::shared_ptr<CommandBuffer>> all;
    r.fake->pause();
    for (int i = 0; i < 40; i++) {
        auto cb = r.queue->commandBuffer();
        cb->fill(*b, 4 * i, 4, uint8_t(i));
        cb->addCompletedHandler([&, i](CommandBuffer&) {
            std::lock_guard<std::mutex> g(m);
            order.push_back(i);
        });
        cb->commit();
        CHECK(cb->status() == CommandBuffer::kScheduled);   // committed and handed over, the GPU not done
        all.push_back(cb);
    }
    r.fake->resume();
    all.back()->waitUntilCompleted();
    // the last one done means every one before it is done, with its handler run
    for (auto& cb : all) cb->waitUntilCompleted();
    CHECK_EQ(order.size(), size_t(40));
    bool inOrder = true;
    for (int i = 0; i < int(order.size()); i++) inOrder = inOrder && order[i] == i;
    CHECK(inOrder);
    auto* p = static_cast<uint8_t*>(b->contents());
    CHECK_EQ(p[4 * 39], 39);
}

TEST(command_memory_is_used_again) {
    Rig r(true);
    auto b = buffer(r, 4096);
    for (int i = 0; i < 100; i++) {
        auto cb = r.queue->commandBuffer();
        cb->fill(*b, 0, 4096, uint8_t(i));
        cb->commit();
        cb->waitUntilCompleted();
    }
    // one command stream's buffer, taken back after every completion: not a hundred of them
    CHECK(r.queue->idleCommandBuffers() <= 2);
    CHECK(r.fake->liveBuffers() <= 4);
}

TEST(buffers_are_given_back) {
    Rig r;
    {
        auto a = buffer(r, 1 << 16);
        auto b = buffer(r, 1 << 16);
        CHECK(r.fake->liveBuffers() >= 2);
    }
    CHECK_EQ(r.fake->liveBuffers(), 0u);
}

namespace hakios::metal { std::shared_ptr<Buffer> newAppBuffer(Gpu& gpu, uint64_t length, std::string* why); }

// metal_buf_recycle (default on): an application's buffer comes from the memory an earlier one gave back (a size class, no kernel call),
// and is zeroed as Metal promises; the one that is not from the cache is the kernel's, zero already
TEST(an_application_buffer_comes_again_from_the_cache_and_is_zeroed) {
    Rig r;
    std::string why;
    const uint64_t before = r.gpu->recycleStats(false).hits;
    uint8_t* first = nullptr;
    {
        auto a = newAppBuffer(*r.gpu, 100000, &why);
        CHECK(a != nullptr);
        CHECK_EQ(a->length(), 100000ull);
        first = static_cast<uint8_t*>(a->contents());
        memset(first, 0xab, 100000);
    }
    auto b = newAppBuffer(*r.gpu, 110000, &why);   // (the same class: 112 KB)
    CHECK(b != nullptr);
    CHECK_EQ(b->length(), 110000ull);
    CHECK(r.gpu->recycleStats(false).hits > before);
    const uint8_t* p = static_cast<const uint8_t*>(b->contents());
    bool zero = true;
    for (uint64_t i = 0; i < 110000; i++) zero = zero && p[i] == 0;
    CHECK(zero);
    // a small one (one page) is kept too, and found again
    const uint64_t hits = r.gpu->recycleStats(false).hits;
    { auto s = newAppBuffer(*r.gpu, 100, &why); memset(s->contents(), 0x55, 100); }
    auto t = newAppBuffer(*r.gpu, 3000, &why);
    CHECK(r.gpu->recycleStats(false).hits > hits);
    CHECK_EQ(static_cast<const uint8_t*>(t->contents())[0], 0);
    CHECK_EQ(static_cast<const uint8_t*>(t->contents())[99], 0);
}

// the list of buffers a submission names is each buffer once, the command buffer first, read and write merged -- long lists too (the
// submit builds them with a table, not a scan, past 24 uses)
TEST(a_long_list_of_uses_names_each_buffer_once) {
    Rig r;
    auto cb = r.queue->commandBuffer();
    std::vector<std::shared_ptr<Buffer>> bufs;
    for (int i = 0; i < 80; i++) bufs.push_back(buffer(r, 4096));
    for (int i = 0; i < 80; i++) CHECK(cb->fill(*bufs[size_t(i)], 0, 4096, uint8_t(i + 1)));
    for (int i = 0; i < 80; i++) CHECK(cb->fill(*bufs[size_t(79 - i)], 16, 64, uint8_t(0xf0)));   // (every buffer used twice)
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    for (int i = 0; i < 80; i++) {
        CHECK_EQ(static_cast<uint8_t*>(bufs[size_t(i)]->contents())[0], uint8_t(i + 1));
        CHECK_EQ(static_cast<uint8_t*>(bufs[size_t(i)]->contents())[16], 0xf0);
    }
}

TEST(a_bad_stream_is_a_hang_the_kernel_resets_the_gpu_for) {
    // a packet the real GPU hangs on, with the kernel's gpu_recover=1: the hung submission's own wait fails, FAULTS
    // counts the reset, and the GPU takes work again
    Rig r;
    int e = 0;
    auto bo = r.gpu->newBo(4096, 0, &e);
    auto* w = static_cast<uint32_t*>(bo->cpu());
    w[0] = pm4::type7(0x7f, 0) ^ (1u << 15);   // parity broken
    uint32_t fence = 0;
    CHECK_EQ(r.gpu->submit(0, *bo, 0, 1, {}, &fence), 0);
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), ETIMEDOUT);
    CHECK_EQ(r.fake->stats().faults, 1u);
    CHECK_EQ(r.gpu->faults(), 1ull);
    w[0] = pm4::type7(pm4::kNop, 0);
    CHECK_EQ(r.gpu->submit(0, *bo, 0, 1, {}, &fence), 0);
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
    CHECK_EQ(r.gpu->faults(), 1ull);
}

TEST(a_command_buffer_behind_a_hang_is_given_up_not_run) {
    // The reset gives up everything the GPU had been given: the fence word is set to the last submission's number, so
    // a command buffer behind the hung one completes without having run. It must say so, not claim completion over
    // memory it never touched (two zero buffers were once counted as a match that way).
    Rig r(true);
    auto b = buffer(r, 4096);
    memset(b->contents(), 0, 4096);
    r.fake->pause();
    int e = 0;
    auto bad = r.gpu->newBo(4096, 0, &e);
    static_cast<uint32_t*>(bad->cpu())[0] = pm4::type7(0x7f, 0) ^ (1u << 15);
    uint32_t fence = 0;
    CHECK_EQ(r.gpu->submit(0, *bad, 0, 1, {}, &fence), 0);   // first in the ring: hangs
    auto cb = r.queue->commandBuffer();                        // behind it
    CHECK(cb->fill(*b, 0, 4096, 0xee));
    cb->commit();
    // (a real hang is found by the kernel's hang check after hundreds of milliseconds, so the wait of the one behind it is a long one:
    // metal_fault_poll, on by default, asks for the reset count after a wait of more than 20 ms. The fake resets at once, so the wait
    // is made as long here.)
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    r.fake->resume();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kError);
    CHECK(cb->error().find("given up") != std::string::npos);
    CHECK_EQ(static_cast<uint8_t*>(b->contents())[0], 0);     // and indeed nothing of it ran
    CHECK_EQ(r.gpu->faults(), 1ull);
    // committed after the reset: runs
    auto cb2 = r.queue->commandBuffer();
    CHECK(cb2->fill(*b, 0, 4096, 0xee));
    cb2->commit();
    cb2->waitUntilCompleted();
    CHECK(cb2->status() == CommandBuffer::kCompleted);
    CHECK_EQ(static_cast<uint8_t*>(b->contents())[4095], 0xee);
}

TEST(without_recovery_the_first_hang_ends_every_later_wait) {
    // the kernel without gpu_recover=1: gGPUReported is set by the first wait that times out and never cleared
    Rig r(false, 0, false);
    int e = 0;
    auto bo = r.gpu->newBo(4096, 0, &e);
    auto* w = static_cast<uint32_t*>(bo->cpu());
    w[0] = pm4::type7(0x7f, 0) ^ (1u << 15);
    uint32_t fence = 0;
    CHECK_EQ(r.gpu->submit(0, *bo, 0, 1, {}, &fence), 0);
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), ETIMEDOUT);
    CHECK_EQ(r.gpu->faults(), 0ull);                           // no reset to count
    w[0] = pm4::type7(pm4::kNop, 0);
    CHECK_EQ(r.gpu->submit(0, *bo, 0, 1, {}, &fence), 0);     // still taken, as the ring takes them ...
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), ETIMEDOUT);    // ... and never run
    auto b = buffer(r, 4096);
    auto cb = r.queue->commandBuffer();
    CHECK(cb->fill(*b, 0, 4096, 0x11));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kError);
    CHECK(cb->error().find("without gpu_recover=1") != std::string::npos);
}

TEST(a_hang_with_no_reset_quarantines_the_command_buffers_memory) {
    // Without gpu_recover=1 a wait times out with the GPU neither finishing the work nor reset: it may still be reading
    // the command buffer's command BO, slabs and stamps. They must not go back to a pool for the next buffer to overwrite
    // -- the queue holds the whole command buffer in quarantine instead.
    Rig r(false, 0, false);
    int e = 0;
    auto bo = r.gpu->newBo(4096, 0, &e);
    static_cast<uint32_t*>(bo->cpu())[0] = pm4::type7(0x7f, 0) ^ (1u << 15);   // a packet the GPU hangs on
    uint32_t fence = 0;
    CHECK_EQ(r.gpu->submit(0, *bo, 0, 1, {}, &fence), 0);
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), ETIMEDOUT);   // wedged, no reset
    CHECK_EQ(r.gpu->faults(), 0ull);
    CHECK_EQ(r.queue->quarantinedCount(), size_t(0));
    auto b = buffer(r, 4096);
    auto cb = r.queue->commandBuffer();
    CHECK(cb->fill(*b, 0, 4096, 0x11));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kError);
    CHECK_EQ(r.queue->quarantinedCount(), size_t(1));   // its memory held, not pooled
}

TEST(a_fence_never_handed_out_is_a_hang) {
    // the kernel does not know such a fence: it waits the whole patience, and that is a hang like any other
    Rig r;
    CHECK_EQ(r.gpu->wait(0, 7, 1000000), ETIMEDOUT);
    CHECK_EQ(r.gpu->faults(), 1ull);
}

TEST(big_copies_are_cut_into_packets_the_gpu_takes) {
    Rig r;
    auto a = buffer(r, 16 << 20), b = buffer(r, 16 << 20);
    auto* pa = static_cast<uint32_t*>(a->contents());
    for (size_t i = 0; i < (4u << 20); i++) pa[i] = uint32_t(i * 2654435761u);
    auto cb = r.queue->commandBuffer();
    CHECK(cb->copy(*a, 0, *b, 0, 16 << 20));
    CHECK(cb->fill(*a, 0, 16 << 20, 0x77));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    CHECK_EQ(static_cast<uint32_t*>(b->contents())[(4u << 20) - 1], uint32_t(((4u << 20) - 1) * 2654435761u));
    CHECK_EQ(static_cast<uint8_t*>(a->contents())[(16 << 20) - 1], 0x77);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// --- metal_async_submit -----------------------------------------------------------------------------------------

namespace {
// a fake GPU whose Nth submission the "driver" refuses (EIO), and which records the order of the submissions' first bytes
struct RefusingGpu : FakeGpu {
    RefusingGpu() : FakeGpu(true, 100, true) {}
    int call(uint32_t request, void* data, size_t size) override {
        if (request == kGemSubmit) {
            std::lock_guard<std::mutex> g(m);
            submitters.insert(std::this_thread::get_id());
            if (++calls == refuseAt) return EIO;
        }
        return FakeGpu::call(request, data, size);
    }
    std::mutex m;
    int calls = 0, refuseAt = 0;
    std::set<std::thread::id> submitters;
};
}  // namespace

TEST(async_submit_keeps_commit_order_and_the_scheduled_stage) {
    Rig r(true, 200);
    r.queue->setAsyncSubmit(true);
    CHECK(r.queue->asyncSubmit());
    auto b = buffer(r, 65536);
    std::vector<int> order, scheduledOrder;
    std::mutex m;
    std::vector<std::shared_ptr<CommandBuffer>> all;
    r.fake->pause();
    for (int i = 0; i < 40; i++) {
        auto cb = r.queue->commandBuffer();
        cb->fill(*b, 0, 4, uint8_t(i));   // every one the same word: the last one committed is the one left
        cb->fill(*b, 4 * (i + 1), 4, uint8_t(i));
        cb->addCompletedHandler([&, i](CommandBuffer&) { std::lock_guard<std::mutex> g(m); order.push_back(i); });
        CHECK(cb->onScheduled([&, i](CommandBuffer& c) {
            std::lock_guard<std::mutex> g(m);
            scheduledOrder.push_back(i);
            CHECK(c.status() == CommandBuffer::kScheduled);   // (with its fence: the waiter may take it from here)
        }));
        cb->commit();
        all.push_back(cb);
    }
    // (not asked to wait for a completion: the scheduled stage is what the commit leaves to the submitter, and it does not need the GPU)
    for (auto& cb : all) CHECK(cb->waitUntilScheduled(5000000000ll));
    r.fake->resume();
    for (auto& cb : all) cb->waitUntilCompleted();
    CHECK_EQ(order.size(), size_t(40));
    CHECK_EQ(scheduledOrder.size(), size_t(40));
    bool inOrder = true;
    for (int i = 0; i < 40; i++) inOrder = inOrder && order[i] == i && scheduledOrder[i] == i;
    CHECK(inOrder);
    auto* p = static_cast<uint8_t*>(b->contents());
    CHECK_EQ(p[0], 39);
    CHECK_EQ(p[4 * 40], 39);
    for (auto& cb : all) CHECK(cb->status() == CommandBuffer::kCompleted);
    // a handler on a buffer that is scheduled already is refused (the caller does its work itself)
    CHECK(!all[0]->onScheduled([](CommandBuffer&) {}));
}

TEST(async_submit_refused_submission_ends_in_error_and_later_ones_still_run) {
    auto f = std::make_unique<RefusingGpu>();
    RefusingGpu* fake = f.get();
    fake->refuseAt = 3;
    Gpu gpu(std::move(f));
    std::string why;
    auto q = CommandQueue::make(gpu, &why);
    q->setAsyncSubmit(true);
    auto b = newBuffer(gpu, 4096, &why);
    CHECK(b != nullptr);
    std::vector<std::shared_ptr<CommandBuffer>> all;
    std::atomic<int> scheduledCalls{0}, completedCalls{0};
    for (int i = 0; i < 6; i++) {
        auto cb = q->commandBuffer();
        cb->fill(*b, 4 * i, 4, uint8_t(i + 1));
        cb->onScheduled([&](CommandBuffer&) { scheduledCalls++; });
        cb->addCompletedHandler([&](CommandBuffer&) { completedCalls++; });
        cb->commit();
        all.push_back(cb);
    }
    for (auto& cb : all) cb->waitUntilCompleted();
    CHECK_EQ(scheduledCalls.load(), 6);    // (the error one too: nobody waits for ever for a stage that will not come)
    CHECK_EQ(completedCalls.load(), 6);
    for (int i = 0; i < 6; i++) {
        if (i == 2) {
            CHECK(all[i]->status() == CommandBuffer::kError);
            CHECK(all[i]->error().find("the driver refused the submission") != std::string::npos);
        } else {
            CHECK(all[i]->status() == CommandBuffer::kCompleted);
        }
    }
    auto* p = static_cast<uint8_t*>(b->contents());
    CHECK_EQ(p[0], 1);
    CHECK_EQ(p[8], 0);     // the refused one did not run
    CHECK_EQ(p[12], 4);
    CHECK_EQ(p[20], 6);
    // every driver call came from the submitter, one thread, not the one that committed
    CHECK_EQ(fake->submitters.size(), size_t(1));
    CHECK(fake->submitters.count(std::this_thread::get_id()) == 0);
    q.reset();
}

TEST(async_submit_off_submits_inside_commit) {
    Rig r(true);
    auto b = buffer(r, 4096);
    auto cb = r.queue->commandBuffer();
    cb->fill(*b, 0, 4, 7);
    cb->commit();
    CHECK(cb->scheduled());   // the default: scheduled when commit returns
    cb->waitUntilCompleted();
}

// A scheduled handler that is slow: no completion handler of that buffer may start before it has returned, in either mode (the waiter can
// find the buffer done while the handler is still running on the submitting thread)
TEST(scheduled_handlers_return_before_any_completed_handler_starts) {
    for (int async = 0; async < 2; async++) {
        Rig r(true, 0);
        r.queue->setAsyncSubmit(async != 0);
        auto b = buffer(r, 4096);
        std::vector<std::shared_ptr<CommandBuffer>> all;
        std::atomic<int> bad{0}, schedDone{0}, completedRuns{0};
        std::vector<std::unique_ptr<std::atomic<bool>>> done;
        for (int i = 0; i < 50; i++) done.push_back(std::make_unique<std::atomic<bool>>(false));
        for (int i = 0; i < 50; i++) {
            auto cb = r.queue->commandBuffer();
            cb->fill(*b, 4 * i, 4, uint8_t(i + 1));
            std::atomic<bool>* flag = done[i].get();
            cb->onScheduled([flag, &schedDone](CommandBuffer&) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));   // (long enough for the GPU to finish the buffer meanwhile)
                flag->store(true);
                schedDone++;
            });
            cb->addCompletedHandler([flag, &bad, &completedRuns](CommandBuffer& c) {
                if (!flag->load()) bad++;
                if (c.status() != CommandBuffer::kCompleted) bad++;
                completedRuns++;
            });
            cb->commit();
            all.push_back(cb);
        }
        for (auto& cb : all) cb->waitUntilCompleted();
        CHECK_EQ(bad.load(), 0);
        CHECK_EQ(schedDone.load(), 50);
        CHECK_EQ(completedRuns.load(), 50);
    }
}

namespace {
// a driver whose submit takes a while: the commits pile up behind the submitter
struct SlowSubmitGpu : FakeGpu {
    SlowSubmitGpu() : FakeGpu(true, 0, true) {}
    int call(uint32_t request, void* data, size_t size) override {
        if (request == kGemSubmit) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        return FakeGpu::call(request, data, size);
    }
};
}  // namespace

TEST(async_submit_switched_off_drains_what_is_pending_and_keeps_the_commit_order) {
    auto f = std::make_unique<SlowSubmitGpu>();
    Gpu gpu(std::move(f));
    std::string why;
    auto q = CommandQueue::make(gpu, &why);
    q->setAsyncSubmit(true);
    auto b = newBuffer(gpu, 4096, &why);
    CHECK(b != nullptr);
    std::vector<std::shared_ptr<CommandBuffer>> all;
    for (int i = 0; i < 15; i++) {
        auto cb = q->commandBuffer();
        cb->fill(*b, 0, 4, uint8_t(i + 1));   // the word left is that of the last one the GPU ran
        cb->commit();
        all.push_back(cb);
    }
    q->setAsyncSubmit(false);   // returns with every one of them in the driver
    for (auto& cb : all) CHECK(cb->scheduled());
    {
        auto cb = q->commandBuffer();           // synchronous now: behind them, not past them
        cb->fill(*b, 0, 4, 99);
        cb->commit();
        CHECK(cb->scheduled());
        all.push_back(cb);
    }
    for (auto& cb : all) cb->waitUntilCompleted();
    CHECK_EQ(static_cast<uint8_t*>(b->contents())[0], 99);
    q.reset();
}

// a commit racing the switch: whatever came first is run first
TEST(async_submit_a_synchronous_commit_waits_for_pending_ones) {
    auto f = std::make_unique<SlowSubmitGpu>();
    Gpu gpu(std::move(f));
    std::string why;
    auto q = CommandQueue::make(gpu, &why);
    q->setAsyncSubmit(true);
    auto b = newBuffer(gpu, 4096, &why);
    CHECK(b != nullptr);
    std::vector<std::shared_ptr<CommandBuffer>> all;
    for (int i = 0; i < 10; i++) {
        auto cb = q->commandBuffer();
        cb->fill(*b, 0, 4, uint8_t(i + 1));
        cb->commit();
        all.push_back(cb);
    }
    q->setAsyncSubmit(false);
    auto last = q->commandBuffer();
    last->fill(*b, 0, 4, 77);
    last->commit();
    all.push_back(last);
    for (auto& cb : all) cb->waitUntilCompleted();
    CHECK_EQ(static_cast<uint8_t*>(b->contents())[0], 77);
    q.reset();
}

// --- the handler thread (HAKIOS_METAL_HANDLER_THREAD): the waiter completes a buffer and the queue's handler thread runs its handlers -------

namespace {
// the variable set for the queues made in its scope, put back after
struct HandlerThreadEnv {
    explicit HandlerThreadEnv(const char* v) { setenv("HAKIOS_METAL_HANDLER_THREAD", v, 1); }
    ~HandlerThreadEnv() { unsetenv("HAKIOS_METAL_HANDLER_THREAD"); }
};
}  // namespace

TEST(handler_thread_runs_scheduled_before_completed_and_keeps_the_commit_order) {
    for (int on = 0; on < 2; on++) {
        for (int async = 0; async < 2; async++) {
            HandlerThreadEnv env(on ? "1" : "0");
            Rig r(true, 100);
            r.queue->setAsyncSubmit(async != 0);
            auto b = buffer(r, 65536);
            const int n = 300;
            std::mutex m;
            std::vector<int> order, schedOrder;
            std::set<std::thread::id> threads;
            std::atomic<int> bad{0};
            std::vector<std::unique_ptr<std::atomic<bool>>> schedDone;
            for (int i = 0; i < n; i++) schedDone.push_back(std::make_unique<std::atomic<bool>>(false));
            std::vector<std::shared_ptr<CommandBuffer>> all;
            for (int i = 0; i < n; i++) {
                auto cb = r.queue->commandBuffer();
                cb->fill(*b, 4 * (i % 1000), 4, uint8_t(i));
                std::atomic<bool>* flag = schedDone[i].get();
                cb->onScheduled([flag, i](CommandBuffer&) {
                    if (i % 7 == 0) std::this_thread::sleep_for(std::chrono::microseconds(300));
                    flag->store(true);
                });
                cb->addCompletedHandler([&, flag, i](CommandBuffer& c) {
                    if (!flag->load()) bad++;
                    if (c.status() != CommandBuffer::kCompleted) bad++;
                    std::lock_guard<std::mutex> g(m);
                    order.push_back(i);
                    threads.insert(std::this_thread::get_id());
                });
                cb->commit();
                all.push_back(cb);
            }
            for (auto& cb : all) cb->waitUntilCompleted();
            CHECK_EQ(bad.load(), 0);
            CHECK_EQ(order.size(), size_t(n));
            bool inOrder = true;
            for (int i = 0; i < int(order.size()); i++) inOrder = inOrder && order[i] == i;
            CHECK(inOrder);
            CHECK_EQ(threads.size(), size_t(1));   // (one thread runs a queue's handlers either way)
            CHECK(threads.count(std::this_thread::get_id()) == 0);
        }
    }
}

TEST(handler_thread_waiter_does_not_wait_for_a_slow_handler) {
    // with the thread on, the next buffer completes (its status is set) while the first's handler is still running; the waiters of both
    // wake only after their own handlers
    HandlerThreadEnv env("1");
    Rig r(true, 0);
    auto b = buffer(r, 4096);
    std::atomic<bool> release{false}, firstDone{false}, secondRan{false};
    auto c1 = r.queue->commandBuffer();
    c1->fill(*b, 0, 4, 1);
    c1->addCompletedHandler([&](CommandBuffer&) {
        for (int i = 0; i < 5000 && !release.load(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        firstDone.store(true);
    });
    c1->commit();
    auto c2 = r.queue->commandBuffer();
    c2->fill(*b, 4, 4, 2);
    c2->addCompletedHandler([&](CommandBuffer&) { secondRan.store(firstDone.load()); });
    c2->commit();
    for (int i = 0; i < 5000 && c2->status() != CommandBuffer::kCompleted; i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK(c2->status() == CommandBuffer::kCompleted);   // (the GPU's end of it is done)
    CHECK(!firstDone.load());                            // (the first's handler still holds the thread)
    release.store(true);
    c2->waitUntilCompleted();
    CHECK(firstDone.load());
    CHECK(secondRan.load());   // (the second's handler began after the first's returned)
    c1->waitUntilCompleted();
}

TEST(wait_until_completed_returns_after_the_handlers_in_either_mode) {
    for (int on = 0; on < 2; on++) {
        HandlerThreadEnv env(on ? "1" : "0");
        Rig r(true, 200);
        auto b = buffer(r, 4096);
        for (int i = 0; i < 50; i++) {
            std::atomic<int> ran{0};
            auto cb = r.queue->commandBuffer();
            cb->fill(*b, 0, 4, uint8_t(i));
            cb->addCompletedHandler([&](CommandBuffer&) {
                std::this_thread::sleep_for(std::chrono::microseconds(200));
                ran.fetch_add(1);
            });
            cb->addCompletedHandler([&](CommandBuffer&) { ran.fetch_add(1); });
            cb->commit();
            cb->waitUntilCompleted();
            CHECK_EQ(ran.load(), 2);
            CHECK(cb->status() == CommandBuffer::kCompleted);
        }
        auto never = r.queue->commandBuffer();
        never->waitUntilCompleted();   // (not committed: returns)
    }
}

TEST(handler_thread_a_queue_let_go_of_inside_its_last_handler) {
    for (int on = 0; on < 2; on++) {
        HandlerThreadEnv env(on ? "1" : "0");
        auto f = std::make_unique<FakeGpu>(true, 100, true);
        auto gpu = std::make_unique<Gpu>(std::move(f));
        std::string why;
        auto b = newBuffer(*gpu, 4096, &why);
        CHECK(b != nullptr);
        for (int round = 0; round < 20; round++) {
            std::atomic<int> done{0};
            std::weak_ptr<CommandQueue> weak;
            {
                auto queue = CommandQueue::make(*gpu, &why);
                weak = queue;
                // the handler owns the caller's only reference to the queue: when it returns the handler's buffer and the thread's let go
                auto holder = std::make_shared<std::shared_ptr<CommandQueue>>(queue);
                auto cb = queue->commandBuffer();
                cb->fill(*b, 0, 4, uint8_t(round));
                cb->addCompletedHandler([holder, &done](CommandBuffer&) {
                    holder->reset();
                    done.fetch_add(1);
                });
                cb->commit();
            }   // (the caller's references go here, the queue's last in the handler or after it)
            for (int spin = 0; spin < 3000 && !(done.load() == 1 && weak.expired()); spin++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            CHECK_EQ(done.load(), 1);
            CHECK(weak.expired());   // (and destroyed, on whichever thread was last)
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));   // (a detached thread's last lines)
    }
}

TEST(handler_thread_shutdown_runs_the_handlers_still_pending) {
    for (int on = 0; on < 2; on++) {
        HandlerThreadEnv env(on ? "1" : "0");
        auto f = std::make_unique<FakeGpu>(true, 0, true);
        auto gpu = std::make_unique<Gpu>(std::move(f));
        std::string why;
        auto b = newBuffer(*gpu, 65536, &why);
        CHECK(b != nullptr);
        const int n = 40;
        std::mutex m;
        std::vector<int> order;
        std::weak_ptr<CommandQueue> weak;
        {
            auto queue = CommandQueue::make(*gpu, &why);
            weak = queue;
            for (int i = 0; i < n; i++) {
                auto cb = queue->commandBuffer();
                cb->fill(*b, 4 * i, 4, uint8_t(i));
                cb->addCompletedHandler([&, i](CommandBuffer&) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));   // (handlers pile up behind each other)
                    std::lock_guard<std::mutex> g(m);
                    order.push_back(i);
                });
                cb->commit();
            }
        }   // the queue and every buffer let go of with the handlers pending: each buffer in flight holds the queue to its handlers' end
        for (int spin = 0; spin < 5000 && !weak.expired(); spin++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        CHECK(weak.expired());
        std::lock_guard<std::mutex> g(m);
        CHECK_EQ(order.size(), size_t(n));
        bool inOrder = true;
        for (int i = 0; i < int(order.size()); i++) inOrder = inOrder && order[i] == i;
        CHECK(inOrder);
    }
}

TEST(handler_thread_a_handler_may_commit_without_back_pressure) {
    // inflight limit 1: a commit from the handler thread must not wait for the handler's own buffer to leave the queue
    setenv("HAKIOS_METAL_INFLIGHT", "1", 1);
    HandlerThreadEnv env("1");
    Rig r(true, 0);
    unsetenv("HAKIOS_METAL_INFLIGHT");
    auto b = buffer(r, 4096);
    std::atomic<int> chained{0};
    std::shared_ptr<CommandBuffer> second;
    auto cb = r.queue->commandBuffer();
    cb->fill(*b, 0, 4, 1);
    cb->addCompletedHandler([&](CommandBuffer&) {
        second = r.queue->commandBuffer();
        second->fill(*b, 4, 4, 2);
        second->commit();
        chained.fetch_add(1);
    });
    const auto t0 = std::chrono::steady_clock::now();
    cb->commit();
    cb->waitUntilCompleted();
    CHECK_EQ(chained.load(), 1);
    second->waitUntilCompleted();
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(1));
}

TEST(program_slice_suballocates_aligned_from_slab_and_detects_modified_words) {
    Rig r(true, 0);
    std::vector<uint32_t> w1(17, 0x11111111u);   // 68 bytes -> padded to 128 bytes
    std::vector<uint32_t> w2(33, 0x22222222u);   // 132 bytes -> padded to 256 bytes
    std::vector<uint32_t> w3(8, 0x33333333u);    // 32 bytes -> padded to 128 bytes
    Kernel k1{}, k2{}, k3{};
    k1.words = w1.data(); k1.numWords = uint32_t(w1.size());
    k2.words = w2.data(); k2.numWords = uint32_t(w2.size());
    k3.words = w3.data(); k3.numWords = uint32_t(w3.size());
    std::string why;
    auto s1 = r.queue->programSlice(k1, &why);
    auto s2 = r.queue->programSlice(k2, &why);
    auto s3 = r.queue->programSlice(k3, &why);
    CHECK(s1.buffer != nullptr && s2.buffer != nullptr && s3.buffer != nullptr);
    CHECK(s1.buffer == s2.buffer && s2.buffer == s3.buffer);
    CHECK_EQ(s1.gpuAddress % 128, 0u);
    CHECK_EQ(s2.gpuAddress % 128, 0u);
    CHECK_EQ(s3.gpuAddress % 128, 0u);
    CHECK_EQ(s2.gpuAddress - s1.gpuAddress, 128u);
    CHECK_EQ(s3.gpuAddress - s2.gpuAddress, 256u);
    // Repeated lookup returns exact same slice
    auto s1b = r.queue->programSlice(k1, &why);
    CHECK(s1b.buffer == s1.buffer && s1b.gpuAddress == s1.gpuAddress);
    // Modifying a middle word at the same pointer must invalidate the stale entry and upload new words
    w2[15] = 0xdeadbeefu;
    auto s2b = r.queue->programSlice(k2, &why);
    CHECK(s2b.buffer == s1.buffer);
    CHECK_EQ(s2b.gpuAddress % 128, 0u);
    CHECK(s2b.gpuAddress != s2.gpuAddress);
    const uint64_t off = s2b.gpuAddress - s2b.buffer->gpuAddress();
    const uint32_t* uploaded = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(s2b.buffer->contents()) + off);
    CHECK_EQ(uploaded[15], 0xdeadbeefu);
    // Repeated lookup after update returns the new slice without allocating again
    auto s2c = r.queue->programSlice(k2, &why);
    CHECK(s2c.buffer == s2b.buffer && s2c.gpuAddress == s2b.gpuAddress);
    // Larger than one slab falls back cleanly to a 128-byte aligned buffer of its own
    std::vector<uint32_t> big(70000, 0x44444444u);   // 280 KB > 256 KB slab
    Kernel kBig{};
    kBig.words = big.data(); kBig.numWords = uint32_t(big.size());
    auto sBig = r.queue->programSlice(kBig, &why);
    CHECK(sBig.buffer != nullptr && sBig.buffer != s1.buffer);
    CHECK_EQ(sBig.gpuAddress % 128, 0u);
    CHECK_EQ(sBig.gpuAddress, sBig.buffer->gpuAddress());
}

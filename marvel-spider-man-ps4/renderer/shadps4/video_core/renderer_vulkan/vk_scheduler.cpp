// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <thread>
#include "bbport_switch_step.h"
#ifdef __SWITCH__
#include <atomic>
#include <cstdlib>
#include <cstring>
// bbport-switch: numbered submissions (first 400), synced to SD (GPU fault localization).
static std::atomic<unsigned> bb_switch_submits{0};
// The first 400 submissions are logged and synced only in a GPU fault hunt (800 synced
// lines held the first 5.5 s of rendering).
static bool BbFaultHunt() {
    static const bool hunting = [] {
        const char* nvk = std::getenv("NVK_DEBUG");
        const char* each = std::getenv("BB_SUBMIT_EACH");
        return (nvk && std::strstr(nvk, "push_sync")) || (each && each[0] == '1');
    }();
    return hunting;
}
#include <chrono>
#include <cstdio>
// bbport-switch: frame pacing numbers, one line every 2 s (where the frame time goes: the time
// in vkQueueSubmit is GPU time while NVK_DEBUG=push_sync makes each submit wait for the GPU).
static std::atomic<uint64_t> bb_perf_submit_ns{0}, bb_perf_submits{0};
// The part of it in submissions that wait on semaphores (earlier work), and how many took
// over a millisecond: shows whether vkQueueSubmit itself waits for the GPU.
static std::atomic<uint64_t> bb_perf_wait_submit_ns{0}, bb_perf_wait_submits{0}, bb_perf_slow_submits{0};
static inline uint64_t BbPerfNow() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}
void BbSwitchPerfPresent(uint64_t present_ns) {
    static uint64_t window_start, frames, present_total;
    const uint64_t now = BbPerfNow();
    if (!window_start) window_start = now;
    ++frames;
    present_total += present_ns;
    const uint64_t span = now - window_start;
    if (span < 2'000'000'000ull) return;
    const double seconds = (double)span / 1e9;
    const uint64_t submit_ns = bb_perf_submit_ns.exchange(0), submits = bb_perf_submits.exchange(0);
    const uint64_t wait_ns = bb_perf_wait_submit_ns.exchange(0), wait_submits = bb_perf_wait_submits.exchange(0);
    const uint64_t slow = bb_perf_slow_submits.exchange(0);
    std::fprintf(stderr, "perf: %.1f fps, %.0f submits/s, GPU submit wait %.0f ms/s (%.0f ms/s in the "
                 "%.0f/s that wait on semaphores; %.0f/s over 1 ms), present %.0f ms/s\n",
                 (double)frames / seconds, (double)submits / seconds,
                 (double)submit_ns / 1e6 / seconds, (double)wait_ns / 1e6 / seconds,
                 (double)wait_submits / seconds, (double)slow / seconds, (double)present_total / 1e6 / seconds);
    window_start = now;
    frames = 0;
    present_total = 0;
}
#define BB_SUBMIT_BEGIN(where) const unsigned bb_submit_no = bb_switch_submits.fetch_add(1) + 1; \
    if (bb_submit_no <= 400 && BbFaultHunt()) { std::fprintf(stderr, "gpu: submit #%u (%s)\n", bb_submit_no, where); std::fflush(stderr); (void)fsync(2); } \
    const uint64_t bb_submit_t0 = BbPerfNow();
#define BB_SUBMIT_END(res, waits) { const uint64_t bb_submit_dt = BbPerfNow() - bb_submit_t0; \
    bb_perf_submit_ns.fetch_add(bb_submit_dt); bb_perf_submits.fetch_add(1); \
    if (waits) { bb_perf_wait_submit_ns.fetch_add(bb_submit_dt); bb_perf_wait_submits.fetch_add(1); } \
    if (bb_submit_dt > 1000000) bb_perf_slow_submits.fetch_add(1); } \
    if (bb_submit_no <= 400 && BbFaultHunt()) { std::fprintf(stderr, "gpu: submit #%u -> %s\n", bb_submit_no, vk::to_string(res).c_str()); std::fflush(stderr); (void)fsync(2); }
#else
#define BB_SUBMIT_BEGIN(where)
#define BB_SUBMIT_END(res, waits)
#endif
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <unordered_map>
#include <cstring>
#include <string>
#include <dlfcn.h>
#include <execinfo.h>
#include <unistd.h>
#include "platform.h"
#include <functional>

#include "bbport_copy.h"
#include "video_core/renderer_vulkan/vk_gpu_profiler.h"
#include "bbport_toggles.h"
#include "common/assert.h"
#include "common/debug.h"
#include "common/thread.h"
#include "imgui/renderer/texture_manager.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "bbport_threads.h"

#include <map>

namespace Vulkan {

std::mutex Scheduler::submit_mutex;

namespace {
// bbport: ProducerScope state of this thread: the producer function it is in (any scheduler).
thread_local const char* producer_scope_where = nullptr;
std::atomic<u32> producer_reports{0};

/// Names a thread of this process (its comm).
std::string ThreadName(u32 tid) {
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/self/task/%u/comm", tid);
    std::string name = "?";
    if (FILE* file = std::fopen(path, "r")) {
        char buffer[32]{};
        if (std::fgets(buffer, sizeof(buffer), file)) {
            name = buffer;
            if (!name.empty() && name.back() == '\n') {
                name.pop_back();
            }
        }
        std::fclose(file);
    }
    return name;
}

void ReportProducer(const char* what, u32 other, const char* other_where, const char* where) {
    if (producer_reports.fetch_add(1, std::memory_order_relaxed) >= 8) {
        return;
    }
    const u32 self = u32(bb_gettid());
    std::fprintf(stderr,
                 "Scheduler: %s: thread %u (%s) entering %s while thread %u (%s) is in %s\n",
                 what, self, ThreadName(self).c_str(), where, other, ThreadName(other).c_str(),
                 other_where ? other_where : "?");
    void* frames[24];
    const int depth = backtrace(frames, 24);
    backtrace_symbols_fd(frames, depth, 2);
}
} // namespace

void Scheduler::ProducerScope::Enter(const char* where) noexcept {
    previous_where = producer_scope_where;
    static thread_local const u32 tid = u32(bb_gettid());
    producer_scope_where = where;
    u32 expected = 0;
    if (scheduler.producer_tid.compare_exchange_strong(expected, tid,
                                                       std::memory_order_acq_rel)) {
        outer = true;
        scheduler.producer_where.store(where, std::memory_order_relaxed);
        return;
    }
    if (expected != tid) {
        ReportProducer("CONCURRENT recording", expected,
                       scheduler.producer_where.load(std::memory_order_relaxed), where);
    }
}

void Scheduler::ProducerScope::Leave() noexcept {
    producer_scope_where = previous_where;
    if (outer) {
        scheduler.producer_tid.store(0, std::memory_order_release);
    }
}

namespace {

/// bbport: Vulkan recording threads: BB_VK_RECORD_THREADS, else 2 from 8 hardware threads and 3
/// from 12. One thread records ~75% of a core at 200 FPS (4 cores / 8 threads); the segments
/// let the stream use more than one.
u32 RecordingThreadCount() {
    if (const char* env = std::getenv("BB_VK_RECORD_THREADS")) {
        return std::clamp(std::atoi(env), 1, 8);
    }
    const unsigned available = BbThreads::Available();
    return available >= 12 ? 3 : available >= 8 ? 2 : 1;
}

vk::CommandBuffer BeginCommandBuffer(CommandPool& pool) {
    const vk::CommandBuffer cmdbuf = pool.Commit();
    Check(cmdbuf.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit}));
    return cmdbuf;
}

} // namespace

// ---- bbport v27: RecordChunk pool and backpressure ------------------------------------------
// v26 died at 486.6 s: free_chunks was empty, a new 128 KiB RecordChunk could not be allocated
// (host heap fragmented) and RecordChunk's constructor called abort(). v27:
//  - pre-allocates 64 normal chunks (8 MiB) per threaded scheduler at startup;
//  - keeps a few spare chunks per scheduler for the case where nothing is with the recording
//    threads (e.g. several chunks retired into full_chunks between two hand-overs);
//  - when free_chunks is empty and the heap cannot give a chunk, waits (recorder_mutex released)
//    until a recording thread returns a chunk, instead of aborting.
// The state lives here, keyed by scheduler, so vk_scheduler.h (and the layout of Scheduler that
// other translation units see) stays exactly as in v26.
namespace {

constexpr size_t V27PoolChunks = 64;
constexpr size_t V27SpareChunks = 4;

thread_local bool v27_chunk_alloc_failed = false;
thread_local u32 v27_handover_depth = 0;

struct V27Pool {
    std::mutex mutex; ///< guards spare and the log counter; taken alone or under recorder_mutex
    std::condition_variable_any recycled;
    std::vector<std::unique_ptr<RecordChunk>> spare;
    size_t preallocated = 0;
    u64 waits = 0;
    u64 spare_uses = 0;
    u64 heap_chunks = 0;
};

std::mutex v27_pools_mutex;
std::unordered_map<const Scheduler*, std::unique_ptr<V27Pool>> v27_pools;

V27Pool& V27PoolOf(const Scheduler* scheduler) {
    std::scoped_lock lk{v27_pools_mutex};
    auto& slot = v27_pools[scheduler];
    if (!slot) {
        slot = std::make_unique<V27Pool>();
    }
    return *slot;
}

void V27DropPool(const Scheduler* scheduler) {
    std::scoped_lock lk{v27_pools_mutex};
    v27_pools.erase(scheduler);
}

/// A chunk of `capacity` bytes, or null when its storage cannot be allocated (no abort()).
std::unique_ptr<RecordChunk> V27TryMakeChunk(size_t capacity) {
    v27_chunk_alloc_failed = false;
    auto chunk = std::make_unique<RecordChunk>(capacity);
    if (v27_chunk_alloc_failed) {
        return nullptr;
    }
    return chunk;
}

} // namespace


Scheduler::Scheduler(const Instance& instance, bool threaded_recording)
    : instance{instance}, work_semaphore{instance}, command_pool{instance, &work_semaphore} {
    // v27: the RecordChunk pool, allocated first, while the host heap is still unfragmented.
    // Only a scheduler with recording threads uses chunks.
    {
        const char* record_env = std::getenv("BB_VK_RECORD_THREAD");
        if (threaded_recording && !(record_env && record_env[0] == '0')) {
            V27Pool& pool = V27PoolOf(this);
            free_chunks.reserve(V27PoolChunks + 16);
            for (size_t i = 0; i < V27PoolChunks; ++i) {
                auto chunk = V27TryMakeChunk(RecordChunk::Capacity);
                if (!chunk) {
                    break;
                }
                free_chunks.push_back(std::move(chunk));
            }
            for (size_t i = 0; i < V27SpareChunks; ++i) {
                auto chunk = V27TryMakeChunk(RecordChunk::Capacity);
                if (!chunk) {
                    break;
                }
                pool.spare.push_back(std::move(chunk));
            }
            pool.preallocated = free_chunks.size();
            std::fprintf(stderr,
                         "GPU bbport v27: RecordChunk pool: %zu of %zu chunks of %zu KiB preallocated "
                         "(+%zu spare), free_chunks has no cap\n",
                         free_chunks.size(), V27PoolChunks, RecordChunk::Capacity / 1024,
                         pool.spare.size());
        }
    }
    crumb_stream = Breadcrumbs::NewStream(
        instance, threaded_recording ? "draws: game and presenter" : "presentation");
    Breadcrumbs::SetProgress(crumb_stream, work_semaphore.KnownGpuTickPtr());
    Breadcrumbs::SetProgressSemaphore(crumb_stream, &work_semaphore); // v24
    // bbport: BB_VK_RECORD_THREAD=0 records on the calling thread.
    const char* env = std::getenv("BB_VK_RECORD_THREAD");
    if (threaded_recording && !(env && env[0] == '0')) {
        record_chunk = AcquireChunk();
        ordered_chunk = AcquireChunk();
        // A segment of ~64 KiB of closures is ~60 draws: a frame of ~700 draws gives each
        // thread several segments, and the render passes a cut reopens stay few.
        const char* segment_kb = std::getenv("BB_VK_SEGMENT_KB");
        split_bytes = size_t(segment_kb ? std::max(1, std::atoi(segment_kb)) : 128) * 1024;
        const u32 count = RecordingThreadCount();
        for (u32 i = 0; i < count; ++i) {
            auto worker = std::make_unique<Worker>();
            if (i == 0) {
                worker->pool = &command_pool;
            } else {
                worker->own_pool = std::make_unique<CommandPool>(instance, &work_semaphore);
                worker->pool = worker->own_pool.get();
            }
            workers.push_back(std::move(worker));
        }
        for (u32 i = 0; i < count; ++i) {
            workers[i]->thread =
                std::jthread(std::bind_front(&Scheduler::RecorderThread, this), i);
        }
        std::printf("GPU: %u Vulkan recording thread%s, segments of %zu KiB\n", count,
                    count == 1 ? "" : "s", split_bytes / 1024);
    }
#if TRACY_GPU_ENABLED
    profiler_scope = reinterpret_cast<tracy::VkCtxScope*>(std::malloc(sizeof(tracy::VkCtxScope)));
#endif
    // bbport BB_ASYNC_SUBMIT (default on; 0: off): submissions go out from the recording threads
    // once their segments are recorded, instead of this thread waiting for them (~65 us each).
    if (!workers.empty()) {
        const char* async = std::getenv("BB_ASYNC_SUBMIT");
        async_submit = !async || async[0] != '0';
        if (async_submit) {
            std::printf("GPU: submissions go out from the recording threads (BB_ASYNC_SUBMIT)\n");
        }
    }
    AllocateWorkerCommandBuffers();
    priority_pending_ops_thread =
        std::jthread(std::bind_front(&Scheduler::PriorityPendingOpsThread, this));
}

Scheduler::~Scheduler() {
    if (!workers.empty()) {
        SyncRecording();
        for (auto& worker : workers) {
            worker->thread.request_stop(); // wakes its wait on worker->cv
        }
        for (auto& worker : workers) {
            worker->thread.join();
        }
    }
#if TRACY_GPU_ENABLED
    std::free(profiler_scope);
#endif
    V27DropPool(this); // v27: spare chunks; free_chunks itself is freed with the members
}

namespace {
bool PassBreakTrace() {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_PASS_BREAKS");
        return env && env[0] == '1';
    }();
    return enabled;
}
} // namespace

// bbport BB_PASS_BREAKS=1: render passes split and started again with the same attachments, by the
// code that ended them, every 5 s. Each costs a tile-based GPU a store and a reload of them all.
void Scheduler::NotePassBreak(void* caller, std::array<void*, 2> above) {
    static std::mutex mutex;
    static std::unordered_map<void*, u64> callers;
    static std::unordered_map<void*, std::unordered_map<void*, u64>> above_callers;
    static auto last_report = std::chrono::steady_clock::now();
    static u64 total = 0;
    std::scoped_lock lk{mutex};
    ++above_callers[caller][above[0]];
    ++callers[caller];
    ++total;
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - last_report).count();
    if (seconds < 5.0) {
        return;
    }
    std::vector<std::pair<u64, void*>> top;
    for (const auto& [address, count] : callers) {
        top.emplace_back(count, address);
    }
    std::ranges::sort(top, std::greater{});
    std::printf("Pass breaks: %.0f/s\n", total / seconds);
    for (size_t i = 0; i < std::min<size_t>(top.size(), 12); ++i) {
        Dl_info info{};
        dladdr(top[i].second, &info);
        const char* slash = info.dli_fname ? std::strrchr(info.dli_fname, '/') : nullptr;
        const char* fname = slash ? slash + 1 : (info.dli_fname ? info.dli_fname : "?");
        std::printf("  %7.1f/s %s+0x%lx (%s)\n", top[i].first / seconds, fname,
                    static_cast<unsigned long>(reinterpret_cast<uintptr_t>(top[i].second) -
                                               reinterpret_cast<uintptr_t>(info.dli_fbase)),
                    info.dli_sname ? info.dli_sname : "?");
        // Its most frequent callers.
        std::vector<std::pair<u64, void*>> ups;
        for (const auto& [address, count] : above_callers[top[i].second]) {
            ups.emplace_back(count, address);
        }
        std::ranges::sort(ups, std::greater{});
        for (size_t j = 0; j < std::min<size_t>(ups.size(), 3); ++j) {
            Dl_info up{};
            dladdr(ups[j].second, &up);
            std::printf("           <- %5.1f/s %s\n", ups[j].first / seconds,
                        up.dli_sname ? up.dli_sname : "?");
        }
    }
    callers.clear();
    above_callers.clear();
    total = 0;
    last_report = now;
}

namespace {
/// bbport BB_PASS_BREAKS=1: a pass started on the same attachment views as the one before it but
/// with other state (layouts, clears, size): split all the same. What differed, and who ended the
/// pass before (0: a state change ended it).
void NoteNearBreak(const RenderState& before, const RenderState& after, void* caller) {
    if (before.num_color_attachments != after.num_color_attachments) {
        return;
    }
    for (u32 i = 0; i < after.num_color_attachments; ++i) {
        if (before.color_attachments[i].image_view != after.color_attachments[i].image_view) {
            return;
        }
    }
    if (before.depth_stencil_attachment.image_view != after.depth_stencil_attachment.image_view) {
        return;
    }
    u32 mask = 0;
    for (u32 i = 0; i < after.num_color_attachments; ++i) {
        const auto& x = before.color_attachments[i];
        const auto& y = after.color_attachments[i];
        mask |= x.image_layout != y.image_layout ? 1 : 0;
        mask |= x.is_clear != y.is_clear || x.clear_value != y.clear_value ? 2 : 0;
    }
    const auto& x = before.depth_stencil_attachment;
    const auto& y = after.depth_stencil_attachment;
    mask |= x.image_layout != y.image_layout ? 4 : 0;
    mask |= x.is_clear != y.is_clear || x.clear_value != y.clear_value ? 8 : 0;
    mask |= before.width != after.width || before.height != after.height ||
                    before.num_layers != after.num_layers ? 16 : 0;
    static std::mutex mutex;
    static std::map<std::pair<u32, void*>, u64> counts;
    static auto last_report = std::chrono::steady_clock::now();
    std::scoped_lock lk{mutex};
    ++counts[{mask, caller}];
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - last_report).count();
    if (seconds < 5.0) {
        return;
    }
    std::vector<std::pair<u64, std::pair<u32, void*>>> top;
    for (const auto& [key, count] : counts) {
        top.emplace_back(count, key);
    }
    std::ranges::sort(top, std::greater{});
    std::printf("Near pass breaks (same attachments, other state):\n");
    for (size_t i = 0; i < std::min<size_t>(top.size(), 8); ++i) {
        const u32 m = top[i].second.first;
        Dl_info info{};
        if (top[i].second.second) {
            dladdr(top[i].second.second, &info);
        }
        std::printf("  %7.1f/s%s%s%s%s%s ended by %s\n", top[i].first / seconds,
                    m & 1 ? " color-layout" : "", m & 2 ? " color-clear" : "",
                    m & 4 ? " depth-layout" : "", m & 8 ? " depth-clear" : "", m & 16 ? " size" : "",
                    top[i].second.second ? (info.dli_sname ? info.dli_sname : "?") : "a state change");
    }
    counts.clear();
    last_report = now;
}
} // namespace

void Scheduler::BeginRendering(const RenderState& new_state) {
    // bbport: a pass that takes a deferred clear (Runtime::TakePendingClear) starts anew even
    // when the open pass has the same state: the clear happens between its draws.
    const bool fresh = force_new_pass;
    force_new_pass = false;
    if (is_rendering && !fresh && (render_state == new_state || ContinuesClearedPass(new_state))) {
        return;
    }
    if (PassBreakTrace() && !is_rendering && last_end_valid && new_state == last_ended_state) {
        NotePassBreak(last_end_caller, last_end_callers);
    }
    if (PassBreakTrace()) {
        if (is_rendering) {
            NoteNearBreak(render_state, new_state, nullptr);
        } else if (last_end_valid && !(new_state == last_ended_state)) {
            NoteNearBreak(last_ended_state, new_state, last_end_caller);
        }
    }
    last_end_valid = false;
    // bbport: a cut of the command stream (MaybeSplit) closed this render pass; it continues
    // in the next command buffer without clearing its attachments again.
    const bool resume = resume_rendering && !is_rendering && render_state == new_state && !fresh;
    if (!is_rendering && render_state == new_state && pass_end_caller) {
        TracePassBreak(pass_end_caller);
    }
    resume_rendering = false;
    EndRendering();
    CarrySuspend(false);
    is_rendering = true;
    render_state = new_state;
    // bbport (BB_HOIST_COPIES): room before the pass's first command for copies hoisted there.
    pass_anchor = {};
    ++pass_anchor_generation;
    if (HoistCopies() && IsRecordingDeferred()) {
        void* room = record_chunk->Allocate(PassAnchorRoom, 64);
        if (!room) {
            RetireChunk();
            room = record_chunk->Allocate(PassAnchorRoom, 64);
        }
        if (room) {
            pass_anchor = {record_chunk.get(), record_chunk->LastCommand(),
                           static_cast<std::byte*>(room), PassAnchorRoom};
        }
    }
    if (!pass_label.empty()) {
        pass_label_open = true;
        Record([label = std::move(pass_label)](vk::CommandBuffer cmdbuf) {
            cmdbuf.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{.pLabelName = label.c_str()});
        });
        pass_label.clear();
    }

    std::array<vk::RenderingAttachmentInfo, 8> color_attachments;
    for (u32 i = 0; i < render_state.num_color_attachments; ++i) {
        const auto& cb = render_state.color_attachments[i];
        color_attachments[i] = vk::RenderingAttachmentInfo{
            .imageView = ToVkImageView(cb.image_view),
            .imageLayout = ToVkImageLayout(cb.image_layout),
            .loadOp = cb.is_clear && !resume ? vk::AttachmentLoadOp::eClear
                                             : vk::AttachmentLoadOp::eLoad,
            .storeOp = vk::AttachmentStoreOp::eStore,
            .clearValue = vk::ClearValue{.color = vk::ClearColorValue{.uint32 = cb.clear_value}},
        };
    }

    const auto& db = render_state.depth_stencil_attachment;
    const vk::RenderingAttachmentInfo depth_attachment = {
        .imageView = ToVkImageView(db.image_view),
        .imageLayout = ToVkImageLayout(db.image_layout),
        .loadOp = db.depth_clear && !resume ? vk::AttachmentLoadOp::eClear
                                            : vk::AttachmentLoadOp::eLoad,
        .storeOp = vk::AttachmentStoreOp::eStore,
        .clearValue =
            vk::ClearValue{.depthStencil = vk::ClearDepthStencilValue{.depth = std::bit_cast<float>(
                                                                          db.clear_value[0])}},
    };
    const vk::RenderingAttachmentInfo stencil_attachment = {
        .imageView = ToVkImageView(db.image_view),
        .imageLayout = ToVkImageLayout(db.image_layout),
        .loadOp = db.stencil_clear && !resume ? vk::AttachmentLoadOp::eClear
                                              : vk::AttachmentLoadOp::eLoad,
        .storeOp = vk::AttachmentStoreOp::eStore,
        .clearValue = vk::ClearValue{.depthStencil =
                                         vk::ClearDepthStencilValue{.stencil = db.clear_value[1]}},
    };

    const vk::RenderingInfo rendering_info = {
        .renderArea =
            {
                .offset = {0, 0},
                .extent = {render_state.width, render_state.height},
            },
        .layerCount = render_state.num_layers,
        .colorAttachmentCount = render_state.num_color_attachments,
        .pColorAttachments = color_attachments.data(),
        .pDepthAttachment = db.has_depth ? &depth_attachment : nullptr,
        .pStencilAttachment = db.has_stencil ? &stencil_attachment : nullptr,
    };

    const bool use_vrs = instance.IsFragmentShadingRateSupported();
    vk::Extent2D vrs_rate{1, 1};
    if (use_vrs) {
        const u32 packed = GetRuntimeVrsPacked();
        const u32 rw = (packed >> 8) & 0xffu;
        const u32 rh = packed & 0xffu;
        if ((rw > 1 || rh > 1) && render_state.num_color_attachments > 0 &&
            render_state.width >= 640 && render_state.height >= 360 &&
            (!instance.IsVrsDepthOnly() || db.has_depth)) {
            vrs_rate = vk::Extent2D{rw, rh};
            static std::atomic<u64> vrs_coarse_passes{0};
            if (vrs_coarse_passes.fetch_add(1, std::memory_order_relaxed) == 99) {
                LOG_INFO(Render_Vulkan,
                         "v32: VRS {}x{} active on 100+ color passes (sample: {}x{}, {} color, depth={})",
                         vrs_rate.width, vrs_rate.height, render_state.width, render_state.height,
                         render_state.num_color_attachments, db.has_depth);
            }
        }
    }
    static constexpr std::array<vk::FragmentShadingRateCombinerOpKHR, 2> kVrsKeepOps = {
        vk::FragmentShadingRateCombinerOpKHR::eKeep,
        vk::FragmentShadingRateCombinerOpKHR::eKeep,
    };

    if (workers.empty()) {
        encoder->BeginRendering(current_cmdbuf, rendering_info);
        if (use_vrs) {
            current_cmdbuf.setFragmentShadingRateKHR(vrs_rate, kVrsKeepOps);
        }
        CarryResume(true);
        return;
    }
    // The attachment infos live on this stack frame: the recorded closure keeps copies.
    Record([enc = encoder, info = rendering_info, color_attachments, depth_attachment,
            stencil_attachment, use_vrs, vrs_rate](vk::CommandBuffer cmdbuf) mutable {
        info.pColorAttachments = color_attachments.data();
        if (info.pDepthAttachment) {
            info.pDepthAttachment = &depth_attachment;
        }
        if (info.pStencilAttachment) {
            info.pStencilAttachment = &stencil_attachment;
        }
        enc->BeginRendering(cmdbuf, info);
        if (use_vrs) {
            cmdbuf.setFragmentShadingRateKHR(vrs_rate, kVrsKeepOps);
        }
    });
    CarryResume(true);
}

bool Scheduler::HoistCopies() {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_HOIST_COPIES");
        return !env || env[0] != '0';
    }();
    return enabled;
}

__attribute__((noinline)) void Scheduler::EndRendering() {
    pass_anchor = {};
    ++pass_anchor_generation;
    if (!is_rendering) {
        return;
    }
    if (PassBreakTrace()) {
        // The caller and the two above it (helpers like CopyBuffer have many users).
        void* frames[4]{};
        backtrace(frames, 4);
        last_end_caller = __builtin_return_address(0);
        last_end_callers = {frames[2], frames[3]};
        last_ended_state = render_state;
        last_end_valid = true;
    }
    static const bool trace = [] {
        const char* env = std::getenv("BB_PASS_BREAK_TRACE");
        return env && env[0] == '1';
    }();
    if (trace) {
        pass_end_caller = __builtin_return_address(0);
    }
    CarrySuspend(true);
    is_rendering = false;
    Record([enc = encoder](vk::CommandBuffer cmdbuf) { enc->EndRendering(cmdbuf); });
    if (pass_label_open) {
        pass_label_open = false;
        Record([](vk::CommandBuffer cmdbuf) { cmdbuf.endDebugUtilsLabelEXT(); });
    }
    CarryResume(false);
}

void Scheduler::TracePassBreak(void* caller) {
    static std::mutex mutex;
    static std::unordered_map<void*, u64> callers;
    static u64 breaks = 0;
    static auto last = std::chrono::steady_clock::now();
    std::scoped_lock lk{mutex};
    ++callers[caller];
    ++breaks;
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(5)) {
        return;
    }
    std::vector<std::pair<u64, void*>> top;
    for (const auto& [address, count] : callers) {
        top.emplace_back(count, address);
    }
    std::ranges::sort(top, std::greater{});
    std::printf("Render pass breaks (the same pass begun again): %llu in %.0f s\n",
                static_cast<unsigned long long>(breaks),
                std::chrono::duration<double>(now - last).count());
    for (size_t i = 0; i < std::min<size_t>(top.size(), 10); ++i) {
        Dl_info info{};
        dladdr(top[i].second, &info);
        std::printf("Render pass break caller: %llu x %s+0x%lx\n",
                    static_cast<unsigned long long>(top[i].first),
                    info.dli_fname ? info.dli_fname : "?",
                    static_cast<unsigned long>(reinterpret_cast<uintptr_t>(top[i].second) -
                                               reinterpret_cast<uintptr_t>(info.dli_fbase)));
    }
    callers.clear();
    breaks = 0;
    last = now;
}

void Scheduler::TraceDirectRecording(void* caller) {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_RECORDER_TRACE");
        return env && env[0] == '1';
    }();
    if (!enabled) {
        return;
    }
    static std::mutex mutex;
    static std::unordered_map<void*, u64> callers;
    static u64 calls;
    std::scoped_lock lk{mutex};
    ++callers[caller];
    if (++calls % 2000) {
        return;
    }
    std::vector<std::pair<u64, void*>> top;
    for (const auto& [address, count] : callers) {
        top.emplace_back(count, address);
    }
    std::ranges::sort(top, std::greater{});
    for (size_t i = 0; i < std::min<size_t>(top.size(), 8); ++i) {
        Dl_info info{};
        dladdr(top[i].second, &info);
        std::printf("Recorder sync caller: %llu x %s+0x%lx\n",
                    static_cast<unsigned long long>(top[i].first),
                    info.dli_fname ? info.dli_fname : "?",
                    static_cast<unsigned long>(reinterpret_cast<uintptr_t>(top[i].second) -
                                               reinterpret_cast<uintptr_t>(info.dli_fbase)));
    }
    callers.clear();
}

RecordChunk::RecordChunk(size_t capacity_) : capacity{std::max(capacity_, Capacity)} {
    void* memory = nullptr;
    if (posix_memalign(&memory, 64, capacity) != 0 || !memory) {
        // v27: no abort() here. The scheduler (V27TryMakeChunk) sees the failure and waits for a
        // recycled chunk instead; only an unrecoverable case still aborts, there.
        std::fprintf(stderr, "GPU bbport v27: RecordChunk allocation of %zu bytes failed; "
                     "waiting for a recycled chunk instead of aborting\n", capacity);
        storage = nullptr;
        v27_chunk_alloc_failed = true;
        return;
    }
    storage = static_cast<std::byte*>(memory);
}

RecordChunk::~RecordChunk() {
    std::free(storage);
}

void Scheduler::UseOversizedChunk(size_t need) {
    ProducerScope producer{*this, "UseOversizedChunk"};
    // Keep what the current chunk holds, in order, like RetireChunk().
    if (record_chunk && record_chunk->Size() != 0) {
        segment_bytes += record_chunk->Size();
        full_chunks.push_back(std::move(record_chunk));
    }
    std::unique_ptr<RecordChunk> next;
    {
        std::scoped_lock lk{recorder_mutex};
        // A recycled oversized chunk that fits, if there is one.
        for (auto it = free_chunks.begin(); it != free_chunks.end(); ++it) {
            if (*it && (*it)->GetCapacity() >= need) {
                next = std::move(*it);
                free_chunks.erase(it);
                break;
            }
        }
        // The empty current chunk (too small) goes back to the pool.
        if (record_chunk) {
            free_chunks.push_back(std::move(record_chunk));
        }
        V27PoolOf(this).recycled.notify_all(); // v27
    }
    if (!next) {
        const size_t capacity = (need + 64 * 1024 - 1) & ~size_t(64 * 1024 - 1);
        next = V27TryMakeChunk(capacity);
        if (!next) {
            // v27: wait until a recycled oversized chunk that fits comes back.
            V27Pool& pool = V27PoolOf(this);
            std::unique_lock lk{recorder_mutex};
            const auto fits = [&] {
                for (auto& c : free_chunks) {
                    if (c && c->GetCapacity() >= need) {
                        return true;
                    }
                }
                return false;
            };
            const auto t0 = std::chrono::steady_clock::now();
            while (!fits()) {
                if (ChunksWithWorkers() == 0) {
                    std::fprintf(stderr,
                                 "bbgpu FATAL: oversized RecordChunk of %zu bytes: allocation failed "
                                 "and no chunk is with the recording threads (free=%zu)\n",
                                 capacity, free_chunks.size());
                    std::abort();
                }
                pool.recycled.wait_for(lk, std::chrono::milliseconds(20));
                if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(10)) {
                    next = V27TryMakeChunk(capacity);
                    if (next) {
                        break;
                    }
                    std::fprintf(stderr,
                                 "bbgpu FATAL: oversized RecordChunk of %zu bytes: no recycled one "
                                 "in 10 s\n", capacity);
                    std::abort();
                }
            }
            if (!next) {
                for (auto it = free_chunks.begin(); it != free_chunks.end(); ++it) {
                    if (*it && (*it)->GetCapacity() >= need) {
                        next = std::move(*it);
                        free_chunks.erase(it);
                        break;
                    }
                }
            }
        }
    }
    static std::atomic<u32> reported{0};
    if (reported.fetch_add(1) < 8) {
        std::fprintf(stderr,
                     "GPU bbport v13: record reservation of %zu bytes exceeds the %zu KiB chunk; "
                     "using an oversized %zu KiB record chunk\n",
                     need, RecordChunk::Capacity / 1024, next->GetCapacity() / 1024);
    }
    record_chunk = std::move(next);
}

std::unique_ptr<RecordChunk> Scheduler::AcquireChunk() {
    std::unique_lock lk{recorder_mutex};
    return TakeFreeChunkLocked(lk);
}

// v27: chunks the recording threads hold (queued, being recorded, ordered and waiting or
// running): these come back to free_chunks. recorder_mutex held.
size_t Scheduler::ChunksWithWorkers() const {
    size_t n = ordered_queue.size() + (ordered_running ? 1 : 0);
    for (const auto& worker : workers) {
        n += worker->queue.size() + (worker->busy ? 1 : 0);
    }
    return n;
}

// v27: hands only the retired record chunks (full_chunks) to the recording threads, not
// the current ones, so no replacement chunk is needed. Producer thread, recorder_mutex held.
size_t Scheduler::HandOverRetiredLocked() {
    if (workers.empty() || !batch) {
        return 0;
    }
    size_t moved = 0;
    Worker& worker = *workers[current_segment % workers.size()];
    for (auto& chunk : full_chunks) {
        if (!chunk) {
            continue;
        }
        chunk->segment = current_segment;
        chunk->batch = batch;
        worker.queue.push_back(std::move(chunk));
        ++batch->handed[current_segment];
        ++moved;
    }
    full_chunks.clear();
    if (moved) {
        worker.queued.store(worker.queue.size(), std::memory_order_release);
    }
    // ordered_full stays on the producer: an ordered chunk runs once the commands handed over
    // before it are recorded, and those may still be in the current record chunk.
    if (moved) {
        for (auto& w : workers) {
            if (w->sleeping) {
                w->cv.notify_one();
            }
        }
    }
    return moved;
}

// AcquireChunk() with recorder_mutex already held (HandOver takes its chunks under the lock
// it hands over with). v27: never aborts on a failed allocation; waits for a recycle.
std::unique_ptr<RecordChunk> Scheduler::TakeFreeChunkLocked(std::unique_lock<std::mutex>& lk) {
    if (!free_chunks.empty()) {
        auto chunk = std::move(free_chunks.back());
        free_chunks.pop_back();
        return chunk;
    }
    if (auto chunk = V27TryMakeChunk(RecordChunk::Capacity)) {
        // The pool ran dry and the heap could grow it: keep count for the log.
        return chunk;
    }
    return WaitForRecycledChunk(lk);
}

std::unique_ptr<RecordChunk> Scheduler::TakeFreeChunk() {
    std::unique_lock<std::mutex> lk{recorder_mutex, std::adopt_lock};
    auto chunk = TakeFreeChunkLocked(lk);
    lk.release(); // the caller (HandOver) owns recorder_mutex
    return chunk;
}

std::unique_ptr<RecordChunk> Scheduler::WaitForRecycledChunk(std::unique_lock<std::mutex>& lk) {
    V27Pool& pool = V27PoolOf(this);
    const auto t0 = std::chrono::steady_clock::now();
    auto last_log = t0 - std::chrono::seconds(1);
    auto last_alloc_try = t0;
    for (;;) {
        if (!free_chunks.empty()) {
            auto chunk = std::move(free_chunks.back());
            free_chunks.pop_back();
            return chunk;
        }
        size_t in_flight = ChunksWithWorkers();
        if (in_flight == 0 && v27_handover_depth == 0) {
            // Nothing is with the recording threads: retired chunks still on this thread
            // (full_chunks / ordered_full) would never come back. Hand only those over.
            in_flight = HandOverRetiredLocked();
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - last_log >= std::chrono::seconds(1)) {
            last_log = now;
            std::fprintf(stderr,
                         "GPU bbport v27: RecordChunk pool empty, waiting for worker recycle "
                         "(in_flight=%zu, free=%zu, retired=%zu, in_handover=%u)\n",
                         in_flight, free_chunks.size(), full_chunks.size(),
                         v27_handover_depth);
        }
        if (in_flight == 0) {
            // Nothing can come back from the recording threads. Inside HandOver the retired
            // chunks may be about to be handed over: a spare chunk keeps going without waiting.
            {
                std::scoped_lock plk{pool.mutex};
                if (!pool.spare.empty()) {
                    auto chunk = std::move(pool.spare.back());
                    pool.spare.pop_back();
                    ++pool.spare_uses;
                    std::fprintf(stderr,
                                 "GPU bbport v27: RecordChunk pool empty, nothing in flight; using a "
                                 "spare chunk (%zu spare left)\n",
                                 pool.spare.size());
                    return chunk;
                }
            }
            if (now - last_alloc_try >= std::chrono::milliseconds(100)) {
                last_alloc_try = now;
                if (auto chunk = V27TryMakeChunk(RecordChunk::Capacity)) {
                    return chunk;
                }
            }
            if (now - t0 > std::chrono::seconds(10)) {
                std::fprintf(stderr,
                             "bbgpu FATAL: RecordChunk: pool empty, allocation failed, nothing in "
                             "flight and no spare chunk for 10 s (free=%zu)\n",
                             free_chunks.size());
                std::abort();
            }
            // Do not hold recorder_mutex while waiting: the recording threads need it.
            pool.recycled.wait_for(lk, std::chrono::milliseconds(5));
            continue;
        }
        ++pool.waits;
        pool.recycled.wait_for(lk, std::chrono::milliseconds(20));
        if (free_chunks.empty() &&
            std::chrono::steady_clock::now() - last_alloc_try >= std::chrono::milliseconds(500)) {
            last_alloc_try = std::chrono::steady_clock::now();
            if (auto chunk = V27TryMakeChunk(RecordChunk::Capacity)) {
                return chunk;
            }
        }
    }
}


void Scheduler::SignalAfterHostCopies(std::function<void()> signal) {
    // A direct segment queues it too: signals queued before it must not be overtaken.
    if (!IsRecordingDeferred() && !direct_segment) {
        WaitHostCopies();
        signal();
        return;
    }
    BbCopy::FlushBatch();
    deferred_signals_issued.fetch_add(1, std::memory_order_relaxed);
    RecordOrdered([signal = std::move(signal), done = deferred_signals_done]() mutable {
        BbCopy::AfterCopies([signal = std::move(signal), done = std::move(done)] {
            signal();
            done->fetch_add(1, std::memory_order_release);
        });
    });
    KickRecording(true);
}

void Scheduler::WaitDeferredSignals() {
    const u64 issued = deferred_signals_issued.load(std::memory_order_relaxed);
    if (deferred_signals_done->load(std::memory_order_acquire) >= issued ||
        BbToggle::Disabled(BbToggle::OrderedGuestWrites)) {
        return;
    }
    BbStats::WaitTimer timer{BbStats::host_copies_wait_ns};
    KickRecording(true);
    while (deferred_signals_done->load(std::memory_order_acquire) < issued) {
        // Helps the copy threads the signals wait for.
        BbCopy::WaitAsync();
        std::this_thread::yield();
    }
}

namespace {
constexpr u32 HostCopyGranuleShift = 16;
constexpr u64 HostCopyMaxGranules = 64; // larger notes and checks are treated as everywhere
u32 HostCopySlotOf(u64 granule, u32 slots) {
    return u32((granule * 0x9e3779b97f4a7c15ull) >> 40) % slots;
}
} // namespace

void Scheduler::NoteHostCopySource(u64 address, u64 size) {
    if (size == 0) {
        return;
    }
    const u64 first = address >> HostCopyGranuleShift;
    const u64 last = (address + size - 1) >> HostCopyGranuleShift;
    std::scoped_lock lk{host_copy_sources_mutex};
    const u64 seq = ++host_copy_source_seq;
    if (last - first >= HostCopyMaxGranules) {
        host_copy_big_seq = seq;
        return;
    }
    for (u64 g = first; g <= last; ++g) {
        auto& slot = host_copy_slots[HostCopySlotOf(g, HostCopySlots)];
        if (slot.seq > host_copy_sources_done && slot.granule != g) {
            slot.granule = HostCopyWildcard; // two pending granules share it
        } else if (slot.granule != HostCopyWildcard || slot.seq <= host_copy_sources_done) {
            slot.granule = g;
        }
        slot.seq = seq;
    }
}

bool Scheduler::HostCopiesPendingFor(u64 address, u64 size) {
    if (size == 0) {
        return false;
    }
    std::scoped_lock lk{host_copy_sources_mutex};
    bool overlap = host_copy_big_seq > host_copy_sources_done;
    const u64 first = address >> HostCopyGranuleShift;
    const u64 last = (address + size - 1) >> HostCopyGranuleShift;
    if (last - first >= HostCopyMaxGranules) {
        overlap = true;
    }
    for (u64 g = first; !overlap && g <= last; ++g) {
        const auto& slot = host_copy_slots[HostCopySlotOf(g, HostCopySlots)];
        overlap = slot.seq > host_copy_sources_done &&
                  (slot.granule == g || slot.granule == HostCopyWildcard);
    }
    return overlap;
}

void Scheduler::WaitHostCopiesFor(u64 address, u64 size) {
    if (!HostCopiesPendingFor(address, std::max<u64>(size, 1))) {
        BbStats::host_copy_waits_skipped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    WaitHostCopies();
}

void Scheduler::WaitHostCopies() {
    u64 sources_seen;
    {
        std::scoped_lock lk{host_copy_sources_mutex};
        sources_seen = host_copy_source_seq;
    }
    // Copies noted after this point may still run when the waits below return.
    struct Forget {
        Scheduler& s;
        u64 seen;
        ~Forget() {
            std::scoped_lock lk{s.host_copy_sources_mutex};
            s.host_copy_sources_done = std::max(s.host_copy_sources_done, seen);
        }
    } forget{*this, sources_seen};
    if (host_copies_done.load(std::memory_order_acquire) < host_copies_issued) {
        BbStats::WaitTimer timer{BbStats::host_copies_wait_ns};
        BbStats::host_copy_waits.fetch_add(1, std::memory_order_relaxed);
        KickRecording(true);
        while (host_copies_done.load(std::memory_order_acquire) < host_copies_issued) {
            std::this_thread::yield();
        }
    }
    BbStats::WaitTimer timer{BbStats::copy_threads_wait_ns};
    BbCopy::WaitAsync();
}

void Scheduler::KickRecording(bool force) {
    ProducerScope producer{*this, "KickRecording"};
    if (workers.empty()) {
        return;
    }
    // Callers kick where nobody holds the raw command buffer: deferral resumes.
    if (direct_segment) {
        LeaveDirectSegment();
    }
    direct_mode = false;
    // bbport: a pass that may still get hoisted copies keeps its chunks until it ends.
    if (!force && pass_anchor.chunk && is_rendering) {
        return;
    }
    if (!force) {
        MaybeSplit();
    }
    // Batches of tens of KiB keep the queue handoff cheap relative to the work it carries.
    if (!force && full_chunks.empty() && CurrentChunk().Size() < 32 * 1024) {
        return;
    }
    HandOver();
}

void Scheduler::MaybeSplit() {
    if (workers.size() < 2 || current_segment + 1 >= MaxSegments || !IsRecordingDeferred() ||
        BbToggle::Disabled(BbToggle::ParallelRecording)) {
        return;
    }
    // Cutting inside a render pass closes and reopens it: only after a longer stretch.
    const size_t bytes = segment_bytes + CurrentChunk().Size();
    if (bytes < (is_rendering ? 2 * split_bytes : split_bytes)) {
        return;
    }
    if (is_rendering) {
        CarrySuspend(true);
        Record([enc = encoder](vk::CommandBuffer cmdbuf) { enc->EndRendering(cmdbuf); });
        is_rendering = false;
        resume_rendering = true;
    } else {
        CarrySuspend(false);
    }
    if (async_submit) {
        // Its recording thread ends the segment's command buffer (the pool is that thread's).
        Record([](vk::CommandBuffer cmdbuf) { Check(cmdbuf.end()); });
    }
    HandOver();
    ++current_segment;
    batch->segments[current_segment] = vk::CommandBuffer{};
    segment_bytes = 0;
    active_worker.store(current_segment % workers.size(), std::memory_order_relaxed);
    // The next command buffer starts without dynamic state: the next draw sets all of it.
    // Everything else (pipeline, vertex and index buffers, descriptors, push constants) every
    // draw and dispatch records itself.
    dynamic_state.Invalidate();
    CarryResume(false);
}

void Scheduler::HandOver() {
    // Entered from inside Record*() on this thread: a fault handler recording mid-command.
    if (const char* inside = producer_scope_where;
        inside && (std::strcmp(inside, "Record") == 0 || std::strcmp(inside, "RecordData") == 0 ||
                   std::strcmp(inside, "RecordOrdered") == 0 ||
                   std::strcmp(inside, "RetireChunk") == 0)) {
        ReportProducer("REENTERED recording", u32(bb_gettid()), inside, "HandOver");
    }
    ProducerScope producer{*this, "HandOver"};
    struct V27HandoverScope {
        V27HandoverScope() { ++v27_handover_depth; }
        ~V27HandoverScope() { --v27_handover_depth; }
    } v27_handover_scope;
    pass_anchor = {}; // its chunk goes to a recording thread
    ++pass_anchor_generation;
    if (!record_chunk || !ordered_chunk) {
        // Left behind by another HandOver interrupted between handing a chunk over and
        // taking a new one (see ProducerScope). Recover instead of dereferencing null.
        ReportProducer("HandOver without a current chunk", producer_tid.load(), "?", "HandOver");
        if (!record_chunk) {
            record_chunk = AcquireChunk();
        }
        if (!ordered_chunk) {
            ordered_chunk = AcquireChunk();
        }
    }
    const bool commands = !full_chunks.empty() || !record_chunk->Empty();
    const bool ordered = !ordered_full.empty() || !ordered_chunk->Empty();
    if (!commands && !ordered) {
        return;
    }
    const bool hand_record = !record_chunk->Empty();
    const bool hand_ordered = !ordered_chunk->Empty();
    Worker& worker = *workers[current_segment % workers.size()];
    bool wake = false;
    {
        std::scoped_lock lk{recorder_mutex};
        // The chunks that take the current ones' places, swapped in below: record_chunk and
        // ordered_chunk are never null, not even for a fault handler recording on this thread
        // meanwhile (issue #100). Taken under this lock: one take per hand-off of a lock the
        // recording threads contend for.
        std::unique_ptr<RecordChunk> next_record = hand_record ? TakeFreeChunk() : nullptr;
        std::unique_ptr<RecordChunk> next_ordered = hand_ordered ? TakeFreeChunk() : nullptr;
        if (commands) {
            for (auto& chunk : full_chunks) {
                chunk->segment = current_segment;
                chunk->batch = batch;
                worker.queue.push_back(std::move(chunk));
                ++batch->handed[current_segment];
            }
            if (next_record) {
                record_chunk.swap(next_record); // next_record: the chunk handed over
                segment_bytes += next_record->Size();
                next_record->segment = current_segment;
                next_record->batch = batch;
                worker.queue.push_back(std::move(next_record));
                ++batch->handed[current_segment];
            }
            worker.queued.store(worker.queue.size(), std::memory_order_release);
            wake = worker.sleeping;
        }
        if (ordered) {
            // They run after the commands handed over with them (recorded before or among them).
            const auto queue = [&](std::unique_ptr<RecordChunk> chunk) {
                chunk->segment = current_segment;
                chunk->batch = batch;
                chunk->after = batch->handed[current_segment];
                ordered_queue.push_back(std::move(chunk));
            };
            for (auto& chunk : ordered_full) {
                queue(std::move(chunk));
            }
            if (next_ordered) {
                ordered_chunk.swap(next_ordered); // next_ordered: the chunk handed over
                queue(std::move(next_ordered));
            }
            ordered_queued.store(ordered_queue.size(), std::memory_order_release);
            // Any thread may run them; the current segment's thread is woken for them (when it
            // sleeps): it spins for work anyway, and waking another thread per small copy cost
            // a few percent of the frame rate on 4 cores / 8 threads. A thread that is awake
            // picks them up by itself.
            if (!ordered_running) {
                wake |= worker.sleeping;
            }
        }
    }
    full_chunks.clear();
    ordered_full.clear();
    // A busy thread picks the new chunks up by itself: waking it is a syscall per draw.
    if (wake) {
        worker.cv.notify_one();
    }
}

bool Scheduler::RecordingIdle() const {
    if (!ordered_queue.empty() || ordered_running) {
        return false;
    }
    for (const auto& worker : workers) {
        if (!worker->queue.empty() || worker->busy) {
            return false;
        }
    }
    return true;
}

bool Scheduler::OrderedReady() const {
    if (ordered_queue.empty() || ordered_running) {
        return false;
    }
    const RecordChunk& next = *ordered_queue.front();
    for (u32 i = 0; i < next.segment; ++i) {
        if (next.batch->recorded[i] != next.batch->handed[i]) {
            return false;
        }
    }
    return next.batch->recorded[next.segment] >= next.after;
}

void Scheduler::SyncRecording() {
    if (workers.empty()) {
        return;
    }
    KickRecording(true);
    BbStats::WaitTimer timer{BbStats::sync_recording_ns};
    std::unique_lock lk{recorder_mutex};
    ++idle_waiters;
    recorder_idle_cv.wait(lk, [this] { return RecordingIdle(); });
    --idle_waiters;
}

void Scheduler::EnterDirectMode() {
    // bbport: with submissions going out from the recording threads, the commands recorded
    // here get a segment of their own, from this thread's pool, after the segments handed over:
    // the recording threads go on with those instead of this thread waiting for them (~90 us,
    // the upscaler's passes every frame). BB_DIRECT_SEGMENT=0: the wait.
    static const bool own_segment = [] {
        const char* env = std::getenv("BB_DIRECT_SEGMENT");
        return !(env && env[0] == '0');
    }();
    if (own_segment && async_submit && current_segment + 2 < MaxSegments &&
        !BbToggle::Disabled(BbToggle::ThreadedRecording)) {
        if (is_rendering) {
            CarrySuspend(true);
            Record([enc = encoder](vk::CommandBuffer cmdbuf) { enc->EndRendering(cmdbuf); });
            is_rendering = false;
            resume_rendering = true;
        } else {
            CarrySuspend(false);
        }
        // A segment nothing was handed to yet is not begun: it becomes the direct one.
        const bool untouched =
            batch->handed[current_segment] == 0 && full_chunks.empty() && CurrentChunk().Empty();
        if (!untouched) {
            // Its recording thread ends the segment's command buffer (the pool is that thread's).
            Record([](vk::CommandBuffer cmdbuf) { Check(cmdbuf.end()); });
            HandOver();
            ++current_segment;
        }
        if (!direct_pool) {
            direct_pool = std::make_unique<CommandPool>(instance, &work_semaphore);
        }
        current_cmdbuf = BeginCommandBuffer(*direct_pool);
        batch->segments[current_segment] = current_cmdbuf;
        segment_bytes = 0;
        direct_mode = true;
        direct_segment = true;
        dynamic_state.Invalidate();
        CarryResume(false);
        return;
    }
    SyncRecording();
    direct_mode = true;
    // The recording threads are idle: this thread may use the segment's command pool.
    auto& cmdbuf = batch->segments[current_segment];
    if (!cmdbuf) {
        cmdbuf = BeginCommandBuffer(*workers[current_segment % workers.size()]->pool);
    }
    current_cmdbuf = cmdbuf;
}

void Scheduler::LeaveDirectSegment() {
    if (is_rendering) {
        CarrySuspend(true);
        encoder->EndRendering(current_cmdbuf);
        is_rendering = false;
        resume_rendering = true;
    } else {
        CarrySuspend(false);
    }
    Check(current_cmdbuf.end());
    current_cmdbuf = vk::CommandBuffer{};
    direct_mode = false;
    direct_segment = false;
    ++current_segment;
    batch->segments[current_segment] = vk::CommandBuffer{};
    segment_bytes = 0;
    active_worker.store(current_segment % workers.size(), std::memory_order_relaxed);
    dynamic_state.Invalidate();
    CarryResume(false);
}

void Scheduler::RecorderThread(std::stop_token stoken, u32 index) {
    if (index == 0) {
        Common::SetCurrentThreadName("bb:VkRecorder");
    } else {
        char name[16];
        std::snprintf(name, sizeof(name), "bb:VkRecorder%u", index);
        Common::SetCurrentThreadName(name);
    }
    BbThreads::MakeCritical("VkRecorder");
    Worker& worker = *workers[index];
    std::vector<std::unique_ptr<RecordChunk>> ordered;
    const auto has_work = [&] {
        return !worker.queue.empty() || OrderedReady();
    };
    // Takes the next work, with recorder_mutex held and has_work() true: every ordered chunk
    // that is ready (into `ordered`), else the next chunk of this thread's queue.
    const auto take = [&](std::unique_ptr<RecordChunk>& chunk) {
        if (OrderedReady()) {
            // Every chunk whose commands are recorded, in order.
            do {
                ordered.push_back(std::move(ordered_queue.front()));
                ordered_queue.pop_front();
            } while (OrderedReady());
            ordered_running = true;
            ordered_queued.store(ordered_queue.size(), std::memory_order_release);
        } else {
            chunk = std::move(worker.queue.front());
            worker.queue.pop_front();
            worker.queued.store(worker.queue.size(), std::memory_order_release);
            worker.busy = true;
        }
    };
    std::unique_ptr<RecordChunk> chunk;
    while (true) {
        // Work that was waiting when the last chunk went back is taken under that same
        // lock (it took recorder_mutex again here before), so this only runs when there was none.
        if (!chunk && ordered.empty()) {
            // The thread of the segment being recorded spins briefly before sleeping: its next
            // chunk usually follows within microseconds, and a sleeping thread costs the
            // producer a wake-up syscall per kick. With few hardware threads (Steam Deck: 8) the
            // spin would take time from guest threads. The others sleep until a new segment
            // reaches them.
            if (active_worker.load(std::memory_order_relaxed) == index) {
                static const auto spin_time =
                    std::chrono::microseconds(BbThreads::Available() >= 12 ? 200 : 20);
                const auto spin_until = std::chrono::steady_clock::now() + spin_time;
                for (u32 spins = 1; worker.queued.load(std::memory_order_acquire) == 0 &&
                                    ordered_queued.load(std::memory_order_acquire) == 0;
                     ++spins) {
                    __builtin_ia32_pause();
                    // The clock is read every 256 pauses, not per iteration.
                    if (!(spins & 255) && (stoken.stop_requested() ||
                                           std::chrono::steady_clock::now() >= spin_until)) {
                        break;
                    }
                }
            }
            std::unique_lock lk{recorder_mutex};
            if (!has_work()) {
                worker.sleeping = true;
                worker.cv.wait(lk, stoken, has_work);
                worker.sleeping = false;
                if (!has_work()) {
                    return; // stop requested
                }
            }
            take(chunk);
        }
        if (!ordered.empty()) {
            for (auto& task : ordered) {
                task->Execute({});
            }
            std::scoped_lock lk{recorder_mutex};
            for (auto& task : ordered) {
                free_chunks.push_back(std::move(task));
            }
            V27PoolOf(this).recycled.notify_all(); // v27
            ordered.clear();
            ordered_running = false;
            if (idle_waiters) {
                recorder_idle_cv.notify_all();
            }
            if (has_work()) {
                take(chunk);
            }
            continue;
        }
        // The segment's command buffer is begun by the first chunk; it is ended at the
        // submission, after SyncRecording(). Only this thread uses the pool meanwhile.
        auto& cmdbuf = chunk->batch->segments[chunk->segment];
        if (!cmdbuf) {
            cmdbuf = BeginCommandBuffer(*worker.pool);
        }
        chunk->Execute(cmdbuf);
        std::scoped_lock lk{recorder_mutex};
        ++chunk->batch->recorded[chunk->segment];
        free_chunks.push_back(std::move(chunk));
        worker.busy = false;
        V27PoolOf(this).recycled.notify_all(); // v27
        if (worker.queue.empty() && idle_waiters) {
            recorder_idle_cv.notify_all();
        }
        if (has_work()) {
            take(chunk);
        }
    }
}

void Scheduler::Flush(SubmitInfo& info) {
    // When flushing, we only send data to the driver; no waiting is necessary.
    SubmitExecution(info);
}

void Scheduler::Flush() {
    SubmitInfo info{};
    Flush(info);
}

void Scheduler::Finish() {
    // When finishing, we need to wait for the submission to have executed on the device.
    const u64 presubmit_tick = CurrentTick();
    SubmitInfo info{};
    SubmitExecution(info);
    Wait(presubmit_tick);
}

void Scheduler::Wait(u64 tick) {
    if (tick >= work_semaphore.CurrentTick()) {
        // Make sure we are not waiting for the current tick without signalling
        SubmitInfo info{};
        Flush(info);
    }
    BbStats::WaitTimer timer{BbStats::tick_wait_ns};
    work_semaphore.Wait(tick);
}

void Scheduler::PopPendingOperations() {
    if (num_pending_ops.load(std::memory_order_acquire) == 0) {
        return; // every draw comes here
    }
    std::unique_lock lk(pending_ops_mutex);
    // bbport: this runs on every draw and dispatch. Querying the timeline semaphore is an
    // ioctl, so it is skipped when nothing waits and done once per 32 calls (~0.3 ms; reading
    // the clock per draw instead was itself a hot spot).
    if (pending_ops.empty() && release_ops.empty()) {
        return;
    }
    // bbport-switch: the releases have a queue of their own (DeferOperationPastNext).
    const u64 oldest = std::min(pending_ops.empty() ? ~u64{0} : pending_ops.front().gpu_tick,
                                release_ops.empty() ? ~u64{0} : release_ops.front().gpu_tick);
    if (!work_semaphore.IsFree(oldest)) {
        if ((++pending_polls & 31) != 0 && !BbToggle::Disabled(BbToggle::PendingPollLimit)) {
            return;
        }
        work_semaphore.Refresh();
    }
    for (auto* queue : {&pending_ops, &release_ops}) {
        while (!queue->empty() && work_semaphore.IsFree(queue->front().gpu_tick)) {
            queue->front().callback();
            queue->pop();
            num_pending_ops.fetch_sub(1, std::memory_order_release);
        }
    }
}

SubmissionBatch* Scheduler::AcquireBatch() {
    std::scoped_lock lk{recorder_mutex};
    SubmissionBatch* next;
    if (free_batches.empty()) {
        next = all_batches.emplace_back(std::make_unique<SubmissionBatch>()).get();
    } else {
        next = free_batches.back();
        free_batches.pop_back();
    }
    next->Reset();
    return next;
}

void Scheduler::AllocateWorkerCommandBuffers() {
    if (async_submit) {
        // BB_ASYNC_SUBMIT: the earlier submissions may still be recorded (and their pools
        // used) on the recording threads: segment 0 is begun there too, on its first chunk,
        // or by EnterDirectMode once they are idle.
        batch = AcquireBatch();
        current_cmdbuf = vk::CommandBuffer{};
        direct_mode = false;
    } else {
        const vk::CommandBufferBeginInfo begin_info = {
            .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
        };
        current_cmdbuf = command_pool.Commit();
        Check(current_cmdbuf.begin(begin_info));
        // bbport: the first segment (worker 0, whose pool this is) of the next submission.
        if (!batch) {
            batch = AcquireBatch();
        }
        batch->Reset();
        batch->segments[0] = current_cmdbuf;
    }
    current_segment = 0;
    segment_bytes = 0;
    active_worker.store(0, std::memory_order_relaxed);

    // Invalidate dynamic state so it gets applied to the new command buffer.
    dynamic_state.Invalidate();

#if TRACY_GPU_ENABLED
    auto* profiler_ctx = instance.GetProfilerContext();
    if (profiler_ctx) {
        static const auto scope_loc =
            GPU_SCOPE_LOCATION("Guest Frame", MarkersPalette::GpuMarkerColor);
        new (profiler_scope) tracy::VkCtxScope{profiler_ctx, &scope_loc, current_cmdbuf, true};
    }
#endif
}

void Scheduler::SubmitExecution(SubmitInfo& info) {
    ProducerScope producer{*this, "SubmitExecution"};
    if (async_submit) {
        SubmitAsync(info);
        return;
    }
    std::scoped_lock lk{submit_mutex};
    const u64 signal_value = work_semaphore.NextTick();

#if TRACY_GPU_ENABLED
    auto* profiler_ctx = instance.GetProfilerContext();
    if (profiler_ctx) {
        profiler_scope->~VkCtxScope();
        TracyVkCollect(profiler_ctx, batch->segments[0]);
    }
#endif

    if (on_submit) {
        on_submit(info);
    }

    EndRendering();
    CarrySuspend(false);
    if (auto* profiler = GpuProfiler::Get(); profiler && profiler->Records(this)) {
        // Until the next submission's first timestamp: mostly the GPU waiting for it.
        profiler->Mark(0x5B317ull, [] { return std::string{"(between submissions: GPU idle)"}; });
    }
    SyncRecording();
    // Guest memory copies into staging read by this submission (copy threads).
    WaitHostCopies();
    resume_rendering = false;
    // bbport: the segments' command buffers in stream order (the recording threads are idle).
    std::array<vk::CommandBuffer, MaxSegments> cmdbufs;
    u32 num_cmdbufs = 0;
    if (workers.empty()) {
        cmdbufs[num_cmdbufs++] = current_cmdbuf;
    } else {
        for (u32 i = 0; i <= current_segment; ++i) {
            if (batch->segments[i]) {
                cmdbufs[num_cmdbufs++] = batch->segments[i];
            }
        }
        recorded_segments.fetch_add(num_cmdbufs, std::memory_order_relaxed);
        recorded_submissions.fetch_add(1, std::memory_order_relaxed);
    }
    for (u32 i = 0; i < num_cmdbufs; ++i) {
        Check(cmdbufs[i].end());
    }

    const vk::Semaphore timeline = work_semaphore.Handle();
    info.AddSignal(timeline, signal_value);

    // The second wait is the presented frame's ready semaphore: the present pass reads that
    // frame with a blit (transfer stage), which ColorAttachmentOutput did not cover. From
    // bbport 0.6 (8185b88, deadinside28/bloodborne_pc).
    static constexpr std::array<vk::PipelineStageFlags, 2> wait_stage_masks = {
        vk::PipelineStageFlagBits::eAllCommands,
        vk::PipelineStageFlagBits::eAllCommands,
    };

    const vk::TimelineSemaphoreSubmitInfo timeline_si = {
        .waitSemaphoreValueCount = info.num_wait_semas,
        .pWaitSemaphoreValues = info.wait_ticks.data(),
        .signalSemaphoreValueCount = info.num_signal_semas,
        .pSignalSemaphoreValues = info.signal_ticks.data(),
    };

    const vk::SubmitInfo submit_info = {
        .pNext = &timeline_si,
        .waitSemaphoreCount = info.num_wait_semas,
        .pWaitSemaphores = info.wait_semas.data(),
        .pWaitDstStageMask = wait_stage_masks.data(),
        .commandBufferCount = num_cmdbufs,
        .pCommandBuffers = cmdbufs.data(),
        .signalSemaphoreCount = info.num_signal_semas,
        .pSignalSemaphores = info.signal_semas.data(),
    };

    for (auto& operation : info.before_submit) {
        operation();
    }
    ImGui::Core::TextureManager::Submit();
    Breadcrumbs::NoteSubmit(crumb_stream, signal_value, Breadcrumbs::LastNoted(crumb_stream));
    BB_SUBMIT_BEGIN("scheduler");
    auto submit_result = instance.GetGraphicsQueue().submit(submit_info, info.fence);
    BB_SUBMIT_END(submit_result, info.num_wait_semas);
    if (submit_result == vk::Result::eErrorDeviceLost) {
        Breadcrumbs::ReportDeviceLost("submit");
    }
    ASSERT_MSG(submit_result != vk::Result::eErrorDeviceLost, "Device lost during submit");
    submitted_tick.store(signal_value, std::memory_order_release);
    submitted_tick.notify_all();

    // bbport: no semaphore query here (an ioctl per submission, ~3% of the recording thread):
    // PopPendingOperations asks when an operation waits, the GPU signal thread on every fence.
    AllocateWorkerCommandBuffers();
    CarryResume(false);

    // Apply pending operations
    PopPendingOperations();
}

void Scheduler::SubmitAsync(SubmitInfo& info) {
    const u64 signal_value = work_semaphore.NextTick();
    if (on_submit) {
        on_submit(info);
    }
    EndRendering();
    CarrySuspend(false);
    if (auto* profiler = GpuProfiler::Get(); profiler && profiler->Records(this)) {
        profiler->Mark(0x5B317ull, [] { return std::string{"(between submissions: GPU idle)"}; });
    }
    resume_rendering = false;
    // The batch's last command, taken as it closes (the submission goes out later, from a
    // recording thread, after commands of the next batch may have been noted).
    const u64 crumb_last = Breadcrumbs::LastNoted(crumb_stream);
    // Every segment's command buffer is ended by its recording thread (the pool is its own);
    // MaybeSplit ended the earlier ones. A direct segment is this thread's.
    if (direct_segment) {
        Check(current_cmdbuf.end());
        current_cmdbuf = vk::CommandBuffer{};
        direct_mode = false;
        direct_segment = false;
    } else {
        Record([](vk::CommandBuffer cmdbuf) { Check(cmdbuf.end()); });
    }
    // Guest memory copies into staging this submission reads: on the copy threads by then.
    BbCopy::FlushBatch();
    info.AddSignal(work_semaphore.Handle(), signal_value);
    // Goes out once the commands handed over before it are recorded (an ordered task: in order
    // with the other submissions and after the copies and signals queued before it).
    RecordOrdered([this, submitted = batch, info = std::move(info), signal_value,
                   crumb_last]() mutable {
        BbCopy::WaitAsync();
        std::array<vk::CommandBuffer, MaxSegments> cmdbufs;
        u32 num_cmdbufs = 0;
        for (u32 i = 0; i < MaxSegments; ++i) {
            if (submitted->segments[i]) {
                cmdbufs[num_cmdbufs++] = submitted->segments[i];
            }
        }
        recorded_segments.fetch_add(num_cmdbufs, std::memory_order_relaxed);
        recorded_submissions.fetch_add(1, std::memory_order_relaxed);
        // As above: every wait covers all stages (bbport 0.6).
        static constexpr std::array<vk::PipelineStageFlags, 4> wait_stage_masks = {
            vk::PipelineStageFlagBits::eAllCommands,
            vk::PipelineStageFlagBits::eAllCommands,
            vk::PipelineStageFlagBits::eAllCommands,
            vk::PipelineStageFlagBits::eAllCommands,
        };
        const vk::TimelineSemaphoreSubmitInfo timeline_si = {
            .waitSemaphoreValueCount = info.num_wait_semas,
            .pWaitSemaphoreValues = info.wait_ticks.data(),
            .signalSemaphoreValueCount = info.num_signal_semas,
            .pSignalSemaphoreValues = info.signal_ticks.data(),
        };
        const vk::SubmitInfo submit_info = {
            .pNext = &timeline_si,
            .waitSemaphoreCount = info.num_wait_semas,
            .pWaitSemaphores = info.wait_semas.data(),
            .pWaitDstStageMask = wait_stage_masks.data(),
            .commandBufferCount = num_cmdbufs,
            .pCommandBuffers = cmdbufs.data(),
            .signalSemaphoreCount = info.num_signal_semas,
            .pSignalSemaphores = info.signal_semas.data(),
        };
        {
            std::scoped_lock lk{submit_mutex};
            for (auto& operation : info.before_submit) {
                operation();
            }
            Breadcrumbs::NoteSubmit(crumb_stream, signal_value, crumb_last);
            BB_SUBMIT_BEGIN("recording thread");
            const auto result = instance.GetGraphicsQueue().submit(submit_info, info.fence);
            BB_SUBMIT_END(result, info.num_wait_semas);
            if (result == vk::Result::eErrorDeviceLost) {
                Breadcrumbs::ReportDeviceLost("submit");
            }
            ASSERT_MSG(result != vk::Result::eErrorDeviceLost, "Device lost during submit");
        }
        submitted_tick.store(signal_value, std::memory_order_release);
        submitted_tick.notify_all();
        std::scoped_lock lk{recorder_mutex};
        free_batches.push_back(submitted);
    });
    KickRecording(true);
    AllocateWorkerCommandBuffers();
    CarryResume(false);
    PopPendingOperations();
}

void Scheduler::PriorityPendingOpsThread(std::stop_token stoken) {
    Common::SetCurrentThreadName("shadPS4:GpuSchedPriorityPendingOpsRunner");

    while (!stoken.stop_requested()) {
        PendingOp op;
        {
            std::unique_lock lk(priority_pending_ops_mutex);
            priority_pending_ops_cv.wait(lk, stoken,
                                         [this] { return !priority_pending_ops.empty(); });
            if (stoken.stop_requested()) {
                break;
            }

            op = std::move(priority_pending_ops.front());
            priority_pending_ops.pop();
        }

        work_semaphore.Wait(op.gpu_tick);
        if (stoken.stop_requested()) {
            break;
        }

        op.callback();
    }
}

void DynamicState::Commit(const Instance& instance, const vk::CommandBuffer& cmdbuf) {
    // A null command buffer only updates the dirty flags, exactly as recording would.
    CommitWith(instance.IsDepthBoundsSupported(), instance.IsDynamicColorWriteMaskSupported(),
               instance.IsAttachmentFeedbackLoopLayoutSupported(), [&](auto&& command) {
                   if (cmdbuf) {
                       command(cmdbuf);
                   }
               });
}

} // namespace Vulkan

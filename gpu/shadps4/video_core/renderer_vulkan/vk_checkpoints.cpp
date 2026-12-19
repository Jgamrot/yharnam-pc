// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/vk_checkpoints.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "video_core/buffer_cache/buffer.h"
#include "video_core/gpu_events.h"
#include "video_core/renderer_vulkan/vk_instance.h"

namespace Vulkan {
namespace {

struct Entry {
    std::atomic<u64> seq{0};
    u32 kind{};
    u32 a{};
    u32 b{};
    u32 c{};
    u64 hash{};
    u64 extra{};
    u64 aux1{};
    u64 aux2{};
    u64 timeline{};
};

// 2^17 commands: at a few thousand a second, the last minute or so. The hang is at the end,
// so the entries its markers name are the newest.
constexpr u32 RingBits = 17;
constexpr u32 RingSize = 1u << RingBits;
Entry ring[RingSize];
std::atomic<u64> next_seq{1};
/// One ordinal for the entries a person reads as "a draw": guest draw and sanity lines share
/// it, so a skipped draw has the same number the trail would have given it.
std::atomic<u32> guest_ordinal{0};
std::atomic<bool> available{false};
/// The 3 group counts of each indirect dispatch, copied on the GPU just before it runs.
/// Deliberately never freed: a global destructor would run after the Vulkan device is gone.
VideoCore::Buffer* args_copies = nullptr;
constexpr u64 ArgsStride = 16;

// The ring lives in memory only: a hang that ends in a reset, a kill or a freeze leaves
// nothing behind. A background thread appends what was recorded since its last pass to a
// file, so the trail up to the hang is already on disk when the process dies.
std::atomic<u64> flushed_seq{0};
std::mutex flush_mutex;
/// One old trace kept: together they hold the last minutes of commands.
constexpr u64 TraceRotateBytes = 32u << 20;

/// Where the trace goes: the crash dump folder when set (next to the dumps), else the
/// working directory.
std::filesystem::path TracePath() {
    const char* dir = std::getenv("BB_CRASH_DUMP_DIR");
    return std::filesystem::path(dir != nullptr && *dir != '\0' ? dir : ".") /
           "gpu-checkpoints.log";
}

const char* KindName(u32 kind) {
    switch (static_cast<CheckpointKind>(kind)) {
    case CheckpointKind::Submit:
        return "submit";
    case CheckpointKind::Draw:
        return "draw";
    case CheckpointKind::DrawIndirect:
        return "draw indirect";
    case CheckpointKind::Dispatch:
        return "dispatch";
    case CheckpointKind::DispatchIndirect:
        return "dispatch indirect";
    case CheckpointKind::Upscaler:
        return "upscaler";
    case CheckpointKind::Done:
        return "DONE";
    case CheckpointKind::Pass:
        return "pass";
    case CheckpointKind::PassDone:
        return "pass DONE";
    case CheckpointKind::Source:
        return "command";
    case CheckpointKind::Guest:
        return "guest";
    case CheckpointKind::GuestVertex:
        return "guest vertex";
    case CheckpointKind::SnapshotImage:
        return "snapshot image";
    case CheckpointKind::SnapshotBuffer:
        return "snapshot buffer";
    case CheckpointKind::Sanity:
        return "sanity";
    }
    return "?";
}

const char* SanityFieldName(u32 field) {
    switch (field) {
    case 0:
        return "index/vertex count";
    case 1:
        return "instance count";
    case 2:
        return "indirect count";
    case 3:
        return "dispatch groups";
    case 4:
        return "buffer range";
    case 5:
        return "image range";
    case 6:
        return "null descriptor";
    }
    return "?";
}

void PrintAgo(u32 created, u32 destroyed) {
    if (created != ~0u) {
        std::printf(" (created %u events ago", created);
    } else {
        std::printf(" (created: not in the event ring");
    }
    if (destroyed != ~0u) {
        std::printf(", destroyed %u events ago)", destroyed);
    } else {
        std::printf(", not destroyed)");
    }
}

void PrintEntry(u64 seq, const char* prefix) {
    if (seq == 0) {
        return;
    }
    const Entry& e = ring[seq & (RingSize - 1)];
    if (e.seq.load(std::memory_order_acquire) != seq) {
        std::printf("%s %llu: (entry overwritten)\n", prefix, static_cast<unsigned long long>(seq));
        return;
    }
    if (e.kind == static_cast<u32>(CheckpointKind::Source)) {
        // hash is the file name literal's address (still mapped), a the line.
        std::printf("%s %llu t%llu: command at %s:%u\n", prefix,
                    static_cast<unsigned long long>(seq),
                    static_cast<unsigned long long>(e.timeline),
                    reinterpret_cast<const char*>(static_cast<uintptr_t>(e.hash)), e.a);
    } else if (e.kind == static_cast<u32>(CheckpointKind::Guest)) {
        // a is the ordinal in this run, b says draw or dispatch, hash the guest address,
        // extra the index offset of a draw.
        std::printf("%s %llu t%llu: guest %s #%u at 0x%llx", prefix,
                    static_cast<unsigned long long>(seq),
                    static_cast<unsigned long long>(e.timeline),
                    e.b ? "dispatch" : "draw", e.a,
                    static_cast<unsigned long long>(e.hash));
        if (!e.b && e.extra != 0) {
            std::printf(" + index %llu", static_cast<unsigned long long>(e.extra));
        }
        std::printf("\n");
    } else if (e.kind == static_cast<u32>(CheckpointKind::GuestVertex)) {
        // hash is the vertex buffer's guest address, extra its size, b the stride, c the
        // first vertex the draw reads.
        std::printf("%s %llu t%llu: guest vertex #%u at 0x%llx + %u x %u (size %llu)\n", prefix,
                    static_cast<unsigned long long>(seq),
                    static_cast<unsigned long long>(e.timeline), e.a,
                    static_cast<unsigned long long>(e.hash), e.c, e.b,
                    static_cast<unsigned long long>(e.extra));
    } else if (e.kind == static_cast<u32>(CheckpointKind::SnapshotImage)) {
        // b/c: events ago the image was created/destroyed (~0 = none); hash the bound view,
        // extra the image behind it, aux1 its guest size, aux2 the packed view range.
        std::printf("%s %llu t%llu: snapshot image #%u view 0x%llx image 0x%llx size %llu mip "
                    "%u+%u layer %u+%u", prefix,
                    static_cast<unsigned long long>(seq),
                    static_cast<unsigned long long>(e.timeline), e.a,
                    static_cast<unsigned long long>(e.hash),
                    static_cast<unsigned long long>(e.extra),
                    static_cast<unsigned long long>(e.aux1), u32(e.aux2 & 0xffff),
                    u32((e.aux2 >> 16) & 0xffff), u32((e.aux2 >> 32) & 0xffff),
                    u32((e.aux2 >> 48) & 0xffff));
        PrintAgo(e.b, e.c);
        std::printf("\n");
    } else if (e.kind == static_cast<u32>(CheckpointKind::SnapshotBuffer)) {
        // hash the bound buffer, extra the guest address, aux1 the size, aux2 the offset.
        std::printf("%s %llu t%llu: snapshot buffer #%u buffer 0x%llx at 0x%llx size %llu offset "
                    "%llu", prefix,
                    static_cast<unsigned long long>(seq),
                    static_cast<unsigned long long>(e.timeline), e.a,
                    static_cast<unsigned long long>(e.hash),
                    static_cast<unsigned long long>(e.extra),
                    static_cast<unsigned long long>(e.aux1),
                    static_cast<unsigned long long>(e.aux2));
        PrintAgo(e.b, e.c);
        std::printf("\n");
    } else if (e.kind == static_cast<u32>(CheckpointKind::Sanity)) {
        // a is the draw ordinal ("draw number", shared with the guest draw lines), b the field
        // that failed, c its value.
        std::printf("%s %llu t%llu: sanity SKIP draw #%u: %s = %u (shader %016llx)\n", prefix,
                    static_cast<unsigned long long>(seq),
                    static_cast<unsigned long long>(e.timeline), e.a, SanityFieldName(e.b), e.c,
                    static_cast<unsigned long long>(e.hash));
    } else {
        std::printf("%s %llu t%llu: %s %u %u %u shader %016llx\n", prefix,
                    static_cast<unsigned long long>(seq),
                    static_cast<unsigned long long>(e.timeline), KindName(e.kind), e.a, e.b, e.c,
                    static_cast<unsigned long long>(e.hash));
    }
    if (e.kind == static_cast<u32>(CheckpointKind::DispatchIndirect) && args_copies) {
        const u64 slot = (seq & (RingSize - 1)) * ArgsStride;
        args_copies->Invalidate(slot, 3 * sizeof(u32));
        const auto* counts =
            reinterpret_cast<const u32*>(args_copies->mapped_data.data() + slot);
        std::printf("      its group counts: %u x %u x %u\n", counts[0], counts[1], counts[2]);
    }
}

/// One ring entry as a line for the trace file: the same words PrintEntry prints.
void WriteEntry(std::FILE* file, u64 seq) {
    Entry& e = ring[seq & (RingSize - 1)];
    if (e.seq.load(std::memory_order_acquire) != seq) {
        return; // overwritten: too old to be worth a line
    }
    const u32 kind = e.kind;
    const u32 a = e.a;
    const u32 b = e.b;
    const u32 c = e.c;
    const u64 hash = e.hash;
    const u64 extra = e.extra;
    const u64 aux1 = e.aux1;
    const u64 aux2 = e.aux2;
    const u64 timeline = e.timeline;
    if (e.seq.load(std::memory_order_acquire) != seq) {
        return; // overwritten while it was read
    }
    const auto s = static_cast<unsigned long long>(seq);
    const auto t = static_cast<unsigned long long>(timeline);
    const auto write_ago = [file](u32 created, u32 destroyed) {
        if (created != ~0u) {
            std::fprintf(file, " (created %u events ago", created);
        } else {
            std::fprintf(file, " (created: not in the event ring");
        }
        if (destroyed != ~0u) {
            std::fprintf(file, ", destroyed %u events ago)", destroyed);
        } else {
            std::fprintf(file, ", not destroyed)");
        }
    };
    if (kind == static_cast<u32>(CheckpointKind::Source)) {
        std::fprintf(file, "%llu t%llu command at %s:%u\n", s, t,
                     reinterpret_cast<const char*>(static_cast<uintptr_t>(hash)), a);
    } else if (kind == static_cast<u32>(CheckpointKind::Guest)) {
        std::fprintf(file, "%llu t%llu guest %s #%u at 0x%llx", s, t, b ? "dispatch" : "draw",
                     a, static_cast<unsigned long long>(hash));
        if (!b && extra != 0) {
            std::fprintf(file, " + index %llu", static_cast<unsigned long long>(extra));
        }
        std::fprintf(file, "\n");
    } else if (kind == static_cast<u32>(CheckpointKind::GuestVertex)) {
        std::fprintf(file, "%llu t%llu guest vertex #%u at 0x%llx + %u x %u (size %llu)\n", s, t,
                     a, static_cast<unsigned long long>(hash), c, b,
                     static_cast<unsigned long long>(extra));
    } else if (kind == static_cast<u32>(CheckpointKind::SnapshotImage)) {
        std::fprintf(file, "%llu t%llu snapshot image #%u view 0x%llx image 0x%llx size %llu mip "
                     "%u+%u layer %u+%u", s, t, a, static_cast<unsigned long long>(hash),
                     static_cast<unsigned long long>(extra),
                     static_cast<unsigned long long>(aux1), u32(aux2 & 0xffff),
                     u32((aux2 >> 16) & 0xffff), u32((aux2 >> 32) & 0xffff),
                     u32((aux2 >> 48) & 0xffff));
        write_ago(b, c);
        std::fprintf(file, "\n");
    } else if (kind == static_cast<u32>(CheckpointKind::SnapshotBuffer)) {
        std::fprintf(file, "%llu t%llu snapshot buffer #%u buffer 0x%llx at 0x%llx size %llu "
                     "offset %llu", s, t, a, static_cast<unsigned long long>(hash),
                     static_cast<unsigned long long>(extra),
                     static_cast<unsigned long long>(aux1),
                     static_cast<unsigned long long>(aux2));
        write_ago(b, c);
        std::fprintf(file, "\n");
    } else if (kind == static_cast<u32>(CheckpointKind::Sanity)) {
        std::fprintf(file, "%llu t%llu sanity SKIP draw #%u: %s = %u (shader %016llx)\n", s, t,
                     a, SanityFieldName(b), c, static_cast<unsigned long long>(hash));
    } else {
        std::fprintf(file, "%llu t%llu %s %u %u %u shader %016llx\n", s, t, KindName(kind), a,
                     b, c, static_cast<unsigned long long>(hash));
    }
}

/// Appends the entries recorded since the last pass to the trace file.
void FlushCheckpoints() {
    const u64 last = next_seq.load(std::memory_order_acquire);
    if (last == 0) {
        return;
    }
    // Bounded wait for the flush lock: on the crash path a deadlock in the flush would be
    // worse than a missing tail, and the periodic flush carries what it read.
    std::unique_lock lock{flush_mutex, std::try_to_lock};
    for (u32 tries = 0; !lock.owns_lock() && tries < 20; ++tries) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        lock.try_lock();
    }
    if (!lock.owns_lock()) {
        return;
    }
    const u64 flushed = flushed_seq.load(std::memory_order_relaxed);
    u64 seq = flushed + 1;
    if (seq >= last) {
        return;
    }
    const std::string path = TracePath().string();
    std::FILE* file = std::fopen(path.c_str(), "a");
    if (file == nullptr) {
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true)) {
            std::fprintf(stderr, "GPU checkpoint trace: could not open %s\n", path.c_str());
        }
        return;
    }
    std::fseek(file, 0, SEEK_END);
    if (std::ftell(file) == 0) {
        std::fprintf(file, "--- bbport GPU checkpoint trace ---\n");
    }
    if (last > RingSize && seq <= last - RingSize) {
        // The ring wrapped: the oldest entries are gone already.
        std::fprintf(file, "... %llu commands overwritten ...\n",
                     static_cast<unsigned long long>(last - RingSize - seq));
        seq = last - RingSize + 1;
    }
    for (; seq < last; ++seq) {
        WriteEntry(file, seq);
    }
    const long size = std::ftell(file);
    std::fclose(file);
    flushed_seq.store(last - 1, std::memory_order_relaxed);
    if (size > 0 && static_cast<u64>(size) > TraceRotateBytes) {
        std::error_code ec;
        std::filesystem::remove(path + ".1", ec);
        std::filesystem::rename(path, path + ".1", ec);
    }
}

/// Starts the background flush once (BB_GPU_CHECKPOINTS_FLUSH=0 turns it off,
/// BB_GPU_CHECKPOINTS_FLUSH_MS sets the period).
void StartFlushThread() {
    static std::once_flag once;
    std::call_once(once, [] {
        const char* off = std::getenv("BB_GPU_CHECKPOINTS_FLUSH");
        if (off != nullptr && off[0] == '0') {
            return;
        }
        const char* ms = std::getenv("BB_GPU_CHECKPOINTS_FLUSH_MS");
        const auto period = std::chrono::milliseconds(
            ms != nullptr ? std::strtol(ms, nullptr, 10) : 2000);
        std::thread([period] {
            for (;;) {
                std::this_thread::sleep_for(period);
                FlushCheckpoints();
            }
        }).detach();
    });
}

} // namespace

void GpuCheckpointsAvailable(bool is_available) {    available.store(is_available, std::memory_order_relaxed);
}

void GpuCheckpointsInit(const Instance& instance) {
    if (!GpuCheckpointsEnabled()) {
        return;
    }
    args_copies = new VideoCore::Buffer(instance, 0, RingSize * ArgsStride,
                                        VideoCore::MemoryType::HostCached,
                                        "GPU checkpoint dispatch counts");
    StartFlushThread();
}

bool GpuCheckpointsEnabled() {
    static const bool enabled = [] {
        const char* v = std::getenv("BB_GPU_CHECKPOINTS");
        return !(v && v[0] == '0');
    }();
    return enabled && available.load(std::memory_order_relaxed);
}

/// Publishes an entry: stamps the shared timeline (gpu_events.h, shared with the resource
/// event log), clears unused payload and stores the sequence.
void Seal(Entry& e, u64 seq) {
    e.aux1 = 0;
    e.aux2 = 0;
    e.timeline = VideoCore::NextGpuEvent();
    e.seq.store(seq, std::memory_order_release);
}

void GpuCheckpoint(vk::CommandBuffer cmdbuf, CheckpointKind kind, u32 a, u32 b, u32 c, u64 hash) {
    if (!GpuCheckpointsEnabled()) {
        return;
    }
    const u64 seq = next_seq.fetch_add(1, std::memory_order_relaxed);
    Entry& e = ring[seq & (RingSize - 1)];
    e.seq.store(0, std::memory_order_relaxed);
    e.kind = static_cast<u32>(kind);
    e.a = a;
    e.b = b;
    e.c = c;
    e.hash = hash;
    e.extra = 0;
    Seal(e, seq);
    VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdSetCheckpointNV(
        cmdbuf, reinterpret_cast<void*>(static_cast<uintptr_t>(seq)));
}

void GpuCheckpointDispatchIndirect(vk::CommandBuffer cmdbuf, vk::Buffer args, u64 offset,
                                   u64 shader_hash) {
    if (!GpuCheckpointsEnabled() || !args_copies) {
        return;
    }
    const u64 seq = next_seq.fetch_add(1, std::memory_order_relaxed);
    Entry& e = ring[seq & (RingSize - 1)];
    e.seq.store(0, std::memory_order_relaxed);
    e.kind = static_cast<u32>(CheckpointKind::DispatchIndirect);
    e.a = static_cast<u32>(offset);
    e.b = static_cast<u32>(offset >> 32);
    e.c = 0;
    e.hash = shader_hash;
    e.extra = 0;
    Seal(e, seq);
    // The counts were written by a compute shader (the indirect guard): the copy must see
    // them, or it would read the slot's old contents.
    const vk::MemoryBarrier2 before{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
        .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
    const vk::BufferCopy region{
        .srcOffset = offset,
        .dstOffset = (seq & (RingSize - 1)) * ArgsStride,
        .size = 3 * sizeof(u32),
    };
    cmdbuf.copyBuffer(args, args_copies->Handle(), region);
    VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdSetCheckpointNV(
        cmdbuf, reinterpret_cast<void*>(static_cast<uintptr_t>(seq)));
}

void GpuCheckpointSource(vk::CommandBuffer cmdbuf, u32 line, const char* file) {
    if (!GpuCheckpointsEnabled()) {
        return;
    }
    const u64 seq = next_seq.fetch_add(1, std::memory_order_relaxed);
    Entry& e = ring[seq & (RingSize - 1)];
    e.seq.store(0, std::memory_order_relaxed);
    e.kind = static_cast<u32>(CheckpointKind::Source);
    e.a = line;
    e.b = e.c = 0;
    e.hash = reinterpret_cast<u64>(file);
    e.extra = 0;
    Seal(e, seq);
    VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdSetCheckpointNV(
        cmdbuf, reinterpret_cast<void*>(static_cast<uintptr_t>(seq)));
}

void GpuCheckpointGuest(vk::CommandBuffer cmdbuf, VAddr address, bool dispatch, u32 aux) {
    if (!GpuCheckpointsEnabled()) {
        return;
    }
    const u64 seq = next_seq.fetch_add(1, std::memory_order_relaxed);
    Entry& e = ring[seq & (RingSize - 1)];
    e.seq.store(0, std::memory_order_relaxed);
    e.kind = static_cast<u32>(CheckpointKind::Guest);
    e.a = guest_ordinal.fetch_add(1, std::memory_order_relaxed) + 1;
    e.b = dispatch ? 1u : 0u;
    e.c = 0;
    e.hash = address;
    e.extra = aux;
    Seal(e, seq);
    VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdSetCheckpointNV(
        cmdbuf, reinterpret_cast<void*>(static_cast<uintptr_t>(seq)));
}

void GpuCheckpointVertex(vk::CommandBuffer cmdbuf, VAddr address, u32 stride, u32 first_vertex,
                         u64 size) {
    if (!GpuCheckpointsEnabled()) {
        return;
    }
    static std::atomic<u32> ordinal{0};
    const u64 seq = next_seq.fetch_add(1, std::memory_order_relaxed);
    Entry& e = ring[seq & (RingSize - 1)];
    e.seq.store(0, std::memory_order_relaxed);
    e.kind = static_cast<u32>(CheckpointKind::GuestVertex);
    e.a = ordinal.fetch_add(1, std::memory_order_relaxed) + 1;
    e.b = stride;
    e.c = first_vertex;
    e.hash = address;
    e.extra = size;
    Seal(e, seq);
    VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdSetCheckpointNV(
        cmdbuf, reinterpret_cast<void*>(static_cast<uintptr_t>(seq)));
}

void GpuCheckpointSnapshot(u32 index, u64 handle, u64 parent, u64 aux1, u64 aux2,
                           u32 created_events_ago, u32 destroyed_events_ago, bool image) {
    if (!GpuCheckpointsEnabled()) {
        return;
    }
    const u64 seq = next_seq.fetch_add(1, std::memory_order_relaxed);
    Entry& e = ring[seq & (RingSize - 1)];
    e.seq.store(0, std::memory_order_relaxed);
    e.kind = static_cast<u32>(image ? CheckpointKind::SnapshotImage
                                   : CheckpointKind::SnapshotBuffer);
    e.a = index;
    e.b = created_events_ago;
    e.c = destroyed_events_ago;
    e.hash = handle;
    e.extra = parent;
    e.aux1 = aux1;
    e.aux2 = aux2;
    e.timeline = VideoCore::NextGpuEvent();
    e.seq.store(seq, std::memory_order_release);
    // Ring only, no GPU marker: the snapshot must not change the timing of the game.
}

void GpuCheckpointSanity(u32 field, u32 value, u64 shader_hash) {
    if (!GpuCheckpointsEnabled()) {
        return;
    }
    const u64 seq = next_seq.fetch_add(1, std::memory_order_relaxed);
    Entry& e = ring[seq & (RingSize - 1)];
    e.seq.store(0, std::memory_order_relaxed);
    e.kind = static_cast<u32>(CheckpointKind::Sanity);
    e.a = guest_ordinal.fetch_add(1, std::memory_order_relaxed) + 1;
    e.b = field;
    e.c = value;
    e.hash = shader_hash;
    Seal(e, seq);
}

void GpuCheckpointsReport(const Instance& instance) {    if (!GpuCheckpointsEnabled()) {
        return;
    }
    // The trace file gets the same tail first: the report below is the last thing printed.
    FlushCheckpoints();
    const vk::Queue queue = instance.GetGraphicsQueue();
    u32 count = 0;
    VULKAN_HPP_DEFAULT_DISPATCHER.vkGetQueueCheckpointDataNV(queue, &count, nullptr);
    std::printf("GPU checkpoints: %u in flight\n", count);
    if (count != 0) {
        std::vector<VkCheckpointDataNV> data(count);
        for (auto& d : data) {
            d = VkCheckpointDataNV{
                .sType = VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV,
                .pNext = nullptr,
                .stage = {},
                .pCheckpointMarker = nullptr,
            };
        }
        VULKAN_HPP_DEFAULT_DISPATCHER.vkGetQueueCheckpointDataNV(queue, &count, data.data());
        for (u32 i = 0; i < count; ++i) {
            const u64 seq = reinterpret_cast<uintptr_t>(data[i].pCheckpointMarker);
            // The stage says whether the marker is the top of its command (started) or the
            // bottom (the command and all before it completed).
            std::printf("  [stage %s]\n",
                        vk::to_string(static_cast<vk::PipelineStageFlagBits>(data[i].stage))
                            .c_str());
            PrintEntry(seq, "  GPU was at:");
            // What was recorded around it: the commands before and after say what the stuck
            // one was part of (a pass, a particle step) when the marker's own entry is thin.
            for (u64 around = seq > 4 ? seq - 4 : 1; around < seq + 4; ++around) {
                if (around != seq) {
                    PrintEntry(around, "    around:");
                }
            }
        }
    }
    const u64 last = next_seq.load(std::memory_order_relaxed);
    std::printf("GPU checkpoints: last recorded commands\n");
    for (u64 seq = last > 16 ? last - 16 : 1; seq < last; ++seq) {
        PrintEntry(seq, "  recorded:");
    }
    std::fflush(stdout);
}

void GpuCheckpointsFlushToDisk() {
    FlushCheckpoints();
}

} // namespace Vulkan

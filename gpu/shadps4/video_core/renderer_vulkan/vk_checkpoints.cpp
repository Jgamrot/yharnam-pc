// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/vk_checkpoints.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

#include "video_core/buffer_cache/buffer.h"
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
};

// 2^17 commands: at a few thousand a second, the last minute or so. The hang is at the end,
// so the entries its markers name are the newest.
constexpr u32 RingBits = 17;
constexpr u32 RingSize = 1u << RingBits;
Entry ring[RingSize];
std::atomic<u64> next_seq{1};
std::atomic<bool> available{false};
/// The 3 group counts of each indirect dispatch, copied on the GPU just before it runs.
/// Deliberately never freed: a global destructor would run after the Vulkan device is gone.
VideoCore::Buffer* args_copies = nullptr;
constexpr u64 ArgsStride = 16;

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
    }
    return "?";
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
        std::printf("%s %llu: command at %s:%u\n", prefix,
                    static_cast<unsigned long long>(seq),
                    reinterpret_cast<const char*>(static_cast<uintptr_t>(e.hash)), e.a);
    } else {
        std::printf("%s %llu: %s %u %u %u shader %016llx\n", prefix,
                    static_cast<unsigned long long>(seq), KindName(e.kind), e.a, e.b, e.c,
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

} // namespace

void GpuCheckpointsAvailable(bool is_available) {
    available.store(is_available, std::memory_order_relaxed);
}

void GpuCheckpointsInit(const Instance& instance) {
    if (!GpuCheckpointsEnabled()) {
        return;
    }
    args_copies = new VideoCore::Buffer(instance, 0, RingSize * ArgsStride,
                                        VideoCore::MemoryType::HostCached,
                                        "GPU checkpoint dispatch counts");
}

bool GpuCheckpointsEnabled() {
    static const bool enabled = [] {
        const char* v = std::getenv("BB_GPU_CHECKPOINTS");
        return !(v && v[0] == '0');
    }();
    return enabled && available.load(std::memory_order_relaxed);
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
    e.seq.store(seq, std::memory_order_release);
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
    e.seq.store(seq, std::memory_order_release);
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
    e.seq.store(seq, std::memory_order_release);
    VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdSetCheckpointNV(
        cmdbuf, reinterpret_cast<void*>(static_cast<uintptr_t>(seq)));
}

void GpuCheckpointsReport(const Instance& instance) {
    if (!GpuCheckpointsEnabled()) {
        return;
    }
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

} // namespace Vulkan

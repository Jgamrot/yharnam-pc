// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: GPU breadcrumbs for a lost device (a hang Windows reset the GPU from).
//
// VK_NV_device_diagnostic_checkpoints keeps what the GPU had in flight. Each checkpoint's
// marker is the sequence number of an entry in a ring buffer that says what the command was
// (a draw with its shaders, a dispatch with its group counts). When the device is lost, the
// last markers name the command the GPU was running, not only the wait that noticed it.
#pragma once

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

class Instance;

enum class CheckpointKind : u32 {
    Submit = 1,
    Draw = 2,
    DrawIndirect = 3,
    Dispatch = 4,
    DispatchIndirect = 5,
    Upscaler = 6,
    Done = 7,
    Pass = 8,
    PassDone = 9,
    Source = 10,
    Guest = 11,
    GuestVertex = 12,
    SnapshotImage = 13,
    SnapshotBuffer = 14,
    Sanity = 15,
};

/// Called once the device's extensions are known.
void GpuCheckpointsAvailable(bool available);

/// Called once the device and its allocator exist: makes the buffer indirect dispatch counts
/// are copied into for the report.
void GpuCheckpointsInit(const Instance& instance);

/// False when the device offers no VK_NV_device_diagnostic_checkpoints, or BB_GPU_CHECKPOINTS=0.
bool GpuCheckpointsEnabled();

/// Records a checkpoint for a command (a, b, c and hash say what it was) into the command
/// buffer. Nothing when checkpoints are off.
void GpuCheckpoint(vk::CommandBuffer cmdbuf, CheckpointKind kind, u32 a = 0, u32 b = 0,
                   u32 c = 0, u64 hash = 0);

/// A checkpoint for an indirect dispatch that also copies its 3 group counts to the host, so a
/// hang on it reports the counts the GPU read (the shader that wrote them runs on the GPU).
void GpuCheckpointDispatchIndirect(vk::CommandBuffer cmdbuf, vk::Buffer args, u64 offset,
                                   u64 shader_hash);

/// A checkpoint naming where the command after it was recorded (file and line). Every recorded
/// command outside a render pass gets one, so the last executed marker names the stuck command
/// even when it is a copy, a barrier flush or an upload with no marker of its own.
void GpuCheckpointSource(vk::CommandBuffer cmdbuf, u32 line, const char* file);

/// A checkpoint naming the guest-side command the markers after it belong to: the guest
/// address it reads (index buffer for a draw, program or argument buffer for a dispatch) and
/// its ordinal in this run, so the trace reads as a game-side sequence, not only shader hashes.
/// aux: a draw's index offset.
void GpuCheckpointGuest(vk::CommandBuffer cmdbuf, VAddr address, bool dispatch, u32 aux = 0);

/// A checkpoint naming the vertex buffer a draw reads: its guest address, binding stride, the
/// first vertex, and the buffer's size - so a hang can be checked against the real buffer.
void GpuCheckpointVertex(vk::CommandBuffer cmdbuf, VAddr address, u32 stride, u32 first_vertex,
                         u64 size);

/// The descriptor snapshot of one binding of a draw with the snapshot shader
/// (BB_SNAPSHOT_SHADER, default the composite): the bound handle, the image or guest address
/// behind it, size, offset or view range, and how many events ago it was created or destroyed.
/// Ring only - no GPU marker, so the timing of the game does not change.
void GpuCheckpointSnapshot(u32 index, u64 handle, u64 parent, u64 aux1, u64 aux2,
                           u32 created_events_ago, u32 destroyed_events_ago, bool image);

/// Appends the checkpoint ring so far to the trace file at once, for the crash path: the
/// process can be gone before the next periodic flush. Never waits for the flush lock
/// without a bound.
void GpuCheckpointsFlushToDisk();

/// The sanity checks' entry: the draw ordinal (the same numbers as the guest draw lines), the
/// field that failed, its value and the shader hash. Ring only, no GPU marker.
void GpuCheckpointSanity(u32 field, u32 value, u64 shader_hash);

/// Prints the GPU's last checkpoints and the recent recorded ones. Called on a lost device.
void GpuCheckpointsReport(const Instance& instance);

} // namespace Vulkan

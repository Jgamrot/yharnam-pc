// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: one timeline of GPU-side events (draws, dispatches, resource create/destroy), so the
// checkpoint trail and the resource event log can be read against each other, and a record of
// the last resource events that survives a device lost.
#pragma once

#include <atomic>

#include "common/types.h"

namespace VideoCore {

/// The shared timeline: every draw, dispatch, image and buffer event takes the next number.
u64 NextGpuEvent();

enum class GpuResourceEvent : u32 {
    ImageDestroyed = 0,
    ImageCreated = 1,
    ViewCreated = 2,
    ViewDestroyed = 3,
    BufferCreated = 4,
    BufferDestroyed = 5,
    ImageStressRecreate = 6,
};

/// Records a resource event: uid names the image (0 for buffers), address and size the guest
/// range, handle the VkImage/VkImageView/VkBuffer/VkDeviceMemory validation prints, and
/// parent_handle the VkImage a view belongs to (the arena buffer of a memory chunk for buffers).
void RecordResourceEvent(GpuResourceEvent kind, u64 uid, VAddr address, u64 size, u64 handle,
                         u64 parent_handle);

/// What recently happened at [address, address+size): the newest overlapping image creation
/// and destruction, each with how many events ago it was (a counter, not a clock).
struct RecentImageActivity {
    u64 created_uid{};
    u64 created_events_ago{};
    u64 destroyed_uid{};
    u64 destroyed_events_ago{};
};
RecentImageActivity RecentImageActivityFor(VAddr address, u64 size);

/// The same for buffers (uid is 0 there).
struct RecentBufferActivity {
    u64 created_events_ago{};
    u64 destroyed_events_ago{};
};
RecentBufferActivity RecentBufferActivityFor(VAddr address, u64 size);

/// Appends the events so far to the event file at once, without blocking on a busy flush (a
/// device lost can kill the process before the next periodic one).
void FlushResourceEvents();

} // namespace VideoCore

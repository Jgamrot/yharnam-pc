// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/gpu_events.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <thread>

namespace VideoCore {
namespace {

std::atomic<u64> gpu_event_counter{1};

struct ResourceEvent {
    std::atomic<u64> seq{0};
    u64 timeline{};
    u64 uid{};
    VAddr address{};
    u64 size{};
    u64 handle{};
    u64 parent_handle{};
    u32 kind{};
};
constexpr u32 NumEvents = 512;
ResourceEvent events[NumEvents];
std::atomic<u64> event_count{0};
std::atomic<u64> events_flushed{0};
std::mutex event_file_mutex;

const char* EventName(u32 kind) {
    switch (static_cast<GpuResourceEvent>(kind)) {
    case GpuResourceEvent::ImageDestroyed:
        return "image destroyed";
    case GpuResourceEvent::ImageCreated:
        return "image created";
    case GpuResourceEvent::ViewCreated:
        return "view created";
    case GpuResourceEvent::ViewDestroyed:
        return "view destroyed";
    case GpuResourceEvent::BufferCreated:
        return "buffer created";
    case GpuResourceEvent::BufferDestroyed:
        return "buffer destroyed";
    case GpuResourceEvent::ImageStressRecreate:
        return "image stress recreated";
    }
    return "?";
}

bool EventsToFile() {
    static const bool enabled = [] {
        const char* off = std::getenv("BB_IMAGE_EVENTS");
        return off == nullptr || off[0] != '0';
    }();
    return enabled;
}

std::string EventPath() {
    const char* dir = std::getenv("BB_CRASH_DUMP_DIR");
    return (std::filesystem::path(dir != nullptr && *dir != '\0' ? dir : ".") /
            "resource-events.log").string();
}

/// Appends the events since the last pass. Never waits for the file lock without a bound: on
/// the crash path a deadlock in the flush would be worse than a missing tail.
void FlushEvents() {
    const u64 last = event_count.load(std::memory_order_acquire);
    std::unique_lock lock{event_file_mutex, std::try_to_lock};
    for (u32 tries = 0; !lock.owns_lock() && tries < 20; ++tries) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        lock.try_lock();
    }
    if (!lock.owns_lock()) {
        return; // the periodic flush holds it and will carry the entries it read
    }
    u64 flushed = events_flushed.load(std::memory_order_relaxed);
    if (last <= flushed) {
        return;
    }
    const std::string path = EventPath();
    std::FILE* file = std::fopen(path.c_str(), "a");
    if (file == nullptr) {
        return;
    }
    std::fseek(file, 0, SEEK_END);
    if (std::ftell(file) == 0) {
        // Append only, ordered: the last line for a handle is its current meaning (a reused
        // handle has a destroy before its next create), so a mapping is never stale.
        std::fprintf(file, "--- bbport resource events: seq timeline uid address size vk_handle "
                           "parent_handle event ---\n");
    }
    if (last > NumEvents && flushed + 1 <= last - NumEvents) {
        std::fprintf(file, "... %llu events overwritten ...\n",
                     static_cast<unsigned long long>(last - NumEvents - flushed));
        flushed = last - NumEvents;
    }
    for (u64 seq = flushed + 1; seq <= last; ++seq) {
        const ResourceEvent& event = events[seq % NumEvents];
        if (event.seq.load(std::memory_order_acquire) != seq) {
            continue;
        }
        const u64 timeline = event.timeline;
        const u64 uid = event.uid;
        const VAddr address = event.address;
        const u64 size = event.size;
        const u64 handle = event.handle;
        const u64 parent_handle = event.parent_handle;
        const u32 kind = event.kind;
        if (event.seq.load(std::memory_order_acquire) != seq) {
            continue;
        }
        std::fprintf(file, "%llu %llu %llu 0x%llx %llu 0x%llx 0x%llx %s\n",
                     static_cast<unsigned long long>(seq),
                     static_cast<unsigned long long>(timeline),
                     static_cast<unsigned long long>(uid),
                     static_cast<unsigned long long>(address),
                     static_cast<unsigned long long>(size),
                     static_cast<unsigned long long>(handle),
                     static_cast<unsigned long long>(parent_handle), EventName(kind));
    }
    const long size = std::ftell(file);
    std::fclose(file);
    events_flushed.store(last, std::memory_order_relaxed);
    constexpr long RotateBytes = 8 << 20;
    if (size > RotateBytes) {
        std::error_code ec;
        std::filesystem::remove(path + ".1", ec);
        std::filesystem::rename(path, path + ".1", ec);
    }
}

void StartFlushThread() {
    static std::once_flag once;
    std::call_once(once, [] {
        if (!EventsToFile()) {
            return;
        }
        std::thread([] {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::seconds(2));
                FlushEvents();
            }
        }).detach();
    });
}

} // namespace

u64 NextGpuEvent() {
    return gpu_event_counter.fetch_add(1, std::memory_order_relaxed);
}

void RecordResourceEvent(GpuResourceEvent kind, u64 uid, VAddr address, u64 size, u64 handle,
                         u64 parent_handle) {
    const u64 seq = event_count.fetch_add(1, std::memory_order_relaxed) + 1;
    ResourceEvent& event = events[seq % NumEvents];
    event.seq.store(0, std::memory_order_relaxed);
    event.timeline = NextGpuEvent();
    event.uid = uid;
    event.address = address;
    event.size = size;
    event.handle = handle;
    event.parent_handle = parent_handle;
    event.kind = static_cast<u32>(kind);
    event.seq.store(seq, std::memory_order_release);
    StartFlushThread();
}

RecentImageActivity RecentImageActivityFor(VAddr address, u64 size) {
    RecentImageActivity activity;
    const u64 last = event_count.load(std::memory_order_acquire);
    const u64 first = last > NumEvents ? last - NumEvents + 1 : 1;
    for (u64 seq = first; seq <= last; ++seq) {
        const ResourceEvent& event = events[seq % NumEvents];
        if (event.seq.load(std::memory_order_acquire) != seq) {
            continue;
        }
        const u32 kind = event.kind;
        const VAddr event_address = event.address;
        const u64 event_size = event.size;
        const u64 uid = event.uid;
        if (event.seq.load(std::memory_order_acquire) != seq) {
            continue;
        }
        if (kind > static_cast<u32>(GpuResourceEvent::ImageCreated)) {
            continue; // a view or buffer event: the image query is about images
        }
        if (event_address + event_size <= address || address + size <= event_address) {
            continue;
        }
        const u64 events_ago = last - seq;
        if (kind == static_cast<u32>(GpuResourceEvent::ImageCreated)) {
            activity.created_uid = uid;
            activity.created_events_ago = events_ago;
        } else {
            activity.destroyed_uid = uid;
            activity.destroyed_events_ago = events_ago;
        }
    }
    return activity;
}

RecentBufferActivity RecentBufferActivityFor(VAddr address, u64 size) {
    RecentBufferActivity activity;
    const u64 last = event_count.load(std::memory_order_acquire);
    const u64 first = last > NumEvents ? last - NumEvents + 1 : 1;
    for (u64 seq = first; seq <= last; ++seq) {
        const ResourceEvent& event = events[seq % NumEvents];
        if (event.seq.load(std::memory_order_acquire) != seq) {
            continue;
        }
        const u32 kind = event.kind;
        const VAddr event_address = event.address;
        const u64 event_size = event.size;
        if (event.seq.load(std::memory_order_acquire) != seq) {
            continue;
        }
        if (kind != static_cast<u32>(GpuResourceEvent::BufferCreated) &&
            kind != static_cast<u32>(GpuResourceEvent::BufferDestroyed)) {
            continue;
        }
        if (event_address + event_size <= address || address + size <= event_address) {
            continue;
        }
        if (kind == static_cast<u32>(GpuResourceEvent::BufferCreated)) {
            activity.created_events_ago = last - seq;
        } else {
            activity.destroyed_events_ago = last - seq;
        }
    }
    return activity;
}

void FlushResourceEvents() {
    FlushEvents();
}

} // namespace VideoCore

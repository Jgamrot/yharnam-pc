// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <limits>
#include <mutex>
#include "common/logging/log.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_semaphore.h"

#include "common/assert.h"

namespace Vulkan {

// bbport: in vk_instance.cpp: a dump with every thread, while the process is stuck.
void WriteProcessDump(const char* tag, const char* stamp = nullptr);

constexpr u64 WAIT_TIMEOUT = std::numeric_limits<u64>::max();

Semaphore::Semaphore(const Instance& instance_) : instance{instance_} {
    const vk::StructureChain semaphore_chain = {
        vk::SemaphoreCreateInfo{},
        vk::SemaphoreTypeCreateInfo{
            .semaphoreType = vk::SemaphoreType::eTimeline,
            .initialValue = 0,
        },
    };
    auto [semaphore_result, sem] =
        instance.GetDevice().createSemaphoreUnique(semaphore_chain.get());
    ASSERT_MSG(semaphore_result == vk::Result::eSuccess, "Failed to create master semaphore: {}",
               vk::to_string(semaphore_result));
    semaphore = std::move(sem);
}

Semaphore::~Semaphore() = default;

void Semaphore::Refresh() {
    u64 this_tick{};
    u64 counter{};
    do {
        this_tick = gpu_tick.load(std::memory_order_acquire);
        auto [counter_result, cntr] = instance.GetDevice().getSemaphoreCounterValue(*semaphore);
        if (counter_result == vk::Result::eErrorDeviceLost) {
            instance.DeviceLost("reading the GPU tick");
        }
        ASSERT_MSG(counter_result == vk::Result::eSuccess,
                   "Failed to get master semaphore value: {}", vk::to_string(counter_result));
        counter = cntr;
        if (counter < this_tick) {
            return;
        }
    } while (!gpu_tick.compare_exchange_weak(this_tick, counter, std::memory_order_release,
                                             std::memory_order_relaxed));
}

void Semaphore::Wait(u64 tick) {
    // No need to wait if the GPU is ahead of the tick
    if (IsFree(tick)) {
        return;
    }
    // Update the GPU tick and try again
    Refresh();
    if (IsFree(tick)) {
        return;
    }

    // If none of the above is hit, fallback to a regular wait
    const vk::SemaphoreWaitInfo wait_info = {
        .semaphoreCount = 1,
        .pSemaphores = &semaphore.get(),
        .pValues = &tick,
    };

    // bbport: only a timeout is retried. Device loss returns at once, so retrying it spun
    // forever (frozen game after the driver reset the GPU).
    // bbport: a wait that never ends takes the whole game with it (the driver reports the loss
    // only when it gives up). Wait in 10 s steps: say what is waited for, and after 30 s write
    // a dump with every thread.
    constexpr u64 WatchdogStepNs = 10'000'000'000ULL;
    vk::Result result;
    u32 steps = 0;
    while ((result = instance.GetDevice().waitSemaphores(&wait_info, WatchdogStepNs)) ==
           vk::Result::eTimeout) {
        ++steps;
        u64 counter{};
        const vk::Result read =
            instance.GetDevice().getSemaphoreCounterValue(*semaphore, &counter);
        LOG_CRITICAL(Render_Vulkan,
                     "GPU wait watchdog: tick {} not reached after {} s (GPU counter {}: {})",
                     tick, steps * 10u, counter, vk::to_string(read));
        if (steps >= 3) {
            static std::once_flag once;
            std::call_once(once, [] { WriteProcessDump("gpu-wait"); });
        }
    }
    if (result != vk::Result::eSuccess) {
        instance.DeviceLost("waiting for the GPU");
    }
    Refresh();
}

} // namespace Vulkan

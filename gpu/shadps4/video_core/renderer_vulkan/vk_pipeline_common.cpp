// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <span>

#include <boost/container/small_vector.hpp>
#include <boost/container/static_vector.hpp>

#include "shader_recompiler/resource.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_pipeline_common.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan {

Pipeline::Pipeline(const Instance& instance_, Scheduler& scheduler_, DescriptorHeap& desc_heap_,
                   const Shader::Profile& profile_, vk::PipelineCache pipeline_cache,
                   bool is_compute_ /*= false*/)
    : instance{instance_}, scheduler{scheduler_}, desc_heap{desc_heap_}, profile{profile_},
      is_compute{is_compute_} {}

Pipeline::~Pipeline() = default;


void Pipeline::BindResources(std::span<vk::WriteDescriptorSet> set_writes,
                             const Shader::PushData& push_data) const {
    const auto bind_point =
        IsCompute() ? vk::PipelineBindPoint::eCompute : vk::PipelineBindPoint::eGraphics;
    const auto stage_flags = IsCompute() ? vk::ShaderStageFlagBits::eCompute : AllGraphicsStageBits;
    const vk::PipelineLayout layout = *pipeline_layout;
    scheduler.Record([layout, stage_flags, push_data](vk::CommandBuffer cmdbuf) {
        cmdbuf.pushConstants(layout, stage_flags, 0u, sizeof(push_data), &push_data);
    });

    // Bind descriptor set.
    if (set_writes.empty()) {
        return;
    }

    if (uses_push_descriptors) {
        if (!scheduler.IsRecordingDeferred()) {
            scheduler.Record([&](vk::CommandBuffer cmdbuf) {
                cmdbuf.pushDescriptorSetKHR(bind_point, layout, 0, set_writes);
            });
            return;
        }
        // Writes and the infos they point to are laid out in the recording chunk in contiguous
        // arrays (one allocation per kind instead of one per descriptor write).
        size_t num_buffers = 0, num_images = 0, num_views = 0;
        for (const auto& write : set_writes) {
            if (write.pBufferInfo) {
                num_buffers += write.descriptorCount;
            }
            if (write.pImageInfo) {
                num_images += write.descriptorCount;
            }
            if (write.pTexelBufferView) {
                num_views += write.descriptorCount;
            }
        }
        const size_t bytes = set_writes.size() * sizeof(vk::WriteDescriptorSet) +
                             num_buffers * sizeof(vk::DescriptorBufferInfo) +
                             num_images * sizeof(vk::DescriptorImageInfo) +
                             num_views * sizeof(vk::BufferView) + 128;
        scheduler.ReserveRecordData(bytes);
        auto* patched = scheduler.AllocateRecordArray<vk::WriteDescriptorSet>(set_writes.size());
        std::memcpy(patched, set_writes.data(), set_writes.size() * sizeof(vk::WriteDescriptorSet));
        auto* buf_dst = scheduler.AllocateRecordArray<vk::DescriptorBufferInfo>(num_buffers);
        auto* img_dst = scheduler.AllocateRecordArray<vk::DescriptorImageInfo>(num_images);
        auto* view_dst = scheduler.AllocateRecordArray<vk::BufferView>(num_views);
        for (size_t i = 0; i < set_writes.size(); ++i) {
            auto& write = patched[i];
            const u32 count = write.descriptorCount;
            if (write.pBufferInfo) {
                if (count == 1) {
                    *buf_dst = *write.pBufferInfo;
                } else {
                    std::memcpy(buf_dst, write.pBufferInfo, count * sizeof(vk::DescriptorBufferInfo));
                }
                write.pBufferInfo = buf_dst;
                buf_dst += count;
            }
            if (write.pImageInfo) {
                if (count == 1) {
                    *img_dst = *write.pImageInfo;
                } else {
                    std::memcpy(img_dst, write.pImageInfo, count * sizeof(vk::DescriptorImageInfo));
                }
                write.pImageInfo = img_dst;
                img_dst += count;
            }
            if (write.pTexelBufferView) {
                if (count == 1) {
                    *view_dst = *write.pTexelBufferView;
                } else {
                    std::memcpy(view_dst, write.pTexelBufferView, count * sizeof(vk::BufferView));
                }
                write.pTexelBufferView = view_dst;
                view_dst += count;
            }
        }
        const std::span<const vk::WriteDescriptorSet> writes{patched, set_writes.size()};
        scheduler.Record([bind_point, layout, writes](vk::CommandBuffer cmdbuf) {
            cmdbuf.pushDescriptorSetKHR(bind_point, layout, 0, writes);
        });
        return;
    }

    // Descriptor set updates are device calls: they stay on this thread.
    const auto desc_set = desc_heap.Commit(*desc_layout);
    for (auto& set_write : set_writes) {
        set_write.dstSet = desc_set;
    }
    instance.GetDevice().updateDescriptorSets(set_writes, {});
    scheduler.Record([bind_point, layout, desc_set](vk::CommandBuffer cmdbuf) {
        cmdbuf.bindDescriptorSets(bind_point, layout, 0, desc_set, {});
    });
}

std::string Pipeline::GetDebugString() const {
    std::string stage_desc;
    for (const auto& stage : stages) {
        if (stage) {
            const auto shader_name = PipelineCache::GetShaderName(stage->hw_stage, stage->pgm_hash);
            if (stage_desc.empty()) {
                stage_desc = shader_name;
            } else {
                stage_desc = fmt::format("{},{}", stage_desc, shader_name);
            }
        }
    }
    return stage_desc;
}

} // namespace Vulkan

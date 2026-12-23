// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <boost/container/static_vector.hpp>
#include <xxhash.h>

#include "shader_recompiler/frontend/fetch_shader.h"
#include "video_core/amdgpu/regs_color.h"
#include "video_core/amdgpu/regs_depth.h"
#include "video_core/amdgpu/regs_primitive.h"
#include "video_core/renderer_vulkan/vk_pipeline_common.h"
#include "video_core/renderer_vulkan/vk_pipeline_key.h"

namespace VideoCore {
class BufferCache;
class TextureCache;
} // namespace VideoCore

namespace Vulkan {

class Instance;
class Scheduler;
class DescriptorHeap;

template <typename T>
using VertexInputs = boost::container::static_vector<T, MaxVertexBufferCount>;

class GraphicsPipeline : public Pipeline {
public:
    struct SerializationSupport {
        VertexInputs<vk::VertexInputAttributeDescription> vertex_attributes{};
        VertexInputs<vk::VertexInputBindingDescription> vertex_bindings{};
        VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors{};
        vk::PipelineMultisampleStateCreateInfo multisampling{};
        std::vector<u32> tcs{};
        std::vector<u32> tes{};
        std::vector<u32> fragment{};

        void Serialize(Serialization::Archive& ar) const;
        bool Deserialize(Serialization::Archive& ar);
    };

    GraphicsPipeline(VideoCore::Backend::Device& device, const Shader::Profile& profile,
                     const GraphicsPipelineKey& key,
                     std::span<const Shader::Info*, MaxShaderStages> stages,
                     std::span<const Shader::RuntimeInfo, MaxShaderStages> runtime_infos,
                     std::optional<const Shader::Gcn::FetchShaderData> fetch_shader,
                     std::span<const VideoCore::Backend::ShaderHandle> shaders,
                     SerializationSupport& sdata, bool preloading, bool late_compile = false);
    ~GraphicsPipeline();

    /// bbport-switch: a pipeline made with `late_compile` has its layout only; this, once on
    /// a compile thread, makes the driver's pipeline (Late() says when it is done).
    void CompileLate();
    /// A late pipeline's cache data, from its compile until ReleaseLateBuild; null otherwise.
    [[nodiscard]] SerializationSupport* LateSerialization() noexcept;
    /// Frees what the late compile kept, once it is done and registered.
    void ReleaseLateBuild() noexcept;

    const std::optional<const Shader::Gcn::FetchShaderData>& GetFetchShader() const noexcept {
        return fetch_shader;
    }

    const GraphicsPipelineKey& GetGraphicsKey() const {
        return key;
    }

    /// Gets the attributes and bindings for vertex inputs.
    /// bbport: `sharps`, when given, are the V#s of the fetch shader's attributes as the GPU
    /// command thread read them (in the draw packet): the V# tables they come from may have been
    /// rewritten by a later constant engine dump by the time the recording thread gets here.
    template <typename Attribute, typename Binding>
    void GetVertexInputs(VertexInputs<Attribute>& attributes, VertexInputs<Binding>& bindings,
                         VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT>& divisors,
                         VertexInputs<AmdGpu::Buffer>& guest_buffers, u32 step_rate_0,
                         u32 step_rate_1, std::span<const AmdGpu::Buffer> sharps = {}) const;

    /// The vertex input in the render adapter's terms (each binding with its divisor).
    void GetVertexInputs(VertexInputs<VideoCore::Backend::VertexAttribute>& attributes,
                         VertexInputs<VideoCore::Backend::VertexBinding>& bindings,
                         VertexInputs<AmdGpu::Buffer>& guest_buffers, u32 step_rate_0,
                         u32 step_rate_1, std::span<const AmdGpu::Buffer> sharps = {}) const {
        VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
        GetVertexInputs(attributes, bindings, divisors, guest_buffers, step_rate_0, step_rate_1,
                        sharps);
    }

private:
    struct LateBuild;
    /// The description and the driver's pipeline: the native handle, 0 when it was rejected.
    u64 Build(const BindingSlots& slots,
              std::span<const Shader::RuntimeInfo, MaxShaderStages> runtime_infos,
              std::span<const VideoCore::Backend::ShaderHandle> shaders,
              SerializationSupport& sdata, bool preloading);

    GraphicsPipelineKey key;
    std::optional<const Shader::Gcn::FetchShaderData> fetch_shader{};
    std::unique_ptr<LateBuild> late_build;
};

struct ClipDistanceShaderKey {
    std::array<std::tuple<u8, u8>, 8> clip_locations;

    bool operator==(const ClipDistanceShaderKey& key) const noexcept {
        return std::memcmp(this, &key, sizeof(key)) == 0;
    }
};

} // namespace Vulkan

template <>
struct std::hash<Vulkan::ClipDistanceShaderKey> {
    std::size_t operator()(const Vulkan::ClipDistanceShaderKey& key) const noexcept {
        return XXH3_64bits(&key, sizeof(key));
    }
};

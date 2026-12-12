#pragma once

#include "math/math.hpp"
#include "vulkan/vulkan_pipeline.hpp"

#include <vulkan/vulkan.h>

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>

namespace starforge::environment
{

struct RockRenderContext
{
    math::Mat4f viewProj{};
    math::Vec2f projectionScale{1.0f, 1.0f}; // proj[0][0], proj[1][1]
    math::Vec2f resolution{1.0f, 1.0f};
    math::Vec3f sunDirection{1.0f, 0.5f, 0.3f};
};

// Up to eight baked rock meshes share one vertex and one index buffer;
// instances are partitioned by (seed % variantCount) and drawn in batches.
inline constexpr std::uint32_t kMaxRockVariants = 8;

struct RockDrawParams
{
    std::uint64_t vertexAddress = 0;       // base address of the concatenated vertex buffer
    std::uint32_t verticesPerVariant = 0;  // shared by all variants
    std::uint32_t indicesPerVariant = 0;   // shared by all variants
    std::uint32_t variantCount = 1;
    std::uint64_t nearInstanceAddress = 0;
    std::uint64_t farInstanceAddress = 0;
    // Per-variant counts; instances are stored contiguously in that order.
    std::array<std::uint32_t, kMaxRockVariants> nearCounts{};
    std::array<std::uint32_t, kMaxRockVariants> farCounts{};
    // If set, the renderer binds this buffer with a per-variant byte offset.
    // Otherwise the caller binds the index buffer before render().
    VkBuffer indexBuffer = VK_NULL_HANDLE;
    bool outline = true;
};

// M15.0.8/15.0.9 instanced rock field: baked lumpy base meshes drawn over
// per-instance storage, a distance-aware inverted-hull outline, and a cheap
// impostor draw for distant rocks.
class RockFieldRenderer
{
public:
    struct CreateInfo
    {
        VkDevice device = VK_NULL_HANDLE;
        VkFormat colorFormat = VK_FORMAT_R8G8B8A8_UNORM;
        VkFormat depthFormat = VK_FORMAT_D32_SFLOAT;
        std::string shaderDirectory;
        // Specialization constants for rock_field.slang and rock_impostor.slang,
        // both of which use outputColor(). HDR offscreen targets pass
        // vulkan::hdrOutputSpecialization(true) to keep linear values.
        const VkSpecializationInfo* specializationInfo = nullptr;
    };

    static std::expected<RockFieldRenderer, std::string> create(const CreateInfo& info);
    ~RockFieldRenderer();
    RockFieldRenderer(RockFieldRenderer&& other) noexcept;
    RockFieldRenderer& operator=(RockFieldRenderer&& other) noexcept;
    RockFieldRenderer(const RockFieldRenderer&) = delete;
    RockFieldRenderer& operator=(const RockFieldRenderer&) = delete;

    void render(VkCommandBuffer cmd, const RockRenderContext& context, const RockDrawParams& params) const;

private:
    RockFieldRenderer() = default;
    void destroy() noexcept;

    VkDevice device_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    std::optional<vulkan::GraphicsPipeline> mesh_;
    std::optional<vulkan::GraphicsPipeline> outline_;
    std::optional<vulkan::GraphicsPipeline> impostor_;
};

} // namespace starforge::environment

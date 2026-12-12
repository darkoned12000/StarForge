#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>
#include <expected>
#include <string>
#include <vector>

namespace starforge::vulkan
{

// Sun shadow map for cascaded shadow maps (ADR-0015): a reverse-Z D32 array
// with one image per frame in flight (a frame never overwrites the map another
// frame is still sampling), a nearest-clamp sampler, and a host-mapped
// per-cascade matrix buffer that shaders read through buffer device address.
class ShadowMap
{
public:
    static constexpr std::uint32_t kMaxCascades = 4;

    // One cascade as consumed by the shader. `viewProj` is the light
    // view-projection already composed into the receiver's space; `split`
    // is (near, far, 0, 0) in camera view depth.
    struct CascadeMatrix
    {
        float viewProj[16] = {};
        float split[4] = {};
    };

    struct CreateInfo
    {
        VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
        VkDevice device = VK_NULL_HANDLE;
        std::uint32_t resolution = 2048;
        std::uint32_t cascadeCount = 3;
        std::uint32_t frameCount = 2;
    };

    [[nodiscard]] static std::expected<ShadowMap, std::string> create(const CreateInfo& info);

    ShadowMap() = default;
    ~ShadowMap();
    ShadowMap(ShadowMap&& other) noexcept;
    ShadowMap& operator=(ShadowMap&& other) noexcept;
    ShadowMap(const ShadowMap&) = delete;
    ShadowMap& operator=(const ShadowMap&) = delete;

    [[nodiscard]] bool valid() const noexcept { return device_ != VK_NULL_HANDLE && !images_.empty(); }
    [[nodiscard]] std::uint32_t resolution() const noexcept { return resolution_; }
    [[nodiscard]] std::uint32_t cascadeCount() const noexcept { return cascadeCount_; }
    [[nodiscard]] std::uint32_t frameCount() const noexcept { return frameCount_; }
    [[nodiscard]] VkSampler sampler() const noexcept { return sampler_; }

    [[nodiscard]] VkImage image(std::uint32_t frame) const { return images_.at(frame); }
    [[nodiscard]] VkImageView arrayView(std::uint32_t frame) const { return arrayViews_.at(frame); }
    [[nodiscard]] VkImageView layerView(std::uint32_t frame, std::uint32_t cascade) const
    {
        return layerViews_.at(static_cast<std::size_t>(frame) * cascadeCount_ + cascade);
    }
    // Contiguous [frame][cascade] layer views, for the shadow-pass target.
    [[nodiscard]] const VkImageView* layerViews() const noexcept { return layerViews_.data(); }

    [[nodiscard]] CascadeMatrix* mappedMatrices(std::uint32_t frame) const
    {
        return static_cast<CascadeMatrix*>(mappedMatrices_.at(frame));
    }
    [[nodiscard]] std::uint64_t matrixAddress(std::uint32_t frame) const
    {
        return matrixAddresses_.at(frame);
    }
    // Makes host writes visible to the GPU (no-op on coherent memory).
    void flushMatrices(std::uint32_t frame) const;

private:
    void destroy() noexcept;

    VkDevice device_ = VK_NULL_HANDLE;
    std::uint32_t resolution_ = 0;
    std::uint32_t cascadeCount_ = 0;
    std::uint32_t frameCount_ = 0;
    VkSampler sampler_ = VK_NULL_HANDLE;
    std::vector<VkImage> images_;
    std::vector<VkDeviceMemory> imageMemory_;
    std::vector<VkImageView> arrayViews_;
    std::vector<VkImageView> layerViews_; // [frame * cascadeCount + cascade]
    std::vector<VkBuffer> matrixBuffers_;
    std::vector<VkDeviceMemory> matrixMemory_;
    std::vector<void*> mappedMatrices_;
    std::vector<std::uint64_t> matrixAddresses_;
    bool matrixCoherent_ = true;
};

} // namespace starforge::vulkan

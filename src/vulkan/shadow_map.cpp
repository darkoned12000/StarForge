#include "shadow_map.hpp"

#include "vulkan/vulkan_result.hpp"

#include <algorithm>
#include <array>
#include <utility>

namespace starforge::vulkan
{
namespace
{

[[nodiscard]] std::expected<std::uint32_t, std::string>
findMemoryType(VkPhysicalDevice physicalDevice, std::uint32_t typeBits,
               VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred) noexcept
{
    VkPhysicalDeviceMemoryProperties props{};
    vkGetPhysicalDeviceMemoryProperties(physicalDevice, &props);
    for (std::uint32_t i = 0; i < props.memoryTypeCount; ++i)
    {
        if ((typeBits & (1u << i)) == 0)
        {
            continue;
        }
        const VkMemoryPropertyFlags flags = props.memoryTypes[i].propertyFlags;
        if ((flags & required) == required && (flags & preferred) == preferred)
        {
            return i;
        }
    }
    // Retry without the preferred set: required flags alone still work.
    for (std::uint32_t i = 0; i < props.memoryTypeCount; ++i)
    {
        if ((typeBits & (1u << i)) != 0 &&
            (props.memoryTypes[i].propertyFlags & required) == required)
        {
            return i;
        }
    }
    return std::unexpected("ShadowMap: no suitable memory type");
}

} // namespace

std::expected<ShadowMap, std::string> ShadowMap::create(const CreateInfo& info)
{
    if (info.device == VK_NULL_HANDLE || info.physicalDevice == VK_NULL_HANDLE)
    {
        return std::unexpected("ShadowMap: invalid device");
    }
    if (info.resolution == 0 || info.cascadeCount == 0 || info.cascadeCount > kMaxCascades ||
        info.frameCount == 0)
    {
        return std::unexpected("ShadowMap: invalid resolution, cascade or frame count");
    }

    VkFormatProperties formatProps{};
    vkGetPhysicalDeviceFormatProperties(info.physicalDevice, VK_FORMAT_D32_SFLOAT, &formatProps);
    const VkFormatFeatureFlags required =
        VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    if ((formatProps.optimalTilingFeatures & required) != required)
    {
        return std::unexpected("ShadowMap: D32_SFLOAT lacks depth/sampled support");
    }

    ShadowMap map;
    map.device_ = info.device;
    map.resolution_ = info.resolution;
    map.cascadeCount_ = info.cascadeCount;
    map.frameCount_ = info.frameCount;

    for (std::uint32_t frame = 0; frame < info.frameCount; ++frame)
    {
        VkImageCreateInfo imageInfo{};
        imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imageInfo.imageType = VK_IMAGE_TYPE_2D;
        imageInfo.format = VK_FORMAT_D32_SFLOAT;
        imageInfo.extent = {info.resolution, info.resolution, 1};
        imageInfo.mipLevels = 1;
        imageInfo.arrayLayers = info.cascadeCount;
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imageInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        VkImage image = VK_NULL_HANDLE;
        if (const VkResult result = vkCreateImage(info.device, &imageInfo, nullptr, &image); result != VK_SUCCESS)
        {
            return std::unexpected(describeFailure("vkCreateImage (shadow)", result));
        }
        map.images_.push_back(image);

        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(info.device, image, &req);
        auto typeIndex = findMemoryType(info.physicalDevice, req.memoryTypeBits,
                                       VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
        if (!typeIndex)
        {
            return std::unexpected(typeIndex.error());
        }
        VkMemoryAllocateInfo allocate{};
        allocate.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocate.allocationSize = req.size;
        allocate.memoryTypeIndex = *typeIndex;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        if (const VkResult result = vkAllocateMemory(info.device, &allocate, nullptr, &memory);
            result != VK_SUCCESS)
        {
            return std::unexpected(describeFailure("vkAllocateMemory (shadow image)", result));
        }
        map.imageMemory_.push_back(memory);
        if (const VkResult result = vkBindImageMemory(info.device, image, memory, 0); result != VK_SUCCESS)
        {
            return std::unexpected(describeFailure("vkBindImageMemory (shadow)", result));
        }

        // Array view for shader sampling.
        VkImageViewCreateInfo arrayView{};
        arrayView.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        arrayView.image = image;
        arrayView.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        arrayView.format = VK_FORMAT_D32_SFLOAT;
        arrayView.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        arrayView.subresourceRange.levelCount = 1;
        arrayView.subresourceRange.layerCount = info.cascadeCount;
        VkImageView view = VK_NULL_HANDLE;
        if (const VkResult result = vkCreateImageView(info.device, &arrayView, nullptr, &view);
            result != VK_SUCCESS)
        {
            return std::unexpected(describeFailure("vkCreateImageView (shadow array)", result));
        }
        map.arrayViews_.push_back(view);

        // One render view per cascade layer.
        for (std::uint32_t cascade = 0; cascade < info.cascadeCount; ++cascade)
        {
            VkImageViewCreateInfo layerView = arrayView;
            layerView.viewType = VK_IMAGE_VIEW_TYPE_2D;
            layerView.subresourceRange.baseArrayLayer = cascade;
            layerView.subresourceRange.layerCount = 1;
            VkImageView layer = VK_NULL_HANDLE;
            if (const VkResult result = vkCreateImageView(info.device, &layerView, nullptr, &layer);
                result != VK_SUCCESS)
            {
                return std::unexpected(describeFailure("vkCreateImageView (shadow layer)", result));
            }
            map.layerViews_.push_back(layer);
        }

        // Host-mapped cascade matrix buffer, read by shaders via BDA.
        VkBufferCreateInfo bufferInfo{};
        bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufferInfo.size = sizeof(CascadeMatrix) * kMaxCascades;
        bufferInfo.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                           VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VkBuffer buffer = VK_NULL_HANDLE;
        if (const VkResult result = vkCreateBuffer(info.device, &bufferInfo, nullptr, &buffer);
            result != VK_SUCCESS)
        {
            return std::unexpected(describeFailure("vkCreateBuffer (shadow matrices)", result));
        }
        map.matrixBuffers_.push_back(buffer);

        VkMemoryRequirements bufferReq{};
        vkGetBufferMemoryRequirements(info.device, buffer, &bufferReq);
        auto bufferType = findMemoryType(info.physicalDevice, bufferReq.memoryTypeBits,
                                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                                        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (!bufferType)
        {
            return std::unexpected(bufferType.error());
        }
        VkMemoryAllocateFlagsInfo flagsInfo{};
        flagsInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO;
        flagsInfo.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
        VkMemoryAllocateInfo bufferAllocate{};
        bufferAllocate.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        bufferAllocate.pNext = &flagsInfo;
        bufferAllocate.allocationSize = bufferReq.size;
        bufferAllocate.memoryTypeIndex = *bufferType;
        VkDeviceMemory bufferMemory = VK_NULL_HANDLE;
        if (const VkResult result = vkAllocateMemory(info.device, &bufferAllocate, nullptr, &bufferMemory);
            result != VK_SUCCESS)
        {
            return std::unexpected(describeFailure("vkAllocateMemory (shadow matrices)", result));
        }
        map.matrixMemory_.push_back(bufferMemory);
        if (const VkResult result = vkBindBufferMemory(info.device, buffer, bufferMemory, 0);
            result != VK_SUCCESS)
        {
            return std::unexpected(describeFailure("vkBindBufferMemory (shadow matrices)", result));
        }

        void* mapped = nullptr;
        if (const VkResult result = vkMapMemory(info.device, bufferMemory, 0, VK_WHOLE_SIZE, 0, &mapped);
            result != VK_SUCCESS)
        {
            return std::unexpected(describeFailure("vkMapMemory (shadow matrices)", result));
        }
        map.mappedMatrices_.push_back(mapped);

        VkBufferDeviceAddressInfo addressInfo{};
        addressInfo.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
        addressInfo.buffer = buffer;
        map.matrixAddresses_.push_back(vkGetBufferDeviceAddress(info.device, &addressInfo));

        VkPhysicalDeviceMemoryProperties props{};
        vkGetPhysicalDeviceMemoryProperties(info.physicalDevice, &props);
        const bool coherent =
            (props.memoryTypes[*bufferType].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
        map.matrixCoherent_ = map.matrixCoherent_ && coherent;
    }

    VkSamplerCreateInfo samplerInfo{};
    samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    samplerInfo.magFilter = VK_FILTER_NEAREST;
    samplerInfo.minFilter = VK_FILTER_NEAREST;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.compareEnable = VK_FALSE;
    samplerInfo.maxLod = 0.0f;
    if (const VkResult result = vkCreateSampler(info.device, &samplerInfo, nullptr, &map.sampler_);
        result != VK_SUCCESS)
    {
        return std::unexpected(describeFailure("vkCreateSampler (shadow)", result));
    }

    return map;
}

void ShadowMap::flushMatrices(std::uint32_t frame) const
{
    if (matrixCoherent_)
    {
        return;
    }
    VkMappedMemoryRange range{};
    range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
    range.memory = matrixMemory_.at(frame);
    range.offset = 0;
    range.size = VK_WHOLE_SIZE;
    (void)vkFlushMappedMemoryRanges(device_, 1, &range);
}

ShadowMap::~ShadowMap()
{
    destroy();
}

ShadowMap::ShadowMap(ShadowMap&& other) noexcept
    : device_(std::exchange(other.device_, VK_NULL_HANDLE)),
      resolution_(std::exchange(other.resolution_, 0)),
      cascadeCount_(std::exchange(other.cascadeCount_, 0)),
      frameCount_(std::exchange(other.frameCount_, 0)),
      sampler_(std::exchange(other.sampler_, VK_NULL_HANDLE)),
      images_(std::move(other.images_)),
      imageMemory_(std::move(other.imageMemory_)),
      arrayViews_(std::move(other.arrayViews_)),
      layerViews_(std::move(other.layerViews_)),
      matrixBuffers_(std::move(other.matrixBuffers_)),
      matrixMemory_(std::move(other.matrixMemory_)),
      mappedMatrices_(std::move(other.mappedMatrices_)),
      matrixAddresses_(std::move(other.matrixAddresses_)),
      matrixCoherent_(std::exchange(other.matrixCoherent_, true))
{
}

ShadowMap& ShadowMap::operator=(ShadowMap&& other) noexcept
{
    if (this != &other)
    {
        destroy();
        device_ = std::exchange(other.device_, VK_NULL_HANDLE);
        resolution_ = std::exchange(other.resolution_, 0);
        cascadeCount_ = std::exchange(other.cascadeCount_, 0);
        frameCount_ = std::exchange(other.frameCount_, 0);
        sampler_ = std::exchange(other.sampler_, VK_NULL_HANDLE);
        images_ = std::move(other.images_);
        imageMemory_ = std::move(other.imageMemory_);
        arrayViews_ = std::move(other.arrayViews_);
        layerViews_ = std::move(other.layerViews_);
        matrixBuffers_ = std::move(other.matrixBuffers_);
        matrixMemory_ = std::move(other.matrixMemory_);
        mappedMatrices_ = std::move(other.mappedMatrices_);
        matrixAddresses_ = std::move(other.matrixAddresses_);
        matrixCoherent_ = std::exchange(other.matrixCoherent_, true);
    }
    return *this;
}

void ShadowMap::destroy() noexcept
{
    if (device_ != VK_NULL_HANDLE)
    {
        for (std::size_t i = 0; i < matrixBuffers_.size(); ++i)
        {
            if (mappedMatrices_[i] != nullptr && matrixMemory_[i] != VK_NULL_HANDLE)
            {
                vkUnmapMemory(device_, matrixMemory_[i]);
            }
            if (matrixBuffers_[i] != VK_NULL_HANDLE)
            {
                vkDestroyBuffer(device_, matrixBuffers_[i], nullptr);
            }
            if (matrixMemory_[i] != VK_NULL_HANDLE)
            {
                vkFreeMemory(device_, matrixMemory_[i], nullptr);
            }
        }
        for (const VkImageView view : layerViews_)
        {
            vkDestroyImageView(device_, view, nullptr);
        }
        for (const VkImageView view : arrayViews_)
        {
            vkDestroyImageView(device_, view, nullptr);
        }
        for (std::size_t i = 0; i < images_.size(); ++i)
        {
            vkDestroyImage(device_, images_[i], nullptr);
            vkFreeMemory(device_, imageMemory_[i], nullptr);
        }
        if (sampler_ != VK_NULL_HANDLE)
        {
            vkDestroySampler(device_, sampler_, nullptr);
        }
    }
    device_ = VK_NULL_HANDLE;
    sampler_ = VK_NULL_HANDLE;
    images_.clear();
    imageMemory_.clear();
    arrayViews_.clear();
    layerViews_.clear();
    matrixBuffers_.clear();
    matrixMemory_.clear();
    mappedMatrices_.clear();
    matrixAddresses_.clear();
    resolution_ = 0;
    cascadeCount_ = 0;
    frameCount_ = 0;
}

} // namespace starforge::vulkan

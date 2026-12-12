#include "toon_renderer.hpp"

#include "gpu_resources/allocator.hpp"
#include "gpu_resources/buffer.hpp"
#include "internal/effect_pipeline.hpp"
#include "vulkan/vulkan_result.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstring>
#include <fstream>
#include <utility>
#include <vector>

namespace starforge::environment
{

namespace
{

// Per-draw data for toon.slang. Keep this layout identical to the shader's
// DrawData struct: the model view, light, and color ramp live device-side
// so the push-constant block stays below Vulkan's guaranteed 128-byte range.
struct alignas(16) DrawData
{
    math::Mat4f modelView{1.0f};
    math::Vec4f lightDirView{0.0f, 0.0f, 1.0f, 0.0f};
    math::Vec4f baseColor{1.0f, 0.25f, 0.2f, 1.0f};
    math::Vec4f shadowColor{0.25f, 0.05f, 0.1f, 1.0f};
    // Alpha == 0 means the midpoint of shadowColor and baseColor.
    math::Vec4f midColor{0.0f, 0.0f, 0.0f, 0.0f};
    math::Vec4f params{3.0f, 0.5f, 0.02f, 0.0f};
    math::Vec4f emissive{0.0f, 0.0f, 0.0f, 0.0f};
    math::Vec4f fresnel{0.0f, 0.0f, 0.0f, 0.0f};
    math::Vec4f material{0.0f, 0.0f, 0.0f, 0.0f};
    math::Vec4f highlight{0.0f, 0.0f, 0.0f, 0.0f};
    std::uint64_t textureAddress = 0;
    std::uint32_t textureWidth = 0;
    std::uint32_t textureHeight = 0;
    std::uint64_t emissiveTextureAddress = 0;
    std::uint32_t emissiveTextureWidth = 0;
    std::uint32_t emissiveTextureHeight = 0;
};

static_assert(sizeof(DrawData) == 240, "Toon DrawData must match the shader layout (240 bytes)");
static_assert(offsetof(DrawData, params) == 128, "Toon DrawData params offset must be 128");

// One punctual light as uploaded to toon.slang: position + radius, then
// colour + intensity. Keep in sync with the shader's ToonLight struct.
struct alignas(16) LightData
{
    math::Vec4f positionRadius{0.0f, 0.0f, 0.0f, 1.0f};
    math::Vec4f color{0.0f, 0.0f, 0.0f, 0.0f};
};
static_assert(sizeof(LightData) == 32, "Toon light must match the shader layout (32 bytes)");

// Push constants for toon.slang: clip matrix + BDA pointers + mode. 112 bytes.
struct PushConstants
{
    math::Mat4f mvp{1.0f};
    std::uint64_t drawDataAddress = 0;
    std::uint64_t vertexAddress = 0;
    std::uint32_t mode = 0;
    std::uint32_t vertexCount = 0;
    std::uint32_t pad0 = 0;
    std::uint32_t pad1 = 0;
    std::uint64_t lightAddress = 0;
    std::uint32_t lightCount = 0;
    std::uint32_t pad2 = 0;
    std::uint64_t shadowMatrixAddress = 0;
    std::uint32_t shadowCascadeCount = 0;
    std::uint32_t pad3 = 0;
};

static_assert(sizeof(PushConstants) == 128, "Toon push constants must be 128 bytes");
static_assert(offsetof(PushConstants, drawDataAddress) == 64, "Toon draw data address offset must be 64");
static_assert(offsetof(PushConstants, vertexAddress) == 72, "Toon vertex address offset must be 72");
static_assert(offsetof(PushConstants, lightAddress) == 96, "Toon light address offset must be 96");
static_assert(offsetof(PushConstants, shadowMatrixAddress) == 112,
              "Toon shadow matrix address offset must be 112");

constexpr std::size_t kDrawDataStride = 256;
constexpr std::size_t kLightStride = sizeof(LightData);
constexpr std::uint32_t kDefaultMaxDrawsPerFrame = 512;

// Clears a freshly created depth image to 0 (reverse-Z far) and leaves it in
// SHADER_READ_ONLY_OPTIMAL so it can back a descriptor immediately.
[[nodiscard]] bool clearDepthImage(VkDevice device, VkQueue queue, std::uint32_t queueFamily,
                                  VkImage image)
{
    if (device == VK_NULL_HANDLE || queue == VK_NULL_HANDLE || image == VK_NULL_HANDLE)
    {
        return false;
    }
    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.queueFamilyIndex = queueFamily;
    VkCommandPool pool = VK_NULL_HANDLE;
    if (vkCreateCommandPool(device, &poolInfo, nullptr, &pool) != VK_SUCCESS)
    {
        return false;
    }
    VkCommandBufferAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocInfo.commandPool = pool;
    allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocInfo.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (vkAllocateCommandBuffers(device, &allocInfo, &cmd) != VK_SUCCESS)
    {
        vkDestroyCommandPool(device, pool, nullptr);
        return false;
    }
    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = VK_NULL_HANDLE;
    if (vkCreateFence(device, &fenceInfo, nullptr, &fence) != VK_SUCCESS)
    {
        vkDestroyCommandPool(device, pool, nullptr);
        return false;
    }

    bool ok = false;
    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(cmd, &beginInfo) == VK_SUCCESS)
    {
        VkImageMemoryBarrier2 toTransfer{};
        toTransfer.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        toTransfer.srcStageMask = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
        toTransfer.dstStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT;
        toTransfer.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        toTransfer.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        toTransfer.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toTransfer.image = image;
        toTransfer.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        toTransfer.subresourceRange.levelCount = 1;
        toTransfer.subresourceRange.layerCount = 1;
        VkDependencyInfo dep{};
        dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dep.imageMemoryBarrierCount = 1;
        dep.pImageMemoryBarriers = &toTransfer;
        vkCmdPipelineBarrier2(cmd, &dep);

        VkClearDepthStencilValue clear{0.0f, 0};
        VkImageSubresourceRange range{};
        range.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        range.levelCount = 1;
        range.layerCount = 1;
        vkCmdClearDepthStencilImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                   &clear, 1, &range);

        VkImageMemoryBarrier2 toRead = toTransfer;
        toRead.srcStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT;
        toRead.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        toRead.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        toRead.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        toRead.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        dep.pImageMemoryBarriers = &toRead;
        vkCmdPipelineBarrier2(cmd, &dep);

        if (vkEndCommandBuffer(cmd) == VK_SUCCESS)
        {
            VkCommandBufferSubmitInfo submitCmd{};
            submitCmd.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
            submitCmd.commandBuffer = cmd;
            VkSubmitInfo2 submit{};
            submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
            submit.commandBufferInfoCount = 1;
            submit.pCommandBufferInfos = &submitCmd;
            ok = vkQueueSubmit2(queue, 1, &submit, fence) == VK_SUCCESS &&
                 vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS;
        }
    }
    vkDestroyFence(device, fence, nullptr);
    vkDestroyCommandPool(device, pool, nullptr);
    return ok;
}



} // namespace

std::expected<ToonRenderer, std::string> ToonRenderer::create(const CreateInfo& info)
{
    if (info.instance == VK_NULL_HANDLE)
    {
        return std::unexpected("ToonRenderer: invalid instance");
    }
    if (info.device == VK_NULL_HANDLE)
    {
        return std::unexpected("ToonRenderer: invalid device");
    }
    if (info.physicalDevice == VK_NULL_HANDLE)
    {
        return std::unexpected("ToonRenderer: invalid physical device");
    }
    if (info.framesInFlight == 0)
    {
        return std::unexpected("ToonRenderer: framesInFlight must be at least 1");
    }
    if (info.colorFormat == VK_FORMAT_UNDEFINED)
    {
        return std::unexpected("ToonRenderer: colorFormat is VK_FORMAT_UNDEFINED");
    }
    if (info.shaderDirectory.empty())
    {
        return std::unexpected("ToonRenderer: shaderDirectory is empty");
    }

    VkPhysicalDeviceProperties deviceProps{};
    vkGetPhysicalDeviceProperties(info.physicalDevice, &deviceProps);
    if (deviceProps.limits.maxPushConstantsSize < sizeof(PushConstants))
    {
        return std::unexpected("ToonRenderer: device push-constant range is smaller than " +
                               std::to_string(sizeof(PushConstants)) + " bytes");
    }

    VkPhysicalDeviceFeatures2 deviceFeatures{};
    deviceFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    VkPhysicalDeviceVulkan12Features features12{};
    features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    deviceFeatures.pNext = &features12;
    vkGetPhysicalDeviceFeatures2(info.physicalDevice, &deviceFeatures);
    if (!features12.bufferDeviceAddress || !deviceFeatures.features.shaderInt64)
    {
        return std::unexpected("ToonRenderer requires bufferDeviceAddress and shaderInt64");
    }

    ToonRenderer renderer;
    renderer.device_ = info.device;
    renderer.framesInFlight_ = info.framesInFlight;
    renderer.maxDrawsPerFrame_ = kDefaultMaxDrawsPerFrame;

    // Host-visible per-draw buffer. Each frame gets its own slot so the GPU
    // never reads data that the CPU is about to overwrite on the next frame.
    auto allocator = gpu_resources::Allocator::create({
        .instance = info.instance,
        .physicalDevice = info.physicalDevice,
        .device = info.device,
    });
    if (!allocator)
    {
        return std::unexpected(std::move(allocator.error()));
    }
    auto drawBuffer = gpu_resources::Buffer::create(*allocator, {
        .size = static_cast<VkDeviceSize>(kDrawDataStride * renderer.maxDrawsPerFrame_ * info.framesInFlight),
        .usage = gpu_resources::BufferUsage::Storage,
        .memory = gpu_resources::MemoryPlacement::CpuToGpu,
        .name = "starforge.Toon.DrawData",
    });
    if (!drawBuffer)
    {
        return std::unexpected(std::move(drawBuffer.error()));
    }
    renderer.allocator_ = std::make_shared<gpu_resources::Allocator>(std::move(*allocator));
    renderer.drawDataBuffer_ = std::make_unique<gpu_resources::Buffer>(std::move(*drawBuffer));
    auto mappedDrawData = renderer.drawDataBuffer_->map();
    if (!mappedDrawData)
    {
        return std::unexpected(mappedDrawData.error());
    }
    renderer.mappedDrawData_ = *mappedDrawData;

    // Per-frame-slot punctual lights. Small and host-visible: the shader
    // reads them through BDA in the fragment stage.
    auto lightBuffer = gpu_resources::Buffer::create(*renderer.allocator_, {
        .size = static_cast<VkDeviceSize>(kLightStride * ToonRenderer::kMaxLightsPerFrame *
                                          info.framesInFlight),
        .usage = gpu_resources::BufferUsage::Storage,
        .memory = gpu_resources::MemoryPlacement::CpuToGpu,
        .name = "starforge.Toon.Lights",
    });
    if (!lightBuffer)
    {
        return std::unexpected(std::move(lightBuffer.error()));
    }
    renderer.lightBuffer_ = std::make_unique<gpu_resources::Buffer>(std::move(*lightBuffer));
    auto mappedLights = renderer.lightBuffer_->map();
    if (!mappedLights)
    {
        return std::unexpected(mappedLights.error());
    }
    renderer.mappedLights_ = *mappedLights;

    auto vertModule = internal::loadShaderModule(info.device, info.shaderDirectory + "/toon.vert.spv");
    if (!vertModule)
    {
        return std::unexpected(vertModule.error());
    }
    auto fragModule = internal::loadShaderModule(info.device, info.shaderDirectory + "/toon.frag.spv");
    if (!fragModule)
    {
        vkDestroyShaderModule(info.device, *vertModule, nullptr);
        return std::unexpected(fragModule.error());
    }

    // Shadow sampling set: sampled depth array + nearest-clamp sampler.
    VkDescriptorSetLayoutBinding shadowBindings[2]{};
    shadowBindings[0].binding = 0;
    shadowBindings[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    shadowBindings[0].descriptorCount = 1;
    shadowBindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    shadowBindings[1].binding = 1;
    shadowBindings[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    shadowBindings[1].descriptorCount = 1;
    shadowBindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo shadowSetInfo{};
    shadowSetInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    shadowSetInfo.bindingCount = 2;
    shadowSetInfo.pBindings = shadowBindings;
    if (vkCreateDescriptorSetLayout(info.device, &shadowSetInfo, nullptr,
                                    &renderer.shadowSetLayout_) != VK_SUCCESS)
    {
        vkDestroyShaderModule(info.device, *vertModule, nullptr);
        vkDestroyShaderModule(info.device, *fragModule, nullptr);
        return std::unexpected("ToonRenderer: vkCreateDescriptorSetLayout failed");
    }

    VkPushConstantRange pushRange{};
    pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    pushRange.offset = 0;
    pushRange.size = static_cast<std::uint32_t>(sizeof(PushConstants));

    VkPipelineLayoutCreateInfo layoutInfo{};
    layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layoutInfo.setLayoutCount = 1;
    layoutInfo.pSetLayouts = &renderer.shadowSetLayout_;
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &pushRange;

    VkPipelineLayout layout = VK_NULL_HANDLE;
    if (const VkResult result = vkCreatePipelineLayout(info.device, &layoutInfo, nullptr, &layout);
        result != VK_SUCCESS)
    {
        vkDestroyShaderModule(info.device, *vertModule, nullptr);
        vkDestroyShaderModule(info.device, *fragModule, nullptr);
        vkDestroyDescriptorSetLayout(info.device, renderer.shadowSetLayout_, nullptr);
        renderer.shadowSetLayout_ = VK_NULL_HANDLE;
        return std::unexpected(vulkan::describeFailure("vkCreatePipelineLayout", result));
    }
    renderer.pipelineLayout_ = layout;

    auto toon = vulkan::GraphicsPipeline::create({
        .device = info.device,
        .colorFormat = info.colorFormat,
        .depthFormat = info.depthFormat,
        .vertexShader = *vertModule,
        .fragmentShader = *fragModule,
        .pipelineLayout = renderer.pipelineLayout_,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
        .depthTest = true,
        .depthWrite = true,
        .depthCompare = VK_COMPARE_OP_LESS,
        .backfaceCulling = true,
        .specializationInfo = info.specializationInfo,
        .viewportWidth = 1.0f,
        .viewportHeight = 1.0f,
    });
    auto outline = vulkan::GraphicsPipeline::create({
        .device = info.device,
        .colorFormat = info.colorFormat,
        .depthFormat = info.depthFormat,
        .vertexShader = *vertModule,
        .fragmentShader = *fragModule,
        .pipelineLayout = renderer.pipelineLayout_,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
        .depthTest = true,
        // The outline pass runs after the base pass and must not write
        // depth, so expanded back faces cannot poke through recesses.
        .depthWrite = false,
        // Screen-space outline keeps the base depth, so equal depth must pass.
        .depthCompare = VK_COMPARE_OP_LESS_OR_EQUAL,
        .backfaceCulling = false,
        .cullFrontFace = true,
        .specializationInfo = info.specializationInfo,
        .viewportWidth = 1.0f,
        .viewportHeight = 1.0f,
    });

    auto fail = [&](const std::string& message) {
        vkDestroyShaderModule(info.device, *vertModule, nullptr);
        vkDestroyShaderModule(info.device, *fragModule, nullptr);
        vkDestroyPipelineLayout(info.device, renderer.pipelineLayout_, nullptr);
        renderer.pipelineLayout_ = VK_NULL_HANDLE;
        return std::unexpected(message);
    };
    if (!toon) return fail(toon.error());
    if (!outline) return fail(outline.error());
    auto emissive = vulkan::GraphicsPipeline::create({
        .device = info.device,
        .colorFormat = info.colorFormat,
        .depthFormat = info.depthFormat,
        .vertexShader = *vertModule,
        .fragmentShader = *fragModule,
        .pipelineLayout = renderer.pipelineLayout_,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
        .depthTest = true,
        .depthWrite = false,
        .depthCompare = VK_COMPARE_OP_LESS,
        .backfaceCulling = false,
        .blendEnable = true,
        .blendSrcFactor = VK_BLEND_FACTOR_ONE,
        .blendDstFactor = VK_BLEND_FACTOR_ONE,
        .specializationInfo = info.specializationInfo,
        .viewportWidth = 1.0f,
        .viewportHeight = 1.0f,
    });
    if (!emissive) return fail(emissive.error());
    renderer.toonPipeline_ = std::move(*toon);
    renderer.outlinePipeline_ = std::move(*outline);
    renderer.emissivePipeline_ = std::move(*emissive);

    // Depth-only caster pipeline: vertex stage only, no colour attachment.
    if (info.depthFormat != VK_FORMAT_UNDEFINED)
    {
        auto shadow = vulkan::GraphicsPipeline::create({
            .device = info.device,
            .colorFormat = VK_FORMAT_UNDEFINED,
            .depthFormat = info.depthFormat,
            .vertexShader = *vertModule,
            .fragmentShader = VK_NULL_HANDLE,
            .pipelineLayout = renderer.pipelineLayout_,
            .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
            .depthTest = true,
            .depthWrite = true,
            .depthCompare = VK_COMPARE_OP_GREATER,
            .backfaceCulling = false,
            .specializationInfo = nullptr, // no fragment stage to specialize
            .viewportWidth = 1.0f,
            .viewportHeight = 1.0f,
        });
        if (!shadow) return fail(shadow.error());
        renderer.shadowPipeline_ = std::move(*shadow);
    }

    // Shader modules are consumed by pipeline creation.
    vkDestroyShaderModule(info.device, *vertModule, nullptr);
    vkDestroyShaderModule(info.device, *fragModule, nullptr);

    // Shadow sampler: nearest, clamp to edge (PCF is done in the shader).
    VkSamplerCreateInfo samplerInfo{};
    samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    samplerInfo.magFilter = VK_FILTER_NEAREST;
    samplerInfo.minFilter = VK_FILTER_NEAREST;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.maxLod = 0.0f;
    if (vkCreateSampler(info.device, &samplerInfo, nullptr, &renderer.shadowSampler_) != VK_SUCCESS)
    {
        return std::unexpected("ToonRenderer: vkCreateSampler failed");
    }

    // One descriptor set per frame in flight.
    VkDescriptorPoolSize poolSizes[2] = {
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, info.framesInFlight},
        {VK_DESCRIPTOR_TYPE_SAMPLER, info.framesInFlight}};
    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.maxSets = info.framesInFlight;
    poolInfo.poolSizeCount = 2;
    poolInfo.pPoolSizes = poolSizes;
    if (vkCreateDescriptorPool(info.device, &poolInfo, nullptr, &renderer.shadowPool_) != VK_SUCCESS)
    {
        return std::unexpected("ToonRenderer: vkCreateDescriptorPool failed");
    }

    renderer.shadowSets_.resize(info.framesInFlight);
    renderer.shadowSetViews_.assign(info.framesInFlight, VK_NULL_HANDLE);
    const std::vector<VkDescriptorSetLayout> setLayouts(info.framesInFlight,
                                                        renderer.shadowSetLayout_);
    VkDescriptorSetAllocateInfo setAlloc{};
    setAlloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    setAlloc.descriptorPool = renderer.shadowPool_;
    setAlloc.descriptorSetCount = info.framesInFlight;
    setAlloc.pSetLayouts = setLayouts.data();
    if (vkAllocateDescriptorSets(info.device, &setAlloc, renderer.shadowSets_.data()) != VK_SUCCESS)
    {
        return std::unexpected("ToonRenderer: vkAllocateDescriptorSets failed");
    }

    // 1x1 fallback depth texture so the descriptor is complete even when no
    // shadow map is supplied (standalone renderer tests).
    auto fallback = gpu_resources::Image::create(*renderer.allocator_, {
        .width = 1, .height = 1, .format = VK_FORMAT_D32_SFLOAT,
        .usage = gpu_resources::ImageUsageFlags::DepthAttachment |
                 gpu_resources::ImageUsageFlags::Sampled,
        .name = "starforge.Toon.ShadowFallback",
    });
    if (!fallback) return std::unexpected(fallback.error());
    renderer.fallbackShadowImage_ = std::make_unique<gpu_resources::Image>(std::move(*fallback));
    // The shader samples a Texture2DArray, so even the 1-layer fallback needs
    // a 2D-array view (a plain 2D view fails view-type compatibility).
    VkImageViewCreateInfo fallbackViewInfo{};
    fallbackViewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    fallbackViewInfo.image = renderer.fallbackShadowImage_->handle();
    fallbackViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    fallbackViewInfo.format = VK_FORMAT_D32_SFLOAT;
    fallbackViewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    fallbackViewInfo.subresourceRange.levelCount = 1;
    fallbackViewInfo.subresourceRange.layerCount = 1;
    if (vkCreateImageView(info.device, &fallbackViewInfo, nullptr,
                          &renderer.fallbackShadowView_) != VK_SUCCESS)
    {
        return std::unexpected("ToonRenderer: vkCreateImageView (fallback shadow) failed");
    }

    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(info.device, info.queueFamily, 0, &queue);
    if (!clearDepthImage(info.device, queue, info.queueFamily,
                         renderer.fallbackShadowImage_->handle()))
    {
        return std::unexpected("ToonRenderer: failed to initialize the fallback shadow texture");
    }

    for (std::uint32_t i = 0; i < info.framesInFlight; ++i)
    {
        renderer.updateShadowSet(i, renderer.fallbackShadowView_);
    }
    return renderer;
}

ToonRenderer::~ToonRenderer()
{
    destroy();
}

ToonRenderer::ToonRenderer(ToonRenderer&& other) noexcept
    : device_(std::exchange(other.device_, VK_NULL_HANDLE)),
      pipelineLayout_(std::exchange(other.pipelineLayout_, VK_NULL_HANDLE)),
      framesInFlight_(std::exchange(other.framesInFlight_, 1)),
      maxDrawsPerFrame_(std::exchange(other.maxDrawsPerFrame_, 512)),
      drawsInFrame_(std::exchange(other.drawsInFrame_, 0)),
      currentDrawSlot_(std::exchange(other.currentDrawSlot_, 0)),
      allocator_(std::move(other.allocator_)),
      drawDataBuffer_(std::move(other.drawDataBuffer_)),
      lightBuffer_(std::move(other.lightBuffer_)),
      mappedLights_(std::exchange(other.mappedLights_, nullptr)),
      lightFrameSlot_(std::exchange(other.lightFrameSlot_, 0)),
      lightCount_(std::exchange(other.lightCount_, 0)),
      retiredDrawDataBuffers_(std::move(other.retiredDrawDataBuffers_)),
      mappedDrawData_(std::exchange(other.mappedDrawData_, nullptr)),
      toonPipeline_(std::exchange(other.toonPipeline_, std::nullopt)),
      outlinePipeline_(std::exchange(other.outlinePipeline_, std::nullopt)),
      emissivePipeline_(std::exchange(other.emissivePipeline_, std::nullopt)),
      shadowPipeline_(std::exchange(other.shadowPipeline_, std::nullopt)),
      shadowSetLayout_(std::exchange(other.shadowSetLayout_, VK_NULL_HANDLE)),
      shadowPool_(std::exchange(other.shadowPool_, VK_NULL_HANDLE)),
      shadowSets_(std::move(other.shadowSets_)),
      shadowSetViews_(std::move(other.shadowSetViews_)),
      shadowSampler_(std::exchange(other.shadowSampler_, VK_NULL_HANDLE)),
      fallbackShadowImage_(std::move(other.fallbackShadowImage_)),
      fallbackShadowView_(std::exchange(other.fallbackShadowView_, VK_NULL_HANDLE))
{
}

ToonRenderer& ToonRenderer::operator=(ToonRenderer&& other) noexcept
{
    if (this != &other)
    {
        destroy();
        device_ = std::exchange(other.device_, VK_NULL_HANDLE);
        pipelineLayout_ = std::exchange(other.pipelineLayout_, VK_NULL_HANDLE);
        framesInFlight_ = std::exchange(other.framesInFlight_, 1);
        maxDrawsPerFrame_ = std::exchange(other.maxDrawsPerFrame_, 512);
        drawsInFrame_ = std::exchange(other.drawsInFrame_, 0);
        currentDrawSlot_ = std::exchange(other.currentDrawSlot_, 0);
        allocator_ = std::move(other.allocator_);
        drawDataBuffer_ = std::move(other.drawDataBuffer_);
        lightBuffer_ = std::move(other.lightBuffer_);
        mappedLights_ = std::exchange(other.mappedLights_, nullptr);
        lightFrameSlot_ = std::exchange(other.lightFrameSlot_, 0);
        lightCount_ = std::exchange(other.lightCount_, 0);
        retiredDrawDataBuffers_ = std::move(other.retiredDrawDataBuffers_);
        mappedDrawData_ = std::exchange(other.mappedDrawData_, nullptr);
        toonPipeline_ = std::exchange(other.toonPipeline_, std::nullopt);
        outlinePipeline_ = std::exchange(other.outlinePipeline_, std::nullopt);
        emissivePipeline_ = std::exchange(other.emissivePipeline_, std::nullopt);
        shadowPipeline_ = std::exchange(other.shadowPipeline_, std::nullopt);
        shadowSetLayout_ = std::exchange(other.shadowSetLayout_, VK_NULL_HANDLE);
        shadowPool_ = std::exchange(other.shadowPool_, VK_NULL_HANDLE);
        shadowSets_ = std::move(other.shadowSets_);
        shadowSetViews_ = std::move(other.shadowSetViews_);
        shadowSampler_ = std::exchange(other.shadowSampler_, VK_NULL_HANDLE);
        fallbackShadowImage_ = std::move(other.fallbackShadowImage_);
        fallbackShadowView_ = std::exchange(other.fallbackShadowView_, VK_NULL_HANDLE);
    }
    return *this;
}

void ToonRenderer::destroy() noexcept
{
    emissivePipeline_.reset();
    outlinePipeline_.reset();
    shadowPipeline_.reset();
    toonPipeline_.reset();
    if (device_ != VK_NULL_HANDLE && pipelineLayout_ != VK_NULL_HANDLE)
    {
        vkDestroyPipelineLayout(device_, pipelineLayout_, nullptr);
    }
    pipelineLayout_ = VK_NULL_HANDLE;
    if (device_ != VK_NULL_HANDLE)
    {
        if (shadowPool_ != VK_NULL_HANDLE)
        {
            vkDestroyDescriptorPool(device_, shadowPool_, nullptr);
        }
        if (shadowSetLayout_ != VK_NULL_HANDLE)
        {
            vkDestroyDescriptorSetLayout(device_, shadowSetLayout_, nullptr);
        }
        if (shadowSampler_ != VK_NULL_HANDLE)
        {
            vkDestroySampler(device_, shadowSampler_, nullptr);
        }
    }
    shadowPool_ = VK_NULL_HANDLE;
    shadowSetLayout_ = VK_NULL_HANDLE;
    shadowSampler_ = VK_NULL_HANDLE;
    shadowSets_.clear();
    shadowSetViews_.clear();
    if (fallbackShadowView_ != VK_NULL_HANDLE && device_ != VK_NULL_HANDLE)
    {
        vkDestroyImageView(device_, fallbackShadowView_, nullptr);
    }
    fallbackShadowView_ = VK_NULL_HANDLE;
    fallbackShadowImage_.reset();
    drawDataBuffer_.reset();
    lightBuffer_.reset();
    retiredDrawDataBuffers_.clear();
    mappedDrawData_ = nullptr;
    mappedLights_ = nullptr;
    lightFrameSlot_ = 0;
    lightCount_ = 0;
    allocator_.reset();
    device_ = VK_NULL_HANDLE;
    framesInFlight_ = 2;
    maxDrawsPerFrame_ = 512;
    drawsInFrame_ = 0;
    currentDrawSlot_ = 0;
}

ToonMesh::ToonMesh(std::shared_ptr<gpu_resources::Allocator> allocator,
                   std::unique_ptr<gpu_resources::Buffer> buffer, std::uint64_t address,
                   std::uint32_t count) noexcept
    : allocator_(std::move(allocator)), buffer_(std::move(buffer)), address_(address), vertexCount_(count)
{
}

ToonMesh::~ToonMesh() = default;
ToonMesh::ToonMesh(ToonMesh&&) noexcept = default;
ToonMesh& ToonMesh::operator=(ToonMesh&&) noexcept = default;

std::expected<ToonMesh, std::string> ToonRenderer::createMesh(std::span<const ToonVertex> vertices)
{
    if (!allocator_ || vertices.empty())
    {
        return std::unexpected("ToonRenderer::createMesh requires a renderer and non-empty vertices");
    }

    const std::size_t size = vertices.size() * 48;
    std::vector<char> host(size);
    for (std::size_t i = 0; i < vertices.size(); ++i)
    {
        auto* out = reinterpret_cast<float*>(host.data() + i * 48);
        out[0] = vertices[i].position.x;
        out[1] = vertices[i].position.y;
        out[2] = vertices[i].position.z;
        out[4] = vertices[i].normal.x;
        out[5] = vertices[i].normal.y;
        out[6] = vertices[i].normal.z;
        out[8] = vertices[i].outlineNormal.x;
        out[9] = vertices[i].outlineNormal.y;
        out[10] = vertices[i].outlineNormal.z;
    }

    auto buffer = gpu_resources::Buffer::create(*allocator_, {
        .size = static_cast<VkDeviceSize>(size),
        .usage = gpu_resources::BufferUsage::Storage,
        .memory = gpu_resources::MemoryPlacement::CpuToGpu,
        .name = "starforge.Toon.Mesh",
    });
    if (!buffer) return std::unexpected(buffer.error());

    {
        auto mapped = buffer->map();
        if (!mapped) return std::unexpected(mapped.error());
        std::memcpy(*mapped, host.data(), size);
        (void)buffer->flush(0, size);
        buffer->unmap();
    }
    const std::uint64_t address = buffer->deviceAddress(device_);
    return ToonMesh(allocator_, std::make_unique<gpu_resources::Buffer>(std::move(*buffer)), address,
                    static_cast<std::uint32_t>(vertices.size()));
}

std::expected<ToonMesh, std::string> ToonRenderer::createTexturedMesh(
    std::span<const ToonTexturedVertex> vertices, const std::uint8_t* rgba,
    std::uint32_t width, std::uint32_t height,
    const std::uint8_t* emissiveRgba, std::uint32_t emissiveWidth, std::uint32_t emissiveHeight)
{
    if (!allocator_ || vertices.empty()) return std::unexpected("Textured toon mesh requires vertices");
    if ((width == 0 || height == 0) || rgba == nullptr)
        return std::unexpected("Textured toon mesh requires an RGBA base-colour texture");

    std::vector<char> host(vertices.size() * 80);
    for (std::size_t i = 0; i < vertices.size(); ++i)
    {
        auto* out = reinterpret_cast<float*>(host.data() + i * 80);
        const auto& v = vertices[i];
        out[0] = v.position.x; out[1] = v.position.y; out[2] = v.position.z;
        out[4] = v.normal.x; out[5] = v.normal.y; out[6] = v.normal.z;
        out[8] = v.outlineNormal.x; out[9] = v.outlineNormal.y; out[10] = v.outlineNormal.z;
        out[12] = v.uv.x; out[13] = v.uv.y;
        out[16] = v.tangent.x; out[17] = v.tangent.y; out[18] = v.tangent.z; out[19] = v.tangent.w;
    }

    auto buffer = gpu_resources::Buffer::create(*allocator_, {
        .size = static_cast<VkDeviceSize>(host.size()),
        .usage = gpu_resources::BufferUsage::Storage,
        .memory = gpu_resources::MemoryPlacement::CpuToGpu,
        .name = "starforge.Toon.TexturedMesh",
    });
    if (!buffer) return std::unexpected(buffer.error());
    {
        auto mapped = buffer->map();
        if (!mapped) return std::unexpected(mapped.error());
        std::memcpy(*mapped, host.data(), host.size());
        (void)buffer->flush(0, host.size());
        buffer->unmap();
    }
    const std::uint64_t address = buffer->deviceAddress(device_);

    // One packed RGBA8 uint32 per texel (4 bytes, not 16).
    const std::size_t texelCount = static_cast<std::size_t>(width) * height;
    std::vector<std::uint32_t> texels(texelCount);
    for (std::size_t i = 0; i < texelCount; ++i)
    {
        texels[i] = static_cast<std::uint32_t>(rgba[i * 4 + 0]) |
                    (static_cast<std::uint32_t>(rgba[i * 4 + 1]) << 8) |
                    (static_cast<std::uint32_t>(rgba[i * 4 + 2]) << 16) |
                    (static_cast<std::uint32_t>(rgba[i * 4 + 3]) << 24);
    }
    auto texture = gpu_resources::Buffer::create(*allocator_, {
        .size = static_cast<VkDeviceSize>(texels.size() * sizeof(std::uint32_t)),
        .usage = gpu_resources::BufferUsage::Storage,
        .memory = gpu_resources::MemoryPlacement::CpuToGpu,
        .name = "starforge.Toon.BaseColorTexture",
    });
    if (!texture) return std::unexpected(texture.error());
    {
        auto mapped = texture->map();
        if (!mapped) return std::unexpected(mapped.error());
        std::memcpy(*mapped, texels.data(), texels.size() * sizeof(std::uint32_t));
        (void)texture->flush(0, texels.size() * sizeof(std::uint32_t));
        texture->unmap();
    }

    ToonMesh mesh(allocator_, std::make_unique<gpu_resources::Buffer>(std::move(*buffer)), address,
                  static_cast<std::uint32_t>(vertices.size()));
    mesh.textureBuffer_ = std::make_unique<gpu_resources::Buffer>(std::move(*texture));
    mesh.textureAddress_ = mesh.textureBuffer_->deviceAddress(device_);
    mesh.textureWidth_ = width;
    mesh.textureHeight_ = height;

    if (emissiveRgba != nullptr && emissiveWidth > 0 && emissiveHeight > 0)
    {
        const std::size_t emTexelCount = static_cast<std::size_t>(emissiveWidth) * emissiveHeight;
        std::vector<std::uint32_t> emTexels(emTexelCount);
        for (std::size_t i = 0; i < emTexelCount; ++i)
        {
            emTexels[i] = static_cast<std::uint32_t>(emissiveRgba[i * 4 + 0]) |
                          (static_cast<std::uint32_t>(emissiveRgba[i * 4 + 1]) << 8) |
                          (static_cast<std::uint32_t>(emissiveRgba[i * 4 + 2]) << 16) |
                          (static_cast<std::uint32_t>(emissiveRgba[i * 4 + 3]) << 24);
        }
        auto emTexture = gpu_resources::Buffer::create(*allocator_, {
            .size = static_cast<VkDeviceSize>(emTexels.size() * sizeof(std::uint32_t)),
            .usage = gpu_resources::BufferUsage::Storage,
            .memory = gpu_resources::MemoryPlacement::CpuToGpu,
            .name = "starforge.Toon.EmissiveTexture",
        });
        if (!emTexture) return std::unexpected(emTexture.error());
        {
            auto mapped = emTexture->map();
            if (!mapped) return std::unexpected(mapped.error());
            std::memcpy(*mapped, emTexels.data(), emTexels.size() * sizeof(std::uint32_t));
            (void)emTexture->flush(0, emTexels.size() * sizeof(std::uint32_t));
            emTexture->unmap();
        }
        mesh.emissiveTextureBuffer_ = std::make_unique<gpu_resources::Buffer>(std::move(*emTexture));
        mesh.emissiveTextureAddress_ = mesh.emissiveTextureBuffer_->deviceAddress(device_);
        mesh.emissiveTextureWidth_ = emissiveWidth;
        mesh.emissiveTextureHeight_ = emissiveHeight;
    }
    return mesh;
}

void ToonRenderer::beginFrame() noexcept
{
    drawsInFrame_ = 0;
    // Lights belong to one frame only; rotate to the next per-frame slot so
    // the previous frame can still read its own while this one is recorded.
    lightFrameSlot_ = framesInFlight_ > 0 ? (lightFrameSlot_ + 1) % framesInFlight_ : 0;
    lightCount_ = 0;

    // Release draw-data buffers that the overflow path replaced. They were
    // still referenced by the command buffer of the frame that triggered the
    // growth (and by any frames still in flight), so they cannot be freed at
    // the growth point itself - only once the device is idle.
    if (!retiredDrawDataBuffers_.empty() && device_ != VK_NULL_HANDLE)
    {
        vkDeviceWaitIdle(device_);
        retiredDrawDataBuffers_.clear();
    }
}

void ToonRenderer::setLights(std::span<const ToonLight> lights)
{
    lightCount_ = 0;
    if (!mappedLights_ || !lightBuffer_ || lights.empty())
    {
        return;
    }

    const std::uint32_t count = static_cast<std::uint32_t>(
        std::min<std::size_t>(lights.size(), ToonRenderer::kMaxLightsPerFrame));
    auto* base = static_cast<LightData*>(mappedLights_) +
                 static_cast<std::size_t>(lightFrameSlot_) * ToonRenderer::kMaxLightsPerFrame;
    for (std::uint32_t i = 0; i < count; ++i)
    {
        base[i].positionRadius = math::Vec4f{lights[i].positionView, lights[i].radius};
        base[i].color = lights[i].color;
    }
    const VkDeviceSize offset =
        static_cast<VkDeviceSize>(lightFrameSlot_) * ToonRenderer::kMaxLightsPerFrame * kLightStride;
    (void)lightBuffer_->flush(offset, static_cast<VkDeviceSize>(count) * kLightStride);
    lightCount_ = count;
}

std::optional<VkDeviceSize> ToonRenderer::reserveDrawSlot()
{
    if (drawsInFrame_ >= maxDrawsPerFrame_)
    {
        // Rare overflow: grow per-frame draw capacity. Wait for idle before
        // replacing the buffer because previous frames may still read it.
        if (device_ != VK_NULL_HANDLE)
        {
            vkDeviceWaitIdle(device_);
        }
        const std::uint32_t newMax = std::max(maxDrawsPerFrame_ * 2u, drawsInFrame_ + 1u);
        auto newBuffer = gpu_resources::Buffer::create(*allocator_, {
            .size = static_cast<VkDeviceSize>(kDrawDataStride * newMax * std::max(1u, framesInFlight_)),
            .usage = gpu_resources::BufferUsage::Storage,
            .memory = gpu_resources::MemoryPlacement::CpuToGpu,
            .name = "starforge.Toon.DrawData",
        });
        if (!newBuffer) return std::nullopt; // OOM: drawing must not continue with stale state
        auto mapped = newBuffer->map();
        if (!mapped) return std::nullopt;

        // The draws already recorded into THIS frame's command buffer point
        // into the old buffer. Destroying it here would fault the GPU, so
        // retire it and let beginFrame() free it once the device is idle.
        if (drawDataBuffer_)
            retiredDrawDataBuffers_.push_back(std::move(drawDataBuffer_));
        drawDataBuffer_ = std::make_unique<gpu_resources::Buffer>(std::move(*newBuffer));
        mappedDrawData_ = *mapped;
        maxDrawsPerFrame_ = newMax;
        // The slot cursor stays monotonic on purpose: resetting it would
        // make this frame reuse slots the previous frame may still read.
        drawsInFrame_ = 0;
    }

    // Monotonic slot cursor over framesInFlight * maxDrawsPerFrame_ slots.
    // CONTRACT: callers MUST call beginFrame() once per frame. Without it
    // drawsInFrame_ never resets, so overflow would repeatedly stall and
    // grow the buffer until OOM.
    const std::uint32_t totalSlots = std::max(1u, framesInFlight_) * std::max(1u, maxDrawsPerFrame_);
    const std::uint32_t slot = currentDrawSlot_ % totalSlots;
    ++currentDrawSlot_;
    ++drawsInFrame_;
    return static_cast<VkDeviceSize>(slot) * kDrawDataStride;
}

void ToonRenderer::updateShadowSet(std::uint32_t setIndex, VkImageView view)
{
    if (setIndex >= shadowSets_.size() || view == VK_NULL_HANDLE ||
        shadowSampler_ == VK_NULL_HANDLE)
    {
        return;
    }
    VkDescriptorImageInfo imageInfo{};
    imageInfo.imageView = view;
    imageInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkDescriptorImageInfo samplerInfo{};
    samplerInfo.sampler = shadowSampler_;

    VkWriteDescriptorSet writes[2]{};
    writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[0].dstSet = shadowSets_[setIndex];
    writes[0].dstBinding = 0;
    writes[0].descriptorCount = 1;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    writes[0].pImageInfo = &imageInfo;
    writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[1].dstSet = shadowSets_[setIndex];
    writes[1].dstBinding = 1;
    writes[1].descriptorCount = 1;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    writes[1].pImageInfo = &samplerInfo;
    vkUpdateDescriptorSets(device_, 2, writes, 0, nullptr);
    shadowSetViews_[setIndex] = view;
}

void ToonRenderer::renderMesh(VkCommandBuffer cmd, const ToonRenderContext& context,
                              const ToonParams& params, const ToonMesh& mesh,
                              const ShadowBinding& shadow)
{
    if (!toonPipeline_.has_value() || !outlinePipeline_.has_value() ||
        !emissivePipeline_.has_value() || !drawDataBuffer_)
    {
        return;
    }

    DrawData drawData;
    drawData.modelView = context.modelView;
    drawData.lightDirView = math::Vec4f{context.lightDirectionView, 0.0f};
    drawData.baseColor = params.baseColor;
    drawData.shadowColor = params.shadowColor;
    drawData.midColor = params.midColor;
    drawData.emissive = params.emissiveColor;
    drawData.fresnel = params.fresnelColor;
    drawData.material = params.materialParams;
    drawData.highlight = params.highlightColor;
    drawData.textureAddress = mesh.textureAddress();
    drawData.textureWidth = mesh.textureWidth();
    drawData.textureHeight = mesh.textureHeight();
    drawData.emissiveTextureAddress = mesh.emissiveTextureAddress();
    drawData.emissiveTextureWidth = mesh.emissiveTextureWidth();
    drawData.emissiveTextureHeight = mesh.emissiveTextureHeight();

    // Outline width is now in screen pixels; the shader offsets clip XY by
    // this amount using the viewport passed through push-constant padding.
    drawData.params = math::Vec4f{std::max(params.bandCount, 2.0f), params.rimStrength,
                                   params.outlineWidth, static_cast<float>(params.capabilities)};

    const auto slotOffsetResult = reserveDrawSlot();
    if (!slotOffsetResult.has_value())
    {
        return;
    }
    const VkDeviceSize slotOffset = *slotOffsetResult;
    if (mappedDrawData_ != nullptr)
    {
        auto* destination = static_cast<char*>(mappedDrawData_) + slotOffset;
        std::memcpy(destination, &drawData, sizeof(DrawData));
        (void)drawDataBuffer_->flush(slotOffset, sizeof(DrawData));
    }

    PushConstants push;
    push.mvp = context.viewProj;
    push.drawDataAddress = drawDataBuffer_->deviceAddress(device_) + slotOffset;
    push.vertexAddress = mesh.deviceAddress();
    push.vertexCount = mesh.vertexCount();
    // Screen-space outline needs the viewport size; smuggle it through the
    // free padding as bit-cast floats (no push-constant range growth).
    push.pad0 = std::bit_cast<std::uint32_t>(
        context.resolution.x > 0.0f ? context.resolution.x : 1.0f);
    push.pad1 = std::bit_cast<std::uint32_t>(
        context.resolution.y > 0.0f ? context.resolution.y : 1.0f);
    if (lightBuffer_ && lightCount_ > 0)
    {
        push.lightAddress = lightBuffer_->deviceAddress(device_) +
                            static_cast<std::uint64_t>(lightFrameSlot_) *
                                ToonRenderer::kMaxLightsPerFrame * kLightStride;
        push.lightCount = lightCount_;
    }

    // Bind this frame's shadow descriptor set (fallback depth when the
    // caller supplied none) and publish the cascade matrices.
    if (!shadowSets_.empty())
    {
        const std::uint32_t setIndex =
            shadow.frameIndex % static_cast<std::uint32_t>(shadowSets_.size());
        const VkImageView shadowView =
            shadow.view != VK_NULL_HANDLE ? shadow.view : fallbackShadowView_;
        if (shadowSetViews_[setIndex] != shadowView)
        {
            updateShadowSet(setIndex, shadowView);
        }
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout_, 0, 1,
                                &shadowSets_[setIndex], 0, nullptr);
        push.shadowMatrixAddress = shadow.matrixAddress;
        push.shadowCascadeCount = shadow.cascadeCount;
    }

    const std::uint32_t vertexCount = push.vertexCount > 0 ? push.vertexCount : 36u;
    const bool emissive = (params.capabilities & 1u) != 0;

    // Base pass first: writes depth, so the outline pass only appears beyond
    // the silhouette. Emissive materials use the additive glow pipeline.
    vkCmdPushConstants(cmd, pipelineLayout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof(push), &push);
    (emissive ? *emissivePipeline_ : *toonPipeline_).bindAndDraw(cmd, vertexCount, 0, 1);

    if (!emissive)
    {
        push.mode = 1;
        vkCmdPushConstants(cmd, pipelineLayout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                           0, sizeof(push), &push);
        outlinePipeline_->bindAndDraw(cmd, vertexCount, 0, 1);
    }
}

void ToonRenderer::renderMesh(VkCommandBuffer cmd, const ToonRenderContext& context,
                              const ToonParams& params, const ToonMesh& mesh)
{
    renderMesh(cmd, context, params, mesh, ShadowBinding{});
}

void ToonRenderer::render(VkCommandBuffer cmd, const ToonRenderContext& context, const ToonParams& params)
{
    render(cmd, context, params, ShadowBinding{});
}

void ToonRenderer::render(VkCommandBuffer cmd, const ToonRenderContext& context,
                          const ToonParams& params, const ShadowBinding& shadow)
{
    renderMesh(cmd, context, params, ToonMesh{}, shadow);
}

void ToonRenderer::renderShadow(VkCommandBuffer cmd, const math::Mat4f& lightViewProj,
                               const math::Mat4f& model, const ToonParams& params,
                               const ToonMesh& mesh)
{
    if (!shadowPipeline_.has_value() || !drawDataBuffer_)
    {
        return;
    }

    DrawData drawData;
    drawData.modelView = model;
    drawData.baseColor = params.baseColor;
    drawData.shadowColor = params.shadowColor;
    drawData.midColor = params.midColor;
    drawData.params = math::Vec4f{std::max(params.bandCount, 2.0f), params.rimStrength,
                                  params.outlineWidth, static_cast<float>(params.capabilities)};

    const auto slotOffsetResult = reserveDrawSlot();
    if (!slotOffsetResult.has_value())
    {
        return;
    }
    const VkDeviceSize slotOffset = *slotOffsetResult;
    if (mappedDrawData_ != nullptr)
    {
        auto* destination = static_cast<char*>(mappedDrawData_) + slotOffset;
        std::memcpy(destination, &drawData, sizeof(DrawData));
        (void)drawDataBuffer_->flush(slotOffset, sizeof(DrawData));
    }

    PushConstants push;
    push.mvp = lightViewProj * model;
    push.drawDataAddress = drawDataBuffer_->deviceAddress(device_) + slotOffset;
    push.vertexAddress = mesh.deviceAddress();
    push.vertexCount = mesh.vertexCount();
    const std::uint32_t vertexCount = push.vertexCount > 0 ? push.vertexCount : 36u;

    // The pipeline-layout range covers vertex+fragment; even a vertex-only
    // pipeline must pass every stage in that range (VUID-01796).
    vkCmdPushConstants(cmd, pipelineLayout_,
                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push),
                       &push);
    shadowPipeline_->bindAndDraw(cmd, vertexCount, 0, 1);
}

} // namespace starforge::environment

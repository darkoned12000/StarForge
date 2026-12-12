// T3: cascaded sun-shadow end-to-end proof (ADR-0015). A caster is rendered
// into one shadow cascade with the depth-only pipeline, then a receiver is
// drawn with and without the shadow binding. The shadowed render must be
// darker exactly where the caster blocks the light.
#include <doctest/doctest.h>

#include "environment/toon_renderer.hpp"
#include "gpu_resources/allocator.hpp"
#include "gpu_resources/buffer.hpp"
#include "gpu_resources/image.hpp"
#include "math/math.hpp"
#include "spatial/sun_shadow.hpp"
#include "vulkan/shadow_map.hpp"
#include "vulkan/vulkan_context.hpp"
#include "vulkan/vulkan_device.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

#include <glm/gtc/matrix_transform.hpp>

#ifndef STARFORGE_SHADER_DIR
#define STARFORGE_SHADER_DIR "shaders"
#endif

using namespace starforge::environment;
using namespace starforge::gpu_resources;
using namespace starforge::vulkan;
namespace math = starforge::math;
namespace spatial = starforge::spatial;

namespace
{

constexpr std::uint32_t kW = 64;
constexpr std::uint32_t kH = 64;
constexpr std::uint32_t kShadowRes = 256;
constexpr std::uint32_t kCascades = 1;

struct Pixel
{
    std::uint8_t r = 0;
    std::uint8_t g = 0;
    std::uint8_t b = 0;
    std::uint8_t a = 0;
};

[[nodiscard]] Pixel at(const std::vector<Pixel>& pixels, std::uint32_t x, std::uint32_t y)
{
    return pixels[static_cast<std::size_t>(y) * kW + x];
}

} // namespace

TEST_CASE("Sun shadows: a caster darkens the receiver where the light is blocked (T3)")
{
    ContextCreateInfo info;
    info.enableValidation = kValidationDefault;
    info.requiredExtensions.clear();
    auto context = VulkanContext::create(info);
    REQUIRE(context.has_value());
    auto device = VulkanDevice::create(*context);
    REQUIRE(device.has_value());
    auto allocator = Allocator::create({
        .instance = context->instance(), .physicalDevice = context->physicalDevice(),
        .device = device->device()});
    REQUIRE(allocator.has_value());

    const VkFormat depthFormat = findDepthFormat(context->physicalDevice());
    REQUIRE(depthFormat != VK_FORMAT_UNDEFINED);

    // Colour + depth target for the receiver pass.
    auto colorImage = Image::create(*allocator, {
        .width = kW, .height = kH, .format = VK_FORMAT_R8G8B8A8_UNORM,
        .usage = ImageUsageFlags::ColorAttachment | ImageUsageFlags::TransferSrc});
    REQUIRE(colorImage.has_value());
    auto colorView = colorImage->createImageView(device->device());
    REQUIRE(colorView.has_value());
    auto depthImage = Image::create(*allocator, {
        .width = kW, .height = kH, .format = depthFormat,
        .usage = ImageUsageFlags::DepthAttachment});
    REQUIRE(depthImage.has_value());
    auto depthView = depthImage->createImageView(device->device(), VK_IMAGE_ASPECT_DEPTH_BIT);
    REQUIRE(depthView.has_value());
    auto readback = Buffer::create(*allocator, {
        .size = kW * kH * 4, .usage = BufferUsage::TransferDst, .memory = MemoryPlacement::GpuToCpu});
    REQUIRE(readback.has_value());

    auto shadowMap = ShadowMap::create({
        .physicalDevice = context->physicalDevice(), .device = device->device(),
        .resolution = kShadowRes, .cascadeCount = kCascades, .frameCount = 1});
    REQUIRE(shadowMap.has_value());

    auto toon = ToonRenderer::create({
        .instance = context->instance(), .device = device->device(),
        .physicalDevice = context->physicalDevice(),
        .queueFamily = device->graphicsQueueFamily(), .framesInFlight = 1,
        .colorFormat = VK_FORMAT_R8G8B8A8_UNORM, .depthFormat = depthFormat,
        .shaderDirectory = std::string(STARFORGE_SHADER_DIR)});
    REQUIRE(toon.has_value());

    // Camera and sun: chase-like view, light mostly from the camera side so
    // the caster (origin) sits between the light and the receiver (z = -2).
    const math::Mat4f cameraView =
        glm::lookAt(math::Vec3f{0.0f, 0.0f, 5.0f}, math::Vec3f{0.0f, 0.0f, 0.0f},
                    math::Vec3f{0.0f, 1.0f, 0.0f});
    const math::Vec3f sun = glm::normalize(math::Vec3f{0.15f, 0.15f, 1.0f});
    spatial::SunShadowConfig config;
    config.cascadeCount = kCascades;
    config.resolution = kShadowRes;
    config.shadowDistance = 12.0f;
    const auto cascades = spatial::computeSunShadowCascades(config, cameraView,
                                                            glm::radians(60.0f), 1.0f, sun);
    REQUIRE(cascades.count == kCascades);
    const math::Mat4f lightWorld = cascades.cascades[0].lightViewProj;
    const math::Mat4f lightViewSpace = lightWorld * glm::inverse(cameraView);
    {
        auto* matrices = shadowMap->mappedMatrices(0);
        for (std::size_t column = 0; column < 4; ++column)
        {
            for (std::size_t row = 0; row < 4; ++row)
            {
                matrices[0].viewProj[column * 4 + row] = lightViewSpace[column][row];
            }
        }
        matrices[0].split[0] = cascades.cascades[0].splitNear;
        matrices[0].split[1] = cascades.cascades[0].splitFar;
        shadowMap->flushMatrices(0);
    }

    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.queueFamilyIndex = device->graphicsQueueFamily();
    poolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT |
                     VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VkCommandPool cmdPool = VK_NULL_HANDLE;
    REQUIRE(vkCreateCommandPool(device->device(), &poolInfo, nullptr, &cmdPool) == VK_SUCCESS);
    VkCommandBufferAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocInfo.commandPool = cmdPool;
    allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocInfo.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    REQUIRE(vkAllocateCommandBuffers(device->device(), &allocInfo, &cmd) == VK_SUCCESS);
    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = VK_NULL_HANDLE;
    REQUIRE(vkCreateFence(device->device(), &fenceInfo, nullptr, &fence) == VK_SUCCESS);

    const math::Mat4f receiverModel =
        glm::translate(math::Mat4f{1.0f}, math::Vec3f{0.0f, 0.0f, -2.0f});
    ToonParams params;
    params.baseColor = math::Vec4f{0.6f, 0.45f, 0.3f, 1.0f};
    params.shadowColor = math::Vec4f{0.2f, 0.1f, 0.1f, 1.0f};
    params.rimStrength = 0.0f;
    params.outlineWidth = 0.0f;
    const math::Vec3f viewLight =
        glm::normalize(math::Vec3f{cameraView * math::Vec4f{sun, 0.0f}});

    // Draws the receiver once, with or without the shadow binding, and reads
    // back the 64x64 image.
    auto renderReceiver = [&](bool withShadow) {
        REQUIRE(vkResetCommandBuffer(cmd, 0) == VK_SUCCESS);
        VkCommandBufferBeginInfo beginInfo{};
        beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        REQUIRE(vkBeginCommandBuffer(cmd, &beginInfo) == VK_SUCCESS);

        colorImage->transitionToColorAttachment(cmd);
        Image::transitionLayout(cmd, depthImage->handle(), VK_IMAGE_LAYOUT_UNDEFINED,
                                VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                                VK_IMAGE_ASPECT_DEPTH_BIT,
                                VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                                VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT,
                                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);

        VkRenderingAttachmentInfo colorAttachment{};
        colorAttachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        colorAttachment.imageView = colorView->handle();
        colorAttachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        colorAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        colorAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        colorAttachment.clearValue.color = VkClearColorValue{{0.0f, 0.0f, 0.0f, 1.0f}};
        VkRenderingAttachmentInfo depthAttachment{};
        depthAttachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        depthAttachment.imageView = depthView->handle();
        depthAttachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        depthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        depthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        // Toon pipelines use standard-Z (compare LESS), so clear to 1.
        depthAttachment.clearValue.depthStencil = VkClearDepthStencilValue{1.0f, 0};
        VkRenderingInfo renderingInfo{};
        renderingInfo.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        renderingInfo.renderArea.extent = {kW, kH};
        renderingInfo.layerCount = 1;
        renderingInfo.colorAttachmentCount = 1;
        renderingInfo.pColorAttachments = &colorAttachment;
        renderingInfo.pDepthAttachment = &depthAttachment;
        vkCmdBeginRendering(cmd, &renderingInfo);
        VkViewport viewport{0.0f, static_cast<float>(kH), static_cast<float>(kW),
                            -static_cast<float>(kH), 0.0f, 1.0f};
        VkRect2D scissor{{0, 0}, {kW, kH}};
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        vkCmdSetScissor(cmd, 0, 1, &scissor);

        ToonRenderContext receiverContext;
        receiverContext.modelView = cameraView * receiverModel;
        receiverContext.viewProj =
            glm::perspectiveRH_ZO(glm::radians(60.0f), 1.0f, 0.1f, 100.0f) * receiverContext.modelView;
        receiverContext.lightDirectionView = viewLight;
        receiverContext.resolution = math::Vec2f{static_cast<float>(kW), static_cast<float>(kH)};

        ToonRenderer::ShadowBinding shadow;
        if (withShadow)
        {
            shadow.view = shadowMap->arrayView(0);
            shadow.matrixAddress = shadowMap->matrixAddress(0);
            shadow.cascadeCount = kCascades;
            shadow.frameIndex = 0;
        }
        toon->renderMesh(cmd, receiverContext, params, ToonMesh{}, shadow);
        vkCmdEndRendering(cmd);

        colorImage->transitionToTransferSrc(cmd);
        VkBufferImageCopy region{};
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.layerCount = 1;
        region.imageExtent = {kW, kH, 1};
        vkCmdCopyImageToBuffer(cmd, colorImage->handle(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               readback->handle(), 1, &region);
        VkBufferMemoryBarrier2 hostBarrier{};
        hostBarrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
        hostBarrier.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        hostBarrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        hostBarrier.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
        hostBarrier.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
        hostBarrier.buffer = readback->handle();
        hostBarrier.size = VK_WHOLE_SIZE;
        VkDependencyInfo dep{};
        dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dep.bufferMemoryBarrierCount = 1;
        dep.pBufferMemoryBarriers = &hostBarrier;
        vkCmdPipelineBarrier2(cmd, &dep);
        REQUIRE(vkEndCommandBuffer(cmd) == VK_SUCCESS);

        REQUIRE(vkResetFences(device->device(), 1, &fence) == VK_SUCCESS);
        VkCommandBufferSubmitInfo submitCmd{};
        submitCmd.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
        submitCmd.commandBuffer = cmd;
        VkSubmitInfo2 submitInfo{};
        submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
        submitInfo.commandBufferInfoCount = 1;
        submitInfo.pCommandBufferInfos = &submitCmd;
        REQUIRE(vkQueueSubmit2(device->graphicsQueue(), 1, &submitInfo, fence) == VK_SUCCESS);
        REQUIRE(vkWaitForFences(device->device(), 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS);

        auto mapped = readback->map();
        REQUIRE(mapped.has_value());
        (void)readback->invalidate(0, kW * kH * 4);
        std::vector<Pixel> pixels(kW * kH);
        std::memcpy(pixels.data(), *mapped, kW * kH * sizeof(Pixel));
        readback->unmap();
        return pixels;
    };

    // Shadow pass: draw the caster (origin cube) into cascade 0.
    REQUIRE(vkResetCommandBuffer(cmd, 0) == VK_SUCCESS);
    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    REQUIRE(vkBeginCommandBuffer(cmd, &beginInfo) == VK_SUCCESS);
    {
        VkImageMemoryBarrier2 toDepth{};
        toDepth.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        toDepth.srcStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT;
        toDepth.dstStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                              VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        toDepth.dstAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        toDepth.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        toDepth.newLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        toDepth.image = shadowMap->image(0);
        toDepth.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        toDepth.subresourceRange.levelCount = 1;
        toDepth.subresourceRange.layerCount = 1;
        VkDependencyInfo dep{};
        dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dep.imageMemoryBarrierCount = 1;
        dep.pImageMemoryBarriers = &toDepth;
        vkCmdPipelineBarrier2(cmd, &dep);

        VkRenderingAttachmentInfo depthAttachment{};
        depthAttachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        depthAttachment.imageView = shadowMap->layerView(0, 0);
        depthAttachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        depthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        depthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        depthAttachment.clearValue.depthStencil = VkClearDepthStencilValue{0.0f, 0};
        VkRenderingInfo shadowRendering{};
        shadowRendering.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        shadowRendering.renderArea.extent = {kShadowRes, kShadowRes};
        shadowRendering.layerCount = 1;
        shadowRendering.colorAttachmentCount = 0;
        shadowRendering.pDepthAttachment = &depthAttachment;
        vkCmdBeginRendering(cmd, &shadowRendering);
        VkViewport shadowViewport{0.0f, static_cast<float>(kShadowRes),
                                  static_cast<float>(kShadowRes),
                                  -static_cast<float>(kShadowRes), 0.0f, 1.0f};
        VkRect2D shadowScissor{{0, 0}, {kShadowRes, kShadowRes}};
        vkCmdSetViewport(cmd, 0, 1, &shadowViewport);
        vkCmdSetScissor(cmd, 0, 1, &shadowScissor);
        toon->renderShadow(cmd, lightWorld, math::Mat4f{1.0f}, params, ToonMesh{});
        vkCmdEndRendering(cmd);

        VkImageMemoryBarrier2 toRead = toDepth;
        toRead.srcStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                              VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        toRead.srcAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        toRead.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        toRead.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        toRead.oldLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        toRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        dep.pImageMemoryBarriers = &toRead;
        vkCmdPipelineBarrier2(cmd, &dep);
    }
    REQUIRE(vkEndCommandBuffer(cmd) == VK_SUCCESS);
    REQUIRE(vkResetFences(device->device(), 1, &fence) == VK_SUCCESS);
    {
        VkCommandBufferSubmitInfo submitCmd{};
        submitCmd.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
        submitCmd.commandBuffer = cmd;
        VkSubmitInfo2 submitInfo{};
        submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
        submitInfo.commandBufferInfoCount = 1;
        submitInfo.pCommandBufferInfos = &submitCmd;
        REQUIRE(vkQueueSubmit2(device->graphicsQueue(), 1, &submitInfo, fence) == VK_SUCCESS);
        REQUIRE(vkWaitForFences(device->device(), 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS);
    }

    const auto baseline = renderReceiver(false);
    const auto shadowed = renderReceiver(true);

    int darkened = 0;
    for (std::uint32_t y = 0; y < kH; ++y)
    {
        for (std::uint32_t x = 0; x < kW; ++x)
        {
            const Pixel a = at(baseline, x, y);
            const Pixel b = at(shadowed, x, y);
            if (a.r > 30 && static_cast<int>(a.r) - static_cast<int>(b.r) > 20)
            {
                ++darkened;
            }
        }
    }
    CHECK(darkened > 20);
    CHECK(context->validationErrorCount() == 0);

    vkDestroyFence(device->device(), fence, nullptr);
    vkFreeCommandBuffers(device->device(), cmdPool, 1, &cmd);
    vkDestroyCommandPool(device->device(), cmdPool, nullptr);
}

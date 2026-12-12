// HDR resolve anti-aliasing acceptance: a hard 1-sample edge is fed through
// hdr_resolve with FXAA disabled and enabled. Without AA the edge must stay a
// binary step (no intermediate luma); with AA the silhouette must gain blended
// pixels while flat regions stay untouched.
#include <doctest/doctest.h>

#include "environment/internal/texture_effect.hpp"
#include "gpu_resources/allocator.hpp"
#include "gpu_resources/buffer.hpp"
#include "gpu_resources/image.hpp"
#include "vulkan/vulkan_context.hpp"
#include "vulkan/vulkan_device.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

#ifndef STARFORGE_SHADER_DIR
#define STARFORGE_SHADER_DIR "shaders"
#endif

using namespace starforge::environment::internal;
using namespace starforge::gpu_resources;
using namespace starforge::vulkan;

namespace
{

constexpr std::uint32_t kW = 64;
constexpr std::uint32_t kH = 64;
constexpr VkDeviceSize kLdrBytes = kW * kH * 4;
constexpr VkDeviceSize kSceneBytes = kW * kH * 16; // RGBA32F
constexpr VkFormat kSceneFormat = VK_FORMAT_R32G32B32A32_SFLOAT;
constexpr VkFormat kLdrFormat = VK_FORMAT_R8G8B8A8_UNORM;

// Mirrors hdr_resolve.slang PushConstants (32 bytes).
struct ResolvePush
{
    float exposure = 1.0f;
    float bloomStrength = 0.0f;
    float vignette = 0.0f;
    std::uint32_t mode = 1u; // PBR Neutral, the shipped mode
    std::uint32_t frame = 0u;
    float aaStrength = 0.0f;
    float gradeStrength = 0.0f;
    float streakStrength = 0.0f;
};

// A pixel is "intermediate" when its red channel sits strictly between the
// two plateaus (black background and the ~0.8 tonemapped rock).
int countIntermediate(const std::vector<std::uint8_t>& pixels)
{
    int count = 0;
    for (std::size_t i = 0; i < pixels.size(); i += 4)
    {
        const int r = pixels[i];
        if (r > 40 && r < 160)
        {
            ++count;
        }
    }
    return count;
}

} // namespace

TEST_CASE("HDR resolve: FXAA smooths silhouettes and leaves flat areas alone")
{
    ContextCreateInfo info;
    info.enableValidation = true;
    info.requiredExtensions.clear();
    auto context = VulkanContext::create(info);
    REQUIRE(context.has_value());
    auto device = VulkanDevice::create(*context);
    REQUIRE(device.has_value());
    auto allocator = Allocator::create({
        .instance = context->instance(), .physicalDevice = context->physicalDevice(),
        .device = device->device()});
    REQUIRE(allocator.has_value());

    // Scene: hard diagonal step (x >= y), black below, mid-grey above. A
    // diagonal staircase is what FXAA actually smooths - it blends along the
    // edge, so a perfectly axis-aligned step is intentionally left alone.
    auto scene = Image::create(*allocator, {
        .width = kW, .height = kH, .format = kSceneFormat,
        .usage = ImageUsageFlags::Sampled | ImageUsageFlags::TransferDst});
    REQUIRE(scene.has_value());
    auto sceneView = scene->createImageView(device->device());
    REQUIRE(sceneView.has_value());

    auto target = Image::create(*allocator, {
        .width = kW, .height = kH, .format = kLdrFormat,
        .usage = ImageUsageFlags::ColorAttachment | ImageUsageFlags::TransferSrc});
    REQUIRE(target.has_value());
    auto targetView = target->createImageView(device->device());
    REQUIRE(targetView.has_value());

    auto staging = Buffer::create(*allocator, {
        .size = kSceneBytes, .usage = BufferUsage::TransferSrc, .memory = MemoryPlacement::CpuToGpu});
    REQUIRE(staging.has_value());
    auto readback = Buffer::create(*allocator, {
        .size = kLdrBytes, .usage = BufferUsage::TransferDst, .memory = MemoryPlacement::GpuToCpu});
    REQUIRE(readback.has_value());

    {
        auto mapped = staging->map();
        REQUIRE(mapped.has_value());
        auto* pixels = static_cast<float*>(*mapped);
        for (std::uint32_t y = 0; y < kH; ++y)
        {
            for (std::uint32_t x = 0; x < kW; ++x)
            {
                const bool lit = x >= y;
                float* p = pixels + (static_cast<std::size_t>(y) * kW + x) * 4;
                p[0] = lit ? 0.8f : 0.0f;
                p[1] = lit ? 0.8f : 0.0f;
                p[2] = lit ? 0.8f : 0.0f;
                p[3] = 1.0f;
            }
        }
        (void)staging->flush();
        staging->unmap();
    }

    auto effect = TextureEffect::create({
        .device = device->device(), .colorFormat = kLdrFormat,
        .shaderDirectory = STARFORGE_SHADER_DIR, .shaderBaseName = "hdr_resolve",
        .pushConstantSize = sizeof(ResolvePush)});
    REQUIRE(effect.has_value());

    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.queueFamilyIndex = device->graphicsQueueFamily();
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VkCommandPool pool = VK_NULL_HANDLE;
    REQUIRE(vkCreateCommandPool(device->device(), &poolInfo, nullptr, &pool) == VK_SUCCESS);
    VkCommandBufferAllocateInfo cmdAlloc{};
    cmdAlloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cmdAlloc.commandPool = pool;
    cmdAlloc.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    REQUIRE(vkAllocateCommandBuffers(device->device(), &cmdAlloc, &cmd) == VK_SUCCESS);
    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = VK_NULL_HANDLE;
    REQUIRE(vkCreateFence(device->device(), &fenceInfo, nullptr, &fence) == VK_SUCCESS);

    auto begin = [&]() {
        REQUIRE(vkResetCommandBuffer(cmd, 0) == VK_SUCCESS);
        VkCommandBufferBeginInfo beginInfo{};
        beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        REQUIRE(vkBeginCommandBuffer(cmd, &beginInfo) == VK_SUCCESS);
    };
    auto submit = [&]() {
        REQUIRE(vkEndCommandBuffer(cmd) == VK_SUCCESS);
        REQUIRE(vkResetFences(device->device(), 1, &fence) == VK_SUCCESS);
        VkCommandBufferSubmitInfo submitCmd{};
        submitCmd.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
        submitCmd.commandBuffer = cmd;
        VkSubmitInfo2 submitInfo{};
        submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
        submitInfo.commandBufferInfoCount = 1;
        submitInfo.pCommandBufferInfos = &submitCmd;
        REQUIRE(device->submit(1, &submitInfo, fence) == VK_SUCCESS);
        REQUIRE(vkWaitForFences(device->device(), 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS);
    };

    // Upload the synthetic scene into the sampled HDR image.
    begin();
    scene->transitionToTransferDst(cmd);
    VkBufferImageCopy upload{};
    upload.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    upload.imageSubresource.layerCount = 1;
    upload.imageExtent = {kW, kH, 1};
    vkCmdCopyBufferToImage(cmd, staging->handle(), scene->handle(),
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &upload);
    scene->transitionToShaderReadOnly(cmd);
    submit();

    auto runResolve = [&](float aaStrength, float gradeStrength = 0.0f,
                          float streakStrength = 0.0f) {
        begin();
        target->transitionToColorAttachment(cmd);

        VkRenderingAttachmentInfo attachment{};
        attachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        attachment.imageView = targetView->handle();
        attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        attachment.clearValue.color = VkClearColorValue{{0.0f, 0.0f, 0.0f, 1.0f}};
        VkRenderingInfo rendering{};
        rendering.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        rendering.renderArea.extent = {kW, kH};
        rendering.layerCount = 1;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachments = &attachment;
        vkCmdBeginRendering(cmd, &rendering);

        VkViewport viewport{0.0f, static_cast<float>(kH), static_cast<float>(kW),
                            -static_cast<float>(kH), 0.0f, 1.0f};
        VkRect2D scissor{{0, 0}, {kW, kH}};
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        vkCmdSetScissor(cmd, 0, 1, &scissor);

        ResolvePush push;
        push.aaStrength = aaStrength;
        push.gradeStrength = gradeStrength;
        push.streakStrength = streakStrength;
        // Bloom is disabled; bind the scene as the second texture anyway so
        // the descriptor set is complete.
        effect->render(cmd, sceneView->handle(), &push, sizeof(push), sceneView->handle());
        vkCmdEndRendering(cmd);

        target->transitionToTransferSrc(cmd);
        VkBufferImageCopy copy{};
        copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        copy.imageSubresource.layerCount = 1;
        copy.imageExtent = {kW, kH, 1};
        vkCmdCopyImageToBuffer(cmd, target->handle(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               readback->handle(), 1, &copy);
        VkBufferMemoryBarrier2 barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
        barrier.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
        barrier.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
        barrier.buffer = readback->handle();
        barrier.size = VK_WHOLE_SIZE;
        VkDependencyInfo dep{};
        dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dep.bufferMemoryBarrierCount = 1;
        dep.pBufferMemoryBarriers = &barrier;
        vkCmdPipelineBarrier2(cmd, &dep);
        submit();

        auto mapped = readback->map();
        REQUIRE(mapped.has_value());
        (void)readback->invalidate(0, kLdrBytes);
        std::vector<std::uint8_t> pixels(kLdrBytes);
        std::memcpy(pixels.data(), *mapped, kLdrBytes);
        readback->unmap();
        return pixels;
    };

    const auto noAa = runResolve(0.0f);
    const auto aa = runResolve(1.0f);
    const auto graded = runResolve(0.0f, 1.0f);

    // A 1-sample edge is a binary step: nothing in between.
    CHECK(countIntermediate(noAa) == 0);
    // FXAA must produce blended pixels along the silhouette.
    CHECK(countIntermediate(aa) > 20);

    // Flat regions (away from the edge) are untouched.
    int maxFlatDiff = 0;
    for (std::uint32_t y = 0; y < kH; ++y)
    {
        for (std::uint32_t x = 0; x < kW; ++x)
        {
            if (std::abs(static_cast<int>(x) - static_cast<int>(y)) <= 6)
            {
                continue;
            }
            const std::size_t i = (static_cast<std::size_t>(y) * kW + x) * 4;
            for (std::size_t c = 0; c < 3; ++c)
            {
                maxFlatDiff = std::max(maxFlatDiff,
                                       std::abs(static_cast<int>(aa[i + c]) -
                                                static_cast<int>(noAa[i + c])));
            }
        }
    }
    CHECK(maxFlatDiff <= 2);

    // AA redistributes energy locally; overall brightness stays comparable.
    double sumNoAa = 0.0;
    double sumAa = 0.0;
    for (std::size_t i = 0; i < kLdrBytes; i += 4)
    {
        sumNoAa += noAa[i];
        sumAa += aa[i];
    }
    CHECK(std::abs(sumNoAa - sumAa) / static_cast<double>(kW * kH) < 2.0);

    // The grade tints the lit region but must leave black untouched (the
    // split-tone multiplies, it does not lift the floor).
    int maxGradeDiff = 0;
    int maxBackground = 0;
    for (std::uint32_t y = 0; y < kH; ++y)
    {
        for (std::uint32_t x = 0; x < kW; ++x)
        {
            const std::size_t i = (static_cast<std::size_t>(y) * kW + x) * 4;
            if (x >= y + 6)
            {
                for (std::size_t c = 0; c < 3; ++c)
                {
                    maxGradeDiff = std::max(maxGradeDiff,
                                            std::abs(static_cast<int>(graded[i + c]) -
                                                     static_cast<int>(noAa[i + c])));
                }
            }
            else if (y >= x + 6)
            {
                for (std::size_t c = 0; c < 3; ++c)
                {
                    maxBackground = std::max(maxBackground, static_cast<int>(graded[i + c]));
                }
            }
        }
    }
    CHECK(maxGradeDiff >= 2);
    CHECK(maxBackground <= 2);

    CHECK(context->validationErrorCount() == 0);

    vkDestroyFence(device->device(), fence, nullptr);
    vkFreeCommandBuffers(device->device(), pool, 1, &cmd);
    vkDestroyCommandPool(device->device(), pool, nullptr);
}

#include "asteroid_field_bridge.hpp"

#include "environment/asteroid_field.hpp"
#include "environment/rock_field_renderer.hpp"
#include "gpu_resources/allocator.hpp"
#include "gpu_resources/buffer.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <optional>
#include <utility>
#include <vector>

namespace starforge::public_api_bridge
{

namespace
{

using namespace starforge;
using namespace starforge::gpu_resources;

std::expected<std::unique_ptr<Buffer>, std::string>
upload(Allocator& allocator, const void* data, VkDeviceSize size, BufferUsage usage,
       MemoryPlacement placement = MemoryPlacement::CpuToGpu)
{
    auto buffer = Buffer::create(allocator, {.size = size, .usage = usage, .memory = placement});
    if (!buffer) return std::unexpected(buffer.error());
    auto mapped = buffer->map();
    if (!mapped) return std::unexpected(mapped.error());
    std::memcpy(*mapped, data, static_cast<std::size_t>(size));
    auto flushed = buffer->flush();
    if (!flushed) return std::unexpected(flushed.error());
    buffer->unmap();
    return std::make_unique<Buffer>(std::move(*buffer));
}

} // namespace

struct RawAsteroidField::Impl
{
    VkDevice device = VK_NULL_HANDLE;
    std::unique_ptr<Allocator> allocator;
    std::unique_ptr<Buffer> vertexBuffer;
    std::unique_ptr<Buffer> indexBuffer;
    std::unique_ptr<Buffer> nearInstances;
    std::unique_ptr<Buffer> farInstances;
    std::uint64_t vertexAddress = 0;
    std::uint32_t verticesPerVariant = 0;
    std::uint32_t indicesPerVariant = 0;
    std::uint32_t variantCount = 1;
    std::uint32_t capacity = 0;
    std::optional<environment::RockFieldRenderer> renderer;
};

RawAsteroidField::~RawAsteroidField() = default;
RawAsteroidField::RawAsteroidField(RawAsteroidField&&) noexcept = default;
RawAsteroidField& RawAsteroidField::operator=(RawAsteroidField&&) noexcept = default;

std::expected<std::unique_ptr<RawAsteroidField>, std::string>
RawAsteroidField::create(const CreateInfo& info)
{
    if (info.device == VK_NULL_HANDLE || info.instance == VK_NULL_HANDLE ||
        info.physicalDevice == VK_NULL_HANDLE)
        return std::unexpected("RawAsteroidField requires instance/device/physicalDevice");

    auto allocator = Allocator::create({
        .instance = info.instance, .physicalDevice = info.physicalDevice, .device = info.device});
    if (!allocator) return std::unexpected(allocator.error());

    // Baked mesh variants. The tessellation has to be fine enough for the
    // baked craters to survive: at 20x28 a crater spanned barely one row of
    // vertices and the relief vanished, which is what made the rocks read
    // as plain blobs. 48x64 keeps the craters resolvable for a ~3.2k vertex
    // mesh. All variants share one vertex/index buffer and are drawn as a
    // handful of instanced batches (one draw per tier per variant).
    const std::uint32_t variants = std::clamp(info.variantCount, 1u,
                                              environment::kMaxRockVariants);
    std::vector<environment::AsteroidMesh> meshes;
    meshes.reserve(variants);
    std::vector<float> allVertices;
    std::vector<std::uint32_t> allIndices;
    for (std::uint32_t v = 0; v < variants; ++v)
    {
        auto mesh = environment::generateAsteroidMesh(1.0f, 48, 64, v);
        if (mesh.vertices.empty() || mesh.indices.empty())
            return std::unexpected("RawAsteroidField: base mesh generation failed");
        allVertices.insert(allVertices.end(), mesh.vertices.begin(), mesh.vertices.end());
        allIndices.insert(allIndices.end(), mesh.indices.begin(), mesh.indices.end());
        meshes.push_back(std::move(mesh));
    }
    const std::uint32_t verticesPerVariant =
        static_cast<std::uint32_t>(meshes.front().vertices.size() / 8u);
    const std::uint32_t indicesPerVariant =
        static_cast<std::uint32_t>(meshes.front().indices.size());

    auto vertexBuffer = upload(*allocator, allVertices.data(),
                               allVertices.size() * sizeof(float), BufferUsage::Storage);
    if (!vertexBuffer) return std::unexpected(vertexBuffer.error());
    auto indexBuffer = upload(*allocator, allIndices.data(),
                              allIndices.size() * sizeof(std::uint32_t), BufferUsage::Index);
    if (!indexBuffer) return std::unexpected(indexBuffer.error());

    const VkDeviceSize instanceBytes = static_cast<VkDeviceSize>(info.capacity) * sizeof(RawRockInstance);
    auto nearInstances = Buffer::create(*allocator, {
        .size = instanceBytes, .usage = BufferUsage::Storage, .memory = MemoryPlacement::CpuToGpu});
    if (!nearInstances) return std::unexpected(nearInstances.error());
    auto farInstances = Buffer::create(*allocator, {
        .size = instanceBytes, .usage = BufferUsage::Storage, .memory = MemoryPlacement::CpuToGpu});
    if (!farInstances) return std::unexpected(farInstances.error());

    auto renderer = environment::RockFieldRenderer::create({
        .device = info.device, .colorFormat = info.colorFormat, .depthFormat = info.depthFormat,
        .shaderDirectory = info.shaderDirectory, .specializationInfo = info.specializationInfo});
    if (!renderer) return std::unexpected(renderer.error());

    auto result = std::unique_ptr<RawAsteroidField>(new RawAsteroidField());
    auto impl = std::make_unique<Impl>();
    impl->device = info.device;
    impl->vertexAddress = (*vertexBuffer)->deviceAddress(info.device);
    impl->verticesPerVariant = verticesPerVariant;
    impl->indicesPerVariant = indicesPerVariant;
    impl->variantCount = variants;
    impl->capacity = info.capacity;
    impl->allocator = std::make_unique<Allocator>(std::move(*allocator));
    impl->vertexBuffer = std::move(*vertexBuffer);
    impl->indexBuffer = std::move(*indexBuffer);
    impl->nearInstances = std::make_unique<Buffer>(std::move(*nearInstances));
    impl->farInstances = std::make_unique<Buffer>(std::move(*farInstances));
    impl->renderer = std::move(*renderer);
    result->impl_ = std::move(impl);
    return result;
}

void RawAsteroidField::render(VkCommandBuffer cmd, const RawRockRenderContext& context,
                              const RawRockInstance* instances, std::uint32_t count)
{
    if (!impl_) return;
    auto& impl = *impl_;
    count = std::min(count, impl.capacity);

    std::array<std::vector<RawRockInstance>, environment::kMaxRockVariants> near;
    std::array<std::vector<RawRockInstance>, environment::kMaxRockVariants> far;
    for (auto& bucket : near) bucket.reserve(count);
    for (auto& bucket : far) bucket.reserve(count);

    const float lodSq = context.lodDistance * context.lodDistance;
    // World units per pixel at a given distance: 2*d / (projScaleY * resY).
    const float pixelsToWorld = 2.0f /
        std::max(context.projectionScale.y * context.resolution.y, 1.0f);

    for (std::uint32_t i = 0; i < count; ++i)
    {
        RawRockInstance inst = instances[i];
        const std::uint32_t v = inst.seed % impl.variantCount;
        const float dx = inst.position[0] - context.cameraPosition.x;
        const float dy = inst.position[1] - context.cameraPosition.y;
        const float dz = inst.position[2] - context.cameraPosition.z;
        const float distSq = dx * dx + dy * dy + dz * dz;
        if (distSq > lodSq)
        {
            far[v].push_back(inst);
            continue;
        }
        const float distance = std::sqrt(distSq);
        // Distance-aware outline: constant screen-space thickness.
        inst.tint[3] = std::clamp(context.outlineWidthPixels * distance * pixelsToWorld,
                                  0.002f, 0.25f);
        near[v].push_back(inst);
    }

    // Buckets are written contiguously so the renderer can address each
    // variant with a single base pointer plus a running instance offset.
    auto writeInstances = [&](Buffer& buffer,
                              const std::array<std::vector<RawRockInstance>,
                                               environment::kMaxRockVariants>& buckets) {
        auto mapped = buffer.map();
        if (!mapped) return;
        std::size_t offset = 0;
        for (std::uint32_t v = 0; v < impl.variantCount; ++v)
        {
            const auto& data = buckets[v];
            if (data.empty()) continue;
            std::memcpy(static_cast<std::uint8_t*>(*mapped) + offset * sizeof(RawRockInstance),
                        data.data(), data.size() * sizeof(RawRockInstance));
            offset += data.size();
        }
        (void)buffer.flush();
        buffer.unmap();
    };
    writeInstances(*impl.nearInstances, near);
    writeInstances(*impl.farInstances, far);

    environment::RockRenderContext rctx;
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r)
            rctx.viewProj[c][r] = context.viewProj.columns[c][r];
    rctx.projectionScale = math::Vec2f{context.projectionScale.x, context.projectionScale.y};
    rctx.resolution = math::Vec2f{context.resolution.x, context.resolution.y};
    rctx.sunDirection =
        math::Vec3f{context.sunDirection.x, context.sunDirection.y, context.sunDirection.z};

    environment::RockDrawParams params;
    params.vertexAddress = impl.vertexAddress;
    params.verticesPerVariant = impl.verticesPerVariant;
    params.indicesPerVariant = impl.indicesPerVariant;
    params.variantCount = impl.variantCount;
    params.nearInstanceAddress = impl.nearInstances->deviceAddress(impl.device);
    params.farInstanceAddress = impl.farInstances->deviceAddress(impl.device);
    params.indexBuffer = impl.indexBuffer->handle();
    for (std::uint32_t v = 0; v < impl.variantCount; ++v)
    {
        params.nearCounts[v] = static_cast<std::uint32_t>(near[v].size());
        params.farCounts[v] = static_cast<std::uint32_t>(far[v].size());
    }
    params.outline = context.outline;
    impl.renderer->render(cmd, rctx, params);
}

std::expected<void, std::string> RawAsteroidField::recreate(const CreateInfo& info)
{
    auto recreated = create(info);
    if (!recreated) return std::unexpected(recreated.error());
    impl_ = std::move((*recreated)->impl_);
    return {};
}

} // namespace starforge::public_api_bridge

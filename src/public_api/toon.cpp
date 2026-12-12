#include "starforge/toon.hpp"

#include "convert.hpp"
#include "renderer_impl.hpp"
#include "shader_dir.hpp"
#include "toon_bridge.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <tuple>
#include <utility>
#include <vector>

namespace starforge
{
namespace
{
namespace bridge = public_api_bridge;
using public_api_convert::toRaw;

[[nodiscard]] bridge::RawToon::CreateInfo makeBackendInfo(Renderer& renderer, const std::string& shaderDirectory)
{
    return bridge::RawToon::CreateInfo{
        .instance = RendererInternalAccess::instance(renderer),
        .device = RendererInternalAccess::device(renderer),
        .physicalDevice = RendererInternalAccess::physicalDevice(renderer),
        .queueFamily = RendererInternalAccess::queueFamily(renderer),
        .framesInFlight = RendererInternalAccess::framesInFlight(renderer),
        .colorFormat = RendererInternalAccess::sceneColorFormat(renderer),
        .depthFormat = RendererInternalAccess::depthFormat(renderer),
        .shaderDirectory = shaderDirectory,
        .specializationInfo = RendererInternalAccess::specializationInfo(renderer),
    };
}

[[nodiscard]] std::string resolveShaderDirectory(const std::string& requested)
{
    return public_api_detail::resolveShaderDirectory(requested, "toon.vert.spv");
}

[[nodiscard]] bridge::RawToonParams toRawParams(const Toon::Params& params) noexcept
{
    bridge::RawToonParams rawParams;
    rawParams.baseColor = toRaw(params.baseColor);
    rawParams.shadowColor = toRaw(params.shadowColor);
    rawParams.midColor = toRaw(params.midColor);
    rawParams.bandCount = params.bandCount;
    rawParams.rimStrength = params.rimStrength;
    rawParams.outlineWidth = params.outlineWidth;
    rawParams.capabilities = params.capabilities;
    rawParams.emissiveColor = toRaw(params.emissiveColor);
    rawParams.fresnelColor = toRaw(params.fresnelColor);
    rawParams.materialParams = toRaw(params.materialParams);
    rawParams.highlightColor = toRaw(params.highlightColor);
    return rawParams;
}

} // namespace

struct Toon::Impl
{
    std::unique_ptr<bridge::RawToon> backend;
    std::string shaderDirectory;
};

Toon::Toon(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl))
{
}

Toon::~Toon() = default;

Toon::Toon(Toon&& other) noexcept : impl_(std::move(other.impl_))
{
}

Toon& Toon::operator=(Toon&& other) noexcept
{
    impl_ = std::move(other.impl_);
    return *this;
}

std::expected<Toon, std::string> Toon::create(Renderer& renderer, const CreateInfo& info)
{
    if (!RendererInternalAccess::isValid(renderer))
    {
        return std::unexpected("Toon::create failed: Renderer is invalid or moved-from");
    }

    const std::string shaderDirectory = resolveShaderDirectory(info.shaderDirectory);
    auto backend = bridge::RawToon::create(makeBackendInfo(renderer, shaderDirectory));
    if (!backend)
    {
        return std::unexpected(backend.error());
    }

    auto impl = std::make_unique<Impl>();
    impl->backend = std::move(*backend);
    impl->shaderDirectory = shaderDirectory;
    return Toon(std::move(impl));
}

void Toon::beginFrame() noexcept
{
    if (impl_ && impl_->backend)
    {
        impl_->backend->beginFrame();
    }
}

void Toon::setLights(std::span<const Light> lights)
{
    if (!impl_ || !impl_->backend)
    {
        return;
    }

    // Fixed stack storage: the render path must not allocate per frame.
    constexpr std::size_t kMaxLights = 64;
    const std::size_t count = std::min(lights.size(), kMaxLights);
    std::array<bridge::RawToonLight, kMaxLights> raw{};
    for (std::size_t i = 0; i < count; ++i)
    {
        raw[i].position[0] = lights[i].positionView.x();
        raw[i].position[1] = lights[i].positionView.y();
        raw[i].position[2] = lights[i].positionView.z();
        raw[i].radius = lights[i].radius;
        for (int c = 0; c < 4; ++c)
        {
            raw[i].color[c] = lights[i].color[c];
        }
    }
    impl_->backend->setLights(raw.data(), static_cast<std::uint32_t>(count));
}

void Toon::record(FrameContext& frameContext, const Context& context, const Params& params)
{
    if (!impl_ || !impl_->backend)
    {
        return;
    }

    bridge::RawToonContext rawContext;
    rawContext.viewProj = toRaw(context.viewProj);
    rawContext.modelView = toRaw(context.modelView);
    rawContext.lightDirectionView = toRaw(context.lightDirectionView);

    const Size2D extent = frameContext.extent();
    const math::Vec2f resolution = context.resolution.x() <= 0.0f || context.resolution.y() <= 0.0f
                                       ? math::Vec2f{static_cast<float>(extent.width),
                                                     static_cast<float>(extent.height)}
                                       : context.resolution;
    rawContext.resolution = toRaw(resolution);
    rawContext.shadowView = RendererInternalAccess::shadowImageView(frameContext);
    rawContext.shadowMatrixAddress = RendererInternalAccess::shadowMatrixAddress(frameContext);
    rawContext.shadowCascadeCount = RendererInternalAccess::shadowCascadeCount(frameContext);
    rawContext.frameIndex = RendererInternalAccess::frameIndex(frameContext);

    impl_->backend->render(RendererInternalAccess::commandBuffer(frameContext), rawContext,
                           toRawParams(params));
}

struct Toon::ToonMesh::Impl
{
    std::unique_ptr<bridge::RawToonMesh> backend;
};

Toon::ToonMesh::ToonMesh(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
Toon::ToonMesh::~ToonMesh() = default;
Toon::ToonMesh::ToonMesh(ToonMesh&&) noexcept = default;
Toon::ToonMesh& Toon::ToonMesh::operator=(ToonMesh&&) noexcept = default;

std::uint32_t Toon::ToonMesh::vertexCount() const noexcept
{
    return impl_ && impl_->backend ? impl_->backend->vertexCount() : 0u;
}

std::expected<Toon::ToonMesh, std::string>
Toon::createMesh(std::span<const MeshVertex> vertices) const
{
    if (!impl_ || !impl_->backend)
    {
        return std::unexpected("Toon::createMesh failed: Toon is moved-from");
    }
    if (vertices.empty())
    {
        return std::unexpected("Toon::createMesh requires at least one vertex");
    }

    std::vector<bridge::RawToonVertex> raw(vertices.size());
    for (std::size_t i = 0; i < vertices.size(); ++i)
    {
        raw[i].position[0] = vertices[i].position.x();
        raw[i].position[1] = vertices[i].position.y();
        raw[i].position[2] = vertices[i].position.z();
        raw[i].normal[0] = vertices[i].normal.x();
        raw[i].normal[1] = vertices[i].normal.y();
        raw[i].normal[2] = vertices[i].normal.z();
        raw[i].outlineNormal[0] = vertices[i].outlineNormal.x();
        raw[i].outlineNormal[1] = vertices[i].outlineNormal.y();
        raw[i].outlineNormal[2] = vertices[i].outlineNormal.z();
    }
    auto backend = impl_->backend->createMesh(raw.data(), static_cast<std::uint32_t>(raw.size()));
    if (!backend) return std::unexpected(backend.error());

    auto impl = std::make_unique<ToonMesh::Impl>();
    impl->backend = std::move(*backend);
    return ToonMesh(std::move(impl));
}

std::expected<Toon::ToonMesh, std::string>
Toon::createMeshFromAsset(const MeshData& mesh) const
{
    static constexpr std::uint8_t kWhite[4] = {255, 255, 255, 255};
    const bool hasTexture = mesh.material.hasBaseColorTexture && !mesh.material.textureRGBA.empty();
    const bool hasEmissive = mesh.material.hasEmissiveTexture && !mesh.material.emissiveTextureRGBA.empty();
    const std::span<const std::uint8_t> baseRgba = hasTexture ? std::span<const std::uint8_t>(mesh.material.textureRGBA) : std::span<const std::uint8_t>(kWhite, 4);
    const std::uint32_t baseW = hasTexture ? mesh.material.textureWidth : 1u;
    const std::uint32_t baseH = hasTexture ? mesh.material.textureHeight : 1u;
    const std::span<const std::uint8_t> emRgba = hasEmissive ? std::span<const std::uint8_t>(mesh.material.emissiveTextureRGBA) : std::span<const std::uint8_t>{};
    const std::uint32_t emW = hasEmissive ? mesh.material.emissiveTextureWidth : 0u;
    const std::uint32_t emH = hasEmissive ? mesh.material.emissiveTextureHeight : 0u;
    return createMeshFromAsset(mesh, baseRgba, baseW, baseH, emRgba, emW, emH);
}

std::expected<Toon::ToonMesh, std::string>
Toon::createMeshFromAsset(const MeshData& mesh, std::span<const std::uint8_t> rgba,
                          std::uint32_t textureWidth, std::uint32_t textureHeight,
                          std::span<const std::uint8_t> emissiveRgba,
                          std::uint32_t emissiveTextureWidth,
                          std::uint32_t emissiveTextureHeight) const
{
    if (!impl_ || !impl_->backend)
        return std::unexpected("Toon::createMeshFromAsset failed: Toon is moved-from");
    if (mesh.vertices.empty()) return std::unexpected("Asset mesh has no vertices");
    if (textureWidth == 0 || textureHeight == 0 ||
        rgba.size() < static_cast<std::size_t>(textureWidth) * textureHeight * 4)
        return std::unexpected("Streamed texture has invalid dimensions or pixel count");

    // Weld by position and average normals to bake smooth outline normals.
    // Copying hard per-face normals would crack the inverted-hull outline at
    // every sharp corner (review finding).
    auto positionKey = [](const math::Vec3f& p) {
        auto key = [](float f) {
            return static_cast<std::int64_t>(std::round(f * 10000.0f));
        };
        return std::make_tuple(key(p.x()), key(p.y()), key(p.z()));
    };
    std::map<std::tuple<std::int64_t, std::int64_t, std::int64_t>, math::Vec3f> accumulated;
    for (const auto& v : mesh.vertices)
    {
        accumulated[positionKey(v.position)] =
            accumulated[positionKey(v.position)] + v.normal;
    }

    std::vector<bridge::RawToonTexturedVertex> raw(mesh.vertices.size());
    for (std::size_t i = 0; i < mesh.vertices.size(); ++i)
    {
        const auto& v = mesh.vertices[i];
        raw[i].position[0] = v.position.x(); raw[i].position[1] = v.position.y(); raw[i].position[2] = v.position.z();
        raw[i].normal[0] = v.normal.x(); raw[i].normal[1] = v.normal.y(); raw[i].normal[2] = v.normal.z();
        const math::Vec3f smooth = math::normalize(accumulated[positionKey(v.position)]);
        raw[i].outlineNormal[0] = smooth.x();
        raw[i].outlineNormal[1] = smooth.y();
        raw[i].outlineNormal[2] = smooth.z();
        raw[i].uv[0] = v.uv.x(); raw[i].uv[1] = v.uv.y();
        for (int c = 0; c < 4; ++c) raw[i].tangent[c] = v.tangent[c];
    }

    const std::uint8_t* emData = nullptr;
    std::uint32_t emW = 0;
    std::uint32_t emH = 0;
    if (emissiveTextureWidth > 0 && emissiveTextureHeight > 0 &&
        emissiveRgba.size() >= static_cast<std::size_t>(emissiveTextureWidth) * emissiveTextureHeight * 4)
    {
        emData = emissiveRgba.data();
        emW = emissiveTextureWidth;
        emH = emissiveTextureHeight;
    }
    auto backend = impl_->backend->createTexturedMesh(
        raw.data(), static_cast<std::uint32_t>(raw.size()), rgba.data(), textureWidth, textureHeight,
        emData, emW, emH);
    if (!backend) return std::unexpected(backend.error());
    auto impl = std::make_unique<ToonMesh::Impl>();
    impl->backend = std::move(*backend);
    return ToonMesh(std::move(impl));
}

void Toon::recordMesh(FrameContext& frameContext, const Context& context,
                      const Params& params, const ToonMesh& mesh)
{
    if (!impl_ || !impl_->backend || !mesh.impl_ || !mesh.impl_->backend) return;

    bridge::RawToonContext rawContext;
    rawContext.viewProj = toRaw(context.viewProj);
    rawContext.modelView = toRaw(context.modelView);
    rawContext.lightDirectionView = toRaw(context.lightDirectionView);
    const Size2D extent = frameContext.extent();
    const math::Vec2f resolution = context.resolution.x() <= 0.0f || context.resolution.y() <= 0.0f
                                       ? math::Vec2f{static_cast<float>(extent.width),
                                                     static_cast<float>(extent.height)}
                                       : context.resolution;
    rawContext.resolution = toRaw(resolution);
    rawContext.shadowView = RendererInternalAccess::shadowImageView(frameContext);
    rawContext.shadowMatrixAddress = RendererInternalAccess::shadowMatrixAddress(frameContext);
    rawContext.shadowCascadeCount = RendererInternalAccess::shadowCascadeCount(frameContext);
    rawContext.frameIndex = RendererInternalAccess::frameIndex(frameContext);

    impl_->backend->renderMesh(RendererInternalAccess::commandBuffer(frameContext),
                               rawContext, toRawParams(params), *mesh.impl_->backend);
}

void Toon::recordShadow(FrameContext& frameContext, const Params& params,
                        const ToonMesh& mesh, const math::Mat4f& modelMatrix)
{
    if (!impl_ || !impl_->backend || !mesh.impl_ || !mesh.impl_->backend)
    {
        return;
    }
    impl_->backend->renderShadow(RendererInternalAccess::commandBuffer(frameContext),
                                 toRaw(frameContext.shadowViewProj()), toRaw(modelMatrix),
                                 toRawParams(params), *mesh.impl_->backend);
}

std::expected<Renderer::FrameResult, std::string> Toon::render(Renderer& renderer, const Context& context, const Params& params)
{
    if (!impl_ || !impl_->backend)
    {
        return std::unexpected("Toon is moved-from");
    }

    return renderer.renderFrame(
        Renderer::ClearColor{}, [this, &context, &params](FrameContext& frameContext) {
            record(frameContext, context, params);
        });
}

std::expected<void, std::string> Toon::recreate(Renderer& renderer)
{
    if (!impl_)
    {
        return std::unexpected("Toon is moved-from");
    }
    if (!RendererInternalAccess::isValid(renderer))
    {
        return std::unexpected("Toon::recreate failed: Renderer is invalid or moved-from");
    }

    renderer.waitIdle();
    auto backend = bridge::RawToon::create(makeBackendInfo(renderer, impl_->shaderDirectory));
    if (!backend)
    {
        return std::unexpected(backend.error());
    }
    impl_->backend = std::move(*backend);
    return {};
}

} // namespace starforge

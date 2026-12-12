#include "sun_shadow.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace starforge::spatial
{
namespace
{

// Vulkan orthographic projection with reverse-Z: view z = -near -> 1,
// view z = -far -> 0. Matches the engine's clear-to-0 / compare-GREATER
// depth convention.
[[nodiscard]] math::Mat4f orthoReverseZ(float left, float right, float bottom, float top,
                                       float nearDistance, float farDistance) noexcept
{
    math::Mat4f matrix(1.0f);
    const float width = right - left;
    const float height = top - bottom;
    const float depth = farDistance - nearDistance;
    matrix[0] = math::Vec4f{2.0f / width, 0.0f, 0.0f, 0.0f};
    matrix[1] = math::Vec4f{0.0f, 2.0f / height, 0.0f, 0.0f};
    matrix[2] = math::Vec4f{0.0f, 0.0f, 1.0f / depth, 0.0f};
    matrix[3] = math::Vec4f{-(right + left) / width, -(top + bottom) / height,
                                    farDistance / depth, 1.0f};
    return matrix;
}

[[nodiscard]] math::Vec3f transformPoint(const math::Mat4f& matrix,
                                        const math::Vec3f& point) noexcept
{
    const math::Vec4f transformed = matrix * math::Vec4f{point, 1.0f};
    return math::Vec3f{transformed.x, transformed.y, transformed.z};
}

} // namespace

SunShadowCascades computeSunShadowCascades(const SunShadowConfig& config,
                                           const math::Mat4f& cameraView, float fovYRadians,
                                           float aspect, const math::Vec3f& sunDirection) noexcept
{
    SunShadowCascades result;
    const float sunLength = glm::length(sunDirection);
    if (config.resolution == 0 || config.shadowDistance <= config.nearPlane ||
        fovYRadians <= 0.0f || aspect <= 0.0f || sunLength < 1e-6f)
    {
        return result;
    }

    const std::uint32_t count = std::clamp(config.cascadeCount, 1u, kMaxSunShadowCascades);
    const math::Vec3f sunDir = sunDirection / sunLength;
    const math::Mat4f inverseView = glm::inverse(cameraView);
    const float tanHalfY = std::tan(fovYRadians * 0.5f);
    const float tanHalfX = tanHalfY * aspect;

    // Practical split scheme: blend linear and logarithmic splits.
    std::array<float, kMaxSunShadowCascades + 1> splits{};
    splits[0] = config.nearPlane;
    for (std::uint32_t i = 1; i <= count; ++i)
    {
        const float t = static_cast<float>(i) / static_cast<float>(count);
        const float logarithmic =
            config.nearPlane * std::pow(config.shadowDistance / config.nearPlane, t);
        const float linear = config.nearPlane + (config.shadowDistance - config.nearPlane) * t;
        splits[i] = config.splitLambda * logarithmic + (1.0f - config.splitLambda) * linear;
    }

    // Light basis fixed for the whole frame, so the texel grid is world-stable.
    // A sun near the up axis needs a different reference up to stay valid.
    const math::Vec3f up = std::abs(sunDir.y) > 0.99f ? math::Vec3f{1.0f, 0.0f, 0.0f}
                                                       : math::Vec3f{0.0f, 1.0f, 0.0f};
    const math::Mat4f lightRotation =
        glm::lookAt(math::Vec3f{0.0f, 0.0f, 0.0f}, sunDir, up);

    for (std::uint32_t cascade = 0; cascade < count; ++cascade)
    {
        const float sliceNear = splits[cascade];
        const float sliceFar = splits[cascade + 1];

        // Eight corners of the frustum slice in world space.
        std::array<math::Vec3f, 8> corners{};
        std::size_t cornerIndex = 0;
        for (const float distance : {sliceNear, sliceFar})
        {
            for (const float sy : {-1.0f, 1.0f})
            {
                for (const float sx : {-1.0f, 1.0f})
                {
                    corners[cornerIndex++] = transformPoint(
                        inverseView,
                        math::Vec3f{sx * distance * tanHalfX, sy * distance * tanHalfY, -distance});
                }
            }
        }

        // Bounding sphere: rotation-stable extent, so the texel size depends
        // only on the slice distance.
        math::Vec3f centre{0.0f, 0.0f, 0.0f};
        for (const auto& corner : corners)
        {
            centre = centre + corner;
        }
        centre = centre / 8.0f;
        float radius = 1e-3f;
        for (const auto& corner : corners)
        {
            radius = std::max(radius, glm::length(corner - centre));
        }
        const float texelWorldSize = (2.0f * radius) / static_cast<float>(config.resolution);

        // Snap the sphere centre to the light-space texel grid: camera motion
        // then shifts shadows by whole texels only, never by fractions.
        math::Vec3f centreLight = transformPoint(lightRotation, centre);
        centreLight = math::Vec3f{
            std::round(centreLight.x / texelWorldSize) * texelWorldSize,
            std::round(centreLight.y / texelWorldSize) * texelWorldSize,
            centreLight.z};
        const math::Vec3f snappedCentre =
            transformPoint(glm::inverse(lightRotation), centreLight);

        // The light eye sits on the SUN side of the slice, looking back along
        // -sunDir: shadow depth must grow toward the sun, or casters and
        // receivers swap order and nothing is ever shadowed.
        const float depthMargin = radius * 0.1f + 1.0f;
        const math::Vec3f lightEye = snappedCentre + sunDir * (radius + depthMargin);
        const math::Mat4f lightView = glm::lookAt(lightEye, snappedCentre, up);

        float zMin = std::numeric_limits<float>::max();
        float zMax = -std::numeric_limits<float>::max();
        for (const auto& corner : corners)
        {
            const float z = transformPoint(lightView, corner).z;
            zMin = std::min(zMin, z);
            zMax = std::max(zMax, z);
        }
        const float nearDistance = std::max(-zMax - depthMargin, 0.01f);
        const float farDistance = -zMin + depthMargin;
        if (farDistance <= nearDistance)
        {
            return result; // degenerate: report no shadows rather than a bad matrix
        }

        const math::Mat4f lightProj =
            orthoReverseZ(-radius, radius, -radius, radius, nearDistance, farDistance);
        result.cascades[cascade].lightViewProj = lightProj * lightView;
        result.cascades[cascade].splitNear = sliceNear;
        result.cascades[cascade].splitFar = sliceFar;
        result.cascades[cascade].texelWorldSize = texelWorldSize;
    }

    result.count = count;
    return result;
}

} // namespace starforge::spatial

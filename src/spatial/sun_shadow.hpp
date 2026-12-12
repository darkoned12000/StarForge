#pragma once

// Cascaded sun-shadow fitting (ADR-0015). Pure CPU math: given a camera and a
// sun direction it produces per-cascade light view-projection matrices with
// texel-snapped, rotation-stable bounds. No Vulkan types, so it is testable
// headlessly and usable by the renderer and the game layer alike.

#include "math/math.hpp"

#include <array>
#include <cstdint>

namespace starforge::spatial
{

inline constexpr std::uint32_t kMaxSunShadowCascades = 4;

struct SunShadowConfig
{
    std::uint32_t cascadeCount = 3;
    std::uint32_t resolution = 2048; // per cascade, square
    float shadowDistance = 600.0f;  // metres covered by the last cascade
    float splitLambda = 0.65f;      // 0 = linear splits, 1 = logarithmic
    float nearPlane = 0.1f;         // camera near plane
};

struct SunShadowCascade
{
    // Orthographic light view-projection with the engine's reverse-Z
    // convention (near -> 1, far -> 0; clear to 0, compare GREATER).
    math::Mat4f lightViewProj{1.0f};
    float splitNear = 0.0f;      // camera distance where this cascade starts
    float splitFar = 0.0f;       // ...and where it ends
    float texelWorldSize = 0.0f; // world metres per shadow texel
};

struct SunShadowCascades
{
    std::array<SunShadowCascade, kMaxSunShadowCascades> cascades{};
    std::uint32_t count = 0; // 0 means "no shadows": invalid input
};

// Fits `config.cascadeCount` cascades around the camera frustum slice pairs.
// `cameraView` is a world -> view matrix (camera-relative world space is
// expected, but any world works: the result is relative to it). `sunDirection`
// points TOWARD the sun and need not be normalized. Returns count == 0 for
// invalid configurations (zero resolution, empty frustum, zero sun vector).
[[nodiscard]] SunShadowCascades computeSunShadowCascades(const SunShadowConfig& config,
                                                         const math::Mat4f& cameraView,
                                                         float fovYRadians, float aspect,
                                                         const math::Vec3f& sunDirection) noexcept;

} // namespace starforge::spatial

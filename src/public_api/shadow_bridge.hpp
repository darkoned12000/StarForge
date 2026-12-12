#pragma once

#include "bridge_types.hpp"

#include <cstdint>

// Plain-data bridge between the public Renderer and the internal cascade
// fitting math (starforge_spatial). The facade TU never includes the
// GLM-based internal math header.
namespace starforge::public_api_bridge
{

struct RawSunShadowConfig
{
    std::uint32_t cascadeCount = 3;
    std::uint32_t resolution = 2048;
    float shadowDistance = 600.0f;
    float splitLambda = 0.65f;
    float nearPlane = 0.1f;
};

struct RawSunShadowCascades
{
    RawMat4f lightViewProj[4] = {};
    float splitNear[4] = {};
    float splitFar[4] = {};
    float texelWorldSize[4] = {};
    std::uint32_t count = 0;
};

// Fits cascaded sun shadows (ADR-0015) around `cameraView`. `sunDirection`
// points toward the sun. Returns count == 0 when the configuration is invalid.
[[nodiscard]] RawSunShadowCascades computeSunShadowCascades(
    const RawSunShadowConfig& config, const RawMat4f& cameraView, float fovYRadians,
    float aspect, const RawVec3f& sunDirection) noexcept;

} // namespace starforge::public_api_bridge

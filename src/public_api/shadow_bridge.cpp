#include "shadow_bridge.hpp"

#include "spatial/sun_shadow.hpp"

#include <cstddef>

namespace starforge::public_api_bridge
{

RawSunShadowCascades computeSunShadowCascades(const RawSunShadowConfig& config,
                                              const RawMat4f& cameraView, float fovYRadians,
                                              float aspect, const RawVec3f& sunDirection) noexcept
{
    ::starforge::math::Mat4f view;
    for (std::size_t column = 0; column < 4; ++column)
    {
        for (std::size_t row = 0; row < 4; ++row)
        {
            view[static_cast<int>(column)][static_cast<int>(row)] = cameraView.columns[column][row];
        }
    }

    ::starforge::spatial::SunShadowConfig internalConfig;
    internalConfig.cascadeCount = config.cascadeCount;
    internalConfig.resolution = config.resolution;
    internalConfig.shadowDistance = config.shadowDistance;
    internalConfig.splitLambda = config.splitLambda;
    internalConfig.nearPlane = config.nearPlane;

    const auto cascades = ::starforge::spatial::computeSunShadowCascades(
        internalConfig, view, fovYRadians, aspect,
        ::starforge::math::Vec3f{sunDirection.x, sunDirection.y, sunDirection.z});

    RawSunShadowCascades result;
    result.count = cascades.count;
    for (std::uint32_t i = 0; i < cascades.count; ++i)
    {
        const auto& cascade = cascades.cascades[i];
        for (std::size_t column = 0; column < 4; ++column)
        {
            for (std::size_t row = 0; row < 4; ++row)
            {
                result.lightViewProj[i].columns[column][row] =
                    cascade.lightViewProj[static_cast<int>(column)][static_cast<int>(row)];
            }
        }
        result.splitNear[i] = cascade.splitNear;
        result.splitFar[i] = cascade.splitFar;
        result.texelWorldSize[i] = cascade.texelWorldSize;
    }
    return result;
}

} // namespace starforge::public_api_bridge

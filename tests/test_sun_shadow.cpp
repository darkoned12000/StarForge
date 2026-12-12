// T1: cascaded sun-shadow fitting invariants (ADR-0015).
#include <doctest/doctest.h>

#include "math/math.hpp"
#include "spatial/sun_shadow.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace math = starforge::math;
using namespace starforge::spatial;

namespace
{

constexpr float kPi = 3.14159265358979323846f;
constexpr float kFovY = kPi / 3.0f;
constexpr float kAspect = 16.0f / 9.0f;

[[nodiscard]] math::Mat4f cameraView(const math::Vec3f& eye = {0.0f, 2.0f, 8.0f})
{
    return glm::lookAt(eye, eye + math::Vec3f{0.0f, -2.0f, -8.0f}, math::Vec3f{0.0f, 1.0f, 0.0f});
}

[[nodiscard]] math::Mat4f lightRotation(const math::Vec3f& sunDirection)
{
    const math::Vec3f sun = glm::normalize(sunDirection);
    const math::Vec3f up = std::abs(sun.y) > 0.99f ? math::Vec3f{1.0f, 0.0f, 0.0f}
                                                    : math::Vec3f{0.0f, 1.0f, 0.0f};
    return glm::lookAt(math::Vec3f{0.0f, 0.0f, 0.0f}, sun, up);
}

// The eight corners of a frustum slice, in world space.
[[nodiscard]] std::array<math::Vec3f, 8> sliceCorners(const math::Mat4f& view, float nearDistance,
                                                     float farDistance)
{
    const math::Mat4f inverseView = glm::inverse(view);
    const float tanHalfY = std::tan(kFovY * 0.5f);
    const float tanHalfX = tanHalfY * kAspect;
    std::array<math::Vec3f, 8> corners{};
    std::size_t i = 0;
    for (const float d : {nearDistance, farDistance})
    {
        for (const float sy : {-1.0f, 1.0f})
        {
            for (const float sx : {-1.0f, 1.0f})
            {
                const math::Vec4f p =
                    inverseView * math::Vec4f{sx * d * tanHalfX, sy * d * tanHalfY, -d, 1.0f};
                corners[i++] = math::Vec3f{p.x, p.y, p.z};
            }
        }
    }
    return corners;
}

void checkSliceContained(const SunShadowCascades& cascades, const math::Mat4f& view)
{
    for (std::uint32_t c = 0; c < cascades.count; ++c)
    {
        const auto& cascade = cascades.cascades[c];
        const auto corners = sliceCorners(view, cascade.splitNear, cascade.splitFar);
        for (const auto& corner : corners)
        {
            const math::Vec4f p = cascade.lightViewProj * math::Vec4f{corner, 1.0f};
            CHECK(std::abs(p.x) <= 1.001f);
            CHECK(std::abs(p.y) <= 1.001f);
            CHECK(p.z >= -0.001f);
            CHECK(p.z <= 1.001f);
        }
    }
}

} // namespace

TEST_CASE("Sun shadows: splits are monotonic and span the shadow distance")
{
    SunShadowConfig config;
    config.cascadeCount = 3;
    config.shadowDistance = 500.0f;
    const auto cascades = computeSunShadowCascades(config, cameraView(), kFovY, kAspect,
                                                   math::Vec3f{0.3f, 0.7f, 0.2f});
    REQUIRE(cascades.count == 3);
    CHECK(cascades.cascades[0].splitNear == doctest::Approx(config.nearPlane));
    CHECK(cascades.cascades[2].splitFar == doctest::Approx(config.shadowDistance));
    for (std::uint32_t i = 0; i < cascades.count; ++i)
    {
        CHECK(cascades.cascades[i].splitFar > cascades.cascades[i].splitNear);
        if (i > 0)
        {
            CHECK(cascades.cascades[i].splitNear ==
                  doctest::Approx(cascades.cascades[i - 1].splitFar));
            // Farther cascades cover more area, so their texels are larger.
            CHECK(cascades.cascades[i].texelWorldSize >= cascades.cascades[i - 1].texelWorldSize);
        }
    }
}

TEST_CASE("Sun shadows: every frustum slice corner lands inside its cascade")
{
    SunShadowConfig config;
    config.cascadeCount = 3;
    config.shadowDistance = 600.0f;
    const math::Mat4f view = cameraView();
    const auto cascades = computeSunShadowCascades(config, view, kFovY, kAspect,
                                                   math::Vec3f{0.3f, 0.7f, 0.2f});
    REQUIRE(cascades.count == 3);
    checkSliceContained(cascades, view);
}

TEST_CASE("Sun shadows: reverse-Z depth grows toward the sun")
{
    // A caster closer to the sun must store a LARGER depth than a receiver
    // behind it. Getting this backwards silently disables every shadow.
    SunShadowConfig config;
    config.cascadeCount = 1;
    const math::Vec3f sun = glm::normalize(math::Vec3f{0.15f, 0.15f, 1.0f});
    const auto cascades = computeSunShadowCascades(config, cameraView(), kFovY, kAspect, sun);
    REQUIRE(cascades.count == 1);

    const auto depthOf = [&](const math::Vec3f& world) {
        const math::Vec4f clip = cascades.cascades[0].lightViewProj * math::Vec4f{world, 1.0f};
        return clip.z / clip.w;
    };
    const math::Vec3f caster{0.0f, 0.0f, 0.0f};
    const math::Vec3f receiver = caster - sun * 20.0f;
    CHECK(depthOf(caster) > depthOf(receiver));
}

TEST_CASE("Sun shadows: a sun near the up axis still produces valid cascades")
{
    SunShadowConfig config;
    const math::Mat4f view = cameraView();
    const auto cascades = computeSunShadowCascades(config, view, kFovY, kAspect,
                                                   math::Vec3f{0.0f, 1.0f, 0.0f});
    REQUIRE(cascades.count == 3);
    checkSliceContained(cascades, view);
}

TEST_CASE("Sun shadows: moving the camera one texel leaves the matrices unchanged")
{
    SunShadowConfig config;
    config.cascadeCount = 3;
    const math::Vec3f sun{0.3f, 0.7f, 0.2f};
    const math::Vec3f eye{0.0f, 2.0f, 8.0f};
    const auto before = computeSunShadowCascades(config, cameraView(eye), kFovY, kAspect, sun);
    REQUIRE(before.count == 3);

    // Light-space X in world space is the first row of the light view.
    const math::Mat4f rotation = lightRotation(sun);
    const math::Vec3f lightX{rotation[0][0], rotation[1][0], rotation[2][0]};
    const math::Vec3f delta = lightX * before.cascades[0].texelWorldSize;
    const auto after = computeSunShadowCascades(config, cameraView(eye + delta), kFovY, kAspect, sun);
    REQUIRE(after.count == 3);

    for (std::uint32_t c = 0; c < before.count; ++c)
    {
        for (std::size_t column = 0; column < 4; ++column)
        {
            for (std::size_t row = 0; row < 4; ++row)
            {
                CHECK(before.cascades[c].lightViewProj[column][row] ==
                      doctest::Approx(after.cascades[c].lightViewProj[column][row])
                          .epsilon(1e-3));
            }
        }
    }
}

TEST_CASE("Sun shadows: cascade count is clamped and invalid configs are rejected")
{
    const math::Mat4f view = cameraView();
    const math::Vec3f sun{0.3f, 0.7f, 0.2f};

    SunShadowConfig config;
    config.cascadeCount = 9;
    CHECK(computeSunShadowCascades(config, view, kFovY, kAspect, sun).count ==
          kMaxSunShadowCascades);
    config.cascadeCount = 0;
    CHECK(computeSunShadowCascades(config, view, kFovY, kAspect, sun).count == 1);

    config = SunShadowConfig{};
    config.resolution = 0;
    CHECK(computeSunShadowCascades(config, view, kFovY, kAspect, sun).count == 0);
    config = SunShadowConfig{};
    config.shadowDistance = config.nearPlane;
    CHECK(computeSunShadowCascades(config, view, kFovY, kAspect, sun).count == 0);
    config = SunShadowConfig{};
    CHECK(computeSunShadowCascades(config, view, 0.0f, kAspect, sun).count == 0);
    CHECK(computeSunShadowCascades(config, view, kFovY, 0.0f, sun).count == 0);
    CHECK(computeSunShadowCascades(config, view, kFovY, kAspect, math::Vec3f{0.0f, 0.0f, 0.0f}).count ==
          0);
}

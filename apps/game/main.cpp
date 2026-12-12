// First Flight (M15.0.1 + M15.0.2): playable demo.
// Game shell: fixed-step simulation decoupled from rendering.
// Player ship: Freelancer controls on an ECS ship, chase camera,
// toon ship + starfield via the public API.
//
// Human-readable by design: one clear loop, small helpers, all world
// positions via starforge::WorldPosition / camera-relative math.
// This TU uses the public API only; ECS access goes through the raw
// game bridge (no TU includes both public and internal math).

#include "starforge/application.hpp"
#include "starforge/asset.hpp"
#include "starforge/asteroid_field.hpp"
#include "starforge/audio.hpp"
#include "starforge/combat_fx.hpp"
#include "starforge/hud.hpp"
#include "starforge/math.hpp"
#include "starforge/nebula.hpp"
#include "starforge/planet.hpp"
#include "starforge/renderer.hpp"
#include "starforge/starfield.hpp"
#include "starforge/sun.hpp"
#include "starforge/toon.hpp"
#include "starforge/ui.hpp"
#include "starforge/world.hpp"

#include "combat_fx_state.hpp"
#include "game_bridge.hpp"
#include "game_simulation.hpp"
#include "ship_controller.hpp"
#include "targeting.hpp"
#include "gameplay/ui_shapes.hpp"
#include "ui_comms.hpp"
#include "ui_radar.hpp"
#include "ui_map.hpp"
#include "ui_menu.hpp"
#include "ui_station.hpp"
#include "ui_state.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#ifndef STARFORGE_ASSET_DIR
#define STARFORGE_ASSET_DIR "assets/models"
#endif

namespace
{

constexpr float kPi = 3.141592653589793f;
constexpr float kSimStep = 1.0f / 60.0f; // fixed 60 Hz simulation

// Celestial sun (M15.0.7). One source of truth for the HUD and the
// renderer — the old demo had duplicated literals whose comments said
// ~80 km while the actual position was 469 km away.
//
// Scale: the sun used to sit 30 km away with a 4 km photosphere, which
// filled ~15 degrees of the sky and read as a nearby wall of light rather
// than a star. It now sits 150 km away with a 1.3 km photosphere, so it
// subtends about one degree - the same apparent size as the real sun seen
// from Earth - and the surrounding debris field finally reads as small
// next to something very large and very far away.
//
// The direction is unchanged in spirit (the sun sits off the ship's port
// bow, well away from the planet) but it is now aimed so the star is
// actually inside the opening view: about 17 degrees to the left of the
// nose and 15 degrees up, which lands just under the HUD panel. The debris
// field therefore has a small, very bright, very distant light source in
// frame, which is what sells the scale of the rocks around the ship.
constexpr starforge::game::RawVec3d kSunWorld{1004644.0, 38823.0, -138549.0};
// M17: station is anchored in world space, so flying changes your range to it
// instead of dragging it along in front of the ship.
// Ship spawns at kSpawnX (1047000 m); the outpost sits just ahead of it.
constexpr starforge::game::RawVec3d kStationWorld{1047040.0, 20.0, -450.0};
constexpr double kSunRadius = 1300.0;
constexpr double kSunCoronaMultiplier = 4.0;

void logInfo(const char* message)
{
    std::printf("[STARFORGE] %s\n", message);
    std::fflush(stdout);
}

void logError(const char* message)
{
    std::fprintf(stderr, "[STARFORGE] %s\n", message);
}

// Rotation matrix (column-major) from a unit quaternion (xyzw).
starforge::math::Mat4f matFromQuat(starforge::math::Vec4f q)
{
    const float x = q.x(), y = q.y(), z = q.z(), w = q.w();
    starforge::math::Mat4f m(1.0f);
    m.columns[0] = {1.0f - 2.0f * (y * y + z * z), 2.0f * (x * y + w * z), 2.0f * (x * z - w * y), 0.0f};
    m.columns[1] = {2.0f * (x * y - w * z), 1.0f - 2.0f * (x * x + z * z), 2.0f * (y * z + w * x), 0.0f};
    m.columns[2] = {2.0f * (x * z + w * y), 2.0f * (y * z - w * x), 1.0f - 2.0f * (x * x + y * y), 0.0f};
    m.columns[3] = {0.0f, 0.0f, 0.0f, 1.0f};
    return m;
}

// World-space forward direction (-Z in ship space) from the same quaternion.
starforge::math::Vec3d forwardFromQuat(starforge::math::Vec4f q)
{
    const starforge::math::Mat4f m = matFromQuat(q);
    return starforge::math::Vec3d{-m.columns[2][0], -m.columns[2][1], -m.columns[2][2]};
}

// World-space up direction (+Y in ship space) from the same quaternion.
starforge::math::Vec3d upFromQuat(starforge::math::Vec4f q)
{
    const starforge::math::Mat4f m = matFromQuat(q);
    return starforge::math::Vec3d{m.columns[1][0], m.columns[1][1], m.columns[1][2]};
}

[[nodiscard]] starforge::math::Vec3f toVec3f(starforge::math::Vec3d v)
{
    return starforge::math::Vec3f{static_cast<float>(v.x()), static_cast<float>(v.y()),
                                   static_cast<float>(v.z())};
}

// Compact low-poly fighter used for sector NPCs (nose = -Z). Built once into
// a renderer-owned Toon mesh; hostile/neutral colour is a per-draw param.
[[nodiscard]] std::expected<starforge::Toon::ToonMesh, std::string>
makeNpcFighterMesh(starforge::Toon& toon)
{
    using starforge::math::Vec3f;
    std::vector<starforge::Toon::MeshVertex> vertices;
    auto triangle = [&](Vec3f a, Vec3f b, Vec3f c) {
        const Vec3f ab{b.x() - a.x(), b.y() - a.y(), b.z() - a.z()};
        const Vec3f ac{c.x() - a.x(), c.y() - a.y(), c.z() - a.z()};
        Vec3f n{ab.y() * ac.z() - ab.z() * ac.y(),
                ab.z() * ac.x() - ab.x() * ac.z(),
                ab.x() * ac.y() - ab.y() * ac.x()};
        n = starforge::math::normalize(n);
        for (const auto& p : {a, b, c})
            vertices.push_back({p, n, n});
    };

    const Vec3f nose{0.0f, 0.0f, -1.5f}, tail{0.0f, 0.0f, 0.95f};
    const Vec3f top{0.0f, 0.34f, 0.15f}, bottom{0.0f, -0.24f, 0.15f};
    const Vec3f left{-0.52f, 0.0f, 0.25f}, right{0.52f, 0.0f, 0.25f};
    const Vec3f tipL{-1.55f, -0.04f, 0.70f}, tipR{1.55f, -0.04f, 0.70f};
    // Tapered fuselage.
    triangle(nose, top, left);
    triangle(nose, right, top);
    triangle(nose, left, bottom);
    triangle(nose, bottom, right);
    triangle(tail, left, top);
    triangle(tail, top, right);
    triangle(tail, bottom, left);
    triangle(tail, right, bottom);
    // Swept delta wings with a slight dihedral.
    triangle(left, tipL, tail);
    triangle(right, tail, tipR);
    triangle(left, tail, tipL);
    triangle(right, tipR, tail);
    return toon.createMesh(vertices);
}

// Low-poly sphere used as the shield-hit bubble (the built-in cube read as a
// solid blue block). Rendered through the additive glow pass.
[[nodiscard]] std::expected<starforge::Toon::ToonMesh, std::string>
makeShieldMesh(starforge::Toon& toon)
{
    using starforge::math::Vec3f;
    std::vector<starforge::Toon::MeshVertex> vertices;
    constexpr int kRings = 8, kSegments = 16;
    auto point = [](int ring, int segment) {
        const float phi = static_cast<float>(ring) / kRings * 3.14159265f;
        const float theta = static_cast<float>(segment) / kSegments * 6.2831853f;
        const Vec3f n{std::sin(phi) * std::cos(theta), std::cos(phi),
                      std::sin(phi) * std::sin(theta)};
        return std::pair{n, n};
    };
    auto push = [&](int ring, int segment) {
        const auto [n, o] = point(ring, segment);
        vertices.push_back({n, n, o});
    };
    for (int r = 0; r < kRings; ++r)
        for (int s = 0; s < kSegments; ++s)
        {
            push(r, s);
            push(r + 1, s);
            push(r + 1, s + 1);
            push(r, s);
            push(r + 1, s + 1);
            push(r, s + 1);
        }
    return toon.createMesh(vertices);
}

// M17: authored glTF model with per-part LODs, streamed mips and toon
// material mapping. Everything here uses the public API only.
struct AuthoredPart
{
    std::vector<starforge::Toon::ToonMesh> lods;
    starforge::ToonMaterialDesc material;
    starforge::StreamingTexture texture;
    std::size_t activeMip = 0;
};

struct AuthoredModel
{
    std::string path;
    std::unique_ptr<starforge::Asset> asset;
    std::vector<AuthoredPart> parts;
    starforge::AssetLodSelector selector{std::vector<float>{}};
    std::size_t activeLod = 0;
    bool loaded = false;
};

[[nodiscard]] starforge::Toon::Params
makeToonParams(const starforge::ToonMaterialDesc& desc, starforge::MaterialVariant variant)
{
    const auto mapped = starforge::applyAssetMaterialVariant(desc, variant);
    starforge::Toon::Params params;
    params.baseColor = mapped.baseColor;
    params.shadowColor = mapped.shadowColor;
    params.midColor = mapped.midColor;
    params.bandCount = mapped.bandCount;
    params.rimStrength = mapped.rimStrength;
    params.outlineWidth = mapped.outlineWidth;
    params.capabilities = mapped.capabilities;
    params.emissiveColor = mapped.emissiveColor;
    params.fresnelColor = mapped.fresnelColor;
    params.materialParams = {mapped.fresnelPower, 0.0f, 0.0f, 0.0f};
    return params;
}

// Loads an authored GLB and builds GPU meshes for it. The `screenPixels`
// hint picks the streamed mip used for the base-colour texture.
[[nodiscard]] bool loadAuthoredModel(starforge::Toon& toon, const std::string& path,
                                      float screenPixels, AuthoredModel& out, std::string& error)
{
    // Build into a temporary and swap only on full success. The previous
    // model stays usable if a reload fails halfway through, so a transient
    // file error cannot blank the ship or station.
    AuthoredModel tmp;
    auto asset = starforge::Asset::loadFromFile(path);
    if (!asset) { error = asset.error(); return false; }
    tmp.path = path;
    tmp.asset = std::make_unique<starforge::Asset>(std::move(*asset));
    tmp.selector = starforge::AssetLodSelector(
        std::vector<float>{250.0f, 1000.0f, 1.0e9f});
    tmp.activeLod = 0;

    for (const auto& mesh : tmp.asset->meshes())
    {
        auto levels = starforge::generateAssetLods(mesh, std::vector<float>{0.5f, 0.25f});
        if (!levels) { error = levels.error(); return false; }

        AuthoredPart part;
        part.material = starforge::mapAssetMaterial(mesh.material);
        // Every authored mesh is uploaded as 80-byte textured vertices
        // (createMeshFromAsset supplies a 1x1 white fallback for materials
        // without a base-colour map). Keep the Textured capability bit set so
        // toon.slang uses the matching stride - otherwise texture-free parts
        // such as the navigation lamps read garbage vertices and vanish.
        part.material.capabilities |= 32u;
        if (mesh.material.hasBaseColorTexture && !mesh.material.textureRGBA.empty())
        {
            auto texture = starforge::StreamingTexture::fromRGBA(
                mesh.material.textureWidth, mesh.material.textureHeight,
                mesh.material.textureRGBA);
            if (texture)
            {
                part.activeMip = texture->selectMip(static_cast<std::uint32_t>(screenPixels));
                (void)texture->request(part.activeMip);
                part.texture = std::move(*texture);
            }
        }
        // Flat emissive parts (nav lights / beacons) have no albedo texture;
        // feed the mip overload a 1x1 white pixel so it still uploads.
        static constexpr std::uint8_t kWhitePixel[4] = {255, 255, 255, 255};
        for (const auto& level : *levels)
        {
            const auto pixels = part.texture.mipCount() > 0
                ? part.texture.data(part.activeMip)
                : std::span<const std::uint8_t>(kWhitePixel, 4u);
            const auto width = part.texture.mipCount() > 0
                ? part.texture.width(part.activeMip) : 1u;
            const auto height = part.texture.mipCount() > 0
                ? part.texture.height(part.activeMip) : 1u;
            auto gpu = toon.createMeshFromAsset(level, pixels, width, height);
            if (!gpu) { error = gpu.error(); return false; }
            part.lods.push_back(std::move(*gpu));
        }
        tmp.parts.push_back(std::move(part));
    }
    tmp.loaded = !tmp.parts.empty();
    out = std::move(tmp);
    return out.loaded;
}

// Build the input edges for this frame from the public API.
struct InputTracker
{
    bool prevW = false;
    bool prevS = false;
    bool prevA = false;
    bool prevSpace = false;
    bool prevPause = false;
    bool prevUp = false;
    bool prevDown = false;
    bool prevLeft = false;
    bool prevRight = false;
    bool prevTab = false;
    bool prevReturn = false;
    bool prevBackspace = false;
    bool prevZoomIn = false;
    bool prevZoomOut = false;
    bool prevMap = false;
    bool prevLock = false;
    bool prevNearest = false;
    bool prevEscape = false;
    bool prevPageUp = false;
    bool prevPageDown = false;
};

[[nodiscard]] starforge::game::InputEdge readInput(starforge::Application& app, InputTracker& tracker)
{
    starforge::game::InputEdge edge;
    const bool w = app.isKeyDown(starforge::Key::W);
    const bool s = app.isKeyDown(starforge::Key::S);
    const bool space = app.isKeyDown(starforge::Key::Space);
    const bool pause = app.isKeyDown(starforge::Key::P) || app.isKeyDown(starforge::Key::Escape);

    edge.wPressed = w && !tracker.prevW;
    edge.sPressed = s && !tracker.prevS;
    edge.spacePressed = space && !tracker.prevSpace;
    edge.pausePressed = pause && !tracker.prevPause;
    edge.aDown = app.isKeyDown(starforge::Key::A);
    edge.dDown = app.isKeyDown(starforge::Key::D);
    edge.arrowUpDown = app.isKeyDown(starforge::Key::Up);
    edge.arrowDownDown = app.isKeyDown(starforge::Key::Down);
    edge.arrowLeftDown = app.isKeyDown(starforge::Key::Left);
    edge.arrowRightDown = app.isKeyDown(starforge::Key::Right);

    tracker.prevW = w;
    tracker.prevS = s;
    tracker.prevA = app.isKeyDown(starforge::Key::A);
    tracker.prevSpace = space;
    tracker.prevPause = pause;
    tracker.prevUp = edge.arrowUpDown;
    tracker.prevDown = edge.arrowDownDown;
    tracker.prevLeft = edge.arrowLeftDown;
    tracker.prevRight = edge.arrowRightDown;

    const auto motion = app.takeMouseMotion();
    edge.mouseDx = motion.dx;
    edge.mouseDy = motion.dy;
    edge.mouseScrollY = motion.scrollY;
    edge.mouseLeftDown = app.isMouseButtonDown(starforge::MouseButton::Left);
    edge.mouseRightDown = app.isMouseButtonDown(starforge::MouseButton::Right);
    edge.boostDown = app.isKeyDown(starforge::Key::LeftShift);
    const bool tab = app.isKeyDown(starforge::Key::Tab);
    edge.tabPressed = tab && !tracker.prevTab;
    tracker.prevTab = tab;
    return edge;
}

// UI-mode trading keys (the public Key enum has no digits; arrows + W/S/A
// are reused only while in UI mode). Each is an edge, not a held level.
struct UiTracker
{
    bool up = false, down = false, left = false, right = false;
    bool w = false, s = false, a = false;
};

// Sample held UI keys every frame, even when no panel is open, so opening
// a panel with a key held does not synthesize a click on the first frame.
void syncUiTracker(starforge::Application& app, UiTracker& tracker) noexcept
{
    tracker.up = app.isKeyDown(starforge::Key::Up);
    tracker.down = app.isKeyDown(starforge::Key::Down);
    tracker.left = app.isKeyDown(starforge::Key::Left);
    tracker.right = app.isKeyDown(starforge::Key::Right);
    tracker.w = app.isKeyDown(starforge::Key::W);
    tracker.s = app.isKeyDown(starforge::Key::S);
    tracker.a = app.isKeyDown(starforge::Key::A);
}

void handleUiActions(starforge::Application& app, UiTracker& tracker,
                     starforge::game::GameSimulation& simulation,
                     starforge::game::CommsLog& comms,
                     double stationDistance = 20.0)
{
    const bool up = app.isKeyDown(starforge::Key::Up);
    const bool down = app.isKeyDown(starforge::Key::Down);
    const bool left = app.isKeyDown(starforge::Key::Left);
    const bool right = app.isKeyDown(starforge::Key::Right);
    const bool w = app.isKeyDown(starforge::Key::W);
    const bool s = app.isKeyDown(starforge::Key::S);
    const bool a = app.isKeyDown(starforge::Key::A);
    const bool dockEdge = up && !tracker.up;
    const bool undockEdge = down && !tracker.down;
    const bool buyEdge = left && !tracker.left;
    const bool sellEdge = right && !tracker.right;
    const bool acceptEdge = w && !tracker.w;
    const bool completeEdge = s && !tracker.s;
    const bool jumpEdge = a && !tracker.a;
    tracker.up = up; tracker.down = down; tracker.left = left; tracker.right = right;
    tracker.w = w; tracker.s = s; tracker.a = a;

    if (dockEdge)
    {
        simulation.updateDocking(stationDistance, 0.0, "station-a");
        if (simulation.dock("station-a", "slot-1"))
        {
            logInfo("[TRADE] docked at station-a");
            comms.push(starforge::game::CommsChannel::Trade, "station-a", "Docking granted");
        }
    }
    if (undockEdge)
    {
        simulation.undock();
        logInfo("[TRADE] undocked");
    }
    if (buyEdge)
    {
        if (simulation.buy("station-a", "ore", 5))
        {
            logInfo("[TRADE] bought 5 ore");
            comms.push(starforge::game::CommsChannel::Trade, "station-a", "Bought 5 ore");
        }
        else
        {
            logError(simulation.lastTradeError().c_str());
            comms.push(starforge::game::CommsChannel::System, "system", simulation.lastTradeError());
        }
    }
    if (sellEdge)
    {
        if (simulation.sell("station-a", "ore", 5))
        {
            logInfo("[TRADE] sold 5 ore");
            comms.push(starforge::game::CommsChannel::Trade, "station-a", "Sold 5 ore");
        }
        else
        {
            logError(simulation.lastTradeError().c_str());
            comms.push(starforge::game::CommsChannel::System, "system", simulation.lastTradeError());
        }
    }
    if (acceptEdge)
    {
        if (simulation.acceptMission("haul-ore"))
        {
            logInfo("[MISSION] accepted haul-ore");
            comms.push(starforge::game::CommsChannel::System, "missions", "Contract accepted: Ore Haul");
        }
    }
    if (completeEdge)
    {
        if (simulation.deliverMission("haul-ore", "ore", 10, "station-b") &&
            simulation.completeMission("haul-ore", "station-b"))
        {
            logInfo("[MISSION] haul-ore complete");
            comms.push(starforge::game::CommsChannel::System, "missions", "Ore Haul complete: +500 cr");
        }
        else
            comms.push(starforge::game::CommsChannel::System, "missions",
                       "Accept the haul and carry 10 ore to station-b first");
    }
    if (jumpEdge)
    {
        const float distance = starforge::game::systemDistanceLy(
            simulation.currentSystem(), "alpha-centauri");
        if (distance > 0.0f && simulation.jump("alpha-centauri", distance))
        {
            logInfo("[JUMP] entered alpha-centauri");
            comms.push(starforge::game::CommsChannel::System, "nav", "Jumped to alpha-centauri");
        }
        else
        {
            logError("[JUMP] beyond range");
            comms.push(starforge::game::CommsChannel::System, "nav", "Jump range insufficient");
        }
    }
}

// Game-layer laser one-shot: descending sawtooth sweep + noise bite,
// wrapped as 16-bit mono PCM WAV. Kept here rather than in the public audio
// API because no library consumer needs it yet (ADR-0009).
[[nodiscard]] std::vector<std::uint8_t> makeLaserWav()
{
    constexpr std::uint32_t kRate = 22050;
    constexpr float kDuration = 0.19f;
    const std::size_t count = static_cast<std::size_t>(kRate * kDuration);
    std::vector<std::int16_t> pcm(count);
    float phase = 0.0f;
    std::uint32_t rng = 0x5EED1234u;
    for (std::size_t i = 0; i < count; ++i)
    {
        const float t = static_cast<float>(i) / kRate;
        const float frequency = 170.0f + 1500.0f * std::exp(-t * 13.0f);
        phase += frequency / kRate;
        phase -= std::floor(phase);
        const float saw = phase * 2.0f - 1.0f;
        rng = rng * 1664525u + 1013904223u;
        const float noise = static_cast<float>(rng >> 16) / 32768.0f - 1.0f;
        const float envelope = std::min(1.0f, t * 350.0f) * std::exp(-t * 16.0f);
        const float sample = (saw * 0.75f + noise * 0.25f) * envelope * 0.55f;
        pcm[i] = static_cast<std::int16_t>(std::clamp(sample, -1.0f, 1.0f) * 32767.0f);
    }
    const std::uint32_t dataBytes = static_cast<std::uint32_t>(pcm.size() * sizeof(std::int16_t));
    std::vector<std::uint8_t> wav(44 + dataBytes, 0);
    const auto put16 = [&](std::size_t offset, std::uint16_t value) {
        wav[offset] = static_cast<std::uint8_t>(value & 0xFFu);
        wav[offset + 1] = static_cast<std::uint8_t>(value >> 8);
    };
    const auto put32 = [&](std::size_t offset, std::uint32_t value) {
        for (int b = 0; b < 4; ++b)
            wav[offset + static_cast<std::size_t>(b)] =
                static_cast<std::uint8_t>((value >> (b * 8)) & 0xFFu);
    };
    wav[0] = 'R'; wav[1] = 'I'; wav[2] = 'F'; wav[3] = 'F';
    put32(4, 36 + dataBytes);
    wav[8] = 'W'; wav[9] = 'A'; wav[10] = 'V'; wav[11] = 'E';
    wav[12] = 'f'; wav[13] = 'm'; wav[14] = 't'; wav[15] = ' ';
    put32(16, 16);
    put16(20, 1); // PCM
    put16(22, 1); // mono
    put32(24, kRate);
    put32(28, kRate * 2);
    put16(32, 2);
    put16(34, 16);
    wav[36] = 'd'; wav[37] = 'a'; wav[38] = 't'; wav[39] = 'a';
    put32(40, dataBytes);
    std::memcpy(wav.data() + 44, pcm.data(), dataBytes);
    return wav;
}

} // namespace

int main()
{
    logInfo("First Flight: shell starting");

    auto app = starforge::Application::create({
        .title = "STARFORGE - First Flight",
        .width = 1280,
        .height = 720,
        .resizable = true,
    });
    if (!app)
    {
        logError(app.error().c_str());
        return EXIT_FAILURE;
    }

    auto renderer = starforge::Renderer::create(*app, {});
    if (!renderer)
    {
        logError(renderer.error().c_str());
        return EXIT_FAILURE;
    }

    auto starfield = starforge::Starfield::create(*renderer, {});
    if (!starfield)
    {
        logError(starfield.error().c_str());
        return EXIT_FAILURE;
    }

    auto toon = starforge::Toon::create(*renderer, {});
    if (!toon)
    {
        logError(toon.error().c_str());
        return EXIT_FAILURE;
    }

    // M17: load authored hero ship + station meshes through the asset facade.
    AuthoredModel shipModel;
    AuthoredModel stationModel;
    starforge::AssetWatcher assetWatcher;
    std::string assetError;
    const std::string shipPath = std::string(STARFORGE_ASSET_DIR) + "/hero_ship.glb";
    const std::string stationPath = std::string(STARFORGE_ASSET_DIR) + "/station.glb";
    if (!loadAuthoredModel(*toon, shipPath, 1024.0f, shipModel, assetError))
        logError(("[ASSET] hero ship: " + assetError).c_str());
    if (!loadAuthoredModel(*toon, stationPath, 512.0f, stationModel, assetError))
        logError(("[ASSET] station: " + assetError).c_str());
    if (shipModel.loaded) assetWatcher.watch(shipPath);
    if (stationModel.loaded) assetWatcher.watch(stationPath);
    logInfo(("[ASSET] loaded " + std::to_string(shipModel.parts.size()) +
             " ship parts, " + std::to_string(stationModel.parts.size()) +
             " station parts").c_str());
    auto npcFighter = makeNpcFighterMesh(*toon);
    if (!npcFighter)
        logError(("[ASSET] NPC fighter mesh: " + npcFighter.error()).c_str());
    auto shieldMesh = makeShieldMesh(*toon);
    if (!shieldMesh)
        logError(("[ASSET] shield mesh: " + shieldMesh.error()).c_str());

    auto nebula = starforge::Nebula::create(*renderer, {});
    if (!nebula)
    {
        logError(nebula.error().c_str());
        return EXIT_FAILURE;
    }

    auto sun = starforge::Sun::create(*renderer, {});
    if (!sun)
    {
        logError(sun.error().c_str());
        return EXIT_FAILURE;
    }

    // M15.0.4: ray-sphere planet with an atmosphere limb.
    auto planet = starforge::Planet::create(*renderer, {});
    if (!planet)
    {
        logError(planet.error().c_str());
        return EXIT_FAILURE;
    }

    // M15.0.8/15.0.9: instanced lumpy rock field with tint + LOD + outline.
    // The instance capacity has to cover every rock inside the field's
    // dissolve band, otherwise the surplus is culled by distance and pops
    // back in while flying.
    auto rockField = starforge::AsteroidField::create(*renderer,
                                                      {.shaderDirectory = {},
                                                       .variantCount = 4,
                                                       .capacity = 16384});
    if (!rockField)
    {
        logError(rockField.error().c_str());
        return EXIT_FAILURE;
    }

    // M17.5: instanced HDR combat effects (bolts, impacts, explosions,
    // engine plumes). Fixed capacity, event-driven, no per-frame allocation
    // and no GPU buffer freed while a frame may still read it.
    auto combatFx = starforge::CombatFx::create(*renderer,
                                                {.shaderDirectory = {}, .capacity = 4096});
    if (!combatFx)
    {
        logError(combatFx.error().c_str());
        return EXIT_FAILURE;
    }

    // M9.5 toon HUD draw + M12 audio for combat feedback.
    auto hud = starforge::Hud::create(*renderer, {});
    if (!hud)
    {
        logError(hud.error().c_str());
        return EXIT_FAILURE;
    }

    // M16: toon UI canvas for the flight HUD and target reticle.
    auto uiCanvas = starforge::UiCanvas::create(*renderer, {});
    if (!uiCanvas)
    {
        logError(uiCanvas.error().c_str());
        return EXIT_FAILURE;
    }
    // The facade defaults to the silent backend (for CI/headless tests), so
    // opt into real hardware here; fall back gracefully if no device exists.
    auto audio = starforge::Audio::create({
        .backend = starforge::Audio::CreateInfo::Backend::Default});
    if (!audio)
    {
        std::fprintf(stderr, "[STARFORGE] audio device unavailable (%s); continuing silent\n",
                     audio.error().c_str());
        audio = starforge::Audio::create({});
    }
    if (!audio)
    {
        logError(audio.error().c_str());
        return EXIT_FAILURE;
    }
    // Placeholder one-shots (no binary assets shipped). The laser gets a
    // dedicated generated WAV: a fast descending saw sweep with a short
    // noise bite reads far more like a weapon than a plain 880 Hz sine.
    const auto laserWav = makeLaserWav();
    const auto hitWav = starforge::generateToneWav(22050, 1, 220.0f, 0.16f, 0.5f);
    const auto boomWav = starforge::generateToneWav(22050, 1, 90.0f, 0.35f, 0.6f);
    const auto laserVoice = audio->loadFromMemory(laserWav);
    const auto hitVoice = audio->loadFromMemory(hitWav);
    const auto boomVoice = audio->loadFromMemory(boomWav);

    // Game layer: ECS world holds the player ship (raw bridge).
    starforge::game::GameWorld world;
    starforge::game::FlightState flight;
    starforge::game::GameSimulation simulation;
    starforge::game::TargetingState targeting;
    // Comms keeps a permanent scrollable history; toasts expire on their TTL.
    starforge::game::CommsLog comms{false};
    starforge::game::CommsLog toasts{true};
    starforge::game::TextEntry textEntry;
    bool chatActive = false;
    // Station interaction is opt-in via the proximity prompt; the old Space
    // toggle no longer opens the trade screen.
    bool stationOpen = false;
    enum class StationTab { Trade, Missions };
    StationTab stationTab = StationTab::Trade;
    double stationRangeMetres = 1.0e9;
    starforge::game::UiState uiState;
    // M16 polish: spawn a set of travelling NPCs (hostiles + neutrals) so
    // targeting can be exercised against several moving contacts.
    simulation.spawnNpcs(5);
    logInfo("First Flight: ship + 5 NPCs + trading loop ready. W/S throttle, mouse steer, T lock/untarget, Space UI, P pause.");
    // Resolve an NPC's last known position for combat effects (the NPC stays
    // in the list after death, so its position is still available here).
    auto npcPositionById = [&simulation](const std::string& id) -> starforge::game::RawVec3f {
        for (const auto& npc : simulation.npcs())
            if (npc.id == id)
                return npc.position;
        return {};
    };

    bool needRecreate = false;
    float time = 0.0f;
    float accumulator = 0.0f;
    float hudTimer = 0.0f;
    // Development-only FPS readout in the top-left HUD. Set to false to
    // remove it before the demo is considered finished.
    constexpr bool kShowFps = true;
    float fpsWindow = 0.0f;
    int fpsFrames = 0;
    float displayFps = 0.0f;
    auto lastFrame = std::chrono::steady_clock::now();

    // Input carried across frames so taps and mouse deltas are never
    // lost on frames with zero fixed steps (display > 60 Hz).
    starforge::game::InputEdge pending;
    InputTracker inputTracker;
    UiTracker uiTracker;
    float lastThrottle = -1.0f;
    bool lastPaused = false;
    starforge::game::FlightMode lastMode = starforge::game::FlightMode::Flight;
    bool lastFirePrimary = false;
    bool lastFireSecondary = false;
    bool lastRelativeMouse = false;
    bool lastBoost = false;
    float radarRange = 2000.0f;
    bool mapVisible = false;
    // A mouse press that begins on the main menu / map / station UI must not
    // turn into a shot when that screen closes with the button still held.
    bool suppressPrimaryFire = false;
    bool suppressSecondaryFire = false;
    bool quitRequested = false;
    std::string selectedSystem = "sol";
    float cameraDist = 8.0f; // chase-camera distance (fixed for FOV zoom)
    // M17.5 combat presentation: all transient effects live in fixed
    // pools and are spawned from simulation events, never polled.
    starforge::game::CombatFxState fxState;
    float cameraFov = kPi / 3.0f; // vertical FOV radians (wheel zoom)

    while (!app->shouldClose() && !quitRequested)
    {
        app->pollEvents();
        if (app->shouldClose())
        {
            break;
        }
        if (app->takeResized())
        {
            needRecreate = true;
        }

        const auto now0 = std::chrono::steady_clock::now();
        const float rawDt = std::chrono::duration<float>(now0 - lastFrame).count();
        float frameDt = rawDt;
        lastFrame = now0;
        frameDt = std::min(std::max(frameDt, 0.0f), 0.25f); // spiral-of-death guard

        // Average over half a second so the readout is legible instead of
        // flickering every frame. Uses the raw wall-clock delta, not the
        // clamped simulation step, so a stall is reflected honestly.
        if constexpr (kShowFps)
        {
            fpsWindow += rawDt;
            ++fpsFrames;
            if (fpsWindow >= 0.5f)
            {
                displayFps = static_cast<float>(fpsFrames) / fpsWindow;
                fpsWindow = 0.0f;
                fpsFrames = 0;
            }
        }

        const auto size = app->framebufferSize();
        if (app->isMinimized() || size.width == 0 || size.height == 0)
        {
            accumulator = 0.0f; // flush time so resume doesn't play catch-up
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
            continue;
        }

        if (needRecreate)
        {
            auto recreated = renderer->recreate();
            if (!recreated)
            {
                logError(recreated.error().c_str());
                return EXIT_FAILURE;
            }
            if (*recreated == starforge::Renderer::RecreateResult::FormatChanged)
            {
                if (auto sf = starfield->recreate(*renderer); !sf)
                {
                    logError(sf.error().c_str());
                    return EXIT_FAILURE;
                }
                if (auto nb = nebula->recreate(*renderer); !nb)
                {
                    logError(nb.error().c_str());
                    return EXIT_FAILURE;
                }
                if (auto s = sun->recreate(*renderer); !s)
                {
                    logError(s.error().c_str());
                    return EXIT_FAILURE;
                }
                if (auto t = toon->recreate(*renderer); !t)
                {
                    logError(t.error().c_str());
                    return EXIT_FAILURE;
                }
                if (auto p = planet->recreate(*renderer); !p)
                {
                    logError(p.error().c_str());
                    return EXIT_FAILURE;
                }
                if (auto r = rockField->recreate(*renderer); !r)
                {
                    logError(r.error().c_str());
                    return EXIT_FAILURE;
                }
                if (auto e = combatFx->recreate(*renderer); !e)
                {
                    logError(e.error().c_str());
                    return EXIT_FAILURE;
                }
                if (auto h = hud->recreate(*renderer); !h)
                {
                    logError(h.error().c_str());
                    return EXIT_FAILURE;
                }
                // The old canvas owns GPU buffers that in-flight frames may
                // still read; wait before letting its unique_ptr destroy them.
                renderer->waitIdle();
                uiCanvas = starforge::UiCanvas::create(*renderer, {});
                if (!uiCanvas)
                {
                    logError(uiCanvas.error().c_str());
                    return EXIT_FAILURE;
                }
            }
            needRecreate = false;
        }

        if (!flight.paused)
        {
            time += frameDt;
        }

        // Station range for the proximity prompt (world-anchored outpost).
        {
            const auto shipPos = world.shipTransform().position;
            stationRangeMetres = std::sqrt(
                (kStationWorld.x - shipPos.x) * (kStationWorld.x - shipPos.x) +
                (kStationWorld.y - shipPos.y) * (kStationWorld.y - shipPos.y) +
                (kStationWorld.z - shipPos.z) * (kStationWorld.z - shipPos.z));
        }

        // Merge this frame's input into `pending` first...
        {
            const auto edge = readInput(*app, inputTracker);
            pending.wPressed = pending.wPressed || edge.wPressed;
            pending.sPressed = pending.sPressed || edge.sPressed;
            pending.spacePressed = pending.spacePressed || edge.spacePressed;
            pending.pausePressed = pending.pausePressed || edge.pausePressed;
            pending.aDown = edge.aDown;
            pending.dDown = edge.dDown;
            pending.arrowUpDown = edge.arrowUpDown;
            pending.arrowDownDown = edge.arrowDownDown;
            pending.arrowLeftDown = edge.arrowLeftDown;
            pending.arrowRightDown = edge.arrowRightDown;
            pending.mouseDx += edge.mouseDx;
            pending.mouseDy += edge.mouseDy;
            pending.mouseScrollY += edge.mouseScrollY;
            pending.mouseLeftDown = edge.mouseLeftDown;
            pending.mouseRightDown = edge.mouseRightDown;
            pending.boostDown = edge.boostDown;
            pending.tabPressed = pending.tabPressed || edge.tabPressed;
        }

        // Scroll-wheel FOV zoom (runs every frame, not step-gated).
        // Roll out (down) widens the view so you see more around you;
        // roll in (up) narrows it like a magnifier.
        if (pending.mouseScrollY != 0.0f)
        {
            const float before = cameraFov;
            cameraFov = std::clamp(cameraFov - pending.mouseScrollY * 0.02f, 0.4f, 1.7f);
            if (cameraFov != before)
            {
                std::printf("[INPUT] fov %.0f deg\n", cameraFov * 57.29578f);
                std::fflush(stdout);
            }
            pending.mouseScrollY = 0.0f;
        }

        // ...then consume BUTTON EDGES immediately (never gated on the
        // fixed-step accumulator — MAILBOX uncapped fps starved them
        // while paused, the reported "cannot un-pause" bug).
        // Continuum (mouse steer, weapons) runs inside sim steps.
        {
            if (pending.pausePressed && !chatActive)
            {
                flight.paused = !flight.paused;
                pending.pausePressed = false;
            }
            if (!flight.paused && !chatActive && pending.tabPressed)
            {
                targeting.cycleNext();
                pending.tabPressed = false;
            }
            // Radar zoom on +/- edges (both flight and UI modes).
            {
                const bool zoomIn = app->isKeyDown(starforge::Key::Equal);
                const bool zoomOut = app->isKeyDown(starforge::Key::Minus);
                if (zoomIn && !inputTracker.prevZoomIn)
                    radarRange = std::max(250.0f, radarRange * 0.75f);
                if (zoomOut && !inputTracker.prevZoomOut)
                    radarRange = std::min(8000.0f, radarRange * 1.333f);
                inputTracker.prevZoomIn = zoomIn;
                inputTracker.prevZoomOut = zoomOut;
                const bool mapKey = app->isKeyDown(starforge::Key::M);
                if (mapKey && !inputTracker.prevMap)
                {
                    mapVisible = !mapVisible;
                    if (mapVisible)
                    {
                        // Free the cursor so the map is immediately clickable.
                        flight.paused = false;
                        flight.mode = starforge::game::FlightMode::Ui;
                    }
                }
                inputTracker.prevMap = mapKey;
                const bool lockKey = app->isKeyDown(starforge::Key::T);
                if (lockKey && !inputTracker.prevLock)
                {
                    targeting.toggleReticleLock();
                    logInfo(targeting.hasSelection() ? "[TGT] locked hostile nearest reticle"
                                                      : "[TGT] target cleared");
                }
                inputTracker.prevLock = lockKey;
                // R = nearest contact by distance; T = nearest the reticle.
                const bool nearestKey = app->isKeyDown(starforge::Key::R);
                if (nearestKey && !inputTracker.prevNearest && !flight.paused && !chatActive)
                {
                    targeting.lockNearest();
                    logInfo(targeting.hasSelection() ? "[TGT] nearest contact locked"
                                                     : "[TGT] no contacts");
                }
                inputTracker.prevNearest = nearestKey;
            }
            // Space frees the cursor so UI buttons (including the proximity
            // dock/chat prompt) can be clicked. It does not open the station
            // panel directly - that still requires the <DOCK> prompt.
            if (!flight.paused && pending.spacePressed)
            {
                flight.mode = flight.mode == starforge::game::FlightMode::Flight
                                  ? starforge::game::FlightMode::Ui
                                  : starforge::game::FlightMode::Flight;
                pending.spacePressed = false;
            }
            if (flight.paused)
            {
                // While paused only the unpause edge is live: discard
                // throttle / mode taps so the ship cannot "speed up"
                // during the pause menu (matches applyInput).
                pending.wPressed = false;
                pending.sPressed = false;
                pending.spacePressed = false;
                // Discard steering deltas while paused so unpausing
                // doesn't deliver a stale jump.
                pending.mouseDx = 0.0f;
                pending.mouseDy = 0.0f;
                pending.mouseScrollY = 0.0f;
                pending.mouseLeftDown = false;
                pending.mouseRightDown = false;
                pending.boostDown = false;
                accumulator = 0.0f;
            }
        }

        // One hit-test frame shared by the pause menu, station screen and
        // sector map. Calling beginFrame once keeps every widget's hover /
        // click state alive for the whole frame (including rendering).
        {
            const auto cursor = app->mousePosition();
            uiState.beginFrame(cursor.x, cursor.y,
                               app->mouseButtonPressed(starforge::MouseButton::Left));
            syncUiTracker(*app, uiTracker);

            // Any hold that starts while a UI screen owns the mouse is
            // poisoned for weapons until the button is released. This is
            // evaluated before the menu/map click handlers below, so a
            // Resume / map click cannot fire a shot on the following frame
            // when flight mode and combatInput become live again.
            const bool uiOwnsMouse = stationOpen || mapVisible || chatActive ||
                                     flight.paused ||
                                     flight.mode != starforge::game::FlightMode::Flight;
            const bool leftDown = app->isMouseButtonDown(starforge::MouseButton::Left);
            const bool rightDown = app->isMouseButtonDown(starforge::MouseButton::Right);
            if (uiOwnsMouse)
            {
                suppressPrimaryFire = leftDown;
                suppressSecondaryFire = rightDown;
            }
            if (!leftDown) suppressPrimaryFire = false;
            if (!rightDown) suppressSecondaryFire = false;
        }

        // Proximity station prompt: register its two buttons before any other
        // UI so the prompt is clickable while flying (no Space toggle).
        if (!flight.paused && !chatActive && !stationOpen &&
            stationRangeMetres < 1000.0)
        {
            const auto fb = app->framebufferSize();
            const auto prompt = starforge::game::stationPromptRect(
                static_cast<float>(fb.width), static_cast<float>(fb.height));
            uiState.addWidget("prompt:dock", prompt.dock);
            uiState.addWidget("prompt:chat", prompt.chat);
            if (uiState.clicked("prompt:dock"))
            {
                stationOpen = true;
                flight.mode = starforge::game::FlightMode::Ui;
                comms.push(starforge::game::CommsChannel::System, "station-a",
                           "Docking session opened");
            }
            if (uiState.clicked("prompt:chat"))
            {
                chatActive = true;
                textEntry.begin(">");
            }
        }
        if (stationOpen && !flight.paused)
            flight.mode = starforge::game::FlightMode::Ui;

        // Pause menu: clickable Resume / Map / Quit buttons.
        if (flight.paused && !chatActive)
        {
            const auto fb = app->framebufferSize();
            const starforge::game::UiRect panel{fb.width * 0.5f - 110.0f,
                                                fb.height * 0.5f - 80.0f, 220.0f, 240.0f};
            for (const auto& button : starforge::game::menuButtons())
                uiState.addWidget(button.id,
                                  starforge::game::UiRect{panel.x + button.x,
                                                          panel.y + button.y,
                                                          button.w, button.h});
            for (const auto& button : starforge::game::menuButtons())
            {
                if (!uiState.clicked(button.id)) continue;
                switch (starforge::game::menuActionFor(button.id))
                {
                case starforge::game::MenuAction::Resume:
                    flight.paused = false;
                    break;
                case starforge::game::MenuAction::ToggleMap:
                    // Opening the map from the menu closes the menu and enters
                    // UI mode so the cursor is free and the map is immediately
                    // interactive - no need to dismiss the menu first.
                    mapVisible = true;
                    flight.paused = false;
                    flight.mode = starforge::game::FlightMode::Ui;
                    break;
                case starforge::game::MenuAction::Quit:
                    quitRequested = true;
                    break;
                default:
                    break;
                }
            }
        }

        // --- Comms chat composer (works in BOTH flight and UI modes) ---
        // Enter toggles the composer open/closed; type, Enter sends to sector
        // traffic and Escape cancels. PageUp/PageDown scroll the history.
        {
            const std::string typed = app->takeTextInput();
            const bool enter = app->isKeyDown(starforge::Key::Return);
            const bool escape = app->isKeyDown(starforge::Key::Escape);
            const bool backspace = app->isKeyDown(starforge::Key::Backspace);
            const bool pageUp = app->isKeyDown(starforge::Key::PageUp);
            const bool pageDown = app->isKeyDown(starforge::Key::PageDown);

            if (enter && !inputTracker.prevReturn)
            {
                if (chatActive)
                {
                    const std::string line = textEntry.submit();
                    if (!line.empty())
                    {
                        comms.push(starforge::game::CommsChannel::Local, "you", line);
                        logInfo(("[CHAT] " + line).c_str());
                        // Canned reply from a nearby NPC until chat AI is wired.
                        for (const auto& npc : simulation.npcs())
                            if (npc.alive)
                            {
                                comms.push(starforge::game::CommsChannel::Local, npc.id,
                                           starforge::game::npcReply(npc.id));
                                break;
                            }
                    }
                    chatActive = false;
                    textEntry.end();
                }
                else
                {
                    chatActive = true;
                    textEntry.begin(">");
                }
            }
            if (escape && !inputTracker.prevEscape)
            {
                if (chatActive)
                {
                    chatActive = false;
                    textEntry.end();
                }
                else if (stationOpen)
                {
                    stationOpen = false;
                    flight.mode = starforge::game::FlightMode::Flight;
                }
            }
            if (chatActive)
            {
                textEntry.append(typed);
                if (backspace && !inputTracker.prevBackspace) textEntry.backspace();
            }

            if (pageUp && !inputTracker.prevPageUp) comms.scrollBack(3);
            if (pageDown && !inputTracker.prevPageDown) comms.scrollForward(3);

            inputTracker.prevReturn = enter;
            inputTracker.prevEscape = escape;
            inputTracker.prevBackspace = backspace;
            inputTracker.prevPageUp = pageUp;
            inputTracker.prevPageDown = pageDown;
        }
        if (chatActive)
        {
            // Typing letters must not steer the ship or fire weapons.
            pending.wPressed = false;
            pending.sPressed = false;
            pending.aDown = false;
            pending.dDown = false;
            pending.spacePressed = false;
            pending.pausePressed = false;
            pending.mouseDx = 0.0f;
            pending.mouseDy = 0.0f;
        }

        // Station trading / mission actions (only while docked at the prompt).
        if (stationOpen && flight.mode == starforge::game::FlightMode::Ui &&
            !flight.paused && !chatActive)
        {
            const auto stationShip = world.shipTransform().position;
            const double stationRange = std::sqrt(
                (kStationWorld.x - stationShip.x) * (kStationWorld.x - stationShip.x) +
                (kStationWorld.y - stationShip.y) * (kStationWorld.y - stationShip.y) +
                (kStationWorld.z - stationShip.z) * (kStationWorld.z - stationShip.z));
            // M16.8: clickable station screen. Register widgets in the same
            // geometry the renderer uses, then apply any clicked action.
            {
                const auto fb = app->framebufferSize();
                const auto panel = starforge::game::stationPanelRect(
                    static_cast<float>(fb.width), static_cast<float>(fb.height));
                uiState.addWidget("tab:trade",
                                  starforge::game::UiRect{panel.x + 18.0f, panel.y + 50.0f,
                                                          150.0f, 28.0f});
                uiState.addWidget("tab:missions",
                                  starforge::game::UiRect{panel.x + 176.0f, panel.y + 50.0f,
                                                          150.0f, 28.0f});
                if (uiState.clicked("tab:trade")) stationTab = StationTab::Trade;
                if (uiState.clicked("tab:missions")) stationTab = StationTab::Missions;
                for (const auto& button : starforge::game::stationButtons())
                {
                    // "dock" is intentionally omitted: the Trading view is
                    // only reachable after docking, so a DOCK button is noise.
                    const bool onTrade = button.id == "buy-5" || button.id == "sell-5" ||
                                         button.id == "undock";
                    const bool always = button.id == "close";
                    if (!always && (stationTab == StationTab::Trade ? !onTrade : onTrade))
                        continue;
                    uiState.addWidget(button.id,
                                      starforge::game::UiRect{panel.x + button.x, panel.y + button.y,
                                                              button.w, button.h});
                }
                for (const auto& button : starforge::game::stationButtons())
                {
                    if (!uiState.clicked(button.id)) continue;
                    if (button.id == "close" || button.id == "undock")
                    {
                        stationOpen = false;
                        flight.mode = starforge::game::FlightMode::Flight;
                        comms.push(starforge::game::CommsChannel::Trade, "station-a",
                                   "Undocked - safe travels");
                        continue;
                    }
                    starforge::game::applyStationAction(button.id, simulation, comms,
                                                        stationRange);
                }
            }
            if (stationOpen)
                handleUiActions(*app, uiTracker, simulation, comms, stationRange);
        }

        // Interactive sector map: click a system to select it, then JUMP TO
        // <name> if it is within range. Runs whenever the map is open so a
        // map opened from the pause menu is interactive immediately.
        if (mapVisible && !flight.paused && !chatActive)
        {
            const auto fb = app->framebufferSize();
            const auto layout = starforge::game::mapLayout(
                static_cast<float>(fb.width), static_cast<float>(fb.height),
                simulation.currentSystem(), simulation.jumpRangeLy());
            for (const auto& sys : layout.systems)
                uiState.addWidget("map:" + sys.id, sys.rect);
            uiState.addWidget("map-jump", layout.jumpButton);
            for (const auto& sys : layout.systems)
                if (uiState.clicked("map:" + sys.id))
                {
                    selectedSystem = sys.id;
                    comms.push(starforge::game::CommsChannel::System, "nav",
                               "Selected " + selectedSystem);
                }
            if (uiState.clicked("map-jump"))
            {
                const auto found = std::find_if(layout.systems.begin(), layout.systems.end(),
                    [&](const auto& s) { return s.id == selectedSystem; });
                if (found != layout.systems.end() && found->point.reachable)
                {
                    if (simulation.jump(selectedSystem, found->point.distance))
                        comms.push(starforge::game::CommsChannel::System, "nav",
                                   "Jumped to " + selectedSystem);
                }
                else
                    comms.push(starforge::game::CommsChannel::System, "nav",
                               "System out of jump range");
            }
        }

        comms.tick(frameDt);
        toasts.tick(frameDt);

        // M17: poll authored assets and hot-reload any that changed on disk.
        for (const auto& changed : assetWatcher.poll())
        {
            std::string reloadError;
            const bool isShip = changed == shipPath;
            auto& target = isShip ? shipModel : stationModel;
            // Swapping a model destroys its old GPU meshes: wait for any
            // in-flight frames before the buffers go away.
            renderer->waitIdle();
            if (loadAuthoredModel(*toon, changed, isShip ? 1024.0f : 512.0f,
                                  target, reloadError))
            {
                comms.push(starforge::game::CommsChannel::System, "assets",
                           std::string("Hot-reloaded ") + (isShip ? "hero ship" : "station"));
                logInfo(("[ASSET] hot-reloaded " + changed).c_str());
            }
            else
                logError(("[ASSET] reload failed: " + reloadError).c_str());
        }

        // M17: pick the station LOD from the real ship-to-station range.
        if (stationModel.loaded)
        {
            const auto shipForLod = world.shipTransform().position;
            const float stationRange = static_cast<float>(std::sqrt(
                (kStationWorld.x - shipForLod.x) * (kStationWorld.x - shipForLod.x) +
                (kStationWorld.y - shipForLod.y) * (kStationWorld.y - shipForLod.y) +
                (kStationWorld.z - shipForLod.z) * (kStationWorld.z - shipForLod.z)));
            stationModel.activeLod = stationModel.selector.update(stationRange, 40.0f);
        }

        // M17: streamed mip follows the camera zoom (FOV). Rebuild GPU
        // meshes only when the chosen mip actually changes.
        for (auto* model : {&shipModel, &stationModel})
        {
            if (!model->loaded) continue;
            const auto* firstPart = &model->parts.front();
            if (firstPart->texture.mipCount() == 0) continue;
            // Close-up ships should use the full-resolution ink texture;
            // a 512 px footprint estimate keeps 256 px textures on mip 0.
            const auto wanted = firstPart->texture.selectMip(
                static_cast<std::uint32_t>(512.0f / std::max(0.4f, cameraFov)));
            if (wanted == firstPart->activeMip) continue;
            for (auto& part : model->parts)
                if (part.texture.mipCount() > 0) (void)part.texture.request(wanted);
            // Mip change rebuilds the meshes; same GPU lifetime rule.
            renderer->waitIdle();
            if (loadAuthoredModel(*toon, model->path,
                                  512.0f / std::max(0.4f, cameraFov), *model, assetError))
                firstPart = &model->parts.front();
            else
                logError(("[ASSET] mip stream failed: " + assetError).c_str());
        }

        // --- Fixed-step simulation (M15.0.1) + streaming (M15.0.3) ---
        if (!flight.paused)
        {
            accumulator += frameDt;
        }
        if (const int loaded = world.updateStreaming(); loaded > 0)
        {
            std::printf("[STREAM] loaded %d chunk(s); mounted=%zu chunks=%zu\n", loaded,
                        world.mountedAsteroidCount(), world.streamedChunkCount());
            std::fflush(stdout);
        }
        int steps = 0;
        while (accumulator >= kSimStep && steps < 5 && !flight.paused) // cap: avoid spiral of death
        {
            const auto stepEdge = pending; // snapshot; edges already consumed
            starforge::game::applyInput(flight, stepEdge, kSimStep);

            const auto ship = world.shipTransform();
            const auto forward = forwardFromQuat(
                {ship.orientation.x, ship.orientation.y, ship.orientation.z, ship.orientation.w});
            // Zero the approach speed while overlapping a rock: the
            // controller rebuilds velocity each step, so bridge-side
            // damping alone would be overwritten next tick.
            const bool blocked = world.collideShip();
            const float speed = blocked ? 0.0f : starforge::game::targetSpeed(flight);
            world.setVelocity(
                {forward.x() * speed, forward.y() * speed, forward.z() * speed},
                {flight.pitchRate, flight.yawRate, flight.rollRate});
            world.step(kSimStep);

            const auto boltQuatShip = starforge::math::Vec4f{
                ship.orientation.x, ship.orientation.y,
                ship.orientation.z, ship.orientation.w};
            const auto boltUpShip = upFromQuat(boltQuatShip);

            // M17.5: reticle-aligned bolt geometry. The cosmetic tracers
            // travel down the camera's optical axis so they pass through the
            // crosshair rather than under the ship's nose.
            const auto boltF = toVec3f(forward);
            const auto boltU = toVec3f(boltUpShip);
            const auto boltEye = boltF * (-cameraDist) + boltU * (0.31f * cameraDist);
            const auto boltAim = starforge::math::normalize(
                boltF * (10.0f + cameraDist) + boltU * (-0.31f * cameraDist));
            const auto boltOrigin = boltEye + boltAim * (cameraDist + 2.0f);
            const auto boltBasis = matFromQuat(boltQuatShip);
            const auto boltRight = starforge::math::Vec3f{
                boltBasis.columns[0][0], boltBasis.columns[0][1], boltBasis.columns[0][2]};

            // Resolve the instant asteroid hit for a fired shot, so striking
            // a rock still throws sparks without an unbounded bolt vector.
            const auto applyAsteroidBeam = [&](const starforge::math::Vec3f& origin,
                                               const starforge::math::Vec3f& aim) {
                const auto rocksInRange = world.visibleAsteroids(600.0f);
                const starforge::game::RawTransform* nearest = nullptr;
                float nearestT = 1.0e9f;
                for (const auto& rock : rocksInRange)
                {
                    const auto rp = starforge::math::Vec3f{
                        static_cast<float>(rock.position.x),
                        static_cast<float>(rock.position.y),
                        static_cast<float>(rock.position.z)};
                    const auto toRock = rp - origin;
                    const float along = toRock.x() * aim.x() + toRock.y() * aim.y() +
                                        toRock.z() * aim.z();
                    if (along < 0.0f || along > 600.0f || along >= nearestT) continue;
                    const auto closest = origin + aim * along;
                    const auto miss = rp - closest;
                    const float radius = rock.scale * 0.866f + 2.0f;
                    if (miss.x() * miss.x() + miss.y() * miss.y() + miss.z() * miss.z() >
                        radius * radius)
                        continue;
                    nearest = &rock;
                    nearestT = along;
                }
                if (!nearest) return;
                starforge::game::RawVec3d impact{};
                float scale = 0.0f;
                const bool destroyed = world.damageAsteroid(
                    nearest->seed, 12.0f, &impact, &scale);
                // Only a destroyed rock throws debris; a glancing hit must
                // not spray sparks on every shot in a dense field.
                if (destroyed)
                    fxState.onImpact(
                        {static_cast<float>(impact.x), static_cast<float>(impact.y),
                         static_cast<float>(impact.z)},
                        starforge::math::Vec4f{1.0f, 0.62f, 0.25f, 1.6f}, false);
            };

            // M15 combat slice: advance hostile AI, weapons and damage.
            const starforge::game::RawVec3f shipForward{
                static_cast<float>(forward.x()), static_cast<float>(forward.y()),
                static_cast<float>(forward.z())};
            // Docked / UI mode: the left mouse button belongs to the station
            // panel, not the guns. Suppress weapon input at the simulation
            // boundary rather than clearing flight state (so releasing the
            // button after undocking still behaves normally).
            const bool combatInput = !stationOpen && !mapVisible &&
                                     !chatActive && !flight.paused &&
                                     flight.mode == starforge::game::FlightMode::Flight;
            // Damage is gated on the actual reticle ray (camera origin and
            // optical axis), not the ship's nose. This keeps a locked target
            // from being hit while the crosshair is pointed somewhere else.
            const starforge::game::RawVec3f reticleOrigin{
                boltEye.x(), boltEye.y(), boltEye.z()};
            const starforge::game::RawVec3f reticleAim{
                boltAim.x(), boltAim.y(), boltAim.z()};
            for (const auto& event : simulation.step(kSimStep, shipForward,
                                                     combatInput && !suppressPrimaryFire &&
                                                         flight.firePrimary,
                                                     combatInput && !suppressSecondaryFire &&
                                                         flight.fireSecondary,
                                                     reticleOrigin, reticleAim))
            {
                switch (event.type)
                {
                case starforge::game::GameEvent::Type::WeaponFired:
                {
                    if (laserVoice.has_value()) audio->play(*laserVoice, true);
                    // Two barrels, symmetric around the reticle. HDR colour
                    // (>1) drives the bloom pass; the shader drives the core
                    // towards white.
                    const bool secondary = event.text == "secondary";
                    const auto boltColor = secondary
                        ? starforge::math::Vec4f{1.0f, 0.72f, 0.25f, 4.5f}
                        : starforge::math::Vec4f{0.35f, 0.85f, 1.0f, 4.0f};
                    for (const float bx : {-0.28f, 0.28f})
                    {
                        const auto origin = boltOrigin + boltRight * bx;
                        fxState.onWeaponFired(origin, boltAim, boltColor,
                                              secondary ? 0.7f : 0.42f,
                                              secondary ? 9.0f : 6.0f);
                        applyAsteroidBeam(origin, boltAim);
                    }
                    break;
                }
                case starforge::game::GameEvent::Type::PlayerShieldHit:
                case starforge::game::GameEvent::Type::PlayerHullHit:
                {
                    toasts.push(starforge::game::CommsChannel::Combat, "", "SHIELD HIT", 2.0f);
                    for (const auto& attacker : simulation.npcs())
                    {
                        if (!attacker.alive || attacker.id != event.sourceId) continue;
                        const auto from = starforge::math::Vec3f{
                            attacker.position.x, attacker.position.y, attacker.position.z};
                        const auto toward = starforge::math::normalize(starforge::math::Vec3f{-from.x(), -from.y(), -from.z()});
                        fxState.onWeaponFired(from, toward,
                                              starforge::math::Vec4f{1.0f, 0.28f, 0.16f, 2.2f},
                                              0.24f, 3.0f);
                        break;
                    }
                    fxState.onShieldHit({}, starforge::math::Vec4f{0.3f, 0.85f, 1.0f, 1.8f},
                                        std::max(1.0f, event.amount * 0.12f));
                    if (hitVoice.has_value()) audio->play(*hitVoice, true);
                    break;
                }
                case starforge::game::GameEvent::Type::PlayerDestroyed:
                {
                    toasts.push(starforge::game::CommsChannel::Combat, "",
                                "SHIP DESTROYED - PRESS P TO REPAIR", 5.0f);
                    comms.push(starforge::game::CommsChannel::Combat, "system",
                               "Hull destroyed - use the pause menu to repair");
                    std::array<starforge::math::Vec3f, 6> wreck{};
                    for (std::size_t i = 0; i < wreck.size(); ++i)
                    {
                        const float a = static_cast<float>(i) * 1.0471976f;
                        wreck[i] = {std::cos(a) * 2.0f, std::sin(a) * 0.8f,
                                    std::sin(a) * 2.0f};
                    }
                    fxState.onShipDestroyed({}, 7.0f,
                                            starforge::math::Vec4f{1.0f, 0.5f, 0.2f, 2.6f},
                                            wreck, true);
                    break;
                }
                case starforge::game::GameEvent::Type::HostileHit:
                {
                    if (event.amount <= 0.0f) break;
                    const auto victim = npcPositionById(event.sourceId);
                    fxState.onImpact({victim.x, victim.y, victim.z},
                                     starforge::math::Vec4f{1.0f, 0.75f, 0.35f, 2.0f}, true);
                    break;
                }
                case starforge::game::GameEvent::Type::HostileDestroyed:
                {
                    comms.push(starforge::game::CommsChannel::Combat, "combat",
                               (event.sourceId.empty() ? std::string("NPC")
                                                       : event.sourceId + " destroyed"));
                    toasts.push(starforge::game::CommsChannel::Combat, "", "TARGET DESTROYED", 3.0f);
                    const auto pos = npcPositionById(event.sourceId);
                    const auto centre = starforge::math::Vec3f{pos.x, pos.y, pos.z};
                    std::array<starforge::math::Vec3f, 8> debris{};
                    for (std::size_t i = 0; i < debris.size(); ++i)
                    {
                        const float a = static_cast<float>(i) * 0.785398f;
                        debris[i] = centre + starforge::math::Vec3f{
                            std::cos(a) * 2.2f, std::sin(a * 1.7f) * 1.1f,
                            std::sin(a) * 2.2f};
                    }
                    fxState.onShipDestroyed(centre, 6.0f,
                                            starforge::math::Vec4f{1.0f, 0.45f, 0.18f, 2.4f},
                                            debris, false);
                    if (boomVoice.has_value()) audio->play(*boomVoice, true);
                    logInfo(("[COMBAT] NPC destroyed: " + event.sourceId).c_str());
                    break;
                }
                default:
                    break;
                }
            }
            if (blocked)
            {
                static float lastCollideLog = -10.0f;
                if (time - lastCollideLog >= 1.0f)
                {
                    std::printf("[COLLIDE] asteroid contact\n");
                    std::fflush(stdout);
                    lastCollideLog = time;
                }
            }
            accumulator -= kSimStep;
            ++steps;
            // Throttle edges are consumed deterministically on the
            // first step; levels (A/D, arrows, buttons, pad) persist.
            pending.wPressed = false;
            pending.sPressed = false;
            // Mouse deltas are consumed by the first step; held levels
            // (A/D roll, arrows, mouse buttons) must survive every sub-step.
            pending.mouseDx = 0.0f;
            pending.mouseDy = 0.0f;
            pending.mouseScrollY = 0.0f;
        }

        // --- Console HUD + edge logs (troubleshooting feedback) ---
        if (flight.throttle != lastThrottle)
        {
            std::printf("[INPUT] throttle %.0f%%\n", flight.throttle * 100.0f);
            std::fflush(stdout);
            lastThrottle = flight.throttle;
        }
        if (flight.paused != lastPaused)
        {
            std::printf("[INPUT] %s\n", flight.paused ? "PAUSED" : "UNPAUSED");
            std::fflush(stdout);
            lastPaused = flight.paused;
        }
        if (flight.mode != lastMode)
        {
            std::printf("[INPUT] mode: %s\n",
                        flight.mode == starforge::game::FlightMode::Ui ? "UI" : "FLIGHT");
            if (flight.mode == starforge::game::FlightMode::Ui)
            {
                std::printf("[UI] Up=dock  Down=undock  Left=buy 5 ore  Right=sell 5 ore\n");
                std::printf("[UI] W=accept haul-ore  S=deliver+complete  A=jump (needs unlock)\n");
                std::printf("[UI] Enter=toggle chat, PgUp/PgDn=comms history\n");
            }
            std::fflush(stdout);
            lastMode = flight.mode;
        }
        if (flight.firePrimary && !lastFirePrimary)
        {
            std::printf("[INPUT] PRIMARY FIRE (held)\n");
            std::fflush(stdout);
        }
        if (flight.fireSecondary && !lastFireSecondary)
        {
            std::printf("[INPUT] SECONDARY FIRE\n");
            std::fflush(stdout);
        }
        if (flight.boost != lastBoost)
        {
            std::printf("[INPUT] %s (%.0f m/s at full throttle)\n",
                        flight.boost ? "AFTERBURNER ON" : "AFTERBURNER OFF",
                        starforge::game::targetSpeed(flight));
            std::fflush(stdout);
            lastBoost = flight.boost;
        }
        lastFirePrimary = flight.firePrimary;
        lastFireSecondary = flight.fireSecondary;

        // M16.5: rebuild target contacts from every live NPC each frame.
        {
            using Relation = starforge::gameplay::ui_relation::Relation;
            // NPC positions are camera-relative WORLD offsets. "Nearest the
            // reticle" needs SHIP-LOCAL directions, otherwise a turn makes
            // T lock targets behind the nose.
            const auto contactShip = world.shipTransform();
            const auto contactQuat = starforge::math::Vec4f{
                contactShip.orientation.x, contactShip.orientation.y,
                contactShip.orientation.z, contactShip.orientation.w};
            const auto contactBasis = matFromQuat(contactQuat);
            const auto contactRight = starforge::math::Vec3f{
                contactBasis.columns[0][0], contactBasis.columns[0][1],
                contactBasis.columns[0][2]};
            const auto contactUp = starforge::math::Vec3f{
                contactBasis.columns[1][0], contactBasis.columns[1][1],
                contactBasis.columns[1][2]};
            const auto contactForward = forwardFromQuat(contactQuat);
            const auto toShipLocal = [&](const starforge::math::Vec3f& v) {
                return starforge::math::Vec3f{
                    v.x() * contactRight.x() + v.y() * contactRight.y() +
                        v.z() * contactRight.z(),
                    v.x() * contactUp.x() + v.y() * contactUp.y() + v.z() * contactUp.z(),
                    v.x() * contactForward.x() + v.y() * contactForward.y() +
                        v.z() * contactForward.z()};
            };

            std::vector<starforge::game::TargetContact> contacts;
            for (const auto& npc : simulation.npcs())
            {
                if (!npc.alive) continue;
                const auto p = starforge::gameplay::ui_targeting::Vec3{
                    npc.position.x, npc.position.y, npc.position.z};
                const float distance = starforge::gameplay::ui_targeting::length(p);
                const auto local = toShipLocal({npc.position.x, npc.position.y, npc.position.z});
                const auto direction = distance > 1e-3f
                    ? starforge::gameplay::ui_targeting::Vec3{
                          local.x() / distance, local.y() / distance, local.z() / distance}
                    : starforge::gameplay::ui_targeting::Vec3{};
                contacts.push_back({
                    .id = npc.id,
                    .name = npc.name.empty() ? npc.id : npc.name,
                    .relation = npc.relation,
                    .hostile = npc.hostile,
                    .distance = distance,
                    .shield = npc.shield,
                    .hull = npc.hull,
                    .direction = direction,
                    .position = p,
                    .velocity = {npc.velocity.x, npc.velocity.y, npc.velocity.z},
                });
            }
            // The station is a navigational contact at its real world
            // position, not the old hardcoded offset inside the cockpit.
            // RawTransform::position is already in world metres.
            const auto stationOffset = starforge::math::Vec3f{
                static_cast<float>(kStationWorld.x - contactShip.position.x),
                static_cast<float>(kStationWorld.y - contactShip.position.y),
                static_cast<float>(kStationWorld.z - contactShip.position.z)};
            const float stationDistance = starforge::gameplay::ui_targeting::length(
                {stationOffset.x(), stationOffset.y(), stationOffset.z()});
            const auto stationLocal = toShipLocal(stationOffset);
            contacts.push_back({.id = "station-a", .name = "Station A",
                                .relation = Relation::Neutral, .hostile = false,
                                .distance = stationDistance,
                                .direction = stationDistance > 1e-3f
                                    ? starforge::gameplay::ui_targeting::Vec3{
                                          stationLocal.x() / stationDistance,
                                          stationLocal.y() / stationDistance,
                                          stationLocal.z() / stationDistance}
                                    : starforge::gameplay::ui_targeting::Vec3{},
                                .position = {stationOffset.x(), stationOffset.y(),
                                             stationOffset.z()}});
            targeting.setContacts(std::move(contacts));
            targeting.tick(frameDt, flight.firePrimary && !suppressPrimaryFire &&
                                    !flight.paused && !stationOpen && !mapVisible &&
                                    !chatActive &&
                                    flight.mode == starforge::game::FlightMode::Flight);
            // Identification allows locking allies/neutrals/stations, but
            // never hand a non-hostile id to weapons as a firing solution.
            const auto* selectedContact = targeting.selected();
            simulation.setTargetId(selectedContact && selectedContact->hostile
                                       ? selectedContact->id : std::string{});
        }

        hudTimer += frameDt;
        if (hudTimer >= 1.0f)
        {
            hudTimer = 0.0f;
            const auto ship = world.shipTransform();
            // While paused the ship velocity is zero, not the throttle
            // target — show effective speed so it reads as stopped.
            const float effectiveSpeed = flight.paused ? 0.0f : starforge::game::targetSpeed(flight);
            const auto cell = world.shipCell();
            // World-anchored planet marker (~63 km from spawn).
            const double pdx = 1067000.0 - ship.position.x;
            const double pdy = 8000.0 - ship.position.y;
            const double pdz = -60000.0 - ship.position.z;
            const double planetDist = std::sqrt(pdx * pdx + pdy * pdy + pdz * pdz);

            // World-anchored celestial sun (~30 km from spawn).
            const double sdx = kSunWorld.x - ship.position.x;
            const double sdy = kSunWorld.y - ship.position.y;
            const double sdz = kSunWorld.z - ship.position.z;
            const double sunDist = std::sqrt(sdx * sdx + sdy * sdy + sdz * sdz);

            std::size_t aliveNpcs = 0, aliveHostiles = 0;
            for (const auto& npc : simulation.npcs())
                if (npc.alive) { ++aliveNpcs; if (npc.hostile) ++aliveHostiles; }
            std::printf(
                "[HUD] throttle %.0f%% speed %.0f m/s cell (%.0f,%.0f,%.0f) rocks %zu planet %.0f m sun %.0f m mode %s%s\n",
                flight.throttle * 100.0f, effectiveSpeed, cell.x, cell.y, cell.z,
                world.mountedAsteroidCount(), planetDist, sunDist,
                flight.mode == starforge::game::FlightMode::Ui ? "UI" : "FLIGHT",
                flight.paused ? " PAUSED" : "");
            std::printf(
                "[M15] shield %.0f hull %.0f NPCs %zu/%zu (hostiles %zu) target %s credits %d cargo %d system %s jump %.1fly missions %d%s\n",
                simulation.playerShield(), simulation.playerHull(),
                aliveNpcs, simulation.npcs().size(), aliveHostiles,
                targeting.hasSelection() ? targeting.selected()->id.c_str() : "NONE",
                simulation.credits(), simulation.cargoUsed(),
                simulation.currentSystem().c_str(), simulation.jumpRangeLy(),
                simulation.completedMissions(), simulation.isDocked() ? " DOCKED" : "");
            std::fflush(stdout);
        }

        // Mouse-trapping: Flight mode captures the cursor for steering;
        // UI mode / pause frees it for clicking.
        {
            const bool wantRelative =
                flight.mode == starforge::game::FlightMode::Flight && !flight.paused;
            if (wantRelative != lastRelativeMouse)
            {
                app->setRelativeMouseMode(wantRelative);
                lastRelativeMouse = wantRelative;
            }
        }

        // --- Rendering (camera-relative) ---
        // Chase camera follows the ship: eye sits behind and above the
        // ship, looking ahead down the forward vector. No astronomical
        // coordinates reach the GPU — everything is ship-relative.
        // M16 polish: each system gets a distinct look so jumps are visible.
        const auto visual = starforge::game::systemVisual(simulation.currentSystem());
        const auto ship = world.shipTransform();
        const starforge::math::Vec4f shipQuat{
            ship.orientation.x, ship.orientation.y, ship.orientation.z, ship.orientation.w};
        const starforge::math::Vec3f shipForward = toVec3f(forwardFromQuat(shipQuat));
        const starforge::math::Vec3f shipUp = toVec3f(upFromQuat(shipQuat));
        // Camera-relative offsets (ship at origin); scroll wheel zooms.
        // M17.5c: explosion camera shake is scaled by size and distance and
        // decays with the event, so it never accumulates permanently.
        const starforge::math::Vec3f baseEyeOffset = {
            -shipForward.x() * cameraDist + shipUp.x() * (cameraDist * 0.31f),
            -shipForward.y() * cameraDist + shipUp.y() * (cameraDist * 0.31f),
            -shipForward.z() * cameraDist + shipUp.z() * (cameraDist * 0.31f)};
        const auto shake = fxState.cameraShake(baseEyeOffset);
        const starforge::math::Vec3f eyeOffset = baseEyeOffset + shake;
        const starforge::math::Vec3f lookAhead = {
            shipForward.x() * 10.0f, shipForward.y() * 10.0f, shipForward.z() * 10.0f};

        const float aspect = static_cast<float>(size.width) / std::max(static_cast<float>(size.height), 1.0f);
        const auto view = starforge::math::lookAt(eyeOffset, lookAhead, shipUp);
        // Far plane covers the world-anchored planet (~63 km), the sun
        // (150 km away, plus its corona) and rocks (within 2.2 km), with
        // margin. The near plane stays tight so depth precision in the
        // debris field is not eaten by the far distance.
        const auto proj = starforge::math::perspectiveVulkan(cameraFov, aspect, 0.1f, 250000.0f);
        const auto viewProj = proj * view;
        const auto invViewProj = starforge::math::inverse(viewProj);
        // Ship sits at the ship-relative origin; lookAt already places it
        // 8 m ahead of the camera. Adding another translation would
        // double-shift it (review fix).
        const auto model = matFromQuat(shipQuat);

        starforge::Starfield::RenderContext starContext;
        starContext.viewProj = viewProj;
        starContext.invViewProj = invViewProj;
        starContext.time = time;
        starContext.clearColor = {.red = visual.nebulaColor[0] * 0.25f,
                                  .green = visual.nebulaColor[1] * 0.25f,
                                  .blue = visual.nebulaColor[2] * 0.25f,
                                  .alpha = 1.0f};
        if (flight.paused)
        {
            // Dark red tint while paused: visible without needing the console.
            starContext.clearColor = {.red = 0.25f, .green = 0.0f, .blue = 0.0f, .alpha = 1.0f};
        }

        // Flat billboard sun is disabled (intensity = 0.0f) in favor of the real 3D celestial sun (M15.0.7).
        starforge::Starfield::Params sunBillboardParams;
        sunBillboardParams.worldPosition = {-5000.0f, 2500.0f, -6000.0f};
        sunBillboardParams.radius = 800.0f;
        sunBillboardParams.intensity = 0.0f;   // billboard off; 3D sun is used instead
        sunBillboardParams.starIntensity = 1.0f; // stars remain visible

        starforge::Toon::Context toonContext;
        toonContext.viewProj = proj * view * model;
        toonContext.modelView = view * model;
        // Ship uses a fixed SHIP-LOCAL key light transformed by its full
        // modelView, so its cel shading does not slide as the ship turns.
        // (World-anchored objects like the station use the real sun instead.)
        const auto shipLight4 = (view * model) * starforge::math::Vec4f{
            0.4f, 0.5f, 0.75f, 0.0f};
        toonContext.lightDirectionView = starforge::math::normalize(
            starforge::math::Vec3f{shipLight4.x(), shipLight4.y(), shipLight4.z()});

        starforge::Toon::Params toonParams;
        toonParams.baseColor = {0.85f, 0.25f, 0.2f, 1.0f};
        toonParams.shadowColor = {0.2f, 0.05f, 0.3f, 1.0f};
        toonParams.bandCount = 3.0f;
        toonParams.rimStrength = 0.6f;
        toonParams.outlineWidth = 2.0f;

        // M16 polish: render every live NPC. Hostiles keep the brown/red
        // hull with a shield shell; neutral traders use a cooler cyan hull.
        struct NpcRender
        {
            starforge::Toon::Context context;
            starforge::Toon::Params params;
        };
        std::vector<NpcRender> npcRenders;
        for (const auto& npc : simulation.npcs())
        {
            if (!npc.alive) continue;
            // Orient the fighter toward the player so it reads as a ship,
            // not an axis-aligned box. Nose is -Z in object space.
            const starforge::math::Vec3f toward = starforge::math::normalize(
                starforge::math::Vec3f{-npc.position.x, -npc.position.y, -npc.position.z});
            const starforge::math::Vec3f worldUp{0.0f, 1.0f, 0.0f};
            starforge::math::Vec3f right = starforge::math::cross(toward, worldUp);
            right = starforge::math::length(right) > 1e-4f
                ? starforge::math::normalize(right) : starforge::math::Vec3f{1.0f, 0.0f, 0.0f};
            const auto correctedUp = starforge::math::cross(right, toward);
            constexpr float kNpcScale = 6.0f; // make small craft readable at range
            starforge::math::Mat4f hm(1.0f);
            hm.columns[0] = {right.x() * kNpcScale, right.y() * kNpcScale,
                             right.z() * kNpcScale, 0.0f};
            hm.columns[1] = {correctedUp.x() * kNpcScale, correctedUp.y() * kNpcScale,
                             correctedUp.z() * kNpcScale, 0.0f};
            hm.columns[2] = {-toward.x() * kNpcScale, -toward.y() * kNpcScale,
                             -toward.z() * kNpcScale, 0.0f};
            hm.columns[3] = {npc.position.x, npc.position.y, npc.position.z, 1.0f};
            NpcRender r;
            r.context.viewProj = viewProj * hm;
            r.context.modelView = view * hm;
            // Ship-local key light keeps NPC colours stable as they manoeuvre.
            const auto npcLight4 = (view * hm) * starforge::math::Vec4f{
                0.4f, 0.5f, 0.75f, 0.0f};
            r.context.lightDirectionView = starforge::math::normalize(
                starforge::math::Vec3f{npcLight4.x(), npcLight4.y(), npcLight4.z()});
            r.context.resolution = {static_cast<float>(size.width), static_cast<float>(size.height)};
            // M17.5d: faction look. Hull, the graphic ink outline (derived
            // from shadowColor in toon.slang), nav/emissive glow and engine
            // colour all use the same relation palette as the HUD.
            const auto faction = starforge::gameplay::ui_relation::color(npc.relation);
            r.params.baseColor = {faction.r, faction.g, faction.b, 1.0f};
            r.params.shadowColor = {faction.r * 0.22f, faction.g * 0.22f,
                                    faction.b * 0.22f, 1.0f};
            r.params.emissiveColor = {faction.r * 0.6f, faction.g * 0.6f,
                                      faction.b * 0.6f, 1.4f}; // HDR nav glow
            r.params.bandCount = 3.0f;
            r.params.rimStrength = 0.7f;
            r.params.outlineWidth = 1.5f;
            r.params.capabilities = npc.shield > 0.0f ? 2u : 0u; // fresnel shield
            r.params.fresnelColor = {faction.r, faction.g, faction.b, 0.45f};
            npcRenders.push_back(std::move(r));
        }

        // Visible combat feedback (M15.0.5): emissive muzzle flash while
        // firing and a fresnel shield bubble when the player is hit.
        // M17.5: all transient combat feedback (muzzle, bolts, impacts,
        // shield ripple and layered explosions) is now issued through the
        // single instanced HDR effect draw below.

        // --- Asteroid field (M15.0.3): procedural world-space field +
        // authored near cluster, drawn as cratered toon rocks.
        // The query radius matches the field's dissolve band exactly: every
        // rock the field generates inside the band has to reach the GPU, or
        // the ones the budget drops would pop back in while flying.
        const auto visibleRocks = world.visibleAsteroids(starforge::game::kRockFadeEnd);
        std::vector<const starforge::game::RawTransform*> sorted;
        sorted.reserve(visibleRocks.size());
        for (const auto& r : visibleRocks)
        {
            sorted.push_back(&r);
        }
        // The field is dense, so the draw budget has to cover the whole
        // dissolve band (roughly 8000 rocks); the far tier is two triangles
        // per impostor, and only the closest few hundred get the detailed
        // cratered mesh.
        constexpr std::size_t kMaxRocks = 16384;
        const std::size_t take = std::min(sorted.size(), kMaxRocks);
        std::partial_sort(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(take), sorted.end(),
                          [](const starforge::game::RawTransform* a, const starforge::game::RawTransform* b) {
                              const double da = a->position.x * a->position.x + a->position.y * a->position.y +
                                                a->position.z * a->position.z;
                              const double db = b->position.x * b->position.x + b->position.y * b->position.y +
                                                b->position.z * b->position.z;
                              return da < db;
                          });

        // --- Environment showcase (M15.0.4) ---
        // Nebula backdrop first (fullscreen FBM), then stars, then
        // 3D visitable sun (M15.0.7), then planet dish placeholder + ship + asteroids.
        starforge::Nebula::RenderContext nebContext;
        nebContext.viewProj = viewProj;
        nebContext.invViewProj = invViewProj;
        nebContext.cameraPosition = eyeOffset;
        nebContext.resolution = {static_cast<float>(size.width), static_cast<float>(size.height)};
        nebContext.time = time;

        starforge::Nebula::Params nebParams;
        nebParams.baseColor = {visual.nebulaColor[0], visual.nebulaColor[1],
                               visual.nebulaColor[2], visual.nebulaColor[3]};
        nebParams.density = 1.0f;
        nebParams.scattering = 0.45f;
        nebParams.time = time;

        // --- 3D Visitable Celestial Sun (M15.0.7) ---
        // Real 3D celestial mesh with M7 quadtree LOD (LargeObjectSetup),
        // Eddington limb darkening (1 - u(1 - μ)), and additive corona shell.
        // Anchored at world coordinates (~30 km from spawn); the core and
        // corona both sit inside the far plane so the whole body renders.
        starforge::Sun::RenderContext sunContext;
        sunContext.viewProj = viewProj;
        sunContext.cameraPosition = starforge::WorldPosition::fromMeters(
            ship.position.x + eyeOffset.x(),
            ship.position.y + eyeOffset.y(),
            ship.position.z + eyeOffset.z()).value_or(starforge::WorldPosition{});
        sunContext.resolution = {static_cast<float>(size.width), static_cast<float>(size.height)};
        sunContext.time = time;

        starforge::Sun::Params sun3DParams;
        sun3DParams.worldPosition = starforge::WorldPosition::fromMeters(
            kSunWorld.x, kSunWorld.y, kSunWorld.z).value_or(starforge::WorldPosition{});
        sun3DParams.radius = kSunRadius; // 1.3 km celestial photosphere radius
        sun3DParams.coronaRadiusMultiplier = kSunCoronaMultiplier; // Corona reaches out to 5.2 km
        sun3DParams.coreColor = {visual.sunCore[0], visual.sunCore[1],
                                 visual.sunCore[2], visual.sunCore[3]};
        sun3DParams.limbColor = {visual.sunLimb[0], visual.sunLimb[1],
                                 visual.sunLimb[2], visual.sunLimb[3]};
        sun3DParams.coronaColor = {visual.sunCorona[0], visual.sunCorona[1],
                                   visual.sunCorona[2], visual.sunCorona[3]};
        sun3DParams.limbDarkeningCoeff = 0.6f;
        sun3DParams.coronaIntensity = visual.coronaIntensity;
        sun3DParams.time = time;

        // M15.0.4 planet: WORLD-anchored (~63 km from spawn), computed
        // ship-relative each frame, rendered as a ray-sphere disc with a
        // projective depth write and a Fresnel atmosphere limb.
        constexpr starforge::game::RawVec3d kPlanetWorld{1067000.0, 8000.0, -60000.0};
        starforge::math::Vec3f planetRel{
            static_cast<float>(kPlanetWorld.x - ship.position.x),
            static_cast<float>(kPlanetWorld.y - ship.position.y),
            static_cast<float>(kPlanetWorld.z - ship.position.z)};
        const starforge::math::Vec3f stationRel{
            static_cast<float>(kStationWorld.x - ship.position.x),
            static_cast<float>(kStationWorld.y - ship.position.y),
            static_cast<float>(kStationWorld.z - ship.position.z)};
        starforge::Planet::RenderContext planetContext;
        planetContext.viewProj = viewProj;
        planetContext.invViewProj = invViewProj;
        planetContext.cameraPosition = eyeOffset;
        planetContext.resolution = {static_cast<float>(size.width), static_cast<float>(size.height)};
        planetContext.time = time;
        starforge::Planet::Params planetParams;
        planetParams.center = planetRel;
        planetParams.radius = visual.planetRadius;
        planetParams.baseColor = {visual.planetBase[0], visual.planetBase[1],
                                  visual.planetBase[2], visual.planetBase[3]};
        planetParams.shadowColor = {visual.planetShadow[0], visual.planetShadow[1],
                                    visual.planetShadow[2], visual.planetShadow[3]};
        planetParams.rimColor = {visual.planetRim[0], visual.planetRim[1],
                                 visual.planetRim[2], visual.planetRim[3]};
        // Light direction must be planet->sun (not ship->sun), otherwise the
        // terminator points the wrong way because the two bodies are far apart.
        planetParams.sunDirection = starforge::math::normalize(
            starforge::math::Vec3f{kSunWorld.x - kPlanetWorld.x,
                                   kSunWorld.y - kPlanetWorld.y,
                                   kSunWorld.z - kPlanetWorld.z});
        planetParams.fresnelPower = 3.5f;
        planetParams.rimStrength = 0.45f;
        planetParams.atmosphereRatio = 1.18f;
        planetParams.atmosphereColor = {0.35f, 0.6f, 1.0f, 1.0f};
        // The additive limb read as a second, hollow planet at some angles,
        // so it is disabled in the demo; the disc alone is unmistakably solid.
        planetParams.atmosphereIntensity = 0.0f;
        // ~250 s per revolution (halved from 0.05 rad/s).
        planetParams.spin = time * 0.025f;

        // M15.0.8/15.0.9 instanced asteroid field: build camera-relative
        // instances with a palette tint keyed by the rock seed/position.
        starforge::AsteroidField::RenderContext rockContext;
        rockContext.viewProj = viewProj;
        rockContext.projectionScale = {proj.columns[0][0], proj.columns[1][1]};
        rockContext.resolution = {static_cast<float>(size.width), static_cast<float>(size.height)};
        // Rock normals are in ship-relative world space (not view space), so
        // pass the real direction to the sun; backlit faces go dark.
        rockContext.sunDirection = starforge::math::normalize(
            starforge::math::Vec3f{kSunWorld.x - ship.position.x,
                                   kSunWorld.y - ship.position.y,
                                   kSunWorld.z - ship.position.z});
        rockContext.cameraPosition = eyeOffset;
        // Close rocks get the detailed cratered mesh; everything beyond
        // this uses the cheap impostor.
        rockContext.lodDistance = static_cast<float>(starforge::game::kRockFadeStart);
        rockContext.outlineWidthPixels = 1.2f;
        rockContext.outline = true;
        std::vector<starforge::AsteroidField::Instance> rockInstances;
        rockInstances.reserve(sorted.size());
        for (const auto* rock : sorted)
        {
            const double rdist = std::sqrt(rock->position.x * rock->position.x +
                                           rock->position.y * rock->position.y +
                                           rock->position.z * rock->position.z);
            if (rdist > starforge::game::kRockFadeEnd) break;
            // Stable per-entity seed: never derived from camera-relative
            // position, which changes as the ship flies and caused flicker.
            // The palette follows the reference art: warm tan, rust red,
            // neutral basalt grey and cold ice blue. All four are kept
            // fairly dark - the shader multiplies them by the light term,
            // so a mid-grey albedo ends up as white rock.
            const int palette = static_cast<int>(rock->seed % 4);
            // Darker, higher-contrast families: the reference rocks are
            // charcoal / iron-rust / ochre, not bright pastel pebbles. The
            // shader multiplies by the light term, so keep the albedo low.
            const float tints[4][3] = {
                {0.38f, 0.30f, 0.22f}, // ochre sandstone
                {0.40f, 0.20f, 0.12f}, // rust iron
                {0.20f, 0.21f, 0.23f}, // basalt charcoal
                {0.27f, 0.33f, 0.44f}}; // slate blue
            starforge::AsteroidField::Instance instance;
            instance.position = {static_cast<float>(rock->position.x),
                                 static_cast<float>(rock->position.y),
                                 static_cast<float>(rock->position.z)};
            instance.scale = rock->scale;
            instance.rotation = {rock->orientation.x, rock->orientation.y,
                                 rock->orientation.z, rock->orientation.w};
            instance.tint = {tints[palette][0], tints[palette][1], tints[palette][2], 1.0f};
            instance.seed = rock->seed; // stable shape/tint across frames
            // Dissolve factor so the field edge never pops.
            instance.fade = rock->fade;
            rockInstances.push_back(instance);
        }
        starforge::Hud::Params hudParams;
        hudParams.panelX = 16.0f;
        hudParams.panelY = 16.0f;
        hudParams.panelWidth = 200.0f;
        hudParams.panelHeight = 96.0f;
        hudParams.portraitX = 28.0f;
        hudParams.portraitY = 28.0f;
        hudParams.portraitWidth = 56.0f;
        hudParams.portraitHeight = 56.0f;
        hudParams.panelColor = {0.06f, 0.10f, 0.20f, 1.0f};
        hudParams.outlineColor = {0.02f, 0.02f, 0.04f, 1.0f};
        hudParams.accentColor = {0.95f, 0.65f, 0.15f, 1.0f};
        // Live readouts: shield / hull / cargo.
        const float flightBars[3] = {
            std::clamp(simulation.playerShield() / 100.0f, 0.0f, 1.0f),
            std::clamp(simulation.playerHull() / 100.0f, 0.0f, 1.0f),
            std::clamp(static_cast<float>(simulation.cargoUsed()) / 30.0f, 0.0f, 1.0f)};
        std::copy_n(flightBars, 3, hudParams.barValues);

        // UI mode: a larger trade/combat panel with status bars.
        starforge::Hud::Params uiParams = hudParams;
        uiParams.panelX = static_cast<float>(size.width) * 0.5f - 240.0f;
        uiParams.panelY = static_cast<float>(size.height) * 0.5f - 160.0f;
        uiParams.panelWidth = 480.0f;
        uiParams.panelHeight = 320.0f;
        uiParams.portraitX = uiParams.panelX + 20.0f;
        uiParams.portraitY = uiParams.panelY + 20.0f;
        uiParams.portraitWidth = 96.0f;
        uiParams.portraitHeight = 96.0f;
        uiParams.panelColor = {0.08f, 0.14f, 0.26f, 1.0f};
        uiParams.accentColor = {0.35f, 0.85f, 0.55f, 1.0f};
        // Credits / cargo / completed missions.
        const float uiBars[3] = {
            std::clamp(static_cast<float>(simulation.credits()) / 2000.0f, 0.0f, 1.0f),
            std::clamp(static_cast<float>(simulation.cargoUsed()) / 30.0f, 0.0f, 1.0f),
            std::clamp(static_cast<float>(simulation.completedMissions()) / 2.0f, 0.0f, 1.0f)};
        std::copy_n(uiBars, 3, uiParams.barValues);

        // Composition order: starfield base (opaque stars), then nebula
        // additive over it, then 3D celestial sun (opaque core + additive corona),
        // then planet/ship/rocks depth-tested.
        //
        // The toon renderer keeps a per-frame draw-data buffer. Without this
        // reset it counts draws cumulatively for the whole session and keeps
        // replacing the buffer underneath frames that are still in flight,
        // which faults the GPU.
        toon->beginFrame();
        // M17.5: engine plumes are continuous state, not events. Derive them
        // from the ship pose AFTER the simulation step, then advance all
        // effect pools once so plumes, cores and event sparks share the
        // same frame's transform (no one-frame lag during fast turns).
        starforge::math::Vec3f engineLeft{};
        starforge::math::Vec3f engineRight{};
        float enginePower = 0.0f;
        {
            const auto shipRotation = matFromQuat(shipQuat);
            const auto toWorld = [&](float x, float y, float z) {
                const auto v = shipRotation * starforge::math::Vec4f{x, y, z, 1.0f};
                return starforge::math::Vec3f{v.x(), v.y(), v.z()};
            };
            const float power = std::clamp(flight.throttle * (flight.boost ? 1.9f : 1.0f),
                                           0.0f, 1.0f);
            engineLeft = toWorld(-0.42f, 0.02f, 2.12f);
            engineRight = toWorld(0.42f, 0.02f, 2.12f);
            enginePower = power;
            fxState.setEngines(
                engineLeft, engineRight,
                toWorld(0.0f, 0.0f, 1.0f),
                starforge::math::Vec4f{0.12f, 0.55f, 1.0f, 1.0f},
                power, flight.boost, time);
        }
        fxState.update(frameDt);

        // Punctual lights for the toon materials: the engine nozzles plus the
        // brightest combat flashes, converted to view space (the shader's
        // lighting space). Fixed capacity - no heap allocation per frame.
        std::array<starforge::Toon::Light, 8> toonLights{};
        std::size_t toonLightCount = 0;
        {
            const auto toView = [&](const starforge::math::Vec3f& worldPos) {
                const auto v = view * starforge::math::Vec4f{worldPos.x(), worldPos.y(),
                                                             worldPos.z(), 1.0f};
                return starforge::math::Vec3f{v.x(), v.y(), v.z()};
            };
            const auto addLight = [&](const starforge::math::Vec3f& worldPos,
                                      const starforge::math::Vec4f& color, float radius) {
                if (toonLightCount >= toonLights.size()) return;
                auto& light = toonLights[toonLightCount++];
                light.positionView = toView(worldPos);
                light.radius = radius;
                light.color = color;
            };
            if (enginePower > 0.02f)
            {
                const float intensity = 0.8f + 1.4f * enginePower;
                addLight(engineLeft, {0.2f, 0.55f, 1.0f, intensity}, 9.0f);
                addLight(engineRight, {0.2f, 0.55f, 1.0f, intensity}, 9.0f);
            }
            // Explosions and shock rings become short-lived lights so combat
            // illuminates the hull instead of only drawing additive glow.
            for (const auto& fx : fxState.instances())
            {
                if (toonLightCount >= toonLights.size()) break;
                if (fx.kind != starforge::CombatFx::Kind::Fireball &&
                    fx.kind != starforge::CombatFx::Kind::Ring)
                    continue;
                const float energy = fx.color.w() * fx.fade;
                if (energy < 0.5f) continue;
                addLight(fx.position, {fx.color.x(), fx.color.y(), fx.color.z(), energy},
                         std::max(6.0f, fx.radius * 3.0f));
            }
            toon->setLights(std::span<const starforge::Toon::Light>(toonLights.data(),
                                                                   toonLightCount));
        }

        // --- Sun shadows ---------------------------------------------------
        // Depth-only caster pass per cascade, recorded before the scene pass.
        // The player ship is the caster for now; every toon draw receives.
        starforge::Renderer::SunShadowFrame shadowFrame;
        shadowFrame.cameraView = view;
        shadowFrame.sunDirection = starforge::math::normalize(
            starforge::math::Vec3f{kSunWorld.x - ship.position.x,
                                   kSunWorld.y - ship.position.y,
                                   kSunWorld.z - ship.position.z});
        shadowFrame.fovYRadians = cameraFov;
        shadowFrame.aspect = aspect;
        shadowFrame.record = [&](starforge::FrameContext& fc) {
            if (!shipModel.loaded) return;
            for (const auto& part : shipModel.parts)
            {
                const auto& mesh = part.lods[shipModel.activeLod];
                toon->recordShadow(
                    fc, makeToonParams(part.material, starforge::MaterialVariant::Default), mesh,
                    model);
            }
        };

        auto frame = renderer->renderFrame(starContext.clearColor, [&](starforge::FrameContext& fc) {
            starfield->record(fc, starContext, sunBillboardParams);
            nebula->record(fc, nebContext, nebParams);
            sun->record(fc, sunContext, sun3DParams);
            planet->record(fc, planetContext, planetParams);
            // M17: authored hero ship (material variant + streamed mip + LOD).
            if (shipModel.loaded)
            {
                auto variant = starforge::MaterialVariant::Default;
                if (simulation.playerHull() < 50.0f)
                    variant = starforge::MaterialVariant::Damaged;
                else if (simulation.playerShield() < 25.0f)
                    variant = starforge::MaterialVariant::Shielded;
                // Targeting (T) is purely a HUD/UI concern: never recolour the
                // ship just because a target was locked.
                for (const auto& part : shipModel.parts)
                {
                    const auto& mesh = part.lods[shipModel.activeLod];
                    toon->recordMesh(fc, toonContext, makeToonParams(part.material, variant), mesh);
                }
            }
            else
                toon->record(fc, toonContext, toonParams);

            // M17: authored station at a fixed sector position.
            if (stationModel.loaded)
            {
                starforge::math::Mat4f stationModel4(1.0f);
                // Bring the outpost into view: scaled up and ahead of the
                // ship instead of a speck 1.2 km off to the side.
                constexpr float kStationScale = 10.0f;
                stationModel4.columns[0][0] = kStationScale;
                stationModel4.columns[1][1] = kStationScale;
                stationModel4.columns[2][2] = kStationScale;
                stationModel4.columns[3] = {stationRel.x(), stationRel.y(), stationRel.z(), 1.0f};
                starforge::Toon::Context stationContext;
                stationContext.viewProj = viewProj * stationModel4;
                stationContext.modelView = view * stationModel4;
                // World sun rotated into view space: stable for a world-anchored
                // object regardless of which way the ship is pointing.
                const starforge::math::Vec3f stationSunWorld = starforge::math::normalize(
                    starforge::math::Vec3f{kSunWorld.x - ship.position.x,
                                           kSunWorld.y - ship.position.y,
                                           kSunWorld.z - ship.position.z});
                const auto stationSun4 = view * starforge::math::Vec4f{
                    stationSunWorld.x(), stationSunWorld.y(), stationSunWorld.z(), 0.0f};
                stationContext.lightDirectionView = starforge::math::normalize(
                    starforge::math::Vec3f{stationSun4.x(), stationSun4.y(), stationSun4.z()});
                stationContext.resolution = toonContext.resolution;
                for (const auto& part : stationModel.parts)
                {
                    const auto& mesh = part.lods[stationModel.activeLod];
                    auto params = makeToonParams(part.material,
                                                 starforge::MaterialVariant::Default);
                    if (part.material.name == "station-beacons")
                    {
                        // Smooth red navigation flash on the OPAQUE toon path.
                        // The additive glow pipeline skips depth writes and
                        // backface culling, which made overlapping lamps pile
                        // into a pink scribble and hide behind the pods.
                        // Modulate every ramp stop so the lamp stays red from
                        // any angle, including its shadow side.
                        const float pulse = 0.5f + 0.5f * std::sin(time * 2.3f);
                        const float blink = 0.12f + 0.88f * pulse * pulse;
                        params.capabilities &= ~1u; // never the additive pass
                        // Every ramp stop is the SAME red: a navigation lamp is
                        // self-lit, so outward faces in shadow must stay just
                        // as bright as faces pointing at the key light.
                        const starforge::math::Vec4f lampColor{
                            blink, 0.10f * blink, 0.05f * blink, 1.0f};
                        params.baseColor = lampColor;
                        params.shadowColor = lampColor;
                        params.midColor = lampColor; // w=1 -> custom ramp stop
                        params.emissiveColor = {0.0f, 0.0f, 0.0f, 0.0f};
                        params.outlineWidth = 0.0f;
                    }
                    toon->recordMesh(fc, stationContext, params, mesh);
                }
            }
            // One instanced additive draw for every transient combat effect.
            {
                starforge::CombatFx::RenderContext fxContext;
                fxContext.viewProj = viewProj;
                // Billboards must follow the VIEW basis, not the hull's: the
                // chase camera sits above and behind the ship and pitches
                // down, so its up/right differ from the ship rotation.
                // Rows of the view matrix are the camera axes in world space.
                fxContext.cameraRight = {view.columns[0][0], view.columns[1][0],
                                         view.columns[2][0], 0.0f};
                fxContext.cameraUp = {view.columns[0][1], view.columns[1][1],
                                      view.columns[2][1], 0.0f};
                fxContext.resolution = {static_cast<float>(size.width),
                                        static_cast<float>(size.height)};
                fxContext.cameraPosition = eyeOffset;
                const auto& fxInstances = fxState.instances();
                combatFx->record(fc, fxContext, fxInstances.data(),
                                 static_cast<std::uint32_t>(fxInstances.size()));
            }

            if (npcFighter)
                for (const auto& r : npcRenders)
                    toon->recordMesh(fc, r.context, r.params, *npcFighter);
            else
                for (const auto& r : npcRenders) toon->record(fc, r.context, r.params);

            // M17.5: target portrait. Render the locked contact's own mesh
            // into a small sub-viewport of the HDR scene - NPC fighters and
            // the station alike - so the target panel shows what you are
            // actually looking at, not just two numbers. The sub-viewport
            // writes a near depth so the portrait draws in front of the
            // world; the UI panel leaves this area unfilled.
            const auto* portraitSelection = targeting.selected();
            if (portraitSelection)
            {
                const starforge::game::NpcInfo* portraitNpc = nullptr;
                for (const auto& npc : simulation.npcs())
                    if (npc.alive && npc.id == portraitSelection->id)
                    {
                        portraitNpc = &npc;
                        break;
                    }
                const bool stationPortrait = portraitSelection->id == "station-a" &&
                                             stationModel.loaded;
                const bool fighterPortrait = portraitNpc != nullptr &&
                                             npcFighter.has_value();
                if (fighterPortrait || stationPortrait)
                {
                    const float panelX = std::max(8.0f, static_cast<float>(size.width) - 510.0f);
                    const float panelY = 18.0f;
                    const float portraitX = panelX + 8.0f;
                    const float portraitY = panelY + 10.0f;
                    const float portraitW = 130.0f;
                    const float portraitH = 130.0f;
                    const float screenW = static_cast<float>(size.width);
                    const float screenH = static_cast<float>(size.height);
                    const float sx = portraitW / screenW * 2.0f;
                    const float sy = portraitH / screenH * 2.0f;
                    const float ox = ((portraitX + portraitW * 0.5f) / screenW) * 2.0f - 1.0f;
                    const float oy = 1.0f - ((portraitY + portraitH * 0.5f) / screenH) * 2.0f;

                    auto subViewport = starforge::math::Mat4f(1.0f);
                    subViewport.columns[0] = {sx, 0.0f, 0.0f, 0.0f};
                    subViewport.columns[1] = {0.0f, sy, 0.0f, 0.0f};
                    subViewport.columns[2] = {0.0f, 0.0f, 0.001f, 0.0f};
                    subViewport.columns[3] = {ox, oy, 0.01f, 1.0f};

                    // 3/4 view of the target. The station is roughly 2.5x
                    // the fighter's native size, so shrink it to frame both
                    // similarly inside the square window.
                    const auto orbit = time * 0.6f;
                    const auto portraitEye = starforge::math::Vec3f{
                        std::sin(orbit) * 10.0f, 4.0f, std::cos(orbit) * 10.0f};
                    const auto portraitView = starforge::math::lookAt(portraitEye,
                        starforge::math::Vec3f{0.0f, 0.0f, 0.0f},
                        starforge::math::Vec3f{0.0f, 1.0f, 0.0f});
                    const auto portraitProj = starforge::math::perspectiveVulkan(
                        0.8f, portraitW / portraitH, 0.1f, 100.0f);
                    auto portraitModel = starforge::math::Mat4f(1.0f);
                    const float modelScale = stationPortrait ? 0.42f : 1.15f;
                    portraitModel.columns[0][0] = portraitModel.columns[1][1] =
                        portraitModel.columns[2][2] = modelScale;
                    const auto modelView = portraitView * portraitModel;

                    starforge::Toon::Context portraitContext;
                    portraitContext.viewProj = subViewport * portraitProj * modelView;
                    portraitContext.modelView = modelView;
                    const auto lightView = modelView * starforge::math::Vec4f{0.4f, 0.6f, 0.8f, 0.0f};
                    portraitContext.lightDirectionView = starforge::math::normalize(
                        starforge::math::Vec3f{lightView.x(), lightView.y(), lightView.z()});
                    // Outline width is expressed in these units; using the full
                    // screen size here would make the ink 6-10x too thick
                    // relative to the shrunken silhouette.
                    portraitContext.resolution = {portraitW, portraitH};

                    if (fighterPortrait)
                    {
                        starforge::Toon::Params portraitParams;
                        const auto faction = starforge::gameplay::ui_relation::color(
                            portraitSelection->relation);
                        // Render brighter than final: the UI pass lays a 50%
                        // dark veil over the portrait window to mute the
                        // space background, so the ship is pre-boosted.
                        portraitParams.baseColor = {faction.r * 1.9f, faction.g * 1.9f,
                                                     faction.b * 1.9f, 1.0f};
                        portraitParams.shadowColor = {faction.r * 0.5f, faction.g * 0.5f,
                                                       faction.b * 0.5f, 1.0f};
                        portraitParams.emissiveColor = {faction.r * 1.9f, faction.g * 1.9f,
                                                         faction.b * 1.9f, 3.4f};
                        portraitParams.outlineWidth = 1.2f;
                        portraitParams.bandCount = 3.0f;
                        portraitParams.rimStrength = 0.6f;
                        toon->recordMesh(fc, portraitContext, portraitParams, *npcFighter);
                    }
                    else
                    {
                        for (const auto& part : stationModel.parts)
                        {
                            auto params = makeToonParams(part.material,
                                starforge::MaterialVariant::Default);
                            // Same veil compensation as the fighter portrait.
                            params.baseColor = {params.baseColor.x() * 1.9f,
                                                params.baseColor.y() * 1.9f,
                                                params.baseColor.z() * 1.9f, 1.0f};
                            params.shadowColor = {params.shadowColor.x() * 0.6f,
                                                  params.shadowColor.y() * 0.6f,
                                                  params.shadowColor.z() * 0.6f, 1.0f};
                            params.emissiveColor = {params.emissiveColor.x() * 1.9f,
                                                    params.emissiveColor.y() * 1.9f,
                                                    params.emissiveColor.z() * 1.9f,
                                                    3.0f};
                            if (part.material.name == "station-beacons")
                            {
                                // Navigation lamps stay self-lit red from
                                // every angle, just like in the world view.
                                const starforge::math::Vec4f lamp{1.0f, 0.10f, 0.05f, 1.0f};
                                params.baseColor = lamp;
                                params.shadowColor = lamp;
                                params.midColor = lamp;
                                params.emissiveColor = {lamp.x(), lamp.y(), lamp.z(), 2.5f};
                                params.outlineWidth = 0.0f;
                            }
                            toon->recordMesh(fc, portraitContext, params,
                                             part.lods[stationModel.activeLod]);
                        }
                    }
                }
            }
            // One instanced draw (+ outline + impostor tiers) replaces the
            // old 64 per-rock Toon draws (M15.0.9).
            rockField->record(fc, rockContext, rockInstances.data(),
                              static_cast<std::uint32_t>(rockInstances.size()));

        }, [&](starforge::FrameContext& fc) {
            // M16.5 flight HUD + targeting reticle (toon canvas, one draw).
            // This runs in the post-tonemap pass so UI stays in 8-bit space.
            uiCanvas->clear();
            const float hudScale = 3.0f;
            const float cx = static_cast<float>(size.width) * 0.5f;
            const float cy = static_cast<float>(size.height) * 0.5f;
            uiCanvas->addPanel({.x = 16.0f, .y = 16.0f, .w = 430.0f, .h = 212.0f,
                                .outlineWidth = 2.0f,
                                .fillColor = {0.05f, 0.09f, 0.18f, 0.85f},
                                .accentColor = {0.4f, 0.8f, 1.0f, 1.0f}});
            const auto hudText = [&](float tx, float ty, const char* label, float value) {
                char buffer[48];
                std::snprintf(buffer, sizeof(buffer), "%s %.0f", label, value);
                uiCanvas->addText({.x = tx, .y = ty, .scale = hudScale,
                                   .color = {0.85f, 0.95f, 1.0f, 1.0f}, .text = buffer});
            };
            hudText(28.0f, 24.0f, "THROTTLE", flight.throttle * 100.0f);
            hudText(28.0f, 48.0f, "SPEED", starforge::game::targetSpeed(flight));
            if constexpr (kShowFps)
                hudText(300.0f, 24.0f, "FPS", displayFps);
            // Shield / hull readouts live inside their bars.
            const float shield = simulation.playerShield();
            const float hull = simulation.playerHull();
            uiCanvas->addBar({.x = 28.0f, .y = 80.0f, .w = 350.0f, .h = 24.0f,
                              .value = shield / 100.0f,
                              .fillColor = {0.2f, 0.6f, 1.0f, 1.0f}});
            char shieldLabel[32];
            std::snprintf(shieldLabel, sizeof(shieldLabel), "SHIELD %.0f", shield);
            uiCanvas->addText({.x = 34.0f, .y = 83.0f, .scale = hudScale,
                               .color = {0.02f, 0.05f, 0.1f, 1.0f}, .text = shieldLabel});
            // Hull bar colour tracks remaining health.
            const starforge::math::Vec4f hullColor =
                hull >= 75.0f ? starforge::math::Vec4f{0.2f, 0.9f, 0.4f, 1.0f}
              : hull >= 50.0f ? starforge::math::Vec4f{0.95f, 0.9f, 0.2f, 1.0f}
              : hull >= 25.0f ? starforge::math::Vec4f{1.0f, 0.55f, 0.15f, 1.0f}
                              : starforge::math::Vec4f{1.0f, 0.2f, 0.2f, 1.0f};
            uiCanvas->addBar({.x = 28.0f, .y = 112.0f, .w = 350.0f, .h = 24.0f,
                              .value = hull / 100.0f, .fillColor = hullColor});
            char hullLabel[32];
            std::snprintf(hullLabel, sizeof(hullLabel), "HULL %.0f", hull);
            uiCanvas->addText({.x = 34.0f, .y = 115.0f, .scale = hudScale,
                               .color = {0.02f, 0.05f, 0.1f, 1.0f}, .text = hullLabel});
            hudText(28.0f, 148.0f, "CREDITS", static_cast<float>(simulation.credits()));
            hudText(28.0f, 178.0f, "CARGO", static_cast<float>(simulation.cargoUsed()));
            uiCanvas->addText({.x = 28.0f, .y = 202.0f, .scale = 1.0f,
                               .color = {0.55f, 0.9f, 1.0f, 1.0f},
                               .text = "SYSTEM: " + simulation.currentSystem() +
                                       " - " + visual.description});
            char assetStatus[160];
            std::snprintf(assetStatus, sizeof(assetStatus),
                          "ASSETS ship %zu/station %zu parts  LOD %zu/%zu  MIP %zu",
                          shipModel.parts.size(), stationModel.parts.size(),
                          shipModel.activeLod, stationModel.activeLod,
                          shipModel.parts.empty() ? 0 : shipModel.parts.front().activeMip);
            uiCanvas->addText({.x = 28.0f, .y = 214.0f, .scale = 1.0f,
                               .color = {0.6f, 0.85f, 0.7f, 1.0f}, .text = assetStatus});

            // Crosshair: four strokes + centre dot, all around screen centre.
            const auto reticle = starforge::math::Vec4f{1.0f, 1.0f, 1.0f, 0.95f};
            uiCanvas->addRect({.x = cx - 20.0f, .y = cy - 1.0f, .w = 12.0f, .h = 2.0f, .color = reticle});
            uiCanvas->addRect({.x = cx + 8.0f, .y = cy - 1.0f, .w = 12.0f, .h = 2.0f, .color = reticle});
            uiCanvas->addRect({.x = cx - 1.0f, .y = cy - 20.0f, .w = 2.0f, .h = 12.0f, .color = reticle});
            uiCanvas->addRect({.x = cx - 1.0f, .y = cy + 8.0f, .w = 2.0f, .h = 12.0f, .color = reticle});
            uiCanvas->addRect({.x = cx - 2.0f, .y = cy - 2.0f, .w = 4.0f, .h = 4.0f, .color = reticle});
            // --- M17.5a relationship + targeting HUD ---------------------
            // Relation drives colour AND shape in world markers, radar and
            // the target panel, so friend/foe survives colour blindness and
            // reads when a hull is only a few pixels across.
            using Relation = starforge::gameplay::ui_relation::Relation;
            using namespace starforge::gameplay;
            const auto uiColor = [](const ui_relation::Color& c, float alpha = 1.0f) {
                return starforge::math::Vec4f{c.r, c.g, c.b, alpha};
            };

            const float hudW = static_cast<float>(size.width);
            const float hudH = static_cast<float>(size.height);

            // Project a camera-relative world point into screen pixels.
            struct HudProjection
            {
                float x = 0.0f, y = 0.0f, ndcX = 0.0f, ndcY = 0.0f;
                float w = 0.0f;
                bool valid = false;
            };
            const auto projectHud = [&](const starforge::math::Vec3f& pos) {
                HudProjection out;
                const auto clip = viewProj * starforge::math::Vec4f{pos.x(), pos.y(), pos.z(), 1.0f};
                out.w = clip.w();
                if (clip.w() <= 1e-3f) return out;
                out.ndcX = clip.x() / clip.w();
                out.ndcY = clip.y() / clip.w();
                out.x = (out.ndcX * 0.5f + 0.5f) * hudW;
                out.y = (0.5f - out.ndcY * 0.5f) * hudH;
                out.valid = true;
                return out;
            };

            const auto drawRelationMarker = [&](float mx, float my, float half,
                                                Relation relation, float alpha, float converge = 1.0f) {
                const auto col = uiColor(ui_relation::color(relation), alpha);
                for (const auto& q : ui_shapes::relationMarkerQuads(
                         ui_relation::shape(relation), mx, my, half, converge))
                {
                    uiCanvas->addRect({.x = q.quad.x0, .y = q.quad.y0,
                                       .w = q.quad.x1 - q.quad.x0,
                                       .h = q.quad.y1 - q.quad.y0, .color = col});
                }
            };

            const auto* selectedContact = targeting.selected();
            // A locked contact is self-contained data, NOT an NPC lookup:
            // stations and other non-NPC contacts must stay targetable.
            struct TrackedTarget
            {
                starforge::math::Vec3f position{};
                starforge::math::Vec3f velocity{};
                Relation relation = Relation::Neutral;
                bool hostile = false;
            };
            std::optional<TrackedTarget> tracked;
            if (selectedContact)
            {
                tracked = TrackedTarget{
                    {selectedContact->position.x, selectedContact->position.y,
                     selectedContact->position.z},
                    {selectedContact->velocity.x, selectedContact->velocity.y,
                     selectedContact->velocity.z},
                    selectedContact->relation, selectedContact->hostile};
            }
            else
            {
                // No lock: cue the hostile nearest the reticle. Use the
                // ship-local contacts (same convention as T), never the
                // world-space -Z shortcut that broke after turning.
                float bestAlign = 0.0f;
                for (const auto& c : targeting.contacts())
                {
                    if (!c.hostile || c.direction.z <= 0.0f) continue;
                    if (c.direction.z > bestAlign)
                    {
                        bestAlign = c.direction.z;
                        tracked = TrackedTarget{
                            {c.position.x, c.position.y, c.position.z},
                            {c.velocity.x, c.velocity.y, c.velocity.z},
                            c.relation, c.hostile};
                    }
                }
            }

            if (tracked)
            {
                const Relation relation = tracked->relation;
                const auto relationColor = ui_relation::color(relation);
                const bool isSelected = selectedContact != nullptr;
                const float alpha = isSelected ? 1.0f : 0.45f;
                const auto project = projectHud({tracked->position.x(),
                                                 tracked->position.y(),
                                                 tracked->position.z()});
                const auto viewDir = view * starforge::math::Vec4f{
                    tracked->position.x(), tracked->position.y(),
                    tracked->position.z(), 0.0f};
                const auto arrow = ui_targeting::edgeArrow(
                    {viewDir.x(), viewDir.y(), viewDir.z()},
                    project.ndcX, project.ndcY, hudW, hudH, 56.0f);

                if (project.valid && !arrow.behind &&
                    project.x > 20.0f && project.x < hudW - 20.0f &&
                    project.y > 20.0f && project.y < hudH - 20.0f)
                {
                    // Lock-on brackets converge over 0.25 s with a flash.
                    const float converge = isSelected ? targeting.lockProgress() : 0.0f;
                    drawRelationMarker(project.x, project.y, 25.0f, relation, alpha, converge);
                    if (isSelected && converge > 0.0f && converge < 1.0f)
                    {
                        const float flash = std::sin(converge * 3.14159265f);
                        drawRelationMarker(project.x, project.y, 25.0f + flash * 8.0f,
                                           relation, flash * 0.7f, 1.0f);
                    }

                    // Lead pip: where to aim for a moving target.
                    if (isSelected && selectedContact)
                    {
                        const auto p = ui_targeting::Vec3{tracked->position.x(),
                                                          tracked->position.y(),
                                                          tracked->position.z()};
                        const auto v = ui_targeting::Vec3{
                            tracked->velocity.x() - shipForward.x() * starforge::game::targetSpeed(flight),
                            tracked->velocity.y() - shipForward.y() * starforge::game::targetSpeed(flight),
                            tracked->velocity.z() - shipForward.z() * starforge::game::targetSpeed(flight)};
                        const auto solution = ui_targeting::solveLead(p, v, 600.0f);
                        if (solution.valid && solution.time < 2.0f)
                        {
                            const auto pip = projectHud({solution.aim.x, solution.aim.y,
                                                         solution.aim.z});
                            if (pip.valid)
                            {
                                const auto pipColor = uiColor(relationColor, 0.9f);
                                uiCanvas->addRect({.x = pip.x - 6.0f, .y = pip.y - 1.0f,
                                                   .w = 12.0f, .h = 2.0f, .color = pipColor});
                                uiCanvas->addRect({.x = pip.x - 1.0f, .y = pip.y - 6.0f,
                                                   .w = 2.0f, .h = 12.0f, .color = pipColor});
                            }
                        }
                    }
                }
                else if (!arrow.onScreen)
                {
                    // Edge arrow with distance; flipped for targets behind.
                    // Uses the same relation colour as the world marker.
                    const auto arrowColor = uiColor(relationColor, 1.0f);
                    const float a = arrow.angle;
                    const float ux = std::cos(a), uy = std::sin(a);
                    const float px = arrow.x, py = arrow.y;
                    uiCanvas->addRect({.x = px - ux * 16.0f - 3.0f,
                                       .y = py - uy * 16.0f - 3.0f,
                                       .w = 6.0f, .h = 6.0f, .color = arrowColor});
                    uiCanvas->addRect({.x = px - uy * 9.0f - 2.0f,
                                       .y = py + ux * 9.0f - 2.0f,
                                       .w = 4.0f, .h = 4.0f, .color = arrowColor});
                    uiCanvas->addRect({.x = px + uy * 9.0f - 2.0f,
                                       .y = py - ux * 9.0f - 2.0f,
                                       .w = 4.0f, .h = 4.0f, .color = arrowColor});
                    char edgeText[40];
                    std::snprintf(edgeText, sizeof(edgeText), "%s %s %.0fm",
                                  arrow.behind ? "BEHIND" : "TARGET",
                                  ui_relation::label(relation), selectedContact
                                      ? selectedContact->distance : 0.0f);
                    const float textX = std::clamp(px - 80.0f, 8.0f, hudW - 168.0f);
                    uiCanvas->addText({.x = textX, .y = std::clamp(py + 16.0f, 8.0f, hudH - 20.0f),
                                       .scale = 1.0f, .color = arrowColor, .text = edgeText});
                }

                // Crosshair turn cue: shortest way to turn, fades on alignment.
                if (isSelected)
                {
                    const auto cue = ui_targeting::turnCue(
                        {viewDir.x(), viewDir.y(), viewDir.z()});
                    if (cue.visible)
                    {
                        const float ca = cue.angle;
                        const float rx = cx + std::cos(ca) * 34.0f;
                        const float ry = cy - std::sin(ca) * 34.0f;
                        const auto cueColor = uiColor(relationColor, cue.strength * 0.9f);
                        uiCanvas->addRect({.x = rx - 3.0f, .y = ry - 3.0f,
                                           .w = 6.0f, .h = 6.0f, .color = cueColor});
                    }
                }

                // Target panel: a portrait of the locked contact on the left
                // (rendered into the HDR pass) plus name/faction/range and
                // shield/hull bars on the right. NPC ships and the station
                // share the identical layout. The portrait area is left
                // unfilled here so the rendered model shows through.
                if (isSelected && selectedContact)
                {
                    const float px = std::max(8.0f, hudW - 510.0f);
                    const float py = 18.0f;
                    const bool npcPortrait = std::any_of(simulation.npcs().begin(),
                        simulation.npcs().end(), [&](const auto& npc) {
                            return npc.alive && npc.id == selectedContact->id;
                        });
                    const bool stationPortrait = selectedContact->id == "station-a" &&
                                                 stationModel.loaded;
                    const bool hasPortrait = npcPortrait || stationPortrait;
                    // One geometry for every contact: portrait window on the
                    // left, stats panel on the right.
                    const float statsX = px + 146.0f;
                    const float statsW = 354.0f;
                    const float textX = statsX + 14.0f; // 14px inset from the panel rim
                    const float barX = statsX + 12.0f;
                    const float barW = statsW - 26.0f;
                    uiCanvas->addPanel({.x = statsX, .y = py + 10.0f,
                                        .w = statsW, .h = 130.0f,
                                        .outlineWidth = 1.5f,
                                        .fillColor = {0.04f, 0.08f, 0.14f, 0.88f},
                                        .outlineColor = uiColor(relationColor, 0.9f),
                                        .accentColor = uiColor(relationColor, 1.0f)});
                    if (hasPortrait)
                    {
                        // Half-opaque backing mutes the space behind the
                        // model without hiding it; the portrait was rendered
                        // brighter in HDR to compensate for this veil.
                        uiCanvas->addRect({.x = px + 8.0f, .y = py + 10.0f,
                                           .w = 130.0f, .h = 130.0f,
                                           .color = {0.02f, 0.04f, 0.07f, 0.5f}});
                        // Four thin strokes frame the portrait.
                        const auto frameColor = uiColor(relationColor, 0.9f);
                        uiCanvas->addRect({.x = px + 8.0f, .y = py + 10.0f,
                                           .w = 130.0f, .h = 1.5f, .color = frameColor});
                        uiCanvas->addRect({.x = px + 8.0f, .y = py + 138.5f,
                                           .w = 130.0f, .h = 1.5f, .color = frameColor});
                        uiCanvas->addRect({.x = px + 8.0f, .y = py + 10.0f,
                                           .w = 1.5f, .h = 130.0f, .color = frameColor});
                        uiCanvas->addRect({.x = px + 136.5f, .y = py + 10.0f,
                                           .w = 1.5f, .h = 130.0f, .color = frameColor});
                        uiCanvas->addText({.x = px + 10.0f, .y = py + 144.0f,
                                           .scale = 1.0f, .color = frameColor,
                                           .text = "TARGET VIEW"});
                    }
                    char title[96];
                    std::snprintf(title, sizeof(title), "%.20s  [%s]",
                                  selectedContact->name.c_str(),
                                  ui_relation::label(selectedContact->relation));
                    // Every string is inset from the panel rim so glyphs never
                    // touch the border (glyphs render downward from their y).
                    uiCanvas->addText({.x = textX, .y = py + 18.0f, .scale = 1.0f,
                                       .color = uiColor(relationColor), .text = title});
                    char rangeText[40];
                    std::snprintf(rangeText, sizeof(rangeText), "RANGE %.0f m%s",
                                  selectedContact->distance,
                                  targeting.locked() ? "  LOCKED" : "");
                    uiCanvas->addText({.x = textX, .y = py + 42.0f, .scale = 1.0f,
                                       .color = {0.65f, 0.82f, 0.92f, 1.0f},
                                       .text = rangeText});
                    uiCanvas->addBar({.x = barX, .y = py + 62.0f,
                                      .w = barW, .h = 12.0f,
                                      .value = std::clamp(selectedContact->shield / 100.0f, 0.0f, 1.0f),
                                      .fillColor = {0.25f, 0.7f, 1.0f, 1.0f},
                                      .trackColor = {0.12f, 0.18f, 0.26f, 1.0f}});
                    uiCanvas->addText({.x = barX + 4.0f, .y = py + 63.0f, .scale = 1.0f,
                                       .color = {0.02f, 0.05f, 0.10f, 1.0f}, .text = "SHIELD"});
                    uiCanvas->addBar({.x = barX, .y = py + 86.0f,
                                      .w = barW, .h = 12.0f,
                                      .value = std::clamp(selectedContact->hull / 100.0f, 0.0f, 1.0f),
                                      .fillColor = uiColor(relationColor),
                                      .trackColor = {0.12f, 0.18f, 0.26f, 1.0f}});
                    uiCanvas->addText({.x = barX + 4.0f, .y = py + 87.0f, .scale = 1.0f,
                                       .color = {0.02f, 0.05f, 0.10f, 1.0f}, .text = "HULL"});
                    if (targeting.lockProgress() > 0.0f)
                        uiCanvas->addBar({.x = barX, .y = py + 118.0f,
                                          .w = barW, .h = 6.0f,
                                          .value = targeting.lockProgress(),
                                          .fillColor = uiColor(relationColor)});
                }
            }

            // Contact markers: every NPC gets a relation-shaped cue. Hostiles
            // are always marked; friendlies/neutrals are marked beyond hull
            // visibility range so the field is readable at a glance.
            for (const auto& npc : simulation.npcs())
            {
                if (!npc.alive) continue;
                if (targeting.selected() && targeting.selected()->id == npc.id) continue;
                const auto project = projectHud({npc.position.x, npc.position.y, npc.position.z});
                if (!project.valid || project.x < 8.0f || project.x > hudW - 8.0f ||
                    project.y < 8.0f || project.y > hudH - 8.0f) continue;
                const float range = std::sqrt(npc.position.x * npc.position.x +
                                              npc.position.y * npc.position.y +
                                              npc.position.z * npc.position.z);
                if (!npc.hostile && range < 150.0f) continue;
                drawRelationMarker(project.x, project.y, npc.hostile ? 7.0f : 6.0f,
                                   npc.relation, 0.9f);
                char contactLabel[32];
                std::snprintf(contactLabel, sizeof(contactLabel), "%s %.0fm",
                              ui_relation::label(npc.relation), range);
                uiCanvas->addText({.x = project.x + 10.0f, .y = project.y - 5.0f, .scale = 1.0f,
                                   .color = uiColor(ui_relation::color(npc.relation), 0.9f),
                                   .text = contactLabel});
            }

            // Proximity station prompt: appears within 1 km, above Comms.
            if (!flight.paused && !chatActive && !stationOpen &&
                stationRangeMetres < 1000.0)
            {
                const auto prompt = starforge::game::stationPromptRect(
                    static_cast<float>(size.width), static_cast<float>(size.height));
                uiCanvas->addPanel({.x = prompt.panel.x, .y = prompt.panel.y,
                                    .w = prompt.panel.w, .h = prompt.panel.h,
                                    .outlineWidth = 1.5f,
                                    .fillColor = {0.06f, 0.12f, 0.16f, 0.92f},
                                    .accentColor = {0.95f, 0.75f, 0.25f, 1.0f}});
                char promptText[96];
                std::snprintf(promptText, sizeof(promptText),
                              "STATION A  %.0f m  -  SELECT ACTION", stationRangeMetres);
                uiCanvas->addText({.x = prompt.panel.x + 10.0f, .y = prompt.panel.y + 6.0f,
                                   .scale = 1.0f, .color = {1.0f, 0.9f, 0.5f, 1.0f},
                                   .text = promptText});
                for (const auto& [id, label, hot] : {
                         std::tuple<const char*, const char*, bool>{
                             "prompt:dock", "<DOCK>", uiState.hovered("prompt:dock")},
                         std::tuple<const char*, const char*, bool>{
                             "prompt:chat", "<CHAT>", uiState.hovered("prompt:chat")}})
                {
                    const auto& rect = std::string(id) == "prompt:dock" ? prompt.dock : prompt.chat;
                    uiCanvas->addPanel({.x = rect.x, .y = rect.y, .w = rect.w, .h = rect.h,
                                        .outlineWidth = 1.0f,
                                        .fillColor = hot
                                            ? starforge::math::Vec4f{0.25f, 0.45f, 0.3f, 1.0f}
                                            : starforge::math::Vec4f{0.10f, 0.2f, 0.28f, 1.0f}});
                    uiCanvas->addText({.x = rect.x + 42.0f, .y = rect.y + 7.0f, .scale = 2.0f,
                                       .color = {0.95f, 0.98f, 1.0f, 1.0f}, .text = label});
                }
            }

            // M16.7: comms panel is ALWAYS visible bottom-left with a full
            // scrollable history and an always-present chat input box. Combat
            // alerts go to toasts only (top-centre), so they are not doubled.
            {
                const float commsX = 16.0f;
                const float commsY = static_cast<float>(size.height) - 232.0f;
                constexpr std::size_t kCommsLines = 7;
                uiCanvas->addPanel({.x = commsX, .y = commsY, .w = 420.0f, .h = 216.0f,
                                    .outlineWidth = 2.0f,
                                    .fillColor = {0.04f, 0.08f, 0.14f, 0.9f},
                                    .accentColor = {0.35f, 0.8f, 1.0f, 1.0f}});
                uiCanvas->addText({.x = commsX + 10.0f, .y = commsY + 14.0f, .scale = 2.0f,
                                   .color = {0.4f, 0.9f, 1.0f, 1.0f},
                                   .text = chatActive ? "COMMS  [CHAT]" : "COMMS"});
                if (comms.scrolledUp())
                {
                    uiCanvas->addText({.x = commsX + 250.0f, .y = commsY + 14.0f, .scale = 1.0f,
                                       .color = {1.0f, 0.85f, 0.4f, 1.0f},
                                       .text = "PgUp/PgDn - history"});
                }
                const auto& messages = comms.messages();
                const auto [first, last] = comms.visibleRange(kCommsLines);
                std::size_t row = 0;
                for (std::size_t i = first; i < last; ++i)
                {
                    const auto& msg = messages[i];
                    if (msg.channel == starforge::game::CommsChannel::Combat) continue;
                    std::string text = msg.sender + ": " + msg.text;
                    // Panel is 420 px wide with a 10 px inset; at scale 2 a
                    // glyph cell is 12 px, so 32 chars is the safe maximum.
                    if (text.size() > 32) text.resize(32);
                    const float ly = commsY + 32.0f + static_cast<float>(row++) * 19.0f;
                    const auto lc = msg.channel == starforge::game::CommsChannel::Trade
                        ? starforge::math::Vec4f{0.3f, 1.0f, 0.6f, 1.0f}
                        : msg.channel == starforge::game::CommsChannel::Local
                            ? starforge::math::Vec4f{1.0f, 0.95f, 0.7f, 1.0f}
                            : starforge::math::Vec4f{0.75f, 0.9f, 1.0f, 1.0f};
                    uiCanvas->addText({.x = commsX + 10.0f, .y = ly, .scale = 2.0f,
                                       .color = lc, .text = text});
                }
                // Always-visible chat input box. Enter toggles it; type to
                // talk to sector traffic (canned replies until chat AI lands).
                const float inputY = commsY + 178.0f;
                uiCanvas->addRect({.x = commsX + 8.0f, .y = inputY, .w = 404.0f, .h = 28.0f,
                                   .color = chatActive
                                       ? starforge::math::Vec4f{0.10f, 0.28f, 0.34f, 1.0f}
                                       : starforge::math::Vec4f{0.07f, 0.13f, 0.20f, 1.0f}});
                std::string entry = chatActive
                    ? (textEntry.prompt() + textEntry.text())
                    : std::string("> press ENTER to chat");
                if (chatActive && static_cast<int>(time * 2.0f) % 2 == 0) entry += "_";
                if (entry.size() > 32) entry = entry.substr(entry.size() - 32);
                uiCanvas->addText({.x = commsX + 14.0f, .y = inputY + 6.0f, .scale = 2.0f,
                                   .color = chatActive
                                       ? starforge::math::Vec4f{0.6f, 1.0f, 0.8f, 1.0f}
                                       : starforge::math::Vec4f{0.5f, 0.65f, 0.75f, 1.0f},
                                   .text = entry});
            }

            // M16.6: navigation radar (bottom-right) + destination readout.
            {
                const float kRadarRange = radarRange;
                constexpr float kRadarRadius = 110.0f;
                const float rx = static_cast<float>(size.width) - 256.0f;
                const float ry = static_cast<float>(size.height) - 256.0f;
                const float ccx = rx + 120.0f;
                const float ccy = ry + 128.0f;
                uiCanvas->addPanel({.x = rx, .y = ry, .w = 240.0f, .h = 240.0f,
                                    .outlineWidth = 2.0f,
                                    .fillColor = {0.04f, 0.08f, 0.14f, 0.85f}});
                const starforge::math::Vec4f ringColor{0.15f, 0.35f, 0.5f, 1.0f};
                for (float r : {kRadarRadius * 0.5f, kRadarRadius})
                {
                    uiCanvas->addRect({.x = ccx - r, .y = ccy - 1.0f, .w = 2.0f * r, .h = 1.0f, .color = ringColor});
                    uiCanvas->addRect({.x = ccx - r, .y = ccy + r - 1.0f, .w = 2.0f * r, .h = 1.0f, .color = ringColor});
                    uiCanvas->addRect({.x = ccx - 1.0f, .y = ccy - r, .w = 1.0f, .h = 2.0f * r, .color = ringColor});
                    uiCanvas->addRect({.x = ccx + r - 1.0f, .y = ccy - r, .w = 1.0f, .h = 2.0f * r, .color = ringColor});
                }
                const auto radarColor = [&](starforge::game::RadarKind kind) -> starforge::math::Vec4f {
                    using Faction = starforge::gameplay::ui_relation::Relation;
                    switch (kind)
                    {
                    case starforge::game::RadarKind::Hostile: return uiColor(ui_relation::color(Faction::Hostile));
                    case starforge::game::RadarKind::Ally:    return uiColor(ui_relation::color(Faction::Ally));
                    case starforge::game::RadarKind::Neutral: return uiColor(ui_relation::color(Faction::Neutral));
                    case starforge::game::RadarKind::Planet:  return {0.2f, 0.55f, 1.0f, 1.0f};
                    case starforge::game::RadarKind::Station: return {0.3f, 1.0f, 0.6f, 1.0f};
                    default:                                  return {0.7f, 0.7f, 0.7f, 1.0f};
                    }
                };
                // M16 polish: continuous rotating sweep + an expanding ping
                // every few seconds, so the radar reads as an active scanner.
                {
                    const float sweep = time * 1.7f;
                    const float sweepUx = std::cos(sweep), sweepUy = std::sin(sweep);
                    const starforge::math::Vec4f sweepColor{0.2f, 0.9f, 0.7f, 0.55f};
                    for (int i = 1; i <= 22; ++i)
                    {
                        const float t = static_cast<float>(i) / 22.0f * kRadarRadius;
                        uiCanvas->addRect({.x = ccx + sweepUx * t - 1.0f,
                                           .y = ccy + sweepUy * t - 1.0f,
                                           .w = 2.0f, .h = 2.0f, .color = sweepColor});
                    }
                    const float ping = std::fmod(time, 3.0f) / 3.0f;
                    const float pingR = 12.0f + ping * (kRadarRadius - 12.0f);
                    const starforge::math::Vec4f pingColor{0.3f, 1.0f, 0.8f,
                                                            (1.0f - ping) * 0.45f};
                    for (int i = 0; i < 24; ++i)
                    {
                        const float a = static_cast<float>(i) / 24.0f * 6.2831853f;
                        uiCanvas->addRect({.x = ccx + std::cos(a) * pingR - 1.0f,
                                           .y = ccy + std::sin(a) * pingR - 1.0f,
                                           .w = 3.0f, .h = 3.0f, .color = pingColor});
                    }
                }
                // Contacts arrive as camera-relative WORLD offsets. Rotate
                // them into the ship's local basis so a 180 turn moves them
                // from behind to ahead on the radar.
                const auto shipBasis = matFromQuat(shipQuat);
                const starforge::math::Vec3f shipRight{shipBasis.columns[0][0],
                                                       shipBasis.columns[0][1],
                                                       shipBasis.columns[0][2]};
                const auto shipForwardWorld = forwardFromQuat(shipQuat);
                const starforge::math::Vec3f shipForward{
                    static_cast<float>(shipForwardWorld.x()),
                    static_cast<float>(shipForwardWorld.y()),
                    static_cast<float>(shipForwardWorld.z())};
                const auto plotWorld = [&](const char* id, float wx, float wy, float wz,
                                           starforge::game::RadarKind kind) {
                    const auto [localX, localF] = starforge::game::toShipLocal(
                        {wx, wy, wz}, {shipRight.x(), shipRight.y(), shipRight.z()},
                        {shipForward.x(), shipForward.y(), shipForward.z()});
                    const auto p = starforge::game::projectRadar(
                        {id, localX, localF, kind}, kRadarRange, kRadarRadius);
                    if (!p.visible) return;
                    const bool threat = kind == starforge::game::RadarKind::Hostile;
                    const float dotSize = threat ? 5.0f : 3.0f;
                    uiCanvas->addRect({.x = ccx + p.x - dotSize * 0.5f,
                                       .y = ccy + p.y - dotSize * 0.5f,
                                       .w = dotSize, .h = dotSize, .color = radarColor(kind)});
                };
                plotWorld("planet", planetRel.x(), planetRel.y(), planetRel.z(),
                          starforge::game::RadarKind::Planet);
                plotWorld("station-a", stationRel.x(), stationRel.y(), stationRel.z(),
                          starforge::game::RadarKind::Station);
                for (const auto& npc : simulation.npcs())
                    if (npc.alive)
                        plotWorld(npc.id.c_str(), npc.position.x, npc.position.y,
                                  npc.position.z,
                                  npc.relation == starforge::gameplay::ui_relation::Relation::Ally
                                      ? starforge::game::RadarKind::Ally
                                      : (npc.hostile ? starforge::game::RadarKind::Hostile
                                                     : starforge::game::RadarKind::Neutral));
                int radarRocks = 0;
                for (const auto* rock : sorted)
                {
                    if (radarRocks++ >= 12) break; // keep the radar readable
                    plotWorld("rock", static_cast<float>(rock->position.x),
                              static_cast<float>(rock->position.y),
                              static_cast<float>(rock->position.z),
                              starforge::game::RadarKind::Rock);
                }
                // Selected target wears a yellow bracket on the radar, so it
                // is obvious which blip is locked (no target = no bracket).
                if (const auto* target = targeting.selected())
                {
                    float wx = 400.0f, wy = 0.0f, wz = -1200.0f;
                    for (const auto& npc : simulation.npcs())
                        if (npc.alive && npc.id == target->id)
                        {
                            wx = npc.position.x; wy = npc.position.y; wz = npc.position.z;
                            break;
                        }
                    const auto [lx, lf] = starforge::game::toShipLocal(
                        {wx, wy, wz}, {shipRight.x(), shipRight.y(), shipRight.z()},
                        {shipForward.x(), shipForward.y(), shipForward.z()});
                    const auto tp = starforge::game::projectRadar(
                        {target->id, lx, lf, starforge::game::RadarKind::Station},
                        kRadarRange, kRadarRadius);
                    if (tp.visible)
                    {
                        const starforge::math::Vec4f marker{1.0f, 0.92f, 0.25f, 1.0f};
                        const float bx = ccx + tp.x, by = ccy + tp.y;
                        uiCanvas->addRect({.x = bx - 8.0f, .y = by - 8.0f, .w = 6.0f, .h = 2.0f, .color = marker});
                        uiCanvas->addRect({.x = bx + 2.0f, .y = by - 8.0f, .w = 6.0f, .h = 2.0f, .color = marker});
                        uiCanvas->addRect({.x = bx - 8.0f, .y = by + 6.0f, .w = 6.0f, .h = 2.0f, .color = marker});
                        uiCanvas->addRect({.x = bx + 2.0f, .y = by + 6.0f, .w = 6.0f, .h = 2.0f, .color = marker});
                    }
                }
                uiCanvas->addRect({.x = ccx - 2.0f, .y = ccy - 2.0f, .w = 4.0f, .h = 4.0f,
                                   .color = {1.0f, 1.0f, 1.0f, 1.0f}}); // player
                char radarLabel[32];
                std::snprintf(radarLabel, sizeof(radarLabel), "RADAR %.1fkm (+/-)",
                              radarRange / 1000.0f);
                uiCanvas->addText({.x = rx + 8.0f, .y = ry + 12.0f, .scale = 2.0f,
                                   .color = {0.6f, 0.9f, 1.0f, 1.0f}, .text = radarLabel});
                // Selected-target navigation readout, placed directly ABOVE
                // the radar. BRG is degrees clockwise from straight ahead.
                if (const auto* target = targeting.selected())
                {
                    float wx = 400.0f, wy = 0.0f, wz = -1200.0f; // station fallback
                    for (const auto& npc : simulation.npcs())
                        if (npc.alive && npc.id == target->id)
                        {
                            wx = npc.position.x;
                            wy = npc.position.y;
                            wz = npc.position.z;
                            break;
                        }
                    const auto [localX, localF] = starforge::game::toShipLocal(
                        {wx, wy, wz}, {shipRight.x(), shipRight.y(), shipRight.z()},
                        {shipForward.x(), shipForward.y(), shipForward.z()});
                    const auto p = starforge::game::projectRadar(
                        {target->id, localX, localF, starforge::game::RadarKind::Station},
                        kRadarRange, kRadarRadius);
                    char nav[96];
                    std::snprintf(nav, sizeof(nav), "NAV TGT %s  %.0fm  BRG %.0fdeg",
                                  target->id.c_str(), p.distance, p.bearing);
                    uiCanvas->addText({.x = rx + 4.0f, .y = ry - 26.0f,
                                       .scale = 2.0f,
                                       .color = {0.8f, 0.95f, 1.0f, 1.0f}, .text = nav});
                }
                else
                {
                    // Short enough to fit the radar width at scale 1.
                    uiCanvas->addText({.x = rx + 4.0f, .y = ry - 26.0f, .scale = 1.0f,
                                       .color = {0.45f, 0.6f, 0.7f, 1.0f},
                                       .text = "T lock  R nearest  TAB cycle"});
                }
            }
            // Station trade / mission interface (opened via dock prompt only).
            if (stationOpen && flight.mode == starforge::game::FlightMode::Ui)
            {
                const auto panel = starforge::game::stationPanelRect(
                    static_cast<float>(size.width), static_cast<float>(size.height));
                uiCanvas->addPanel({.x = panel.x, .y = panel.y, .w = panel.w, .h = panel.h,
                                    .outlineWidth = 2.0f,
                                    .fillColor = {0.06f, 0.11f, 0.2f, 0.92f},
                                    .accentColor = {0.95f, 0.7f, 0.2f, 1.0f}});
                uiCanvas->addText({.x = panel.x + 14.0f, .y = panel.y + 16.0f, .scale = 2.0f,
                                   .color = {0.9f, 0.95f, 1.0f, 1.0f}, .text = "STATION A"});
                // Two tabs: Trading and Missions.
                for (const auto& tab : {
                         std::tuple<StationTab, float, const char*, bool>{
                             StationTab::Trade, panel.x + 18.0f, "TRADING",
                             stationTab == StationTab::Trade},
                         std::tuple<StationTab, float, const char*, bool>{
                             StationTab::Missions, panel.x + 176.0f, "MISSIONS",
                             stationTab == StationTab::Missions}})
                {
                    const auto tabX = std::get<1>(tab);
                    const bool active = std::get<3>(tab);
                    uiCanvas->addPanel({.x = tabX, .y = panel.y + 50.0f,
                                        .w = 150.0f, .h = 28.0f, .outlineWidth = 1.0f,
                                        .fillColor = active
                                            ? starforge::math::Vec4f{0.18f, 0.38f, 0.42f, 1.0f}
                                            : starforge::math::Vec4f{0.08f, 0.15f, 0.24f, 1.0f},
                                        .accentColor = active
                                            ? starforge::math::Vec4f{0.4f, 1.0f, 0.8f, 1.0f}
                                            : starforge::math::Vec4f{0.3f, 0.5f, 0.7f, 1.0f}});
                    uiCanvas->addText({.x = tabX + 14.0f, .y = panel.y + 57.0f, .scale = 2.0f,
                                       .color = active
                                           ? starforge::math::Vec4f{0.9f, 1.0f, 0.95f, 1.0f}
                                           : starforge::math::Vec4f{0.5f, 0.7f, 0.85f, 1.0f},
                                       .text = std::get<2>(tab)});
                }
                char status[96];
                std::snprintf(status, sizeof(status), "CR %.0f  ORE %d  %s",
                              static_cast<float>(simulation.credits()),
                              simulation.cargoCount("ore"),
                              simulation.isDocked() ? "DOCKED" : "APPROACH");
                uiCanvas->addText({.x = panel.x + 14.0f, .y = panel.y + 40.0f, .scale = 1.0f,
                                   .color = {0.6f, 0.9f, 0.7f, 1.0f}, .text = status});
                // Quest status so the haul mission is discoverable/completable.
                std::string quest;
                if (simulation.missionCompleted("haul-ore"))
                    quest = "HAUL: complete (+500cr, range 2.0ly)";
                else if (simulation.missionActive("haul-ore"))
                    quest = "HAUL: deliver 10 ore to station-b, then COMPLETE";
                else
                    quest = "HAUL: accept contract to begin";
                uiCanvas->addText({.x = panel.x + 14.0f, .y = panel.y + 364.0f, .scale = 1.0f,
                                   .color = {1.0f, 0.85f, 0.45f, 1.0f}, .text = quest});
                for (const auto& button : starforge::game::stationButtons())
                {
                    // "dock" is intentionally omitted: the Trading view is
                    // only reachable after docking, so a DOCK button is noise.
                    const bool onTrade = button.id == "buy-5" || button.id == "sell-5" ||
                                         button.id == "undock";
                    const bool always = button.id == "close";
                    if (!always && (stationTab == StationTab::Trade ? !onTrade : onTrade))
                        continue;
                    const bool hot = uiState.hovered(button.id);
                    uiCanvas->addPanel({.x = panel.x + button.x, .y = panel.y + button.y,
                                        .w = button.w, .h = button.h, .outlineWidth = 1.5f,
                                        .fillColor = hot ? starforge::math::Vec4f{0.2f, 0.45f, 0.3f, 1.0f}
                                                         : starforge::math::Vec4f{0.1f, 0.2f, 0.32f, 1.0f},
                                        .outlineColor = {0.02f, 0.04f, 0.08f, 1.0f},
                                        .accentColor = {0.95f, 0.7f, 0.2f, 1.0f}});
                    uiCanvas->addText({.x = panel.x + button.x + 8.0f,
                                       .y = panel.y + button.y + 10.0f, .scale = 2.0f,
                                       .color = {0.95f, 0.98f, 1.0f, 1.0f}, .text = button.label});
                }
            }

            // M16.9: toast notifications (top-centre, transient).
            {
                const auto& active = toasts.messages();
                const float tx = static_cast<float>(size.width) * 0.5f - 160.0f;
                for (std::size_t i = 0; i < active.size() && i < 3; ++i)
                {
                    uiCanvas->addPanel({.x = tx, .y = 20.0f + static_cast<float>(i) * 32.0f,
                                        .w = 320.0f, .h = 28.0f, .outlineWidth = 1.5f,
                                        .fillColor = {0.25f, 0.1f, 0.06f, 0.9f},
                                        .accentColor = {1.0f, 0.6f, 0.15f, 1.0f}});
                    uiCanvas->addText({.x = tx + 10.0f, .y = 25.0f + static_cast<float>(i) * 32.0f,
                                       .scale = 2.0f,
                                       .color = {1.0f, 0.85f, 0.4f, 1.0f},
                                       .text = active[i].text});
                }
            }

            // M16.9: sci-fi sector chart with a separate info column.
            if (mapVisible)
            {
                const auto layout = starforge::game::mapLayout(
                    static_cast<float>(size.width), static_cast<float>(size.height),
                    simulation.currentSystem(), simulation.jumpRangeLy());
                const auto& ms = layout.mapSection;
                const auto& is = layout.infoSection;
                uiCanvas->addPanel({.x = layout.panel.x, .y = layout.panel.y,
                                    .w = layout.panel.w, .h = layout.panel.h,
                                    .outlineWidth = 2.0f,
                                    .fillColor = {0.02f, 0.04f, 0.09f, 0.96f},
                                    .accentColor = {0.3f, 0.8f, 1.0f, 1.0f}});

                // Header strip + section captions.
                uiCanvas->addRect({.x = layout.panel.x + 2.0f, .y = layout.panel.y + 34.0f,
                                   .w = layout.panel.w - 4.0f, .h = 2.0f,
                                   .color = {0.15f, 0.4f, 0.55f, 1.0f}});
                uiCanvas->addText({.x = layout.panel.x + 14.0f, .y = layout.panel.y + 14.0f,
                                   .scale = 2.0f, .color = {0.5f, 0.9f, 1.0f, 1.0f},
                                   .text = "SECTOR CHART"});
                uiCanvas->addText({.x = is.x + 4.0f, .y = ms.y + 4.0f, .scale = 1.0f,
                                   .color = {0.5f, 0.85f, 1.0f, 1.0f},
                                   .text = "DESTINATION DATA"});

                // Chart backdrop: deterministic star dots + nav grid.
                const starforge::math::Vec4f starColor{0.45f, 0.7f, 0.85f, 0.5f};
                for (int i = 0; i < 90; ++i)
                {
                    const float rx = std::fmod(static_cast<float>(i) * 0.6180339f, 1.0f);
                    const float ry = std::fmod(static_cast<float>(i) * 0.4142135f, 1.0f);
                    uiCanvas->addRect({.x = ms.x + rx * ms.w, .y = ms.y + ry * ms.h,
                                       .w = (i % 7 == 0) ? 2.0f : 1.0f,
                                       .h = (i % 7 == 0) ? 2.0f : 1.0f, .color = starColor});
                }
                const starforge::math::Vec4f gridColor{0.12f, 0.3f, 0.42f, 0.55f};
                for (float gx = ms.x; gx <= ms.x + ms.w; gx += 56.0f)
                    uiCanvas->addRect({.x = gx, .y = ms.y, .w = 1.0f, .h = ms.h, .color = gridColor});
                for (float gy = ms.y; gy <= ms.y + ms.h; gy += 56.0f)
                    uiCanvas->addRect({.x = ms.x, .y = gy, .w = ms.w, .h = 1.0f, .color = gridColor});
                // Dashed range rings around the current position.
                for (float r : {70.0f, 140.0f, 210.0f})
                {
                    for (int i = 0; i < 48; ++i)
                    {
                        if (i % 2) continue;
                        const float a = static_cast<float>(i) / 48.0f * 6.2831853f;
                        uiCanvas->addRect({.x = layout.centreX + std::cos(a) * r - 1.0f,
                                           .y = layout.centreY + std::sin(a) * r - 1.0f,
                                           .w = 2.0f, .h = 2.0f,
                                           .color = {0.18f, 0.45f, 0.6f, 0.6f}});
                    }
                }
                // Bright cyan corner brackets frame the chart.
                const starforge::math::Vec4f bracket{0.3f, 0.9f, 1.0f, 1.0f};
                for (const auto& c : {std::pair<float, float>{ms.x, ms.y},
                                      std::pair<float, float>{ms.x + ms.w, ms.y},
                                      std::pair<float, float>{ms.x, ms.y + ms.h},
                                      std::pair<float, float>{ms.x + ms.w, ms.y + ms.h}})
                {
                    const bool left = c.first < layout.centreX;
                    const bool top = c.second < layout.centreY;
                    uiCanvas->addRect({.x = left ? c.first : c.first - 22.0f,
                                       .y = c.second, .w = 22.0f, .h = 2.0f, .color = bracket});
                    uiCanvas->addRect({.x = c.first,
                                       .y = top ? c.second : c.second - 22.0f,
                                       .w = 2.0f, .h = 22.0f, .color = bracket});
                }

                // Glowing divider between chart and info column.
                uiCanvas->addRect({.x = layout.dividerX, .y = ms.y, .w = 2.0f, .h = ms.h,
                                   .color = {0.3f, 0.8f, 1.0f, 0.9f}});

                const starforge::math::Vec4f currentColor{0.25f, 1.0f, 0.5f, 1.0f};
                const starforge::math::Vec4f selectedColor{1.0f, 0.9f, 0.2f, 1.0f};
                const starforge::game::MapPoint* currentPoint = nullptr;
                const starforge::game::MapPoint* selectedPoint = nullptr;
                for (const auto& sys : layout.systems)
                {
                    if (sys.current) currentPoint = &sys.point;
                    if (sys.id == selectedSystem) selectedPoint = &sys.point;
                }

                // Slim dotted route between current and selected destination.
                if (currentPoint && selectedPoint && currentPoint != selectedPoint)
                {
                    for (int step = 0; step <= 60; ++step)
                    {
                        if (step % 3) continue;
                        const float t = static_cast<float>(step) / 60.0f;
                        const float px = layout.centreX + currentPoint->x +
                                         (selectedPoint->x - currentPoint->x) * t;
                        const float py = layout.centreY + currentPoint->y +
                                         (selectedPoint->y - currentPoint->y) * t;
                        uiCanvas->addRect({.x = px - 1.0f, .y = py - 1.0f, .w = 2.0f, .h = 2.0f,
                                           .color = {1.0f, 0.9f, 0.3f, 0.85f}});
                    }
                }

                // Systems: current = greenish, selection = yellow, others cool.
                for (const auto& sys : layout.systems)
                {
                    const auto dotColor = sys.current ? currentColor
                        : sys.id == selectedSystem ? selectedColor
                        : sys.point.reachable
                            ? starforge::math::Vec4f{0.3f, 0.8f, 1.0f, 1.0f}
                            : starforge::math::Vec4f{0.45f, 0.5f, 0.65f, 1.0f};
                    if (sys.current)
                    {
                        const float pulse = 10.0f + 2.0f * std::sin(time * 3.0f);
                        uiCanvas->addRect({.x = layout.centreX + sys.point.x - pulse,
                                           .y = layout.centreY + sys.point.y - 1.0f,
                                           .w = pulse * 2.0f, .h = 2.0f,
                                           .color = {currentColor.x(), currentColor.y(),
                                                     currentColor.z(), 0.5f}});
                        uiCanvas->addRect({.x = layout.centreX + sys.point.x - 1.0f,
                                           .y = layout.centreY + sys.point.y - pulse,
                                           .w = 2.0f, .h = pulse * 2.0f,
                                           .color = {currentColor.x(), currentColor.y(),
                                                     currentColor.z(), 0.5f}});
                    }
                    const float dot = sys.current || sys.id == selectedSystem ? 9.0f : 6.0f;
                    uiCanvas->addRect({.x = layout.centreX + sys.point.x - dot * 0.5f,
                                       .y = layout.centreY + sys.point.y - dot * 0.5f,
                                       .w = dot, .h = dot, .color = dotColor});
                    float lx = layout.centreX + sys.point.x + 10.0f;
                    float ly = layout.centreY + sys.point.y + 8.0f;
                    lx = std::clamp(lx, ms.x + 4.0f, ms.x + ms.w - 96.0f);
                    ly = std::clamp(ly, ms.y + 4.0f, ms.y + ms.h - 12.0f);
                    uiCanvas->addText({.x = lx, .y = ly, .scale = 1.0f,
                                       .color = dotColor, .text = sys.id});
                }

                // --- Information column (never overlaps the chart) ---
                const float ix = is.x + 8.0f;
                std::string dest = selectedSystem;
                if (dest.size() > 19) dest.resize(19);
                uiCanvas->addText({.x = ix, .y = is.y + 24.0f, .scale = 1.0f,
                                   .color = {0.55f, 0.75f, 0.9f, 1.0f}, .text = "SYSTEM"});
                uiCanvas->addText({.x = ix, .y = is.y + 38.0f, .scale = 2.0f,
                                   .color = selectedColor, .text = dest});
                const bool reachable = selectedPoint && selectedPoint->reachable;
                uiCanvas->addText({.x = ix, .y = is.y + 66.0f, .scale = 1.0f,
                                   .color = reachable
                                       ? starforge::math::Vec4f{0.3f, 1.0f, 0.6f, 1.0f}
                                       : starforge::math::Vec4f{1.0f, 0.5f, 0.3f, 1.0f},
                                   .text = reachable ? "IN JUMP RANGE" : "OUT OF RANGE"});
                if (selectedPoint)
                {
                    char dtext[48];
                    std::snprintf(dtext, sizeof(dtext), "DIST %.2f ly", selectedPoint->distance);
                    uiCanvas->addText({.x = ix, .y = is.y + 84.0f, .scale = 1.0f,
                                       .color = {0.7f, 0.85f, 0.95f, 1.0f}, .text = dtext});
                }
                uiCanvas->addText({.x = ix, .y = is.y + 116.0f, .scale = 1.0f,
                                   .color = {0.55f, 0.75f, 0.9f, 1.0f},
                                   .text = "OBJECTS IN SYSTEM"});
                const auto objects = starforge::game::sectorObjects(selectedSystem);
                std::size_t row = 0;
                for (const auto& obj : objects)
                {
                    std::string label = obj.kind + ": " + obj.id;
                    if (label.size() > 32) label.resize(32);
                    uiCanvas->addText({.x = ix, .y = is.y + 134.0f +
                                            static_cast<float>(row++) * 16.0f,
                                       .scale = 1.0f,
                                       .color = obj.kind == "hostile"
                                           ? starforge::math::Vec4f{1.0f, 0.4f, 0.3f, 1.0f}
                                           : starforge::math::Vec4f{0.8f, 0.92f, 1.0f, 1.0f},
                                       .text = label});
                }
                const bool jumpHot = uiState.hovered("map-jump");
                uiCanvas->addPanel({.x = layout.jumpButton.x, .y = layout.jumpButton.y,
                                    .w = layout.jumpButton.w, .h = layout.jumpButton.h,
                                    .outlineWidth = 1.5f,
                                    .fillColor = jumpHot
                                        ? starforge::math::Vec4f{0.25f, 0.5f, 0.35f, 1.0f}
                                        : starforge::math::Vec4f{0.12f, 0.24f, 0.38f, 1.0f},
                                    .accentColor = {0.3f, 1.0f, 0.6f, 1.0f}});
                const auto jumpLabel = starforge::game::jumpButtonLabel(
                    selectedSystem, simulation.currentSystem());
                uiCanvas->addText({.x = layout.jumpButton.x + 14.0f,
                                   .y = layout.jumpButton.y + 18.0f, .scale = 1.0f,
                                   .color = {0.95f, 0.98f, 1.0f, 1.0f}, .text = jumpLabel});
            }

            // M16.9: clickable pause menu with Quit.
            if (flight.paused)
            {
                const float px = static_cast<float>(size.width) * 0.5f - 110.0f;
                const float py = static_cast<float>(size.height) * 0.5f - 80.0f;
                uiCanvas->addPanel({.x = px, .y = py, .w = 220.0f, .h = 240.0f,
                                    .outlineWidth = 2.0f,
                                    .fillColor = {0.06f, 0.09f, 0.16f, 0.95f},
                                    .accentColor = {0.95f, 0.7f, 0.2f, 1.0f}});
                uiCanvas->addText({.x = px + 18.0f, .y = py + 14.0f, .scale = 3.0f,
                                   .color = {1.0f, 0.9f, 0.5f, 1.0f}, .text = "PAUSED"});
                for (const auto& button : starforge::game::menuButtons())
                {
                    const bool hot = uiState.hovered(button.id);
                    uiCanvas->addPanel({.x = px + button.x, .y = py + button.y,
                                        .w = button.w, .h = button.h, .outlineWidth = 1.5f,
                                        .fillColor = hot
                                            ? starforge::math::Vec4f{0.2f, 0.45f, 0.3f, 1.0f}
                                            : starforge::math::Vec4f{0.1f, 0.2f, 0.32f, 1.0f}});
                    uiCanvas->addText({.x = px + button.x + 10.0f,
                                       .y = py + button.y + 10.0f, .scale = 2.0f,
                                       .color = {0.95f, 0.98f, 1.0f, 1.0f},
                                       .text = button.label});
                }
                uiCanvas->addText({.x = px + 14.0f, .y = py + 216.0f, .scale = 1.0f,
                                   .color = {0.6f, 0.75f, 0.85f, 1.0f},
                                   .text = "P/Esc resume, T lock, M map"});
            }
            uiCanvas->record(fc);

        }, shadowFrame);
        if (!frame)
        {
            logError(frame.error().c_str());
            return EXIT_FAILURE;
        }
        if (*frame == starforge::Renderer::FrameResult::SwapchainOutOfDate)
        {
            needRecreate = true;
        }

        // Weapon feedback is event-driven through CombatFxState; no
        // polled placeholder remains here.
    }

    renderer->waitIdle();
    logInfo("Shutting down");
    return EXIT_SUCCESS;
}

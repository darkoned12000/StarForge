# ADR-0015: Cascaded sun shadow maps

- **Status:** Proposed (implementation started 2026-12-12)
- **Date:** 2026-12-12
- **Target milestone:** M19 pre-slice gate (roadmap "Engine improvement plan")
- **Supersedes:** none

## Context

Every object in the scene is lit by the toon bands alone: nothing casts a
shadow, so ships, stations and rocks float with no contact or occlusion. The
concept-art target (`screenshots/concept_art*.png`) relies heavily on cast
shadow and contrast. The rendering stack is camera-relative, reverse-Z,
dynamic-rendering Vulkan with BDA geometry, one scene record callback and a
separate UI callback; each facade owns its own pipelines.

A sun shadow requires a depth-only pass rendered from the sun's point of
view before the scene pass, casters recorded into that pass, and receivers
sampling the result. The public API currently has no concept for any of
those, which is why this is an API decision before it is an implementation.

## Decision

1. **Cascaded shadow maps for the sun.** Default three cascades, 2048² each,
   `D32_SFLOAT` array, practical split scheme (`lambda = 0.65`) over a
   configurable shadow distance (default 600 m). Cascades cover the near
   field; distant geometry keeps the existing unshadowed toon look, which is
   invisible at that screen size anyway.
2. **Reverse-Z orthographic light projection**, matching the engine
   convention (clear depth to 0, compare `GREATER`). Each cascade is fit to
   the bounding sphere of its frustum slice, which makes the extent
   rotation-stable and the texel size depend only on the slice distance.
3. **Texel snapping.** The light-space centre is quantized to whole shadow
   texels before building the light view matrix, so camera motion produces
   integer texel shifts instead of continuous re-rasterization (no shadow
   shimmer).
4. **The shadow pass is owned by the frame, casters are recorded by the
   consumer.** `Renderer::renderFrame` gains an optional shadow record
   callback that runs before the scene callback, once per cascade, with the
   shadow target bound and the cascade's light matrix available through
   `FrameContext`. The game explicitly lists casters - the scene callback is
   never replayed, because it also contains non-caster work (sky, UI,
   portraits) and side effects.
5. **Per-facade shadow entry points.** `Toon::recordShadow` and
   `AsteroidField::recordShadow` bind depth-only pipeline variants and
   compose `shadowViewProj * model`. The caller passes the object's model
   matrix (it already owns it); the facade does not try to recover it from
   `viewProj`/`modelView`.
6. **Receivers sample through one descriptor.** The shadow array is bound
   as a combined image sampler; per-cascade matrices travel through a BDA
   buffer because the toon push-constant block is already at 112 of the
   guaranteed 128 bytes. Cascade selection blends across a narrow band at
   each split to hide the transition.
7. **Filtering:** 3×3 PCF, with the shadow result folded into the toon ramp
   as another band step (hard-edged, matching the cel art) rather than a
   smooth multiplicative darkening.
8. **Fallback:** with no shadow callback, the descriptor is bound to a
   cleared depth array and the pass is skipped, so every existing consumer
   and golden is unchanged.

## Scope

- Casters (v1): toon meshes (ship, station, NPCs) and asteroid-field rocks.
- Receivers (v1): toon meshes and rock field. The planet keeps its own
  analytic lighting; the sun and nebula are background.
- Not casters: starfield, nebula, combat FX billboards (they are additive
  glow, not occluders).

## Alternatives considered

- **Single shadow map:** simpler, but either the near field is low-res or
  the far field is shadowless anyway. Cascades cost little more.
- **Stencil / projected shadows:** only work for a few planar receivers,
  not a 3D debris field.
- **Ray-traced shadows:** rejected for the same reason as any ray-tracing
  feature - no demonstrated need, and the target is a stylized look.

## Consequences

- One extra depth pass per cascade (three passes) over the caster set. The
  caster draw count is currently small (ship parts, station parts, NPCs,
  rocks), and the rocks are one instanced draw per variant, so the pass is
  cheap relative to the 146 fps headroom measured on the dev machine.
- `Toon`'s pipeline layout grows a descriptor set; the leakage gate still
  holds because the descriptor is backed by a `VkImageView` only inside the
  backend.
- Shadow matrices must stay in camera-relative space: the sun direction is
  translation-invariant, so no astronomical coordinates reach the GPU.
- Golden images for toon scenes will change once shadows are enabled; they
  are regenerated deliberately with `STARFORGE_UPDATE_GOLDENS=ON`, never
  silently.

## Proof plan

- **T1:** cascade split monotonicity, frustum containment in every cascade,
  texel-snap stability under sub-texel camera motion, parallel-sun and
  degenerate-config handling.
- **T3:** a headless scene with a known caster and receiver renders a shadow
  in the expected pixel region, and the same scene with shadows disabled
  does not.
- **T5:** A/B screenshots of the game reviewed against the concept art.

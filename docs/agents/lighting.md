# Lighting -- Reflections, Sky Visibility, GI, Glass

Moved verbatim from `AGENTS.md` on 2026-11-24, when that file had grown to 513 KB; `AGENTS.md` now holds the rules in
short form and an index of these notes. This note keeps the full text: design, measurements, history and the reasons
behind each rule. Section titles are the old ones, so an old reference «AGENTS.md "<title>"» lands here.

## The Water Reflection -- Its Resolve Runs Only Without DLSS

`Main_WaterReflection` traces the water's SSR (with `ssr.waterSurfaceNormal` from GB1, the wave normal of
`waterNormalCascades` cascades) and may resolve it in time (`ssr_temporal_cs`, `waterReflectionTemporal`). **That resolve
runs only while no temporal upscaler accumulates the frame** (2026-11-02, owner at cam 41.47 5.51 8.46, 14:00: "with the
temporal resolve the water's reflections crawl in big pixels; without it noisier but more real") -- UE's rule:
`IsSSRTemporalPassRequired` (ScreenSpaceRayTracing.cpp:213-222, asked for the water by SingleLayerWaterRendering.cpp:1748)
skips the SSR temporal pass under TAA / TSR / DLSS unless `r.SSR.Temporal` (default 0) forces it. Two accumulators in a row
turned the trace's grain into blotches: on that view (DLSS Balanced, the owner's 3 cascades, 1.0 resolution) the
reflection band's coarse detail (9-px box minus a 31-px trend) 5.4-5.8 -> 7.8-7.9 with the resolve, its fine grain not
lower (5.3 -> 6.1); without DLSS the resolve takes the grain 23 -> 14 and is what calms the raw trace. Developer Controls
"Water reflection temporal resolve (without DLSS)" shows "idle" under DLSS; `--set ssr.waterTemporalUnderDlss:1` = before
(UE's r.SSR.Temporal 1, the A/B; transient). The deferred SSR's own resolve is unchanged (it was measured useful there).

**The grain in shaded water is the reflection itself** (same day, the owner at cam 4.37 1.92 -38.31, 14:00, the palms'
shadow on the water: "without the resolve, with DLSS, still noisy"). The sun's shadow on the water (below) took the lit
body away there and left the reflection on top: the shore, the sky between the crowns and the palms, mirrored by ripples
smaller than a pixel at 15-40 m, one sample a pixel. Not the shadow: sparks (> 40 levels over their 7x7 box) in the shaded
water 2.50 / 2.42 / 2.55 % at 1 / 8 rays / the single tap, 2.65 % with the sun glint off, 1.55 % with the water's shadow off
(the bright body masks it), 5.4 % without the SSR hit (the sky alone sparkles more); frame-to-frame std with the wind held
0.91 / 0.71 at 1 / 8 rays. Caustics and the surface refraction do not move it either (pixel boil 3.41 / 3.30 with the
refraction at 0). Developer Controls > Reflections "Water reflection normal filter (mips)" (graphics_settings.json
`reflections.waterNormalFilter`, `--set ocean.reflectionNormalFilter`, 0-4; default 0 = the frame bit for bit as before;
SceneRenderSettings -> `OceanRenderable::SetReflectionNormalFilter` every frame, like the cascades) takes the
reflection's DIRECTION -- the sky's and GB1's -- from the derivatives that many mips coarser (`LightingInput::
reflectionNormal`, surf-sim surface; the run-up one has its macro normal) and adds the slope variance it drops to the sky's
blur by Bruneton's distance law at 2^w the distance; the Fresnel weight keeps the full normal (from the filtered one the
sun-lit lagoon turned bluer: at a grazing view the mean of F over the ripples is below F of their mean normal). Measured
with the wind held: the shaded water's fine grain 8.51 / 8.37 / 8.32 / 7.56 at 0 / 1 / 2 / 3 mips, its pattern coherent
ripples instead of salt and pepper; in motion the pixel-scale boil the same (3.26 -> 3.14 at 2, within run noise), and on
sun-lit water 2-3 show the swell's sky reflection as coherent bands where 0 averages it to an even turquoise. `Ocean.Surface`
+0.007-0.009 ms (the derivatives read once more, up to 4 cascades). Left at 0 for the owner's pick; `ssr.waterNormalCascades:2` (the swell only in
the ray) gave the most coherent shore reflection on that view. GBV (`Transparent,Transparent.Water,WaterReflection,Skybox`
+ the Skybox self-test, that view, the resolve on, the filter at 2): clean.

**The stretched pixel zones by the shore are the reflection's undersampling, and a prefilter in space takes them out**
(same day, the owner at cam -15.63 3.52 -39.53 / 10.97 0.96 -47.95, 14:00, his reflection settings: "zones of stretched
pixels, even without DLSS -- is it the SSR, the sampling, something else?"). Not the tracer: the water's hit mask (white =
the ray hit, `debug.tex:12` with `debug.texMode:1`) near the shore was the same at 8 and 64 steps, starting the march at
the HZB's mip 1 (UE's, SSRTRayCast.ush:660; our HZB's mip 0 is half the render resolution) or 0, with UE High's GGX rays or
one mirror ray, and at 0.5 resolution only coarser; it is hits on the shaded beach and the trunks broken by horizontal runs
of misses (the sky between the crowns) along the ripples. Each water pixel casts ONE mirror ray, from ripples finer than the
pixel at a grazing view (horizontal slivers a pixel tall), into a scene of high contrast -- one sample per pixel of a
reflection that varies faster than the pixels. With the waves HELD, DLSS adds its jittered frames up to a clean, coherent
rippled reflection: the reflection is right, it is undersampled. With them running, nothing can follow the ripples (they run
at their phase speed, no surface point carries them, so no motion vector does): without DLSS the raw runs show, under DLSS
its clamped history smears them -- the stretched zones. `water_composite_cs` now reconstructs the pixel in space, as a TAA
resolve's spatial kernel does: the reflected radiance (the hit, and the sky where the ray missed: GB2 / (W x
preExposure)) averaged over the neighbouring water by a Gaussian of `waterReflectionPrefilter` render pixels across the
columns and half that along them (the ripples are horizontal slivers; a tall kernel merged crests), radius 2 sigma capped
at 3 x 2. Not gated: the reflected ray steps tens of the reflected image's pixels between neighbours on near and far water
alike, and the second difference of those steps (a smooth sweep against a scatter) lit the near crests as much as the far
grain. Developer Controls > Reflections "Water reflection prefilter (px)" (graphics_settings.json `reflections.waterPrefilter`,
`--set ocean.reflectionPrefilter`, 0-3; **default 1**, 0 = before). Sigma 1.5-2 already softened the near shore; 1 turned the
grain into coherent ripples on both views with DLSS, the waves running (the zones' fine grain 3.96 -> 3.54 and 4.94 -> 4.12),
and halved it without DLSS. The near water is unchanged (refraction and glints, not the reflection). `WaterReflection.Composite`
0.012 -> 0.027-0.030 ms. The very grazing band at the waterline (view 2) keeps some horizontal streaking. GBV (the same passes,
the resolve on, the prefilter at its default): clean.

## Glass -- the thinTranslucent Shading Model

Glass is a material SLOT's shading model, not an object type: `"shadingModel": "thinTranslucent"` (UE
MSM_ThinTranslucent, glTF KHR_materials_transmission) with `"transmission"` (factor), `"transmissionMap"` (its R
multiplies it) and `"ior"` -- not the foliage's `transmissionStrength`. `TransparentStaticMesh` (the `glass.hlsl`
panes) stays as it was. A glass slot draws in Main_Translucent through `glass.hlsl`'s GLASS_MATERIAL permutation
(`GBufferRenderable::RenderTranslucent`, reached because `Scene::PrepareViewQueue` adds every visible object with
`HasTranslucentSlots()` to `translucentComplex` and RenderObjectBatch calls `RenderTranslucent` in that pass).

- **A slot with an alpha test SPLITS**: the texels its cutout keeps are opaque and take every opaque path as before
  (written DefaultLit); the ones it removes are glass. **A slot without one is glass only**
  (`MaterialData::IsGlassOnly`) and leaves every opaque path: `Render` / `RenderShadow` skip it, instancing refuses
  the object, its indirect PSO is null and ShadowGpuData zeroes its group's index count (camera and every shadow
  view), an object of nothing else is not in the TLAS. Any glass slot refuses instancing (the instanced shaders read
  one cutoff for the G-buffer and the shadow).
- **glTF BLEND alpha is coverage on top of the transmission model** (three.js and Blender do the same): Sketchfab's
  exporter writes a pane's opacity as BOTH the alpha and 1 - transmission. Left out, the_bathroom_free's shelf was a
  full sheet of blue glass. The share the alpha leaves open is still that glass seen through: it takes the same bend
  as the transmission (sharp, untinted -- Sketchfab's refraction opacity mixes the BENT scene with the surface).
  Until 2026-10-24 it showed the scene straight, and the tumblers (alpha 0.498) passed half their background
  unbent: no wall thickness, not even solid glass, changed the picture. A pane does not bend, so the shelf is as it was.
- **Refraction through a glass shell** (owner 2026-10-24, "no distortion", then "like Sketchfab"): `glass.hlsl
  GlassRefractedUv` takes the surface locally as a quadric with BOTH principal curvatures of the interpolated
  GEOMETRIC normal (the shape operator from the pixel quad): an ellipsoid with semi-axes R, R/s, R (R = 1/k1,
  s = sqrt(k2/k1)) -- a sphere where the surface is round both ways, a cylinder up a tumbler's side (a sphere of
  the larger curvature bent a tumbler's background into a dome). `glass.wall` m of glass lie under the surface:
  thinner than the shape is round = HOLLOW, refracted through both walls exactly; at least that thick = SOLID.
  The view ray then lands on the opaque scene by HDRP's proxy raycast (the depth copy at t18, one refinement; a
  landing in front of the glass keeps the straight sample). A pane or a concave face is not bent. **The default
  is solid (`glass.wall` 0.5)**: the owner picked Sketchfab's preview, whose screen-space refraction bends every
  cup like a magnifying block, over what the_bathroom_free models -- hollow tumblers with a 4.3 mm wall (outer
  and inner surface), `glass.wall:0.004`. 0 = straight through. **A material says its own**: `"glassWall"` (m;
  absent = the frame's glass.wall; Material Editor "Own glass wall"; `MaterialData::glassWall` -> the slot CB's
  matGlass.z, `glassRefraction.y` = the depth copy bound). small_yacht's windshield (`small_yacht_7`) is a pane, 0
  (2026-11-09, owner at its bow: "artefacts on the glass"): as the frame's 0.5 m block its wrapped corners (radius
  under 0.5 m: solid) bent the cockpit like a bottle and its flatter middle read as half a metre of glass, the
  curvature from the pixel quads jumping between its triangles -- torn, stepped blocks; 0 and 5 mm were both
  clean there. A window, a windshield, any open sheet of glass is a pane: the shell model is for closed shapes
  (a cup's far wall). The tumblers keep the frame's; the corner shelf's panes measure the same under every
  value (0.4 % of pixels, noise). Roughness blurs what is behind (`SampleBehindGlass`, SceneOpaque has one mip). Its reflection is
  traced like the panes' since 2026-12-05 (`glass.hlsl PSReflGbuffer` puts the slot's nearest surface -- the split's
  glass texels, the normal-mapped normal -- into the glass-reflection G-buffer, `GBufferRenderable::RenderGlassReflection`
  from `Pass_GlassReflGbuffer`; until then a slot reflected the sky alone, and wind_test's glass, all slots, traced
  nothing). The trace is a mirror: a slot takes it by its gloss (1 - rough) and the sky's mip the rest. The sky's part is
  **occluded by plan S**: the glass has no bent normal of
  its own, so the opaque surface behind it lends its RT sky visibility (t19, `glassSkyVis` = lighting's
  skyVisParams) to the sky fill and the sky reflection (2026-10-24, owner: "why are the transparent objects so
  blue" -- a tumbler in a closed room reflected the whole night sky x nightBrightness).
- It blends OVER the target (ONE / INV_SRC_ALPHA) so glass behind glass shows, after a **depth prepass**
  (`PSDepthOnly`): a concave cup has two front-facing surfaces per pixel, and in index order the far inner wall
  blended over the near one -- the owner's "стаканы вывернуты". The prepass's depth stays: a particle behind glass
  is hidden by it.
- **Shadow**: a split slot's SHADOW cutoff is raised by `kGlassShadowCutoff` (CPU shadow CB, ShadowGpuData's group
  mask -- never the G-buffer's); its glass texels then cast a dithered share equal to their coverage
  (`shadow_depth_common.hlsli ShadowAlphaClip`), which the shadow filters average into a partial shadow. A glass-only
  slot casts nothing.
- The importer decides per NODE (`materialgen::ClassifyGlass`: the share of the surface whose transmission is over
  `kGlassTransmissionMin`; a split needs `kGlassOpaqueShareMin` of it opaque): one glTF material is often an atlas
  for mugs and tumblers alike. `intent_regression` holds it on the staged bathroom.

## Two-Sided Surfaces -- the Back Face and the Sun

A two-sided material's back face (`SV_IsFrontFace` false) takes its normal map in the FRONT face's frame and only then
flips the result -- UE's order (`MaterialTemplate.ush:4369-4380`, `WorldNormal *= TwoSidedSign` after the tangent-space
transform); every G-buffer shader, glass and the editor preview do it. Flipping the vertex normal first left the
tangent unflipped and gave the back face (x, -y, -z) of the map instead of -(x, y, z).

The sun's direct light also needs the visible side's GEOMETRIC normal to face it (`lighting_cs.hlsl
SunGeometricTerminator`, rebuilt from the depth buffer, a ramp over N.L 0 -> 0.05; an edge pixel -- the nearer
neighbour farther than 3 % of the distance -- is not gated). Why (2026-10-28, owner: "light leaking" inside the tent,
cam 70.85 2.24 41.52 at 16:00): the cloth's folds are mostly its normal map, and on the inside the map tilted pixels
toward a sun that lay behind the cloth. No shadow map catches that -- the receiver is its own caster; Legacy, SDSM and
VSM leaked alike with every bias at zero and the LODs off. Traced on the staged glTF from that camera (scratchpad
`tent_rays.py`): 99.5 % of the lit pixels sat on triangles facing away from the sun (N.L median -0.23), the vertex
normals the same; the tent's normal strength at 0 made the leak go. Measured with the exposure pinned: the tent -5.9 %,
the bathroom -1.1 % (0.07 % of pixels over 8 levels), the grove -0.13 % (1.4 %, under its 1.7 % frame-to-frame floor),
Pass_Lighting +0.01-0.015 ms. `--set light.geometricTerminator:0` = before. Local lights are not gated (yet).
**Only where the VERTEX normal is behind the light too** (2026-11-02, owner at cam -5.44 5.72 78.10, 14:00 on Nov 1, the
sun 24 degrees up: "the shadow triangles in VSM and SDSM"). Gated on the facet alone, a smooth-shaded low-poly dune lost
the sun on every triangle of its lee slope that leaned past the light while its vertex normals still faced it: dark
teeth on the sand, the same in VSM, SDSM and Legacy, untouched by tessy.lod / tessy.enabled / the shadow LOD bias / LOD0
(0-0.4 % of the teeth moved), nothing between the sand and the sun (MCP `lookingAt` from the sand toward it: no hit), gone
with the gate off. The tent's normals faced away as well, so the G-buffer now writes GB1.a = whether the visible side's
interpolated vertex normal faces the frame's light (`gbuffer_common.hlsli FinalizeGBuffer`, the light in PerView's new
tail `gbLightToward`, PerViewCB 240 -> 256 bytes -- SDSM's per-partition blocks were 256 already and do not write it),
and the facet gate runs only on the 0s (the ocean writes 0: its gate as it was). The teeth box's mean 85 -> 99.5 (gate off
99.6), all three modes; the tent's leak held -- the new gate against the old one 0.88 % of the frame moved > 8 levels, the
old against itself 0.96 %, no gate 1.70 %. `light.geometricTerminator` 0 / 1 / 2 = none / this / the facet alone
(2026-10-28 .. 11-02). GBV (`GBuffer,Lighting,Skybox` + the Skybox self-test, that view): clean.

**The sun's shadow is looked up from the SMOOTH surface: Hanika's terminator offset** (2026-11-02, owner at cam -11.6 4.17
73.6, rot -0.1281 0.8834 -0.2052 -0.4086, 14:00 on Nov 1: "what is this staircase then? -- the offset after Hanika"). A
smooth-shaded low-poly surface is SHADED by its interpolated normals but SHADOWED by its flat triangles: under a grazing sun
a facet of the island's convex dune fell into its neighbours' shadow while the shading said lit, and the shadow's edge
followed the triangles -- the classic shadow terminator problem. Sharpest under VSM's SMRT (precise rays), blurred by SDSM's
and Legacy's filters; untouched by the gate (0.1 %), tessy.lod / tessy.enabled / the shadow LOD bias / LOD0 (0 %: the
island's own geometry casts), the SMRT knobs (the screen ray 0.015, dither, extrapolation, source angle) and the normal bias
(it only moved the edge). The practice: Hanika, "Hacking the Shadow Terminator" (Ray Tracing Gems II ch. 4; Blender Cycles'
Shadow Terminator Geometry Offset is the same idea). `gbuffer_common.hlsli GBufferTerminatorHeight`: the G-buffer PS reads
its triangle's three vertices (`GetAttributeAtVertex` on VSOut's new `nointerpolation vtxPosWS / vtxNWS`, `SV_Barycentrics`;
every G-buffer PS and the Tessy mesh-shader twins), lifts the point by each vertex's tangent plane it lies under, blended by
the barycentrics, and stores the lift's length in GBAux.a (sqrt-encoded over 2 m; foliage keeps its transmission normal
weight there, water its reflection weight); lighting_cs looks the SUN's shadow up that far above the pixel along the
triangle's normal rebuilt from depth (`Pshadow`; the shading normal's map tilt would jitter it). Flat-shaded and concave
triangles get 0. On the owner's slope the staircase is gone in VSM, SDSM and Legacy -- the lee slope now darkens smoothly
by its normals; low over the sand at 15:00 the striped self-shadow on the near sand went with it (28 % of that frame
brighter); the grove 8.9 % moved (its frame-to-frame floor with the wind held ~1.5-4 %), the bathroom 0.2 %, the tent 0.5 %,
the island from above 0.7 %, the trunks' and palms' shadows where they were. Cost: GBuffer_Indirect 0.152-0.153 ms on the
grove (0.155-0.163 documented before), Pass_Lighting on / off the same (0.39 / 0.39, 0.41 / 0.41). `--set
light.terminatorOffset:0` = before (the A/B; a scale, 1 = the smooth surface). The lamps' shadows do not take it (yet).

**The normal map's bumps do not light a surface the sun has left: the bump terminator** (2026-11-03, owner at cam -55.21
4.85 29.13, rot -0.0525 0.9330 -0.1521 -0.3220, 18:00, the sun 10.7 degrees up: "what is this shadow's silhouette?", then
"why so sharp -- a crease?", then "make the edge smooth"). Not a crease: the beach there slopes at the sun's elevation, the
island's facets' N.L runs -0.016 .. +0.029 across it (exact against the OBJ, scratchpad `island_shadow.py`), and the
island's own shadow (UE's too, the same mesh) ends where the facets turn to the sun. It was SHARP because the sand's normal
map kept the shading N.L above 0 there -- the sun-only probe stepped 66 -> 237 across the edge; with the map off it ramped
50 -> 69 -> 87 .. 205. `utils.hlsli SunBumpShadowing` (Chiang, Li, Burley 2019, "Taming the Shadow Terminator"; Blender
Cycles' bump_shadowing_term): g = (Ng.L) / ((Ns.L) (Ng.Ns)), Ng the interpolated vertex normal, the cubic -g^3 + g^2 + g,
computed in FinalizeGBuffer for the frame's light (PerView gbLightToward) and stored as 1 - G in GBAux.b's HIGH four bits
(the shading model's ID keeps the low four: `EncodeShadingModel` is n/255 now, `DecodeShadingModel` masks; a writer that
does not know -- the ocean -- leaves 0 = none), dithered by a hash of the mapped normal; lighting_cs multiplies the direct
sun by it (opaque and the foliage's front; not the transmission). After: the edge ramps 51 -> 57 -> 70 .. 200, the full
frame 425 -> 415 -> 422 .. 539 (was 446 -> 564). The price is the grazing-lit sand's relief: bumps no longer light up where
the smooth surface barely faces the sun (that view 9.8 % of the frame > 8 levels, mean -7 %); the beach at 14:00 0.79 %
(floor 0.84), the grove at 15:00 1.30 % (floor 0.97). UE has no such term (its edge is as sharp as ours was). `--set
light.bumpShadowing:0` = before (the A/B).

**A leaf passes the sky behind it, not only the sun** (2026-10-31, owner on the island against the sun at 15:03, cam
71.70 6.95 114.59: "isn't it too black now?"). A two-sided foliage pixel adds `subsurface payload x (sky irradiance(-N) +
GroundBounceOverPi(-N))` to its fill, under the front's occlusion (`lighting_cs.hlsl`, after the sky fill) -- UE's
`GetEffectiveSkySHDiffuse(-WorldNormal) * SkyVisibility` times the subsurface colour (BasePassPixelShader.usf:530-536,
:1377). Before, the only light through a leaf was the direct sun, and inside a crown the sun is mostly blocked by other
fronds, so a crown against the sun took just the darker sky on the camera's side while the brightest sky (the aureole) sat
behind it. The GI probes are not asked for the back. Measured at that view (exposure the same, EV 15.99): the crowns' dark
pixels x1.41 linear (median; p25 1.20, p75 1.75), display 7 -> 12, trunks and sand unchanged; the front-lit grove at
15:00 x1.08 (9 % of the frame moved > 8 levels, all foliage); `Pass_Lighting` unchanged (0.231-0.234 / 0.109-0.112 ms,
alternated twice). `--set light.foliageBackSky:0` = before (the A/B). The rest of that view's darkness is the grade
(local exposure off, contrast 1.3 -- 9f88f5e7): the morning's grade puts its trunks at 42 of 255 instead of 24.

Object-level surface keys (`normalStrength`, `metalRough`, `useMR`, `useAlbedo`, `baseColor`, `texOffsScale`, the
emissive pair) reach EVERY material slot -- at load (`GBufferRenderable::MergeMaterialDefaults`) and live
(`SetObject*`: the Inspector, MCP `setSurface`); they used to reach slot 0 alone, so on the tent (sticks, ropes, cloth)
`setSurface` changed the sticks and reported success. No level carried such a key on a multi-slot mesh (checked
over data/levels), so no saved look moved.

## RT Sky Visibility -- the Sky Stops Lighting What It Cannot See

`Main_SkyVis` (`shaders/rt_sky_visibility_cs.hlsl`) is UE's Distance Field AO bent normal traced with inline
RayQuery on the TLAS: half resolution, `skyVis.rays` (8) cosine rays per pixel against the SHADOW casters' geometry
(a cutout at its mesh's opacity, below), out to `skyVis.maxDistance` (15 m). Two entry points, in UE DFAO's order
(since 2026-10-27, below): `CSTrace` writes this frame's rays alone into `skyVisRaw`; `CSAccumulate` filters THEM in
space (UE DFAO's spatial filter: a 9x9 half-resolution gather weighted by relative depth `skyVis.filterDepth` 0.05 and
normal agreement^`skyVis.filterNormalPower` 8; `skyVis.filter:0` = the rays as they are) and only then blends the
result into the history (`skyVis.history` 0.995, reprojected through the G-buffer velocity) -> `skyVisAccum` (next
frame's history) and `skyVis`, the target every consumer reads. Only each frame's NEW value is filtered, never the
history (a filtered history widens the blur every frame). Its length is how much sky a point sees, its
direction where from. `shaders/sky_visibility.hlsli` applies it with UE's formulas, file and line cited there:
the sky diffuse takes min() with the AO (UE's Minimum combine) and a bent lookup normal, the sky specular a cone-cone
occlusion -- in lighting_cs AND compose_cs, the same line, because compose subtracts the sky specular lighting
added. Needs RT hardware (`decisions_.skyVis` also builds the TLAS); off = the open sky, the frame before it.

- Bindless scene slots 26-31 are this pass's (its own TLAS/GB1/depth copies -- the reflection trace that writes
  0/2/3 does not run unless reflections are RT).
- The body writes the target on EVERY path: traced, or cleared to the open sky while the TLAS is not ready --
  lighting and compose read it on the strength of `decisions_.skyVisTraced`, set by the builder.
- Cost is the ray count: 4 rays 0.28-0.34 ms on wind_test's grove, 8 rays 0.63, 2 rays 0.18. Split (2026-10-28, 8 rays,
  the nearest-hit query): ~0.053 ms a ray on the grove, 0.021 in the tunnel, plus ~0.2 / 0.15 that does not follow the
  rays (the G-buffer reads and the reprojection at 743x418; the 9x9 filter is 0.01-0.05 of it). A ray's price is its
  traversal: on the grove the reach 15 -> 5 m saved 0.24 ms and solid cards 0.2 -- which the two any-hit queries
  (below, "A tree's leaf card") now save too.
- Noise (2026-10-24, owner: "the wall is noisy"): a wall lit by a window that fills a few % of its hemisphere gets
  the sky from a few of its rays now and then. wind_test's second room at 24:00 (cam -21.92,1.07,89.75), per-pixel
  temporal std over 12 clean shots (scratchpad noise_map.py): 0.9 and no filter 9.4 % median (p90 18 %), 0.95 +
  the filter 3.2 % (5.7 %), 0.97 2.8 %, 0.97 + 8 rays 2.5 % (+0.075 ms); SkyVis off 0.35 %. Bindless slots 40-41
  and 52-53 are the second dispatch's (this frame's rays, the target; the rays' UAV, the A/B's accumulation SRV).
- 8 rays and 0.98 are the defaults since 2026-10-26 (owner's tunnel of boxes, cam -58.63,1.72,65.12 at 15:00, whose
  floor sees the sky only through the mouth; per-pixel temporal std over 16 shots, scratchpad tunnel_variants.py):
  4 rays / 0.95 8.6 % median (p90 12.3 %), 8 rays 5.6 %, 0.98 5.2 %, both 3.5 % (5.1 %); SkyVis off 0.2 %.
  Pass_SkyVis 0.14 -> 0.25 ms there. **0.995 since 2026-10-27** (below, "Dancing"); the range tops out there.
- **A texel without history is SEEDED** (UE DFAO `FilterHistoryPS`, DistanceFieldLightingPost.usf:297-361; 2026-10-26,
  owner: "flying backwards down the tunnel, noise artifacts"): disoccluded or come in over the screen's edge, it takes
  `lerp(own rays, mean of the neighbours within 4 texels that kept their history, skyVis.history)` -- each neighbour's
  own reprojected history, weighted as the spatial filter weighs (`skyVis.filterDepth` / `filterNormalPower`; UE's
  exp2(-1000 x depth step) drops the next row of a floor seen at 30 degrees). Before, the few rays of that first frame
  went into every later blend at 0.98^n: a camera flying backwards, the floor coming in under the bottom edge every
  frame, wore a band of grain ~50 half-res rows deep. Owner's view (cam -57.89,2.27,65.68 yaw 57.8, 15:00) flying
  back at 3.8 m/s, the floor's bottom band (std of luminance minus an 8-px blur / mean, scratchpad band_noise.py; the
  same frame still = 10.7 %): 300 fps 16.0-17.7 % -> 9.3-9.9 %, 60 fps 22.7-23.5 % -> 9.6-10.2 %; Pass_SkyVis
  0.230-0.239 -> 0.237-0.249 ms. `skyVis.seed:0` = before (the A/B); `skyVis.debug:1` paints the texels that lost
  their history this frame as the open sky (the accumulation's .w is negative there, UE's sign bit -- the target's
  stays positive). A wholly new region (no neighbour kept anything) still starts from its own rays, as in UE.
- **No RT ray but a reflection's alpha-tests** (owner, 2026-10-26): this pass, the GI (probe rays and their
  shadow/sky rays) and the shadow rays of what a reflection hits see the GEOMETRY, a leaf card solid (a tree's partly
  open since 2026-10-27, next bullet) --
  `rt_geometry.hlsli RtVisibilityBlocked` (FORCE_OPAQUE + ACCEPT_FIRST_HIT_AND_END_SEARCH) and ddgi_trace's
  FORCE_OPAQUE closest hit. `rt.alphaMode` / Reflections "RT foliage alpha" is the reflection rays' alone. Why
  (owner: "SkyVis dances inside the house"): they followed the reflections' mode, and its mode 1 alpha-tested the hit
  the traversal met FIRST -- the BVH's order, not the ray's; the palms' wind BLAS are rebuilt every frame, so a crown
  went "blocked" / "open" for every ray through it at once and the bathroom, lit through one window with palms
  outside, pulsed. Owner's view (cam -24.51,1.36,87.74, 15:00), 11 headless shots 0.5 s apart, per-pixel std (scratchpad
  house_series.ps1 + series_noise.py): median 5.08 % / p90 19.9 % -> 1.82-1.88 % / 3.1-3.2 % (twice); the wind frozen
  1.84 %, SkyVis off 0.70 %. Cost (editor closed, alternated x3): SkyVis 0.31 ms in the bathroom, 0.48 on the grove,
  whatever the reflections' mode -- the old mode 1's own traversal. Tried first, dropped: the NEAREST hit's texel
  deciding (deterministic too, but +0.10 / +0.23 ms SkyVis and a ray through a wall behind a transparent texel), and
  closing that leak (1.49 / 1.94 ms on the grove); mode 2 throughout costs the grove's SkyVis 2.0 ms.
- **A tree's leaf card lets part of a visibility ray through: mesh.json `"rtCutoutOpacity"`** (2026-10-27, owner:
  "make the leaves partly transparent for RT rays -- UE has the like", then "a per-MESH setting, only the trees; walls
  must block fully", then "it hit a leaf, the leaf lets its share through, that's it -- the ray goes nowhere after").
  As solid cards a palm crown shut out far more sky and sun than its fronds do (they cut 35-68 % of their cards away):
  the sand under the crowns lay in full GI shade, a leaf's underside saw no sky through the leaves above. Every
  visibility ray -- this pass, the GI's probe, shadow and sky rays, the fog's sky and sun rays -- asks the NEAREST
  surface along it on the hardware's fast path (`rt_geometry.hlsli RtVisibilityTransmittance`: FORCE_OPAQUE, one
  query, no candidate loop): a cutout of such a mesh lets `1 - opacity` through and the ray stops there; anything else
  blocks. The GI probe's own ray stops on the card too and takes `opacity` of its radiance (the rest would have come from
  behind it, not traced: no bounce). The value is the ASSET's (`RenderableObject::SetRtCutoutOpacity`, folded in by
  ResolveMeshAsset like every mesh.json key; Mesh Editor > Ray tracing > "Cutout opacity"); absent = 1, every card solid
  -- the five `*_palm` assets say 0.8 (20 % through; four of them sat at 0.2 for a while), fern and grass nothing. It rides the
  TLAS instance's `InstanceContributionToHitGroupIndex` (inline RayQuery has no hit groups; AccelerationStructure.cpp):
  bits 0-7 = 255 x (1 - opacity), bits 8-23 = which of the mesh's first 16 submesh slots are cutouts, so a palm's TRUNK
  blocks fully -- and the fog, which has no geometry records, reads it as the others do. The first version was ONE global
  0.8, and the bathroom's door, curtains, towels, carpets, cups and window wall are alpha-tested too (Sketchfab): a fifth
  of the sky came through them. `rt.meshOpacity:0` = every card solid, the A/B; `rt.cutoutOpacity:<v>` (transient,
  `--set` / MCP; < 0 off) stands in for every mesh that says < 1, to try a value live. The reflections keep `rt.alphaMode`.
  - **Before (until 2026-10-27): a fixed share of a cutout's TRIANGLES blocked** (a hash of their ids) and the ray traced
    on through the rest -- layers multiplied (0.8 per card: a crown of 3-5 cards passed 1 % or less), but without
    FORCE_OPAQUE every alpha-tested triangle in the scene, a solid mesh's too, was a candidate the RT core handed back
    to a Proceed() loop: ~1.2 ms of the grove's 5 ms frame. The number first written here (+0.01-0.03 ms) was wrong.
  - **The NEAREST hit, not the traversal's first**: ACCEPT_FIRST_HIT (tried first) returns whichever hit the BVH finds
    first -- a ray up from the bathroom found the palm crowns BEYOND its ceiling before the ceiling, and the closed room
    saw the sky through its roof (sky visibility mean 66 -> 117 of 255 with the crowns at 0.2). Nearest: 65.8 / 65.8 / 65.7
    with solid cards / 0.8 / 0.2. Solid cards (`rt.meshOpacity:0`) keep the any-hit query: there every hit answers the same.
  - **Cost** (the live editor, panels closed, the grove camera [34,3.5,68] yaw 80 pitch 8 at 15:00, wind frozen, arms
    alternated twice): GPU frame 4.07-4.09 ms vs 3.85-3.86 with solid cards (the triangle pick: 4.97-5.35) -- SkyVis
    0.67 vs 0.51 (1.21-1.30), GI trace 0.29 vs 0.26 (0.43-0.47), far 0.12-0.13 vs 0.11 (0.20-0.22), fog scatter
    0.25-0.28 vs 0.23 (0.44-0.47). GBV (`SkyVis,GiTrace,VolumetricFog,Skybox` + the Skybox self-test): clean.
  - **The look** (the same camera, the exposure pinned to the solid-card frame, scratchpad `grove_opacity.py`): mean sRGB
    luminance against solid cards, frame / sand / crowns -- 0.95 +2.8 / +2.9 / +3.9 %, 0.8 +9.0 / +9.8 / +12 %, 0.6 +15 /
    +18 / +18 %, 0.4 +20 / +24 / +24 %, 0.2 +26 / +32 / +29 %, 0 +30 / +38 / +33 %. The sunlit sand and trunks brighten
    (the sky and the bounce through the crowns); the sun's own shadows are SDSM's, not RT, and stay. The triangle pick at
    0.8 measured +2.0 % (layers multiplied): one card now passes what a crown used to.
  - **Two any-hit queries, not one nearest** (2026-10-28, `rt.meshOpacity` 1; 2 = the one nearest-hit query above, the
    A/B; 0 = solid cards): the shadow bit of the TLAS mask is split -- a caster whose mesh says rtCutoutOpacity < 1
    answers `rt::kInstanceMaskShadowTransmissive` (0x04), every other caster `kInstanceMaskShadowSolid` (0x02), the
    visibility rays trace both (`kRtMaskShadow`). Anything solid in the way blocks wherever it lies (any hit ends it --
    still the ceiling between the bathroom and the crowns); a ray that met nothing solid takes the first transmissive
    surface the traversal finds: a cutout passes 1 - opacity, a trunk nothing. A leaf in front of something solid now
    passes nothing; a ray through a frond AND a trunk takes either (the wind BLAS's order: one of 8 rays, 0 or 0.2, under
    the 9x9 filter and the 0.995 history -- the grove's visibility moved alike frame to frame in all modes, 48 frames, wind
    on). Live editor, wind frozen, alternated twice, against the nearest query: SkyVis grove 0.505-0.508 vs 0.660-0.663
    ms (solid cards 0.49-0.51), bathroom 0.31-0.32 vs 0.43-0.44, tunnel the same (0.34); GI trace grove 0.24 vs 0.27; fog
    scatter grove 0.15-0.22 vs 0.25-0.26. The look (exposure pinned): grove -0.10 %, |d| > 8 on 1.7 % of the frame (the
    crowns and trunks only), bathroom +0.4 %; solid cards stay -8 % on the grove. Tried first: the nearest surface among
    the transmissive meshes in the second query -- 0.63-0.66 ms on the grove, the rays up through the crowns meet nothing
    solid. GBV (`SkyVis,GiTrace,VolumetricFog,Tonemap,Skybox` + the Skybox self-test): clean.
- **In motion the history is read as UE and Lumen read theirs** (2026-10-26, owner: "SkyVis is very noisy and trails
  when the camera moves or turns fast"). Three things, each cited in `rt_sky_visibility_cs.hlsl SkyVisHistoryAt`:
  (1) the four texels around the reprojected point, bilinearly, each kept only if the point its own depth puts there
  last frame lies on this point's PLANE within 3 % of the view depth (UE UpdateHistoryDepthRejectionPS's manual
  resample with a weight per corner; the plane test is UE GeometryAwareUpsample's -- the 3D distance of the history's
  own test threw history away on walls at grazing angles under DLSS jitter). It was ONE point sample, whose rounding
  in a steady turn slid the history the same fraction of a texel every frame, and a 10 % device-depth test.
  (2) Each texel counts the frames it has accumulated (`skyVisCount`, R8_UNORM per Deferred set, bindless 50-51,
  `kScenePerFrame` 54) and blends the new rays at 1 / (1 + count) up to `skyVis.history`'s own share (0.98 = 49
  frames): Lumen's NumFramesAccumulated (LumenScreenProbeGatherTemporal.usf:481-527). A fixed 0.98 kept a texel's
  FIRST frame at 0.98^n -- 82 % after 10 frames -- and a 90 degree/s turn at 120 fps brings ~10 new half-res columns a
  frame, out of the seed's reach. (3) A seeded texel counts as UE DFAO's history (0.85 = 5.67 frames), not 49.
  Owner's tunnel (cam -57.89,2.27,65.68 yaw 57.8, 15:00), moving frame vs its still retake, one launch, old/new:
  turning 90 degrees/s at 120 fps 6.86 -> 2.26 mean |d| native (DLSS Balanced + bloom 7.27 -> 2.30; SkyVis off 0.32 /
  0.50); flying 4 m/s 3.78 -> 3.17, grain 1.32 -> 1.05; flying backwards (band_noise.py) bottom band 19-21 % -> 18 %.
  Still: the same (floor 11.9-12.4 % per-pixel temporal std both, the whole frame 2.9-3.2 %). Pass_SkyVis +0.004 ms
  still, +0.007 turning. What is left in a turn is the young texels' own noise at the leading edge and the
  reflections' temporal resolve (below, "RT Reflections"): the metal walls' sky reflection is where the sky
  visibility shows most.
- **Rays are point samples, a distance-field cone is not** (2026-10-26, owner: "SkyVis noises like a bastard" in his
  tunnel; "think what the principal difference from DF tracing is"). UE's DFAO cone measures what SHARE of its own
  section the geometry closes -- deterministic, smooth, blurred. A ray says 0 or 1, so where the sky is a share p of
  the hemisphere (the walls by a tunnel's mouth, p a few per cent) 8 rays and the history leave ~1 / sqrt(p x samples)
  of noise per texel: the grain. What rays can do about it, measured on the owner's tunnel with `skyVis.debug:2`
  (the visibility alone, x4, no textures; scratchpad `tunnel_burst.py`, 24 still frames): STRATIFY across texels --
  UE's interleaved gradient noise rotates each texel's rays (`skyVis.sampling` 1; 0 = the old white noise), so the
  spatial filter averages rays that cover the hemisphere between each other: grain median 6.7 -> 4.7 %, flicker p90
  9.0 -> 5.9 %, free -- and WIDEN the spatial filter (`skyVis.filterRadius` 4 = 9x9 half-resolution, was UE's 5x5):
  2.3 % / 3.5 %, +0.01-0.04 ms, the diagonal hatching in flight gone (CSAccumulate's comment has the numbers). 16 rays alone:
  3.8 % for +0.12-0.27 ms. Tried and DROPPED: half the rays into a cone around the history's bent normal (Lumen-style
  guiding, balance-heuristic weights) -- grainier and, interleaved, 12 % darker. The means agree within 1 % across
  every kept arm. Not tried yet: screen-space probes with many rays each (Lumen's gather) -- a redesign.
- **The spatial filter runs BEFORE the history: UE's order** (2026-10-27, owner: "what trembles here?" -- the tent's
  fabric where it meets the floor, cam 71.17 2.11 41.16, 15:00). The fabric's fold (visibility 0: every ray into the
  floor or the fabric over it) beside the wall's bright bottom trembled 4-7 % frame to frame, 0.03 levels with
  `dlss.mode:0`: the filter ran AFTER the accumulation, weighted by this frame's G-buffer under each texel, which the
  DLSS jitter moves across a crease every frame, and nothing averaged those weights. UE DFAO's
  UpdateHistoryDepthRejectionPS runs its GeometryAwareUpsample on the NEW value and then blends
  (DistanceFieldLightingPost.usf:161-240); `CSAccumulate` does the same with our gather. A/B in one launch (scratchpad
  seam_bisect.py: the hem's 97th-percentile band as the mask, 32 consecutive frames, wind frozen, three pairs): the hem
  4.5-6.5 % -> 0.94-1.02 %, the whole frame 0.3 % both. The tunnel's visibility grain (24 still frames, tunnel_burst.py):
  2.27-2.33 % / p90 6.45-6.67 % -> 2.28 % / 6.67 %, the lit frame the same; in motion (motion_err.py, moving frame vs
  its still retake) turning 90 degrees/s 1.95-2.00 / 1.94-2.02 mean |d|, flying 4 m/s 2.82-3.32 / 3.27-3.36 -- the same.
  Pass_SkyVis 0.53-0.59 ms on the grove (the A/B's three dispatches 0.57-0.60), 0.30-0.31 in the tunnel.
  `skyVis.filterFirst:0` = the filter after the history (a third dispatch, `CSFilterHistory`), the A/B. Tried first,
  no help: UE GeometryAwareUpsample's normal weights in the lighting upsample, the tap's plane distance instead of the
  depth step (the fold is coplanar with the floor), normal power 1-2, a ray origin on the eye's side of the normal;
  `skyVis.filterDepth:0.01` calmed the hem and doubled the tunnel's grain. Also dropped: the IGN unshifted plus each
  texel's R2 sequence in time (grain 3.7 % / p90 11.8 % with the gather first). `skyVis.filterNormalPower:0` was NaN
  (pow(0, 0)) -- guarded. `skyVis.debug:1` (and :2, which sets it too) paints texels without history as the open sky.
- **Dancing: the history is 0.995** (2026-10-27, owner: "remove SkyVis's dancing", in his tent, cam 71.17 2.11 41.16,
  15:00). In a closed space the sky comes through small openings, and with the frame-count blend a still texel's
  estimate drifts by 1 / (1 + frames) of a few new rays a frame; the 9x9 filter turns that into crawling blotches.
  Not the wind: the visibility alone (`skyVis.debug:2`) measured the same with the wind on, frozen, and with the palms'
  deformed BLAS off (`rt.windBlas:0`), within the spread of two runs of one arm. 60 consecutive frames, wind on, two
  runs each (scratchpad `dance.py`): the fabric's frame-to-frame std median 1.5 / 0.67 / 0.40 % at 0.98 / 0.99 /
  0.995, p90 3.1 / 1.45 / 0.98 %; the floor 1.4 / 0.64 / 0.33 %; 16 rays at 0.98 only 0.94-1.18 % (+0.1-0.27 ms).
  Free. A moving camera is unaffected (a rejected texel counts from zero); a surface whose sky a MOVED object changes
  follows it over up to 199 frames instead of 49. The settings file's `skyVis.history` overrides it (GI tab "History").
- Developer Controls > GI "Sky visibility": on/off, rays, history, reach, diffuse, specular, spatial filter, its radius,
  the seed -- persisted in graphics_settings.json `skyVis` (`--set=skyVis.*` the same knobs, transient); "Reset GI to
  defaults" resets them with the probes. The filter's depth/normal weights stay `--set` only.
- **Where its time goes, and the seed searched near first** (2026-11-09, the owner's GPU pass on his 18:00 view, cam
  37.93 4.63 71.59, a grove of fronds; GPU sub-scopes `SkyVis.Trace` / `SkyVis.Accumulate`, alternated in one process):
  the trace 0.31 ms (8 rays, two any-hit queries each; 6 rays 0.23), the accumulate 0.17 -- of which the SEED 0.11:
  standing still, texels on the fronds' edges lose their history under the DLSS jitter every frame, and a texel to seed
  reprojected the history of each of 80 neighbours (velocity, four corners, four counts) while its wave's 63 other
  lanes waited. Now it searches the 5x5 first (UE's own reach, HALF_HISTORY_FILL_KERNEL_SIZE 2) and the ring out to 9x9
  only when that holds nothing kept -- the rows a camera flying backwards brings in still reach 4. The accumulate 0.17 ->
  0.115 ms; the still frame the same (the 18:00 view 1.0-1.4 % of pixels over 8 levels either way, the same arm twice
  1.0 %; the bathroom by day within its own drift). `--set skyVis.seedNearFirst:0` = the one 9x9 search (transient).
  The filter's radius (4 / 3 / 2: ~0.025 ms a step) and the seed (off: -0.04 ms, the flying band) are in the UI.
  Tried and DROPPED, each measured against the same arm: the visibility query asking both masks at once (an any-hit
  over solid and transmissive, the solids alone only after a cutout) -- the trace 0.32 -> 0.34 ms, the fog -0.01, GI the
  same; and the group's 16x16 tile of rays and normals in groupshared for the 9x9 gather and the seed -- the seed got
  cheaper, the gather slower than the texture cache's (0.061 -> 0.108 ms without the seed): the sum the same.
- A/B it with the exposure PINNED (`exposure.autoExposure:0` after metering): the metering brightens the whole
  frame to make up for the darker shade, which reads as "the sky got brighter".
- **Without RT: the sky from above** (`skyVis.fallback`, default 1; 2026-11-09, owner with skyVis and GI off for the frame
  time, the island at 18:00, cam 88.11 4.35 61.76: "why is everything so pale without skyVis -- make it look right too, but
  the skyVis frame must not get worse"). Off, the sky lit every point as if it saw all of it: 95 % of the difference to the
  RT frame was the sky DIFFUSE (crowns +23 of 255, trunks and the camp +32, the sand under the palms +24; the sky specular
  7 %, the fog's air 2.5 %), and GTAO's sky walk at 25 m (`gtao.skyIntensity`, 0 in wind_test) closed 15 % of it -- from the
  screen it cannot see the crown over a trunk. Now, on a frame the RT trace does not run (skyVis off, or no RT hardware),
  `Main_SkyVisFallback` writes the SAME target the trace writes -- UE DFAO's bent normal, .w the depth -- so lighting,
  compose, glass, the RT resolve and the night camera's open-sky share read it unchanged (`SkyVisApplied()`). What it
  traces against is the world from above (`app/scene/SkyOcclusionMap`, `shaders/sky_occlusion_cs.hlsl`): the casters drawn
  top-down and bottom-up and the terrain top-down (D16, 4 depth texels a map texel, +-500 m of height, CPU `RenderShadow`
  at LOD 2, Pass_ShoreDepth's road; `Main_SkyOcclusionMap`), reduced into levels of 1 and 4 map texels (1 m and 4 m by
  default) of (coverage, coverage x top, coverage x bottom, ground) (`Main_SkyOcclusionReduce`; premultiplied, so a
  bilinear read halves a slab's coverage instead of inventing one at half its height). A texel is a slab of air from its bottom to its top that passes 1 - coverage straight
  down; 12 cosine directions (the same at every pixel: no noise, no history) march 8 quadratic steps out to
  `skyVis.maxDistance`, losing exp(-sigma x the length inside a slab) and ending under the ground. Measured on the owner's
  view, the exposure pinned to the RT frame's: pixels over 8 levels off the RT frame 29.4 % -> 8.8 %, crowns +23 -> +3.5,
  trunks +32 -> +5, the shaded sand +24 -> +3; the grove at 15:00 [34, 3.5, 68] 6.5 % of the gap left. Cost: the pass
  0.056 ms, the frame +0.075 ms (the RT trace +0.24 ms over that); a redraw 0.37 ms GPU + 0.45 ms of recording, on a 16 m
  snap step of the camera, a change of the caster set, or a static caster moved (an editor drag; at most every 30 frames,
  never for physics, buoyant or animated movers). With the RT trace on the fallback never runs: the RT frame with
  `skyVis.fallback` 1 / 0 differs by 0.39-0.41 % of pixels, the same arm twice 0.37 % (wind at one clock, clouds off).
  THE LIMIT: from above it sees a crown, a roof or a rock, not a wall under a roof (hidden from above by the roof, from below
  by the ceiling) -- a room's horizontal directions see the open sky: the bathroom by day (cam -24.90 1.35 89.34, 15:00)
  meters 1.15 stops brighter than with RT, at the RT frame's exposure +55 of 255 over it (without the fallback +179, white),
  its cabinet's side walls lit blue; the tent likewise. Not the fog's air (`skyVis.fogRays`
  stays RT-only) and not GI. Knobs: Developer Controls > GI "Without RT: sky from above" (graphics_settings.json
  `skyVis.fallback`), `--set skyVis.fallbackStart` (0.5 m: nearer, no slab -- the receiver's own texel is one; against the
  RT frame 1 m 12.8 %, 0.5 m 8.8 %, 0 7.9 % with more self-shadowing of objects), `skyVis.fallbackOpacity` (1; 0.8 was
  worse everywhere). `skyVis.debug:3` = the visibility at one times it (2 is four times). Debug with skyVis off asserted
  on every frame before this: the volumetric fog's mtDep list held `fogTracesSky ? pBuildAS : -1` (Release dropped the -1
  silently); a run-time list now, and an index past the graph names its pass as a Fatal before the assert.
  **Its size and its edge** (same evening, owner: "at the texture's edge the transition shows strongly -- blur it, and a
  setting for the texture's resolution and the texel's size in the world"). The first cut covered 256 m, and the back of
  the grove from the owner's view (120-160 m off) lay outside it: a pale band behind the palms where the march left the map
  and the open sky came in at once. `skyVis.fallbackResolution` (the map's texels a side, a power of two 64-1024, default
  512) and `skyVis.fallbackTexel` (m, 0.125-4, default 1) -- the map covers their product, 512 m now (26 MB: 3 x 8 MB of
  D16, the levels 2 MB); Developer Controls > GI "Map resolution" / "Map texel", graphics_settings.json `skyVis.*`, `--set`.
  The texel only redraws; the resolution re-creates the textures at a GPU-idle point before PrepareViews
  (`Scene::ReconcileSkyOcclusion` -> `SkyOcclusionMap::Resize`, which also frees them while the map is not wanted -- the
  RT trace on). And the edge fades (`skyVis.fallbackFade`, "Edge fade", default 0.25): the occlusion gives way to the open
  sky with the horizontal distance from the CAMERA, over that share of the radius the map traces in full whatever the
  camera's place in its snap cell (half the width, less half a snap step and the reach: 233 m at the default; 175 -> 233 m)
  -- a gradient round the camera instead of the map's square in the world. Pixels over 8 levels off the RT frame, owner's
  view / [-75, 28, 40] toward [10, 0, 90] / 110 m up: 256 m hard 6.2 / 7.3 / 2.8 %, 512 m hard 5.0 / 4.6 / 2.6 %, 512 m and
  0.25 4.7 / 4.5 / 2.5 % (0.5, fading from 116 m, brought part of the band back: 5.7 %). 256 x 2 m covers the same 512 m
  for 6.5 MB and matches outdoors (5.0 / 5.1 / 2.5 %), but spreads a roof: the bathroom by day +89 of 255 over the RT frame
  against +52 at 1 m; 0.5 m keeps less of a crown's column (the grove 34 % of pixels off the RT frame, 1 m 17 %). The
  height was +-100 m round the camera: from 110 m up nothing was in the map (10.3 % off the RT frame, the fallback off
  10.5 %); +-500 m costs the depth 1.5 cm a step. Cost: a redraw ~0.39 ms GPU at 256 and 512 alike (the casters' draws),
  the reduce 0.016 ms, the trace 0.055 ms. GBV (`SkyOcclusionMap,SkyOcclusionReduce,SkyVisFallback,Skybox` + the Skybox
  self-test, `--sweep=skyVis.fallbackResolution:512,256,1024,64` in one Debug process): clean, nothing alive at exit.

## RT Reflections -- Glossy by the GGX Lobe

The RT reflection is ONE sharp mirror ray a pixel whatever the roughness (stochastic GGX rays were tried and parked:
noisy without a production denoiser, RT reflections plan S11). Glossiness is a filter of that image in the
reflector's screen space, `shaders/reflection_glossy_cs.hlsl` (2026-10-26, owner: "the wood under the bathroom window
reflects too much"): through a planar reflector the reflected point `hitT` behind it is a virtual image `d + hitT`
from the eye, so the lobe's spread is `tan(angle) x hitT / (d + hitT)` radians of view, x `0.5 x height x P[1][1]`
pixels a radian. The angle: GGX's half maximum (`tan theta_h = alpha sqrt(sqrt2 - 1)`), twice that for the reflected
direction, as a Gaussian's sigma. A mirror stays sharp (sigma under half a texel copies the pixel), a contact stays
crisp, a far reflection spreads. Before, S16's separable blur added `roughness x Glossy blur` (1.0) pixels: the
panelling's roughness 0.40 got 0.4 px where its lobe is ~35 -- a mirror image of the window and the curtain.

- The trace stores the hit distance in the payload's alpha (`rt_reflect_common.hlsli RtPayloadAlpha`: 0 = miss,
  +t = shaded off screen, -t = finished from the lit HDR); the resolve decides by the sign.
- `Pass_Reflection.Blur` builds two pyramids on the reflection's grid (`reflection_pyramid_cs.hlsl`, the HZB's
  UAV-chain rule): the reflection (after the temporal resolve) and the GEOMETRY under it (world normal, device depth).
  The gather takes 16 taps on a golden-angle spiral out to 2 sigma, each read at the mip its spacing spans, weighted by
  the Gaussian, the centre's plane (2 % of the view distance) and normals^8 -- the bathtub in front of the panelling
  is another surface. Reading the taps' depth/normal from the full-resolution G-buffer missed the cache and cost
  0.11 ms of the gather's 0.13; from the geometry pyramid at the tap's mip the whole filter costs (alternated x3,
  editor closed) 0.077 ms in the bathroom and 0.062 on the grove, against the old blur's 0.024 / 0.022. The tap count
  barely mattered (8 vs 16: the same) -- the footprint's cache misses did.
- RT only (it needs the hit distance); SSR keeps the old blur and "Glossy blur" (`reflections.glossyBlur`) is now the
  SSR's. `--set=reflections.lobe:0` = the old blur on RT too, the A/B. Verified: the bathroom's frame-to-frame
  noise 1.72 % (1.8 before), mean brightness unchanged (energy kept: the DFG weight is compose's as before), the
  mirror sharper than the old blur left it, GBV (Reflection.Blur, RTTrace, RTResolve) clean.
- **An off-screen hit's SKY is occluded by the reflector's sky visibility** (2026-10-26, owner with SSR and RT shots of
  the bathroom, cam -25.27 0.64 88.47: "SSR is much more realistic" -- RT's reflections were blue). A hit shaded off
  screen used to add the sky's fill, the ground bounce and the environment specular at full strength, the open sky in
  a closed room. The trace now writes that sky part apart (`rtPayloadSky`, rgba16f at the reflection's size) and the
  resolve multiplies it by the REFLECTOR's plan-S visibility (`RtReflectorSkyVisibility`, lerped by `skyVis.diffuse`):
  the reflected point sees about the sky the reflector sees. A reuse hit (finished from the lit HDR) takes no
  environment term at all -- its lit colour already holds the occluded sky specular, which was the double count. The
  glass dispatch does the same with the visibility the opaque surface behind it lends. Bindless scene slots 46-49
  (`kScenePerFrame` 54): the trace's sky payload UAV, the resolve's SRV of it and of the sky visibility, the glass's.
- **The mirror ray stays above the reflector's GEOMETRIC plane** (`rt_reflect_common.hlsli RtSetupReflectionRay`,
  2026-10-28, owner at the bathroom window, cam -24.69 1.50 89.12 at 16:00: "the walls are thick, so what leaks here?").
  GB1 holds the SHADING normal; on a grazing view the normal map turned the mirror ray below the surface it left (the
  wainscot's grooves, the sill's grain), the clearance measured along that normal (TMin up to 20x the offset) skipped
  the panel itself, and the ray left the room through the wall behind it onto the sunlit beach: the boards under
  the window glowed with sand. Now the plane is rebuilt from the depth one reflection texel either side (lighting_cs
  SunGeometricNormal's rule: the nearer neighbour per axis, no plane across a 3 % depth step), a ray below it is folded
  back (its mirror image in the plane), the origin is offset along THAT normal and TMin is the offset alone; an edge
  pixel keeps the shading normal and P16.11's grazing TMin. Not the grazing TMin with the plane: the first version kept
  it, and a folded ray grazing up the boards jumped the sill above them and left by the window into the swaying palms
  -- a patch by the faucet that came and went with the wind, 11-50 of 255 (owner: "the spot appears and disappears");
  now 4-7 (the code before all this: 9.5-14; no reflection: 5.9). UE biases the origin along the normal too
  (RayTracingCommon.ush:393-407) with a small TMin (LumenReflectionHardwareRayTracing.usf:153-170). Exposure pinned:
  the boards 17.0 -> 8.7 (the sky-only reflection is 8.3), the sill 56 -> 18, the tent's cloth lost the sand glow on
  its folds (part of the leak earlier put on the GI). Other views (|d| > 8 vs the same arm shot twice): bathroom 1.0 %
  (0.14), mirror wall 0.45 % (0.04), grove 0.92 % (0.68), tunnel 0.32 % (0.37), means within 1.7 %; P16.11's bronze
  floor (ssr_bronze_palms, its camera and two grazing ones) 0.2-0.3 %, no band. Pass_RTTrace: the same within the noise
  of a contended GPU (0.16-0.24 ms both arms; the first version measured clean was 0.141 -> 0.126 at the window, 0.149
  -> 0.092 in the tent -- the escaped rays crossed the world). `--set reflections.geometricNormal:0` = before (the A/B).
  GBV (`RTTrace,GlassReflections,Skybox` + the Skybox self-test): clean.
- **The temporal resolve also follows the reflection HIT** (`ssr_temporal_cs.hlsl`, 2026-10-26, owner: "the reflections'
  temporal lags in motion -- the metal walls in the tunnel"). Its history followed the REFLECTOR's velocity; a mirror's
  image is a virtual scene `hitT` behind the surface along the view ray and slides across it with THAT depth's parallax,
  so the sunlit tunnel mouth in the metal walls trailed a flying camera. Now Lumen's pair
  (LumenReflectionDenoiserTemporal.usf:362-507): a second history reprojected by the virtual point at `d + hitT` (the
  payload's alpha; a miss = the far plane), for narrow lobes only (UE GetSpecularDominantDirFactor > 0.5, roughness up to
  ~0.6), both through the same YCoCg clamp, the one whose unclamped read lies nearer the neighbourhood's centre wins (the
  surface's at 0.8). RT only -- SSR and the water keep the reflector's (`hitReprojection` 0, t3-t5 placeholders).
  Owner's tunnel, moving frame vs its still retake, DLSS Balanced + bloom: flying 8 m/s 5.91-5.98 -> 4.98-5.20 (the
  resolve off: 4.49 -- ~70 % of what it added is gone); turning 90 degrees/s unchanged, 2.37 / 2.45 (a pure turn moves
  both points alike; the 0.7 the resolve still adds there is its bilinear resampling's softening, not lag). Still: the
  same (tunnel 3.1-3.25 %, house 2.2-2.6 %). +0.002 ms. `--set reflections.hitReprojection:0` = before (the A/B). GBV
  (the reflections' CL group, a flying camera) clean. MEASURING it: name `ssr.temporal`, `reflections.*` and
  `skyVis.specular/diffuse` in every arm's base -- they are project knobs and an arm that turned one off left it off
  for every later arm (a whole afternoon's wrong conclusions, 2026-10-26).

## GI Probe Volume (DDGI) -- the Bounce

`rendering/lighting/DdgiVolume` (resources, per-frame placement) + `SceneRenderer_Gi.cpp` (Main_GiTrace, Main_GiUpdate)
+ `shaders/ddgi_common.hlsli` / `ddgi_trace_cs.hlsl` / `ddgi_update_cs.hlsl`: RTXGI's layout and formulas over inline
RayQuery. 32x16x32 probes `gi.spacing` (0.5 m) apart, camera-centred and SCROLLING (a slot records the cell and the
generation it was traced for; a mismatch weighs 0); 1 / `gi.divisor` (4) of them trace 64 rays a frame (+ RTXGI's 32
FIXED rays, below), blended with `gi.hysteresis` (0.98) into octahedral irradiance (6x6, stored as E^(1/5)) and
depth-moment (14x14) atlases. Interior lighting plan D.
0.98, not RTXGI's 0.97: at 64 rays an update 0.9 left the bathroom breathing in metre-sized blotches (frame-to-
frame std 0.68 sRGB levels; 0.37 at 0.97, 0.29 at 0.98, 0.17 without GI -- scratchpad flicker_map: per-pixel std
over 8 clean shots 3 frames apart). The divisor does not change that noise, only how fast it moves.

- **The FAR cascade** (owner 2026-10-26, "сделай второй каскад проб"): `ddgi_[1]`, the same 32x16x32 probes
  `gi.farSpacing` (2 m) apart -- 64 x 32 x 64 m around the camera, where the near one is 16 x 8 x 16 (+-4 m up and
  down: a camera 5 m up had NO bounce on the ground). Same shaders, its own atlases/state (`DdgiFar.*`), bindless
  slots 42-45, its own infinite bounce; traced and updated in the same two passes (a second dispatch each, GPU
  scopes `Pass_GiTraceFar` / `Pass_GiUpdateFar`), 1 / `gi.farDivisor` (4) of its probes a frame. Lighting
  (t21-t23, `ddgiFarBase/Params`) takes the near cascade where it is whole and the far one for what it leaves --
  beyond it, the near one's outer 2 m (its edge fade widens to `kGiNearFadeMetres` while the far one is applied),
  a point no usable near probe surrounds; a pixel well inside the near cascade never reads it. `gi.far:0` = the near
  one alone. Developer Controls > GI "Far cascade" / "Far spacing", persisted (`gi.farCascade`, `gi.farSpacing`).
  Cost, wind_test's start camera, interleaved x3 in one binary: CPU.Frame 3.648 -> 3.889 ms (+0.24) at divisor 4,
  3.840 (+0.19) at 8; far trace 0.113 / 0.070 ms, far update 0.094 / 0.043, Lighting 0.179 -> 0.244 (that view
  is mostly outside the near cascade). VRAM ~51 MB (rays 25.2 -- every probe's row, for any divisor -- irradiance
  8.4, depth 16.8, state 1.0). In the frame the difference is subtle outdoors (the analytic ground bounce
  approximates an open-sky bounce well); `gi.debug:1` shows what it covers (red = no probes).
- The probes hold the BOUNCE only: a ray that misses brings 0. The sky reaches a surface through plan S (RT sky
  visibility), and lighting_cs ADDS the bounce to the indirect diffuse -- occluded by the AO, never by the sky
  visibility -- so nothing is counted twice and the volume's edge fades an addition, not a seam. Inside the volume it
  replaces the analytic `GroundBounceOverPi`, which approximates the same light.
- A hit is shaded diffusely: the directional light with an RT shadow ray, every spot/point light in reach with its
  shadow ray, the sky through ONE cosine visibility ray (plan S's reach), the volume's previous irradiance (the
  infinite bounce, `gi.infiniteBounce`). A back-face hit of a one-sided surface stores -0.2 t (RTXGI): more than a
  quarter of the 32 FIXED rays (`kDdgiFixedRays`: RTXGI's, the same directions every update, never blended, traced
  to their hit and not lit) switches the probe off (inside geometry). Masked geometry (leaf cards) is two-sided.
- **So is a two-sided material** (2026-10-27, owner: "what are these squares inside the tent", cam 71.17 2.11 41.16):
  the trace read every OPAQUE back face as the inside of a solid, and the tent's fabric (glTF doubleSided, `twoSided`
  in tent_2) seen from inside was walls all round -- the probes in the tent switched off or were relocated OUT
  through the fabric, and its floor took the sunlit outside's bounce in 0.5 m cells. The RT record carries the
  material's `doubleSided` as `kGeomFlagTwoSided` (`GeometryInfo.flags` bit1, BindlessTable / RtSceneAs), and a back
  face of such a surface is flipped like a leaf card's. `gi.twoSidedSheets:0` = before (the A/B). Tent: mean 109 ->
  47 of 255, no cells (a closed tent is dark: the fabric does not transmit). Sketchfab marks nearly every material
  doubleSided (108 of 175 here), so the bathroom was the check: day and night the same (mean +0.2 / -0.1, |d| > 8 on
  1.2 % / 0.05 % of the frame, flicker unchanged).
- **The "shadow flicker" in the corner cabinet (2026-10-25, owner: "вот тут тени мерцают")** was the bounce: in a
  shadow the probes are nearly all the light, and `gi.enabled:0` took the niche's frame-to-frame std (candles
  steady, exposure pinned, 16 clean shots) from 1.4 % to 0. Three causes, each RTXGI's own answer: (1) classified
  on the 64 RANDOMLY rotated rays, a probe beside the cabinet wall saw a quarter of them on back faces now and then
  and dropped out for exactly one update -- its patch +6 % for 4 frames; the fixed rays answer the same each time.
  (2) Blended linearly, a probe in the dark cabinet that sees the candle-lit room through its opening (a few rays
  of ~100x its mean) walked +-10 % an update; the atlas now holds E^(1/5) (`kDdgiIrradianceGamma`, RTXGI's
  probeIrradianceEncodingGamma; DdgiIrradiance decodes to E^(1/2) per probe and squares the blend), and the large-
  change test compares the mean of the NEW texels with the old ones in that encoding (the rays' arithmetic mean let
  one hot ray read as a 16x brighter probe). (3) The depth texel (cos^50 lobe, 0.63 rays an update on average, RTXGI
  tunes it for 256) took a lone ray 40 degrees off as a full estimate: it now enters by its weight, at a slower
  `1 - (1 - gi.hysteresis) x 64/256` = 0.995 (geometry rarely moves; a moved door settles its visibility in ~200
  updates). Owner's view (cam -24.90 1.35 89.34, rot -0.0431 -0.4556 -0.0221 0.8889, 00:00), HEAD vs now, candles
  steady: niche median 1.66 -> 1.10 %, p90 3.56 -> 2.56 %; the patch behind the cups 1.76 -> 0.11 % (largest step a
  frame 6.6 -> 0.2 %), the corner under the towel 10.4 -> 2.7 % (12.3 -> 2.5 %). With the level's candle flicker the
  niche stays at 2.7 % -- that is the flicker itself. Price: E^(1/5) averages a noisy probe low (Jensen): the room
  view -2.1 %, the niche view -3.7 %, its darkest corner -28 % (linear blending with the other fixes: -1.6 % on the
  niche, but hot patches 2.2 % instead of 1.4 %). Cost: trace 0.134 ms, update 0.068 ms (0.14 / 0.11 before); the ray
  target 25 MB (+8). A noon -> 23:00 jump still follows: 0.5 % of the day's bounce left at +40 frames.
- **Probe relocation** (RTXGI ProbeRelocationCS, owner: "добей остаток в углу шкафа"): ddgi_update_cs `DdgiRelocate`
  moves a probe by its 32 fixed rays -- inside geometry (a quarter on back faces) through the nearest back face and
  half the minimum beyond; nearer a front face than `kDdgiMinFrontfaceSpacing` (0.225 spacing = DdgiIrradiance's
  surface bias reach; RTXGI's probeMinFrontfaceDistance is 1 world unit) toward the farthest one by just what clears
  it, below 0.9 of the minimum only; at most 0.45 spacing off its grid point (clamped, where RTXGI rejects the move).
  RTXGI's move back toward the grid point is left out (a probe pushed out of a wall would walk back in and out), and
  a cell allows `kDdgiMaxMoves` (3, state bits 6-7): RTXGI runs relocation for a while and switches it off; without
  the budget probes between the one-sided curtain and its wall stepped clear of one face onto another none of the 32
  rays saw and started over every update (the curtain: p90 3.8 -> 7.1 %, 7 % of it over 10 % frame to frame). A
  door moved afterwards is not relocated around until the cell is re-entered or the generation changes. The
  offset is the second uint4 of the probe's slot in the state buffer (`DdgiStateIndex` / `DdgiOffsetIndex`); the
  trace starts there, DdgiIrradiance weighs visibility from there (trilinear weights stay the grid's), and a probe
  that moved starts over at its next update (`kDdgiStateMoved`: its history was seen from elsewhere). The fixed
  rays make it a fixed point: settled, nothing moves (gi.debug:2 after 3000 frames: no red in the niche or the room). `gi.debug:2` shows it -- per point, the 8 probes around it:
  red moved by their last update (red that stays = a probe that never settles), green off their grid point (most
  surfaces: the probes behind a wall were pushed out of it), blue inside geometry. The corner cabinet, candles steady,
  two launches: niche median 1.10 -> 0.94 / 0.93 %, p90 2.56 -> 2.41 / 2.40 %, the corner under the towel 2.7 ->
  1.0 / 1.1 % (largest step a frame 2.5 -> 1.0 %), the curtain beside it 2.16 -> 2.11 / 2.07 % (p90 3.8 -> 3.6 /
  3.5); HEAD had 1.66 % / 10.4 % / 2.86 % there. The patch behind the cups is ~15-20 % brighter (a probe that sat
  switched off in the cabinet's back now lights it). Cost alternated on one exe
  (fixes / + relocation, twice each): trace 0.153, 0.135 / 0.135, 0.142 ms, update 0.081, 0.071 / 0.069, 0.066 ms
  -- launch noise, nothing measurable. The noon -> 23:00 jump: nothing of the day left at +40 frames.
- Bindless scene slots 32-39 are the trace's (`BindlessTable::kScenePerFrame` 54). Lighting binds t18-t20 whenever
  the volume exists and reads them when `ddgiParams.x` (the spacing) is non-zero -- `decisions_.giApplied`.
- `Pass_BuildAS`'s recording task now fans out to six RT passes; `TaskSystemLockFree` dependents_ holds 8 (4 aborted
  the first frame with a bare 0xC0000409 and no log line -- `--log-sync` did not help; the minidump's stack scan did).
- Cost (wind_test, 1440p DLSS Balanced): trace 0.10 ms in the bathroom, 0.18 ms on the grove; update 0.06 ms.
  `gi.debug:1` shows the bounce alone (the lamps' own passes still add), RED where no usable probe surrounds a
  point; `gi.debug:2` the probes' relocation and classification (below). `gi.enabled:0` = the frame before it.
  Developer Controls > GI: on/off, spacing, hysteresis, intensity -- persisted in graphics_settings.json `gi`,
  which overrides the compiled defaults at boot (a `--set gi.*` still wins, it is applied after) -- and the debug
  view (not persisted). The trace's price is persisted too since 2026-11-09 ("Trace cost", below).
- A black patch WITH probes around it is albedo, not a hole: the_bathroom_free's dark wood (cabinet, wainscot, floor)
  measured albedo x AO ~0.07 under a bounce ~1/16 of the candle-lit wallpaper -- check `gi.debug` before blaming GI.
- A/B a look with the exposure pinned to the metered value (`exposure.autoExposure:0;exposure.manualEv100:<adapted
  EV100 from get_readouts>`), not `autoExposure:0` alone -- that jumps to the manual default.
- A LARGE change is followed fast (RTXGI's probeIrradianceThreshold, made scale-free -- the units run from the
  day's 1e5 to the boosted night): when the mean of a probe's new texels and of its previous ones (both as
  E^(1/5), the atlas's encoding, so 4^(1/5) there) differ by more than 4x in the same direction for 3 updates running
  (ProbeState bits 2-4), the irradiance blends at hysteresis - 0.75 until they are within 1.25x; the depth keeps its
  own slower hysteresis. A noon -> 23:00 jump
  (setTime, the slider): 0.98 alone still had +26 % of the day's bounce at a palm's foot 400 frames later, now +3 %
  at 40. The confirmation is what keeps 0.98's calm: taken at once, the 4x test pulsed a probe under the
  bathroom's countertop that sees the lit room through a few rays (+50..+89 % for 4-24 frames, 12 % frame to frame
  on the cabinet); confirmed, 0.05 % -- as before it.
- **What the trace pays for, and the probes nobody looks at** (2026-11-09, owner on the heaviest view, cam 37.93 4.63
  71.59 at 18:00, both cascades, the editor closed, wind frozen, alternated twice: "go through the frame's top consumers,
  GI first, optimise the code, and give knobs for the perf"). Before: trace 0.28 + 0.13 (far), update 0.07 + 0.065,
  lighting's sampling ~0.09 ms. Inside the trace the infinite bounce's lookup at each hit was 28 % (`gi.infiniteBounce:0`
  0.20 / 0.10), the sky ray at a hit 0.04 / 0.02, the bounce's Chebyshev visibility 0.03 / 0.02, the 200 m reach 0.02 /
  0.02 against 30 m, the lamps nothing at 18:00. Three changes with the same picture, one A/B each:
  (1) **a probe inside geometry traces only its fixed rays and blends nothing** (RTXGI ProbeTraceRGS; lighting and the
  bounce never read it): `gi.skipInactive:0` = before (transient). Coming back out (a door, a palm) it starts over (the
  moved flag): its atlases are as old as its last active update. ~-0.02 near, the far update -0.02.
  (2) **the 32 fixed rays every `gi.fixedRayPeriod`-th update** (4): their directions never change, so their answers hold
  in the probe's row while it stands where it stood -- the ray buffer's row is now the probe's own (`probeIndex`, not the
  dispatch group's), and a probe new to its cell, moved, or on its turn traces them. -0.03 / -0.02.
  (3) **probes no pixel reads sleep** (`gi.sleepPeriod`, 4): `ddgi_usage_cs.hlsl`, at the head of Main_GiTrace, stamps the
  8 probes round every 4th pixel each way (another of its 4x4 block each frame: all in 16 frames), both cascades, with the
  frame number (`Ddgi.Usage`, a uint a slot); a probe unstamped for 32 frames (behind the camera, under the ground, in the
  air) updates one turn in 4, staggered by a hash, and on that turn traces its fixed rays too. The trace and the update ask
  the same function (`DdgiProbeSleeps`) with the same stamp, so they skip the same probes. Trace 0.25 / 0.12 -> 0.10 /
  0.05, update 0.075 / 0.055 -> 0.039 / 0.027, the stamping 0.024: the GI passes 0.50 -> 0.24 ms (8: 0.20), GPU frame
  5.0 -> 4.69. The picture standing still is the same (the 18:00 view 1.17-1.23 % of pixels over 8 levels against the same
  arm twice 1.22 %; the bathroom by day within its own drift); turned 180 degrees 4 s after the clock moved 18:00 -> 17:30,
  2 s later 1.75 % of pixels off the settled frame against 1.04 % without sleep (right after the turn both ~11 %: DLSS).
  `gi.sleepPeriod:1` = every turn, and no stamping pass.
  The rest are knobs with a price in the picture (Developer Controls > GI "Trace cost", graphics_settings.json `gi.*`,
  `--set gi.*`): update divisor / far divisor (4 / 4; 8 halves the trace and the update, the light follows twice as
  slowly), rays per probe (`gi.rays` 16-64, 64; 32 = -0.13 ms trace, -0.04 update, and the bathroom by day 4 levels
  DARKER -- a noisier estimate averages low as E^(1/5)), ray reach (200 m), infinite bounce, its visibility
  (`gi.bounceVisibility`; off LEAKS: the bathroom by day +12 levels), the sky ray at hits (`gi.skyRay`; off: every hit sees
  the open sky -- the bathroom washes out, +109 levels), the lamps at hits (`gi.lights`). Outdoors the last three move
  the 18:00 view 0-3 levels. Tried and left: skipping the update's cos^50 weights under 0.75 (kept: free, but the
  update is not ALU-bound -- no measurable change); `pow(e, 2.5)` and the atlas sizes as constants in DdgiIrradiance (the
  same). GBV (`GiTrace,GiUpdate,Lighting,Skybox` + the Skybox self-test, `--sweep` over every knob above): clean.
  MEASURING IT: `gi.*` survives `reset_settings` -- a `gi.far:0` arm left the far cascade off for every later one (its
  rows then read the last EMA, `uses 0` in `get_profile`); name every gi knob in each arm's base.

## Local-Light Falloff -- Metres, Not UE's Centimetres

`LightDistanceAttenuation` (`shaders/utils.hlsli`, every point/spot path: the light passes, glass, the RT
hit shading, the GI trace) is UE's `saturate(1 - (d/r)^4)^2 / (d^2 + bias)` with the bias **1 cm² =
`kLightDistanceBiasSqr` 1e-4 m²**. UE's literal `+1` is in UE units (cm); copied as `+1 m²` it dimmed every
lamp near its source -- 2x at 1 m, 5x at 0.5 m, 17x at 0.25 m -- until 2026-10-24. The volumetric fog's
`max(cellRadius * scale, 1)` floor is 0.01 m for the same reason. Any UE constant that is a LENGTH (a bias,
a radius, a distance) must be divided by 100 when it is transcribed. A light's `radius` is UE's attenuation
radius -- a culling window, not physics: it cuts 12 % at r/2 and 65 % at 0.8 r, so a room-sized light wants a
radius about twice the room.

**Checked against UE 5.8 itself (2026-10-24)**: the source (`DeferredLightingCommon.ush` / `CapsuleLightIntegrate.ush`
`rcp(DistSqr + DistBiasSqr)`, `DistBiasSqr = 1` cm², `PointLightComponent.cpp:145` lumens x 1e4 / 4pi) and a render:
the_bathroom_free imported into the owner's UE (Interchange `import_scene`, an unsaved blank map), the five candles
4 lm / 12 m / (1, 0.7, 0.42) at the fitted positions (0.2 cm), the moon 0.32 lux, manual exposure matched (UE
manual = 2^bias with the physical camera off, so bias = log2(1.44) + log2(nightBrightness) - our EV100), a linear
PPV (ToneCurveAmount 0, no bloom / local exposure). Direct light only (UE Lumen off, our GI off): ours / UE 1.2-1.6
at all eight points of the reference view, near a candle and across the room alike -- the same falloff, a uniform
~0.45-stop calibration offset of the comparison. With GI: ours / UE's PATH TRACER 1.14-1.70 (the same offset: our
DDGI within ~20 % of the reference), while Lumen gives about half that bounce in this room. Spot lights DIFFER:
UE 5.8 puts a spot's lumens into its cone (`SpotLightComponent.cpp:97`, 1e4 / (2pi (1 - cos outer))), ours spreads
them over the sphere (`CandelaFromLumens`, UE4's old rule) -- with a 30-degree outer half-angle the same lumens
are ~15x brighter in UE. Not changed (every spot in the levels would brighten); decide before porting a UE spot.

## Lamps on the Water -- a Local Sun, by the Light Grid

Since 2026-12-04 (`docs/light_grid_plan.md`, L7) the surf-sim water surface takes the point and spot lamps
(`shaders/ocean_lamps.hlsli`; the run-up surface takes none). To the water a lamp is a local sun: its glint is the
sun's GGX (F0 0.02, `OceanGlintRoughness`, x `specularParams.x`), its light into the body goes through `Refraction`'s
deep scatter line by `BodyEntry(L.y)` and its diffuse line by `SurfaceEntry(L.y)` x N.L ("The Water Body's
Colour", below) -- no preset floor, a lamp is not a low sun --, through a
crest by the sun's lobe ("Light Through a Crest", below), and the foam
takes it through `LitFoamColor`'s wrap. A lamp's light at the point is `RtEvalPointLight` / `RtEvalSpotLight`
(`rt_lights.hlsli`: the deferred passes' range, cone and falloff), so the water is to sand under a lamp what it
is under a high sun. Punctual; a lamp under the surface (`L.y <= 0`) is skipped. The lamps' buffers and the light grid
are t31-t34 of the surf-sim table (`shared/ocean_slots.h`), published by `SceneRenderer::PublishLightGridInputs` into
`DirectPassInputs`; without any of them, or with `ocean.lamps:0` (transient), `OceanCB.lampParams.x` is 0 and the
water is the water before L7 (exact zeros added). The walk is glass's: the pixel's cell, or every lamp in a uniform
loop when the grid is one cell -- with `lights.grid:0` the water pays for EVERY lamp per pixel (105 lamps, the water
full-screen at 1440p: +1.9 ms against +0.14 ms by the grid).

A lamp with a shadow slot shades the water as it shades glass: `shaders/local_light_shadow.hlsli` is glass's read
(VSM pages when `vsmParams.x`, else the spot / point atlases or the local pool; the cube PCF of 8 taps, the spot's
3x3), shared by both through the `LLS_*` macros -- glass's bytecode did not change. The water is a receiver only: one
factor on the lamp's E, so glint, body and foam darken together; the bias is along the water's normal. The atlases and
the pool are t35-t37 of the surf-sim table (a pixel shader's read: `Main_Transparent` and glass's `Main_Translucent`
declare the atlases `kSrvAll`, `SceneRenderer::DeclareLocalShadowAtlasRead` -- the light passes leave the spot one
NON_PIXEL); `OceanCB.lampParams.y` is 1 when they are bound and `ocean.lampShadows`
(transient, default 1) is on. Under VSM the page request marks the lamps' pages on the water plane as it marks the
sun's (`VsmWaterPlane().z`, `MarkLocalLights` in `vsm_page_request_cs.hlsl`): over deep water nothing opaque under the
surface asks for them, and without the marks the shadow there is read from coarser pages (a buoy's cage smeared). Cost:
8 shadowed lamps round two boats, the water most of a 1440p frame, +0.47 ms on `Ocean.Surface` (VSM and Legacy alike);
the page request itself did not move.

## Light Through a Crest -- the Water's Subsurface Term

Since 2026-12-09 (owner: "at a low sun, isn't there too much see-through? how right is it by the physics?", then
"fix all of it, and do it for the point and spot lights too"). `SubsurfaceScattering` / `OceanSubsurfaceLobe` in
`shaders/ocean_surface_common.hlsli`, applied in both surface variants' `Refraction`; the lamps' in
`ocean_lamps.hlsli` `OceanAddLamp` (`OceanLampLight::subsurface`).

- **What it is.** Water scatters almost only forward: a wave glows where the eye looks toward a light through the
  thin water of its crest, on the face turned away from that light. One lobe per light -- the sun or the moon, and
  every lamp of the pixel's cell:
  `sunScatterStrength x facing x crest x (L . ray)^(1 / scatterSpread) x (0.5 - 0.5 L.N)^3 x the light x tint`, with
  `crest` the cube of the point's height between a trough (0) and a crest (1) of the LIVE sea
  (`OceanCB.heightFogParams.y` = `OceanSimulation::ReferenceWaveHeightAt(GetWindForce01())`, trough to crest;
  `sssHeightBias` shifts the point by crests), `facing` the old `viewAlignmentStrength` blend, and
  `tint = sssColor^(1.75 .. 1/4)`, trough to crest -- the level's colour is the light after a wave at the mean
  level, a crest's tip a quarter of that path, so the lip is paler, not greener. The sun's lobe takes the sun at full
  strength under the body's shadow (not `SunBodyEntry`: a crest is lit through its back face, not through the mean
  horizontal surface). It is Atlas' crest term (GDC 2019, "Wakes, Explosions and Lighting", slide 52, read from the
  slide: `(k1 H <L.-V>^4 (0.5 - 0.5 L.N)^3 + k2 <V.N>^2) Css Lsun / (1 + Lambda(L)) + k3 <L.N> Css Lsun + k4 Pf Cf
  Lsun`); Atlas' k2 and k3, Crest's "base" and Unity HDRP's "body" / "ambient" scattering are our deep-scatter and
  diffuse lines (Atlas' k2 as a style term: "The faces turned to the eye", below). At 0.35 a crest lit from behind
  returns 0.05-0.1 of a white surface's light by the formula -- single scattering over 0.3 m of coastal water is
  about that (an estimate, not a measurement) --, but that is the best face of the highest crest: "The strength",
  below.
- **What it was.** `sssColor x saturate(sun lobe + "sky" lobe) x (sun + sky) x 6 m / (6 m + distance)`: the "sky"
  lobe took the sun and knew no azimuth, the height factor was 0.5 at the mean level, the colour was one saturated
  green for any path, the fade was a pool that followed the camera, and the body's shadow was applied twice. Measured
  on wind_test (camera `27.41 2.63 160.96` pitch 8, sun 8 degrees = clock 18.288, exposure pinned, wind frozen, 8
  probe points of radius 12, `ocean.sssR|G|B` on / off alternated twice): 17 % of the water's luminance toward the
  sun (yaw 257; 23 % at one point), 32 % AWAY from it (yaw 77; 59 % at one point), 33 % across -- an equivalent
  albedo of 0.03-0.06 over the body's 0.012-0.026, the sea emerald all round at dusk and turquoise by day. After:
  0 % at the same points both ways (2 % at one): the light is on the crests' far faces only.
- **By day the sea's colour is the body's** (`deepScatterColor`, `diffuseColor`): wind_test at a sun 30 degrees up
  went from turquoise to its body's blue. A greener sea is those two colours' job, not this term's ("The Water
  Body's Colour", below, says what they should be).
- **A sun 2 degrees up** gives an amber crest (the sun's colour x the tint), not green patches.
- **No sky lobe, no fade.** `skyScatterStrength` and `sssFadeDistance` are gone (the struct, the JSON, both panels,
  `data/ocean/default.json`; a level's old keys are ignored on read and dropped at its next save;
  `subsurfaceParams.y` is free). From above the water a forward lobe reaches only the sky at the horizon behind the
  wave, 1 / (n + 1) of the lobe: at 0.35 that changed 0.11 % / 0.09 % of the pixels by more than 8 levels (away from
  / toward the sun, the floor 0.02 %). The Fresnel weight takes the far water to its reflection without a fade.
- **Lamps.** The same lobe with the lamp's direction and illuminance (shadowed as its glint is). It shows for a LOW
  lamp behind waves (a point lamp 0.8 m over the water, seen from 12 m across them: green through the near faces); a
  lamp high over the water has `(0.5 - 0.5 L.N)^3` near 0 and lights the body only. The cyan patch under the owner's
  camera at dusk is Lamp 080's BODY light (a spot 3.8 m up at `24.6 3.8 155.9`), not this term.
- **The strength is 1.5** since 2026-12-10 (owner: "I in fact do not see the SSS now: at a high angle the direction
  vector leaves none of it, at a low one it is damped"; 0.35 before). Inspector "Crest Scatter" (the level's
  `sunScatterStrength`, the lamps' too; `ocean.crestScatter`, with `ocean.scatterSpread` and `ocean.sssHeightBias`,
  in `set_settings`). The 0.35 fitted the best face of the highest crest and left nothing on a real sea:
  `(0.5 - 0.5 L.N)^3` is 0.08-0.33 on faces 0-30 degrees steep, the crest factor about a quarter on average,
  `1 - F` 0.4-0.7, and the lobe sits in the glitter path. Measured on wind_test's open sea (camera `27 2.6 1500`,
  2560x1440, the exposure metered once a view and pinned, `wind.freezeAt:30`, clouds off; the water's pixels more
  than 8 levels from strength 0; the floor, one arm twice, 0.0-0.2 %):

  | view | 0.35 | 1 | 1.5 | 2.5 |
  |---|---|---|---|---|
  | sun 8 degrees up (clock 18.288), toward it (yaw 257, pitch 5) | 8.2 % | 21.0 % | 27.7 % | 36.7 % |
  | the same sun, 35 degrees off it (yaw 222) | 6.4 % | 16.0 % | 20.9 % | 27.6 % |
  | sun 15 degrees up (17.543), toward it (yaw 248.5, pitch 4) | 6.2 % | 16.5 % | 22.1 % | 29.9 % |
  | sun 5 degrees up (18.621), toward it (yaw 261.5, pitch 4) | 10.4 % | 24.6 % | 31.6 % | 40.8 % |

  0.35 against 1.5, alternated twice: noon across the sun (12.5, yaw 255.4) 0.1 %, noon toward a sun 37 degrees up
  (yaw 165.4, pitch 6) 2.0 %; at night with the level's lamps on, toward a lamp 0.8 m over the water
  (`24 0.8 170`, yaw 177, pitch 4) 6.0 % against a floor of 1.4 % -- the crest before the lamp glows --, the
  owner's night view of the beach (`27.41 2.63 160.96`, yaw 207.9, pitch -2.4) 0.9-1.1 %, its floor. At 2.5 the
  near crests read as yellow-green paint; 1.5 was picked from the sheet. By day no strength shows: that is the
  lobe, and "The faces turned to the eye" below. wind_test, `data/ocean/default.json` and the compiled default
  hold 1.5; atoll, demo and occlusion_test hold their own 0.35 in their files.
- **No line at the mean level** (same day, owner, of the 2.5 panel: "the border of the transition from the sss is
  strongly visible"). `crest` was a linear ramp, `saturate(y / half the reference height + bias)`: nothing below
  the mean level, and its foot a straight line across the face of every far wave, where a wave is a few pixels
  high. Shown by the bias: at 0 -> 0.5 -> 1 the line walked down the face (53 % and 70 % of the water changed).
  Now the weight is the cube of the height between a trough and a crest, and the tint's path one line through the
  same height (1.75 of the mean level's path in a trough, a quarter at a crest's tip): no level at which the light
  begins, the ramp's mean over a wave (1/4) and its 1 on a crest, so the strength means what it meant -- at 1.5
  toward the sun at 8 degrees the water's mean is 111.5, 90.3, 53.8 with the ramp and 112.0, 91.4, 53.9 with the
  cube, 23.6 % against 27.7 % of its pixels moved from strength 0 (the ramp twice: 23.6 / 23.3 %). The square of
  the height (38.6 %, +3 levels of the mean) and its smoothstep (52.9 %, +8) were brighter seas, not softer edges.
  The arms were swapped by the shader's hot reload in one session of my editor; the table above is the cube's,
  and a cold start of the rebuilt binaries reads the level's 1.5 the same (111.9, 91.5, 54.1; 27.1 % from 0).
- **Away from the light there is none, and that is the water** (same day, owner: "a candle under a lamp shows its
  SSS at any angle of view -- why is it different here?"). Wax scatters light hundreds of times within a
  centimetre and absorbs almost none: the light forgets where it came from and leaves by every side. The level's
  Chl 1 water scatters once in 3 m (b 0.30 1/m at 550 nm), 99 % of it forward (the particles' backward share is
  0.8 %), and absorbs within 12 m (a 0.08 1/m): a crest 1 m thick is a third of ONE scattering event, and what
  comes out of it keeps the light's direction. What water sends back at any angle is the body, `pi x Rrs` -- half
  a percent, there in every frame and dark. A sea glows from every side where it is wax: foam and aerated wakes,
  silt, a bright bed under a few metres. Measured at the sun 8 degrees up, strength 1.5 against 0 (alternated
  twice), the frame's centre 0 / 35 / 60 / 90 / 180 degrees off the sun: 27.2 / 20.7 / 24.6 / 9.4 / 0.0 % of the
  water (each view at its own metered exposure; a frame is 80 degrees wide). `scatterSpread` 0.2 -> 0.5 / 1 / 2
  widens it across the sun (0 -> 19.0 / 24.5 / 28.4 %) and never past 90 degrees (away: 0.0 %). A glow away from
  a low sun is a style, and it is "Face Glow" over a raised `lowSunBodyLight`: away from the sun at 8 degrees
  Face Glow 2 / 4 moves 6.0 / 19.9 % of the water at the level's floor 0.1 and 25.7 / 45.4 % at 0.5.
- **The faces turned to the eye -- a style term, off by default** (same day). By day the crest's lobe is nothing by
  its construction, and by the physics there is nothing to add: a deep sea's body sends the same half a percent
  from every face. Games glow there all the same, so `OceanFaceGlow` is that glow as an option: Atlas'
  `k2 <V.N>^2 Css Lsun` -- `sssColor x (V.N)^2 x the light that ENTERED the water` (the sun through `SunBodyEntry`
  under the body's shadow, the sky's fill, the lamps' body light), added in both variants' `Refraction`. Inspector
  "Face Glow" (the level's `faceGlowStrength`, 0; `ocean.faceGlow`), counted in the body's brightness: at 1 a face
  turned straight to the eye adds the luminance `deepScatterColor` sends (`OceanRenderable::GetSubsurfaceParams`
  packs `strength x luminance(deepScatterColor) / luminance(sssColor)` into `subsurfaceParams.y`: 0.0086 a unit
  for the Chl 1 water). As a plain share of `sssColor` -- a path's transmittance, a hundred times the body's
  reflectance -- 0.05 was turquoise milk (64 % of the water, +25 levels of green) and the knob's whole use lay
  below it. Measured as above, against 0: noon across the sun 1 / 2 / 4 -> 23.6 / 43.8 / 58.0 % of the water (its
  mean 38, 84, 112 -> 39, 88, 115 / 40, 93, 118 / 43, 101, 124), looking down 15 degrees 20.8 / 43.4 / 57.1 %,
  from 10 m 8.9 / 27.9 / 45.1 %; at a sun 15 degrees up 2 / 4 -> 0.0 / 7.1 %, at 8 degrees 0.0 / 0.1 % -- it
  leaves with the body's light, where the crest's lobe begins. 1 is a green depth in the near faces, 2 reads
  clearly, 4 is a strong turquoise.
- **Cost.** `Ocean.Surface`, old shaders against new on one binary, alternated three times, my editor with the
  panels closed, 2560x1440 DLSS Balanced, wind frozen: open sea at a sun 8 degrees up (`27.41 2.63 220.96`, yaw 257,
  pitch 8) 0.536 -> 0.521 ms; night toward Lamp 080 (`24.0 0.8 170.0`, yaw 177, pitch 4) 0.461 -> 0.463; the owner's
  night view (`27.41 2.63 160.96`, yaw 207.9, pitch -2.4) 0.362 -> 0.376 -- all inside the rounds' spread (0.06 ms).
- **Gates.** `check_shaders.py` is the run-up variant's only compile here (`ocean::g_shoreRunup` defaults to
  false). The narrowed GBV `--gbv-passes=Transparent,Skybox` did not reach its first frame in 400 s (the ocean
  shader's patching) and was not run to its end: allow 20 min, as for Lighting.

## The Water Body's Colour -- a Water Type, by Ocean Optics

Since 2026-12-09 (owner: "look in the sources what the water's colour should be and fit ours"). The numbers come
from `python tools/water_color.py [chl ...]` (its header names every source); `--keys <chl>` prints a level's
`ocean.render` keys for a water type and the same as a `set_settings` string.

- **What the sources say.** A deep sea's own colour is its water-leaving light, the remote-sensing reflectance
  `Rrs` = f(bb / (a + bb)): absorption `a` is pure water's (Pope & Fry 1997) plus the plankton's and the dissolved
  matter's, backscatter `bb` the water's (Morel 1974) plus the particles' (the Ocean Optics Web Book's classic
  Case 1 model, by chlorophyll in mg/m3; Lee's QAA turns it into `Rrs`). As a diffuse reflectance, `pi x Rrs`, in
  linear sRGB:

  | Chl | water | body `pi x Rrs` | luminance | through 4 m | through 16 m |
  |---|---|---|---|---|---|
  | 0.03 | the clearest gyres | 0.0003, 0.0029, 0.0336 | 0.0046 | 0.30, 0.81, 0.96 | 0, 0.41, 0.80 |
  | 0.1 | open tropical ocean | 0, 0.0044, 0.0245 | 0.0049 | 0.30, 0.79, 0.93 | 0, 0.39, 0.70 |
  | 0.3 | open temperate ocean | 0, 0.0056, 0.0172 | 0.0052 | 0.30, 0.77, 0.87 | 0, 0.35, 0.54 |
  | 1 | a productive coast | 0.0005, 0.0064, 0.0111 | 0.0055 | 0.30, 0.73, 0.74 | 0, 0.27, 0.29 |
  | 3 | a bloom | 0.0014, 0.0062, 0.0070 | 0.0052 | 0.29, 0.65, 0.55 | 0, 0.17, 0.09 |

  The body is DARK -- half a percent of a white surface's light for every type -- and the type moves its hue, from
  ultramarine to a green-grey; most of what the eye takes for the sea's colour is the sky in it. Turquoise is not a
  deep water's colour: it is a bright bed through a few metres of water, which takes the red in 3 m (0.29 1/m),
  carries the green 17 m (0.058) and the blue 50 m (0.02, clear water). The control: NASA's OC4 chlorophyll
  algorithm reads the model's own `Rrs` back as 0.02 / 0.08 / 0.20 / 0.56 / 1.6 for 0.03 / 0.1 / 0.3 / 1 / 3 (the
  classic model is a little bluer than the world's average).
- **What the shader does with it.** `Refraction`'s body is `deepScatterColor x E / pi`, E the irradiance that
  entered the water: the sky's at the surface normal plus the sun's through `SunBodyEntry` = sin(elevation) x
  (1 - F), over the preset's `lowSunBodyLight` floor. Until this date that ramp was normalised to 1 at 12 degrees
  and capped: the deep-scatter line, which has no cosine of its own, took the sun whole at every height above it --
  twice the light at 30 degrees, seven times at 12. `BodyEntry` now carries the cosine; the diffuse line has N.L and
  takes `SurfaceEntry` (1 - F alone, `SunSurfaceEntry` with the floor); the lamps' two lines the same
  (`ocean_lamps.hlsli`). So `deepScatterColor` IS `pi x Rrs`; `diffuseColor` is a share of it shaded by the wave's
  facet (Atlas' k3) -- physically 0 in clear water, whose light comes from metres down, not from the facet -- and
  `sssColor` is the transmittance over a wave, about 4 m (its crest takes the fourth root).
- **Over a bed** (`ColorThroughWater`): bed x T + body x (1 - T), a channel each -- the shallow-water model (Lee et
  al. 1998, Maritorena et al. 1994) --, T the absorption gradient at exp(-path / `absorptionDepthScale`), the path
  the view's through the water plus the bed's depth. `fogDensity` is murk on top: a grey extinction along the
  view's path that multiplies T (0 = the gradient's water alone). Before, the body came in by that fog ALONE,
  `lerp(bed x T, body, 1 - exp(-fog x path))`: over a bed the water had none of its own colour where the fog was
  thin. No bed shows through an endless path: T goes to 0 over the gradient's last 5 %, whatever its first key
  holds (wind_test's is not black).
- **wind_test, measured.** Its colours were `deepScatterColor` (0.0006, 0.012, 0.040) + `diffuseColor` (0, 0.022,
  0.027): luminance 0.012 + 0.018 against the sources' 0.005, G/B 0.3 and 0.8 against 0.18, and at 30 degrees the
  deep line doubled -- an azure pool to the horizon. With the shader's change alone the level's open water is 15-25 %
  darker at every hour (a 400-pixel box of the tone-mapped frame from the boat's level, G / B: noon 0.22 / 0.46 ->
  0.17 / 0.37, the sun at 30 degrees 0.21 / 0.34 -> 0.18 / 0.26, at 8 degrees looking away 0.12 / 0.15 -> 0.10 /
  0.12). The first fit shown was Chl 0.1 with `diffuseColor` 0: the open sea ultramarine (the same boxes 0.04 /
  0.17, 0.12 / 0.18, 0.08 / 0.11), the shelf round the island turquoise -- the bluest water there is, and the
  owner asked where the green went ("Atlas' sea, measured", below).
- **wind_test holds Chl 1** since 2026-12-09 (owner: "write us Chl 1 and fog 0.1"): `deepScatterColor` (0.00055,
  0.00635, 0.01106), `diffuseColor` 0, `sssColor` (0.296, 0.727, 0.741), the absorption gradient's four keys at
  the positions they had (the first one black), `fogDensity` 0.1 as it was -- `tools/water_color.py --keys 1`,
  written into the file's own lines (15 of them). The same boxes: 0.05 / 0.10, 0.12 / 0.14, 0.08 / 0.10 -- the open
  sea a dark teal-blue with the green share the old colours had, the shelf round the island green-turquoise. The
  level reads them: the frames of the file against the same colours through `set_settings` in one session differ
  by 1.06 / 0.15 / 0.61 % (noon from 25 m, the boat's level at noon, the sun at 30 degrees) against a floor of
  1.03 % (the file twice), a control of 59 % against Chl 0.1. Two SESSIONS of one water differ by 9-25 % at equal
  means: `wind.freezeAt` holds the waves' clock, not the foam's and the surf sim's state -- compare arms inside
  one session. The default preset `data/ocean/default.json` and the compiled defaults (`OceanRenderConfig`,
  `OceanSimulationConfig.h`) hold the same keys (owner: "yes, into the preset too"): a level without its own
  colours reads them -- wind_test without the four keys answers `get_settings` with the Chl 1 values from the
  preset, and with a preset that lacks them too from the compiled defaults (both within 2e-8). The other levels
  (atoll, demo, occlusion_test) and the other presets keep their own.
- **The Water Type knob** (2026-12-10, owner: "make a knob for Chl too, which can change the set of params under
  the hood"). `ocean::ApplyWaterType(render, chl)` (`sources/ocean/OceanWaterType.cpp`) is `tools/water_color.py`
  in C++, formula for formula: it sets `deepScatterColor` (`pi x Rrs`), `diffuseColor` (0), `sssColor` (4 m of this
  water) and every key of `absorptionColors` at the key's OWN position over the config's `absorptionDepthScale`,
  and names the type in `waterChlorophyll`; the murk (`fogDensity`) and every strength stay the level's. Inspector
  and Ocean Controls "Water Type (Chl)", the first row of "Surface color", a logarithmic 0.01-10 mg/m3 (one edit,
  one undo step); `ocean.chlorophyll` in `set_settings`. The colours are what a file holds and what loads --
  `waterChlorophyll` is the knob's position alone, a file with the key and no colours gets the compiled ones --,
  and a tint, a key or the depth scale changed by hand since shows the knob as "custom (1.00)"
  (`ocean::MatchesWaterType`, two parts in a thousand): moving it sets the type's colours again. Measured on the
  open sea as in "Light Through a Crest" (noon across the sun, the exposure pinned at Chl 1's; the water's mean
  colour and the share of its pixels more than 8 levels from Chl 1's):

  | Chl | 0.03 | 0.1 | 0.3 | 1 | 3 | back to 1 |
  |---|---|---|---|---|---|---|
  | mean | 38, 64, 150 | 37, 74, 137 | 37, 80, 125 | 38, 84, 112 | 43, 83, 103 | 38, 84, 112 |
  | moved | 85.5 % | 80.5 % | 68.5 % | -- | 59.7 % | 0.0 % |

  Toward a sun 8 degrees up the type shows in the crests alone: 7.8 / 1.8 / 0.1 / -- / 0.6 %. Typed into either
  panel's row as a person does (MCP `ui`: ctrl+click, the number, Enter), 0.1 and 0.3 give the table's colours in
  the scene and, from the Inspector, in the document; `undo` is one step back to Chl 1. Gate:
  `inspector_regression` `TestAWaterTypeIsTheToolsColours` -- the knob's colours against `--keys 0.1` and
  `--keys 1` to six decimals, the compiled water is Chl 1's, a round trip through the JSON; with the particles'
  scatter 0.30 -> 0.31 it FAILS at "water type Chl 0.100000: the body is the tool's pi x Rrs". A number changed
  in the tool is changed in the `.cpp` too.
- **Water Brightness** (2026-12-23, owner: the Water Type knob must not break the brighter water he picked, "put it into an
  art knob beside it"). `OceanRenderConfig::bodyBrightness`, key `bodyBrightness`, `ocean.bodyBrightness` (0-10, 1 = the
  type's own), the row under "Water Type (Chl)" in the Inspector and in Ocean Controls. `ocean::BodyColour` = `deepScatterColor` x
  it is what the shader gets (no shader change), the faces' glow counts in it too; `ApplyWaterType` leaves it alone and
  `MatchesWaterType` does not read it. A brighter sea is this knob, never a hand-scaled `deepScatterColor`. wind_test holds 2: the
  troughs against the sun go from black to green; 3 and up reads as a pool looking down; the shallows hardly change, the light
  under a lamp over deep water glows more. Against the frame of the doubled colour 0.58 % of the owner's view moved (the
  floor's size), against x1 20.6 %. Gate: `inspector_regression` `TestTheWaterTypeKeepsTheBodysBrightness`; with
  `ApplyWaterType` setting it back to 1 it FAILS at "the Water Type knob leaves the body's brightness alone".
- **The atoll's skirt ends 12 m down** (`tools/gen_island.py`: `skirt_depth` -12 at a radius of 185 m, and no bed
  past it). 12 m of water does not hide a sand bed (owner: "12 m is deep enough not to see the bed, with waves
  all the more"): by the shallow-water form -- above the surface 0.52 x albedo / pi x T over the path down and up,
  a sand of albedo 0.4 -- the water over a bed 12 m down is, seen straight down, 10 times as bright as over the
  deep at Chl 0.1, 5 times at Chl 1, 3.7 times at Chl 2 (8, 3.6 and 2.4 times from a deck at a shallow angle,
  before the sky's reflection), and within 20 % of the deep only at 60 m, 30 m and 27 m. Waves blur a bed's
  detail, not its light; what hides a bed 12 m down is a coast's murk (sediment, dissolved matter), and that is
  `fogDensity`. So with `fogDensity` 0 the skirt's end is a hard ring from above; the level's 0.1 leaves a faint
  step there, and is why it stays. The engine's bed lacks the surface's 0.52 (the body's `pi x Rrs` has it): it
  shows a bed up to twice as bright against the body as the form does (not changed: the lagoon's look is the
  owner's).
- **Atlas' sea, measured** (owner: "so you want the green out of the water altogether? Atlas' own shots show it").
  Slide 54's panels, the water without glints and foam (the mean of the pixels between the 10th and 70th percentile
  of luminance; sRGB, then G/B linear): the sun at 45 degrees 38 62 77 (0.66), at 15 degrees 38 77 76 (1.03), at 5
  degrees 40 86 56 (2.39). Ours from `27 30 1500` pitch 35, 1.3 km off the island, looking across the sun (clock
  12.5 -- the level's highest sun is 37 degrees, it stands in for 45 --, 17.543 and 18.621; the exposure pinned per
  view): the level's colours 15 120 166 (0.50), Chl 0.1 34 63 121 (0.26), Chl 2 41 70 89 (0.61). So by day Atlas'
  water is a green temperate sea of about Chl 2 and as dark as the sources say, and a day sea's green is its water
  type's: Chl 1 has about the share the level's own colours had. Toward a low sun Atlas' sea turns green because
  its scatter terms take the sun whole at any height (k2 has the masking 1 / (1 + Lambda) alone, no cosine onto the
  mean surface) under a sun and a sky that stay white; ours darkens to the sky's reflection (Chl 2: 61 70 66 at 15
  degrees, 75 55 41 at 5 under the level's sunset sky). That look is the floor's, `lowSunBodyLight`: 0.5 gives 63 82
  73 and 79 66 42 -- a style, not the physics (a level surface takes sin(5 degrees) = 9 % of the sun and lets under
  half of that in).
- **Lamps at night.** Lamp 080's patch on the water (a spot 3.8 m up) dims with the same change -- by the formula
  its light enters at 20-40 degrees, 0.3-0.6 of what it was -- and with the fitted colours it is a faint blue under
  the glint. The lamps' crest term with the level's Chl 1 (a point lamp of 6000 lm 0.8 m over the water at `27.41
  0.8 226`, seen from `27.41 1.0 214` pitch 3; added by `addLights`, undone): `sssColor` on against 0 changes
  10.3 % of the pixels (the floor 0.86 %) -- teal through the faces of the waves between the lamp and the eye.
- **The pictures.** My editor, 2560x1440 DLSS Balanced, `wind.freezeAt:30`, the exposure metered once per view on
  the old shader and pinned: noon (clock 12.5) from `27 90 300` yaw 180 pitch 35 and `27 25 215` pitch 20, the boat
  level at `27.41 2.63 220.96`, the sun at 30 degrees (15.618) and 8 (18.288) toward and away.
- **Gates.** `check_shaders.py` (every permutation; the run-up variant's only compile). No C++ changed.

## The Water Against Ocean-URP -- What Is Carried Over, What Is Ours

The water came from gasgiant/Ocean-URP (MIT). On 2026-12-09 it was read against that repository line by line (its
commit `47db0cd` of 2023-11-04; owner: "see how exactly our water is carried over, is everything right").

- **The same, to the formula.** The simulation whole: the spectra (`OceanSpectrum.cpp` = `Oceanography.hlsl`:
  JONSWAP with the TMA depth term, Hasselmann's spread, the dispersion with its capillary term), the cascades'
  lengths and wave-number bands, the initial spectrum's amplitude and its conjugate, the time evolution and the
  packed derivatives, the FFT (inverse, unscaled, the sign permute after it), both mip chains, the foam's Jacobian
  and persistence, the wind force's blend of two presets, the equalizer (ours evaluates the filters where the
  reference bakes a 128-texel ramp, half a texel off). The surface: the clipmap's vertex and morph, the cascades'
  fade weights, the UV warp, the displacement and the derivatives, the foam's coverage, trail texture, detail and
  under-water layer, the mean Fresnel, the slope variance by distance, the refraction's coordinates.
- **Ours, on purpose.** The level's `normalScale` on the slopes (the shader's `kNormalScale` 1.5 from 2025-10-28,
  1 by default since 2026-12-10, "Is the Sea Too Dark" below); the sun's glint (GGX and a sphere light where
  the reference has Bruneton's) and the sky's reflection (the prefiltered cube by the slope variance's roughness
  where it has a mean sky radiance over a sky map); the specular under foam, `(1 - coverage)^5` (2026-09-14); the
  body, the crest term and the colour through water (the two sections above); the engine's fog for the horizon
  blend; the shore, the wake, the lamps, the sun's and the clouds' shadows, the G-buffer layer; a readback that
  mirrors the vertex shader. `mul(worldToWind, v)` turns the wind onto +x; the reference's matrix turns it to twice
  its angle (its slip: the slope variance's upwind / crosswind split, 15 % at most, lies on another axis there).
- **The one thing the port had lost: a shading normal that faces away from the eye is mirrored back** about the
  view direction (`OceanFaceViewer`, `ocean_surface_common.hlsli`; the reference's `if (backface) li.normal =
  reflect(li.normal, li.viewDir)`), the normal and the reflection's normal, in both surfaces. The normal map is
  finer than the mesh and the level's `normalScale` steepens it: at a grazing view the far faces of a visible
  point's ripples
  turn away. Unmirrored, the mean Fresnel's `1 - N.V` went above 1 -- such a face reflected MORE than the water at
  the horizon does (|N.V| 0.2 at a slope deviation of 0.14: a weight of 0.85 where the mirrored normal gives 0.23)
  -- and its reflected ray pointed into the water (the `abs` on its height covered that). Measured in one editor
  session, the arms swapped by the shader's hot reload (rows 1, 2 and 4 twice), `wind.freezeAt:30`, the exposure
  pinned per view; the share of the water's pixels more than 8 levels apart, the floor (one arm twice) 0.04-0.18 %:

  | view (wind_test, the open sea at `27 y 1500`) | the water | its far quarter |
  |---|---|---|
  | the deck, 2.6 m, pitch 4, across the sun (clock 12.5) | 1.6 % | 3.4 % |
  | 10 m, pitch 10, across the sun | 2.2 % | 5.9 % |
  | the deck, toward a sun at 15 degrees | 2.2 % | 4.2 % |
  | the deck, toward a sun at 5 degrees | 4.1 % | 7.2 % |
  | 30 m, pitch 35 (few normals turn away from a steep view) | 0.6 % | 1.8 % |

  The far water darkens by about a level of 255: small, and where the reference has it. The rebuilt binary against
  the hot-reloaded arm: 0.04-0.21 %, the floor.
- **Not carried.** The under-water view (`GetOceanColorUnderwater`, the submergence mask). The foam's fade by
  altitude and distance (`coverage *= 1 - saturate((cameraY + viewDist / 2 - 2000) * 0.0005)`: no foam past 4-8 km
  from the deck) -- an aliasing guard with the reference scene's constants; whitecaps at the horizon are real, and
  ours go into the fog. The clock's wrap: the reference's time is a double taken modulo 18000 s; ours is a float
  that only adds (`OceanRenderable::Tick`), shared with the wind, the wake, the surf and the buoyancy. Its step is
  0.5 ms after 1.1 h, 2 ms after 4.5 h, 4 ms after 9 h (a frame is 16.7 ms), so a session of many hours moves its
  waves in coarser steps. A wrap has to reach every reader of that clock, and the reference's own pops (its
  frequencies are no multiples of 2 pi / 18000). OPEN, the owner's call.
- **Three settings nothing read are gone.** The reference's `anisoLevel`, `simulateFoam` and `updateSpectrum` had
  come over as fields, preset keys and controls of the Ocean window ("Anisotropy", "Simulate foam", "Update
  spectrum each frame"); changing one rebuilt the simulation and nothing else. The surface's sampler takes
  `textures.anisotropy`, the foam is always simulated, the initial spectrum is rebuilt when its inputs change. A
  preset's old keys are ignored and leave the file at its next save.
- **The slopes the spectrum makes** (`data/ocean/default.json`: 256 x 4 cascades of 600 / 56 / 5.3 / 0.49 m; the
  mean square slope the cascades resolve, before the level's `normalScale`): 0.013 at a wind of 1.5 m/s (force
  0.2), 0.051 at 2.5, 0.076 at 4.5 (wind_test's force 0.6), 0.097 at 7, 0.111 at 9.2; the rms height 0.02 / 0.08 /
  0.30 / 0.75 / 1.24 m. Cox and Munk's sea has 0.003 + 0.00512 U: 0.026 at 4.5 m/s. From 2.5 m/s up the preset's
  sea is 2-3 times a real one's slope variance at its wind, and the shader's `kNormalScale` 1.5 multiplied the
  shading's by 2.25 more until 2026-12-10 -- what made the sea read dark between its sparkles; it is the level's
  `normalScale` now, 1 by default ("Is the Sea Too Dark", below). The initial spectrum drops an amplitude under
  1e-6 (the reference keeps every cell): 57-71 % of the cells, 0.02-0.13 % of the slope variance, nothing of the
  height.
- **Gates.** `check_shaders.py` 336 / 336; Debug, Release_Editor, Release; the Ocean window read through MCP `ui`.

## Is the Sea Too Dark -- the Slopes, Not the Colour

Owner, 2026-12-10, of wind_test at 15:00 looking into the sun (`--cam-pos=126.11,9.46,199.89
--cam-rot=0.0223,0.9512,0.0707,-0.2994`: yaw 214.9, 8.5 degrees up; the sun 33.6 degrees up at yaw 211.6): "isn't the
ocean a little dark at these settings and this view? look at the references and the papers again."

- **By its energy it is not.** Measured by the pixel probe (pre-exposed linear, the exposure pinned at the view's
  metered EV100 15.01, `wind.freezeAt:30`, clouds off) looking away from the sun (yaw 35), the mean of five discs
  across the frame at each depression angle of the view, against what a real sea returns under OUR sky: Fresnel
  (n 1.34) over Cox and Munk's Gaussian slopes at wind_test's 4.5 m/s (mean square slope 0.003 + 0.00512 U = 0.026),
  the facets weighted by the area the eye sees, the sky's radiance by elevation as the probe read it at that azimuth
  (0.19 at the horizon, 0.095 at the zenith). The body is read apart by doubling its line in the shader:

  | depression | the water | its body | the rest | a real sea's reflection | the rest / real |
  |---|---|---|---|---|---|
  | 2 degrees | 0.115 | 0.005 | 0.110 | 0.072 | 1.5 |
  | 4 | 0.090 | 0.006 | 0.084 | 0.064 | 1.3 |
  | 7 | 0.075 | 0.007 | 0.068 | 0.053 | 1.3 |
  | 10 | 0.073 | 0.007 | 0.065 | 0.043 | 1.5 |
  | 15 | 0.055 | 0.009 | 0.046 | 0.029 | 1.6 |
  | 20 | 0.043 | 0.009 | 0.033 | 0.019 | 1.8 |
  | 30 | 0.034 | 0.010 | 0.024 | 0.008 | 3.1 |
  | 45 | 0.020 | 0.011 | 0.009 | 0.003 | 3.2 |

  Across the sun (yaw 305) the same: 0.112 at 2 degrees, 0.070 at 10, 0.017 at 45. The surface returns 1.3-1.8
  times a real sea's reflection up to 20 degrees and three times it below (stray glints and foam, where the sky's
  mirror alone is a few thousandths). The body is `deepScatterColor` x 2.0 in these units, the light on a white card
  (`waterLight`): 0.54 % of that card at Chl 1, 0.49 % at Chl 0.1 -- the water type moves the hue, not the brightness.
  A deep sea looked into steeply IS that dark: 2-3 % of the upper sky by Fresnel and half a percent of a white card
  from the body.
- **What reads dark is the faces between the sparkles, and that is the slopes.** The cascades make a mean square
  slope of 0.076 at this wind ("The slopes the spectrum makes", above) and the shader multiplied the shading's by
  1.5 (`kNormalScale`): 0.171, 6.6 times Cox and Munk's. The same sum with those slopes returns 0.033 at 2 degrees
  where the real sea returns 0.079: faces that steep turn to the eye and mirror the dark upper sky at 4-13 % where a
  real sea's mirror the bright low sky at 20-45 %. The far water does not fall that low only because its normals are
  mip-filtered flat with distance. And the sun's glitter, which a real sea of this wind holds in a path, covers
  the frame: sparkles everywhere, dark faces between them. Swapped in the owner's view (the shot's water decoded
  from sRGB; mid = 50-130 m beside the path, near = the bottom of the frame beside it):

  | scale | mid: quartile | mid: median | near: quartile | near: median |
  |---|---|---|---|---|
  | 1.5 | 0.071 | 0.153 | 0.018 | 0.046 |
  | 1.0 | 0.094 | 0.172 | 0.023 | 0.046 |
  | 0.585 (Cox and Munk's variance) | 0.131 | 0.199 | 0.032 | 0.051 |

  The probe's means move less, as they must (the same light, spread otherwise): the water at the horizon 0.239 ->
  0.264 -> 0.289, 50-130 m 0.143 -> 0.148 -> 0.164, near 0.123 -> 0.120 -> 0.124. Across the sun: 0.112 -> 0.126 ->
  0.142 at 2 degrees, 0.079 -> 0.086 -> 0.096 at 7, and 0.054 -> 0.042 -> 0.032 at 30 (the stray glints go).
- **The scale is the level's, and 1 by default**: `OceanRenderConfig::normalScale`, key `normalScale`,
  `ocean.normalScale` (0.25-2.5; "Normal scale" in the Ocean window, "Normal Scale" in the Inspector, both under
  "Specular and reflection"), `OceanCB.absorptionGradientParams.z` -> `OceanNormalScale()`. 1 = the slopes the
  cascades make. The owner, shown the cause: "set it right at once" -- the compiled default,
  `data/ocean/default.json` and wind_test hold 1.0; atoll, demo and occlusion_test name that preset and hold no
  key of their own, so they follow it. Picked from sheets of the owner's view, a deck 2.6 m over the water across
  the sun, 30 degrees down and the sun at 8 degrees, at 1.5 / 1.0 / 0.8 / 0.7 / 0.6: at 1.0 the water beside the
  path lightens and the glitter gathers into the path; from 0.8 down the shading is smoother than the waves it
  lies on and the water under a deck reads as oil, its reflection in patches -- so not Cox and Munk's 0.6, whose
  slopes the spectrum itself would have to make. A boat's wake is divided by the scale, so `wakeNormal` 1 stays the
  field's true slope. The unresolved variance of the sun's glint and the sky's blur (`roughnessScale`) does not
  follow it. The crest's light at 1.0, strength 1.5 against 0 toward a sun 8 degrees up: 21.7 % of the water
  (27.2 % at 1.5), 35 degrees off it 16.3 % (20.7 %) -- the strength stays.
- **Gates.** The knob read through MCP gives the hot-reloaded arms' numbers (at 1.0: 0.277 / 0.241 / 0.155 / 0.126
  at that session's EV 14.94, the arms' x 1.05 by the EV; back at 1.5 the first reading). `inspector_regression`
  `TestTheNormalScaleIsTheLevels` (the default, a level without the key, a saved value, the span's ends): FAILS
  with the default changed under it. `check_shaders.py` 336 / 336, the six configurations, `--settings-selftest`
  (387 ranged rows).
- **The references.** Cox and Munk 1954 for the slopes; Mobley 1999 / 2015 for the surface's reflectance factor
  (the Ocean Optics Web Book's "Surface Reflectance Factors": 0.028 of the sky at 40 degrees from the nadir under a
  light wind, a table by wind, sun and view) -- the sum above is that factor under our sky. An image search for the
  view (the sun ahead and high, an island, from a deck) returned sunsets and generated pictures: nothing to measure.

## The Sun's Path on the Water -- a Physical Glint Tried and Taken Back

Owner, 2026-12-23, of wind_test at 15:00 toward the sun (`--cam-pos=44.01,7.52,247.61
--cam-rot=0.0093,0.9570,0.0308,-0.2884`, the sun 33.6 degrees up): "isn't the water a little dark against the sun?", then
"fix the path"; shown the result: "I don't like the change, the path looked better before it". The path is `OceanSunSpecular`
as it was. Do not put the arm below back for its numbers.

- **What was tried.** Cox and Munk's sum in place of GGX: a Gaussian of the slopes a pixel's normal has lost (the
  spectrum's energy by octave through the pixel's footprint) over the area the mesh's triangle shows the eye. On the sun's
  axis the glint (the probe, EV100 14.9) went from 0.56 / 0.78 / 0.94 / 0.70 at 2 / 7 / 10 / 20 degrees under the sun to 2.70 /
  1.73 / 1.41 / 0.77, the sum for the spectrum's own slopes being 2.90 / 1.92 / 1.53 / 0.79. The sum was met; the look was not: a white
  sheet far off where there had been sparkles.
- **Why the right sum looks wrong here: the slopes under it.** The spectrum's mean square slope is 0.076 at 4.5 m/s, Cox
  and Munk's 0.026: that sea's path is 10-12 degrees wide and about half as bright. By cascade 0.0108 is in waves over 9.4 m, 0.0400 in
  9.4-0.88 m, 0.0240 in 0.88-0.08 m, 0.0021 under 8 cm: under 30 cm at most a fifth (an estimate), where an oil slick, which kills the
  ripples, cuts a real sea's slopes two or three times. A photograph ("Lighthouses at Capo Ferro 03", Wikimedia Commons, the sun at
  36.6 degrees, EV100 17) shows a scatter of points; ours, before the arm and with it, is patches near.
- **OPEN, the owner's call: the body has no 1/pi.** `Refraction` adds the sun's illuminance to a sky that is already E/pi
  (`waterLight`; the probe reads 2.41 where E x entry + sky is 2.48 and E x entry / pi + sky 0.88), so the body is ~2.8
  times its own `pi x Rrs`. The lamps' body line has the same form (read, not measured). Put right in a trial and taken
  back: his view beside the path 5 % darker, looking 35 degrees down 30 % darker and less green (sRGB levels 10 / 28 / 35
  -> 11 / 19 / 26). `waterChlorophyll` 2 and the preset's tints were picked by eye over the body as it is.
- **wind_test shows the body at x2 (owner, 2026-12-23, from a sheet of x1 .. x6):** `bodyBrightness` 2, so ~5.6 times its own
  `pi x Rrs` -- "Water Brightness" in "The Water Body's Colour".

## The World Light Grid -- the Ray Hits' Lamps

Since 2026-12-05 (`docs/light_grid_plan.md`, L8) the ray hits -- the RT reflection trace and the glass reflections
(`rt_reflect_common.hlsli`) and the GI probe trace (`ddgi_trace_cs.hlsl`) -- can walk a world grid instead of every lamp:
`lights.worldGrid` (1 by default since the owner's word 2026-12-05; 0 = every hit walks every lamp), UE's ray tracing
light grid with one XZ grid over the 3D box of every lamp's reach (`rendering/lighting/WorldLightGrid.h`,
`shaders/world_light_grid.hlsli`, the fields
`shaders/shared/world_light_grid.h`). The CPU builds it in `SceneRenderer::EnsureFrameResources` from the authored
reaches, and only when a key moves (the counts, a hash of positions and reaches, the knobs); the lists are sized
exactly, and past `lights.worldGridMaxEntries` the cell doubles with a Warning -- no cell ever "walks all". A consumer
gets the grid only when it was built from ITS lamp counts; otherwise, and at 0, the uniform `wlgGrid.z = 1` walks every
lamp. The RT trace and the glass reflections have a permutation `RT_REFLECT_WORLD_GRID` (0 = the loops before L8):
the untaken grid branch alone cost the trace +0.02 ms. Proof of the lists: `lights.gridVerify:1` (each hit checks every
lamp against its cell; `get_readouts` `lightGrid.world.verify.{rt,glass,gi}` totals) and `--light-grid-selftest=world`
(control arm `world-drop`). At 1011 dark lamps the grid holds `Pass_RTTrace` at 0.08 ms against 1.08 and
`Pass_GiTrace` at 0.10 against 0.72; without it the RT trace on the async queue also stretches `Pass_VsmPageRender`
beside it (0.15 -> 1.12 ms). A moving lamp rebuilds every frame: 0.2-0.3 ms of CPU at ~1000 real-reach lamps.

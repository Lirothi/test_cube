"""Compile the engine's compute shaders offline, so a syntax error cannot reach a run.

MSBuild does NOT compile HLSL in this project -- shaders are compiled at runtime, which means a
broken shader shows up as a *silently missing feature* in Release (the material is null, its pass
early-outs) and as an assert on a constant-buffer field name in Debug. Neither points at the actual
error. This does.

    python tools/check_shaders.py                 # every entry point listed below
    python tools/check_shaders.py exposure        # only shaders whose path contains "exposure"

Architecture plan R5.2: besides the lists below, every permutation the cook's record names
(tools/dist/shader_list.txt -- file|entry|stage|defines, what a shipped build compiles) is compiled at the cook's
shader model. The two are a UNION: the record lacks shaders no recorded run asked for (vis_test_cs.hlsl,
hzb_cull_selftest_cs.hlsl), and the lists below lack most of the record's graphics permutations.

Exit code is non-zero if anything failed, so it can gate a change set.
"""

from __future__ import annotations

import concurrent.futures
import os
import subprocess
import sys
from pathlib import Path

PROJECT_ROOT = Path(__file__).resolve().parent.parent
SHADERS = PROJECT_ROOT / "shaders"
SHADER_LIST = PROJECT_ROOT / "tools" / "dist" / "shader_list.txt"
# The cook compiles the record at the profile's shader model (tools/dist/test.json "shaderModel": 6.6; the package's
# shaders/dxil/cooked.txt says target=6_6).
RECORD_MODEL = "6_6"

# (file, entry point). Compute shaders, which need no permutation to build.
COMPUTE_ENTRIES = [
    # Occlusion plan S2/S3b: the two compute shaders that include hzb_cull.hlsli -- a library
    # edit gets its compile check here (S5's G-buffer cull will be the third).
    ("hzb_cull_selftest_cs.hlsl", "CSMain"),
    ("vis_test_cs.hlsl", "CSMain"),
    ("exposure_histogram_cs.hlsl", "CSClear"),
    ("exposure_histogram_cs.hlsl", "CSBuild"),
    ("exposure_solve_cs.hlsl", "CSMain"),
    ("exposure_baselum_cs.hlsl", "CSMain"),
    ("exposure_bilateral_cs.hlsl", "CSMain"),
    ("tonemap_cs.hlsl", "CSMain"),
    ("fxaa_cs.hlsl", "CSMain"),
    ("compose_cs.hlsl", "CSMain"),
    ("lighting_cs.hlsl", "CSMain"),
    ("ssr_cs.hlsl", "CSMain"),
    # The water's reflection composite (ocean G-buffer plan S4): adds ssr_cs's water hit into scene.
    ("water_composite_cs.hlsl", "CSMain"),
    ("gtao_cs.hlsl", "CSMain"),
    ("gtao_filter_cs.hlsl", "CSMain"),
    ("gtao_temporal_cs.hlsl", "CSMain"),
    ("ssr_temporal_cs.hlsl", "CSMain"),
    ("gtao_upsample_cs.hlsl", "CSMain"),
    ("hzb_build_cs.hlsl", "CSMain"),
    ("debug_preview_cs.hlsl", "CSMain"),
    ("bloom_cs.hlsl", "CSMain"),
    ("bloom_fft_cs.hlsl", "CSMain"),
    ("bloom_conv_cs.hlsl", "CSMain"),
    # P16.5 moved the local-light falloff into utils.hlsli; these are the passes that call it, and
    # none of them was checked while it was being changed under them.
    ("pointlight_cs.hlsl", "CSMain"),
    ("spotlight_cs.hlsl", "CSMain"),
    # The GPU-driven shadow path. Every one of these is plain compute with no permutation, and the
    # whole set was missing here while the terrain-chunking work was editing the setup CS's constant
    # buffer -- exactly the change class this tool exists to catch, since a CB that no longer matches
    # its CPU mirror produces a silently missing shadow pass in Release.
    ("vsm_page_setup_cs.hlsl", "CSMain"),
    ("vsm_page_scatter_cs.hlsl", "CSMain"),
    ("vsm_page_scatter_clear_cs.hlsl", "CSMain"),
    # Tessy N3: the cluster cull between the page setup and the draws.
    ("tessy_vsm_cull_cs.hlsl", "CSMain"),
    ("tessy_ms_args_cs.hlsl", "CSMain"), # N6: the mesh shader's DispatchMesh arguments
    ("tessy_atlas_cull_cs.hlsl", "CSMain"), # N4: the local lights' atlas views' cluster cull
    ("tessy_camera_post_cs.hlsl", "CSMain"), # N5: the camera clusters' HZB post pass
    # Occlusion plan S5b.2: the VSM pool pyramid + the deferred-pair post cull (hzb_cull.hlsli).
    ("vsm_hzb_build_cs.hlsl", "CSMain"),
    ("vsm_hzb_post_cs.hlsl", "CSMain"),
    # Volumetric fog (plan part A): the froxel scatter (shares lighting_cb.hlsli) + integration.
    ("fog_scatter_cs.hlsl", "CSMain"),
    ("fog_integrate_cs.hlsl", "CSMain"),
    ("sky_lut_transmittance_cs.hlsl", "CSMain"),
    ("sky_lut_multiscatter_cs.hlsl", "CSMain"),
    ("sky_lut_debug_cs.hlsl", "CSMain"),
    ("sky_lut_view_cs.hlsl", "CSMain"),
    ("sky_lut_aerial_cs.hlsl", "CSMain"),
    ("sky_ibl_capture_cs.hlsl", "CSMain"),
    ("sky_ibl_filter_cs.hlsl", "CSMain"),
    ("sky_lut_distant_cs.hlsl", "CSMain"),
    # Plan part C volumetric clouds: the noise set (the 2D weather kernel is a define permutation,
    # listed under GRAPHICS_ENTRIES because only that list carries defines), the half-res march,
    # its temporal resolve, the cloud shadow map and its filter.
    ("cloud_noise_cs.hlsl", "CSFormation"),
    ("cloud_noise_cs.hlsl", "CSCells"),
    ("cloud_trace_cs.hlsl", "CSMain"),
    ("cloud_temporal_cs.hlsl", "CSMain"),
    ("cloud_shadow_cs.hlsl", "CSTrace"),
    ("cloud_shadow_cs.hlsl", "CSFilter"),
    ("cloud_capture_cs.hlsl", "CSMain"),
    # Plan A7 light shafts: three kernels of one file.
    ("light_shafts_cs.hlsl", "CSDownsample"),
    ("light_shafts_cs.hlsl", "CSBlur"),
    ("light_shafts_cs.hlsl", "CSApply"),
    ("vsm_page_request_cs.hlsl", "CSMain"),
    ("vsm_page_request_clear_cs.hlsl", "CSMain"),
    ("vsm_water_mask_cs.hlsl", "CSMain"),
    ("vsm_page_bounds_cs.hlsl", "CSMain"),
    ("vsm_page_alloc_init_cs.hlsl", "CSMain"),
    ("vsm_page_alloc_map_cs.hlsl", "CSMain"),
    ("vsm_page_alloc_touch_cs.hlsl", "CSMain"),
    ("vsm_page_alloc_freelist_cs.hlsl", "CSMain"),
    ("shadow_cull_cs.hlsl", "CSMain"),
    ("shadow_cull_clear_cs.hlsl", "CSMain"),
    ("shadow_gi_scatter_cs.hlsl", "CSMain"),
    # Occlusion plan S5b: the cascade HZB post cull (includes hzb_cull.hlsli, like the two above it).
    ("shadow_cull_post_cs.hlsl", "CSMain"),
    # Occlusion plan S5: the camera's HZB post cull (the same include).
    ("cam_cull_post_cs.hlsl", "CSMain"),
    # Texture streaming plan A6: the merged G-buffer's command expand (cull args -> 64-byte commands).
    ("gbuffer_indirect_expand_cs.hlsl", "CSMain"),
    # S15 (SDSM): six entry points of one file, sharing one root signature. All six have to be
    # listed -- they are compiled independently at runtime, and a typo in any one of them takes the
    # whole mode out with a message that names only the entry.
    ("sdsm_analyze_cs.hlsl", "ClearBounds"),
    ("sdsm_analyze_cs.hlsl", "ReduceZBounds"),
    ("sdsm_analyze_cs.hlsl", "LogPartitions"),
    ("sdsm_analyze_cs.hlsl", "ReduceBounds"),
    ("sdsm_analyze_cs.hlsl", "Finalize"),
    ("sdsm_analyze_cs.hlsl", "CarryFrustums"),
    # S16: the EVSM4 converter (depth tile -> moments).
    ("sdsm_evsm_cs.hlsl", "CSMain"),
    ("sdsm_evsm_blur_cs.hlsl", "CSMain"),
    # The light grid (docs/light_grid_plan.md L1): its build, its verify pass (the heat map is the define's other side,
    # GRAPHICS_ENTRIES).
    ("light_grid_cs.hlsl", "CSBuild"),
    ("light_grid_verify_cs.hlsl", "CSVerify"),
]

# Shaders needing a target above the 6_0 default. Kept separate rather than widening every entry to
# a (file, entry, target) triple: exactly one shader needs it, and the reason is specific.
COMPUTE_ENTRIES_SM66 = [
    # ResourceDescriptorHeap (bindless) is SM 6.6, and inline RayQuery is 6.5.
    ("rt_reflections_cs.hlsl", "CSMain"),
]


# (file, target, entry, defines, label). Graphics shaders were left out of this tool on the belief
# that their material permutations "are not reproducible from the command line". For the ocean that
# was not true -- its two whole surfaces are chosen by ONE define -- and the cost of believing it
# was that ocean_surface.hlsl's modern variant stopped compiling (a kSkyRoughMaxMip redefinition,
# left behind when F8 moved that constant into ibl_common.hlsli) and NOBODY NOTICED. That variant
# is off by default, so the only symptom was `--ocean-runup-shore` drawing no water at all.
#
# Only permutations a single flag selects belong here. A shader whose defines really do come from
# runtime material state still cannot be checked this way, and listing it would make this tool lie
# about its own coverage.
GRAPHICS_ENTRIES = [
    # Plan part C: the weather kernel sees a 2D target at u0 under this define (a compute shader,
    # listed here because this is the list that carries defines).
    ("cloud_noise_cs.hlsl", "cs_6_0", "CSWeather", ["CLOUD_NOISE_2D=1"], "weather"),
    ("cloud_noise_cs.hlsl", "cs_6_0", "CSProfile", ["CLOUD_NOISE_2D=1"], "profile"),
    # The light grid's heat map (lights.gridDebug): the verify file's second entry point.
    ("light_grid_verify_cs.hlsl", "cs_6_0", "CSHeatMap", ["LIGHT_GRID_READ_PASS=1"], "heat map"),
    ("skybox.hlsl", "vs_6_0", "VSMain", [], ""),
    ("skybox.hlsl", "ps_6_0", "PSMain", [], ""),
    ("ocean_surface.hlsl", "vs_6_0", "VSMain", [], "runup"),
    ("ocean_surface.hlsl", "ps_6_0", "PSMain", [], "runup"),
    ("ocean_surface.hlsl", "vs_6_0", "VSMain", ["OCEAN_SHORE_RUNUP=0"], "surf_sim"),
    ("ocean_surface.hlsl", "ps_6_0", "PSMain", ["OCEAN_SHORE_RUNUP=0"], "surf_sim"),
    # The other two transparent surfaces. Both were absent while their per-view constant buffer was
    # being extended, and both meet the rule above: one define picks each permutation.
    ("glass.hlsl", "vs_6_0", "VSMain", [], ""),
    ("glass.hlsl", "ps_6_0", "PSMain", [], ""),
    ("glass.hlsl", "ps_6_0", "PSMain", ["EDITOR_OBJECT_ID=1"], "editor-id"),
    ("particles.hlsl", "vs_6_0", "VSMain", [], ""),
    ("particles.hlsl", "vs_6_0", "VSMain", ["PARTICLE_SORTED=1"], "sorted"),
    ("particles.hlsl", "ps_6_0", "PSMain", [], ""),
    # B6.1: the one fog application for the opaque scene and the water (fog_apply.hlsl).
    ("fog_apply.hlsl", "vs_6_0", "VSMain", [], ""),
    ("fog_apply.hlsl", "ps_6_0", "PSMain", [], ""),
    # P8C-2: the lens-flare bokeh scatter.
    ("lens_flare.hlsl", "vs_6_0", "VSMain", [], ""),
    ("lens_flare.hlsl", "ps_6_0", "PSMain", [], ""),
    # Occlusion plan S3a: the box draw of the hardware occlusion queries (no permutations).
    ("occlusion_query.hlsl", "vs_6_0", "VSMain", [], ""),
    ("occlusion_query.hlsl", "ps_6_0", "PSMain", [], ""),
    # Occlusion plan S4: the indirect G-buffer (plus the editor object-id permutation Debug builds).
    ("gbuffer_indirect.hlsl", "vs_6_0", "VSMain", [], ""),
    ("gbuffer_indirect.hlsl", "ps_6_1", "PSMain", [], ""),
    ("gbuffer_indirect.hlsl", "ps_6_1", "PSMain", ["EDITOR_OBJECT_ID=1"], "editor-id"),
    # Texture streaming plan A6: the GBUFFER_BINDLESS permutations of every G-buffer shader and of
    # the masked shadow depth (SM 6.6: ResourceDescriptorHeap[]). One define selects each.
    ("gbuffer.hlsl", "vs_6_6", "VSMain", ["GBUFFER_BINDLESS=1"], "bindless"),
    ("gbuffer.hlsl", "ps_6_6", "PSMain", ["GBUFFER_BINDLESS=1"], "bindless"),
    ("gbuffer.hlsl", "ps_6_1", "PSMain", [], "tables"),
    ("gbuffer_inst.hlsl", "ps_6_6", "PSMain", ["GBUFFER_BINDLESS=1"], "bindless"),
    ("gbuffer_inst.hlsl", "ps_6_1", "PSMain", [], "tables"),
    ("gbuffer_instcb.hlsl", "ps_6_6", "PSMain", ["GBUFFER_BINDLESS=1"], "bindless"),
    ("gbuffer_instcb.hlsl", "ps_6_6", "PSMain", ["GBUFFER_BINDLESS=1", "INSTCB_SLOT_PARAMS=1"], "bindless-slot"),
    ("gbuffer_instcb.hlsl", "ps_6_1", "PSMain", [], "tables"),
    ("gbuffer_instcb.hlsl", "ps_6_1", "PSMain", ["INSTCB_SLOT_PARAMS=1"], "tables-slot"),
    ("gbuffer_indirect.hlsl", "vs_6_6", "VSMain", ["GBUFFER_BINDLESS=1"], "bindless"),
    ("gbuffer_indirect.hlsl", "ps_6_6", "PSMain", ["GBUFFER_BINDLESS=1"], "bindless"),
    # Tessy N5: the camera G-buffer's mesh shader twin of a merged run (the run's own defines on top).
    ("gbuffer_indirect.hlsl", "ms_6_6", "MSMain", ["GBUFFER_BINDLESS=1", "TESSY_GBUFFER_MS=1"], "tessy-gbuffer"),
    ("gbuffer_indirect.hlsl", "ps_6_6", "PSMain", ["GBUFFER_BINDLESS=1", "TESSY_GBUFFER_MS=1"], "tessy-gbuffer"),
    ("gbuffer_indirect.hlsl", "ms_6_6", "MSMain", ["GBUFFER_BINDLESS=1", "TESSY_GBUFFER_MS=1", "ALPHA_TEST=1", "SHADING_MODEL_ID=1", "NORMALMAP_IS_RG=1"], "tessy-gbuffer-foliage"),
    ("gbuffer_indirect.hlsl", "ps_6_6", "PSMain", ["GBUFFER_BINDLESS=1", "TESSY_GBUFFER_MS=1", "ALPHA_TEST=1", "SHADING_MODEL_ID=1", "NORMALMAP_IS_RG=1"], "tessy-gbuffer-foliage"),
    ("gbuffer_indirect.hlsl", "ps_6_6", "PSMain", ["GBUFFER_BINDLESS=1", "TESSY_GBUFFER_MS=1", "SHADING_MODEL_ID=2", "MR_LAYOUT_GLTF=1"], "tessy-gbuffer-terrain"),
    ("gbuffer_indirect.hlsl", "ps_6_6", "PSMain", ["GBUFFER_BINDLESS=1", "TESSY_GBUFFER_MS=1", "EDITOR_OBJECT_ID=1"], "tessy-gbuffer-editor-id"),
    ("shadow_indirect_csm.hlsl", "ps_6_6", "PSMain", ["SHADOW_DEPTH_BIAS=1", "SHADOW_MASKED=1", "GBUFFER_BINDLESS=1"], "atlas-masked-bindless"),
    ("shadow_indirect_csm.hlsl", "vs_6_6", "VSMain", ["VSM_PAGE=1", "SHADOW_MASKED=1", "GBUFFER_BINDLESS=1"], "page-masked-bindless"),
    ("shadow_indirect_csm.hlsl", "ps_6_6", "PSMain", ["VSM_PAGE=1", "SHADOW_MASKED=1", "GBUFFER_BINDLESS=1"], "page-masked-bindless"),
    # Tessy N3: VSM_TESSY, the page permutation drawing clusters (no input assembler) -- all three of its tables.
    ("shadow_indirect_csm.hlsl", "vs_6_0", "VSMain", ["VSM_TESSY=1"], "tessy"),
    ("shadow_indirect_csm.hlsl", "ps_6_0", "PSMain", ["VSM_TESSY=1"], "tessy"),
    ("shadow_indirect_csm.hlsl", "vs_6_0", "VSMain", ["VSM_TESSY=1", "SHADOW_MASKED=1"], "tessy-masked"),
    ("shadow_indirect_csm.hlsl", "ps_6_0", "PSMain", ["VSM_TESSY=1", "SHADOW_MASKED=1"], "tessy-masked"),
    ("shadow_indirect_csm.hlsl", "vs_6_6", "VSMain", ["VSM_TESSY=1", "SHADOW_MASKED=1", "GBUFFER_BINDLESS=1"], "tessy-masked-bindless"),
    ("shadow_indirect_csm.hlsl", "ps_6_6", "PSMain", ["VSM_TESSY=1", "SHADOW_MASKED=1", "GBUFFER_BINDLESS=1"], "tessy-masked-bindless"),
    # Tessy N6: its mesh shader twin (MSMain) and the PS it is paired with, all three tables.
    ("shadow_indirect_csm.hlsl", "ms_6_5", "MSMain", ["VSM_TESSY_MS=1"], "tessy-ms"),
    ("shadow_indirect_csm.hlsl", "ps_6_5", "PSMain", ["VSM_TESSY_MS=1"], "tessy-ms"),
    ("shadow_indirect_csm.hlsl", "ms_6_5", "MSMain", ["VSM_TESSY_MS=1", "SHADOW_MASKED=1"], "tessy-ms-masked"),
    ("shadow_indirect_csm.hlsl", "ps_6_5", "PSMain", ["VSM_TESSY_MS=1", "SHADOW_MASKED=1"], "tessy-ms-masked"),
    ("shadow_indirect_csm.hlsl", "ms_6_6", "MSMain", ["VSM_TESSY_MS=1", "SHADOW_MASKED=1", "GBUFFER_BINDLESS=1"], "tessy-ms-masked-bindless"),
    ("shadow_indirect_csm.hlsl", "ps_6_6", "PSMain", ["VSM_TESSY_MS=1", "SHADOW_MASKED=1", "GBUFFER_BINDLESS=1"], "tessy-ms-masked-bindless"),
    # Tessy N4: the atlas twin (the PerView path, S6 bias, S4 linear depth).
    ("shadow_indirect_csm.hlsl", "ms_6_5", "MSMain", ["TESSY_ATLAS_MS=1", "SHADOW_DEPTH_BIAS=1"], "tessy-atlas"),
    ("shadow_indirect_csm.hlsl", "ps_6_5", "PSMain", ["TESSY_ATLAS_MS=1", "SHADOW_DEPTH_BIAS=1"], "tessy-atlas"),
    ("shadow_indirect_csm.hlsl", "ms_6_5", "MSMain", ["TESSY_ATLAS_MS=1", "SHADOW_DEPTH_BIAS=1", "SHADOW_MASKED=1"], "tessy-atlas-masked"),
    ("shadow_indirect_csm.hlsl", "ps_6_5", "PSMain", ["TESSY_ATLAS_MS=1", "SHADOW_DEPTH_BIAS=1", "SHADOW_MASKED=1"], "tessy-atlas-masked"),
    ("shadow_indirect_csm.hlsl", "ms_6_5", "MSMain", ["TESSY_ATLAS_MS=1", "SHADOW_DEPTH_BIAS=1", "SHADOW_LINEAR_DEPTH=1"], "tessy-atlas-linear"),
    ("shadow_indirect_csm.hlsl", "ps_6_5", "PSMain", ["TESSY_ATLAS_MS=1", "SHADOW_DEPTH_BIAS=1", "SHADOW_LINEAR_DEPTH=1"], "tessy-atlas-linear"),
    ("shadow_indirect_csm.hlsl", "ms_6_5", "MSMain", ["TESSY_ATLAS_MS=1", "SHADOW_DEPTH_BIAS=1", "SHADOW_MASKED=1", "SHADOW_LINEAR_DEPTH=1"], "tessy-atlas-masked-linear"),
    ("shadow_indirect_csm.hlsl", "ps_6_5", "PSMain", ["TESSY_ATLAS_MS=1", "SHADOW_DEPTH_BIAS=1", "SHADOW_MASKED=1", "SHADOW_LINEAR_DEPTH=1"], "tessy-atlas-masked-linear"),
    ("shadow_indirect_csm.hlsl", "ms_6_6", "MSMain", ["TESSY_ATLAS_MS=1", "SHADOW_DEPTH_BIAS=1", "SHADOW_MASKED=1", "GBUFFER_BINDLESS=1"], "tessy-atlas-masked-bindless"),
    ("shadow_indirect_csm.hlsl", "ps_6_6", "PSMain", ["TESSY_ATLAS_MS=1", "SHADOW_DEPTH_BIAS=1", "SHADOW_MASKED=1", "GBUFFER_BINDLESS=1"], "tessy-atlas-masked-bindless"),
    # The cluster view (tessy::g_debugView): the atlas mesh shader drawing the camera row in colour.
    ("shadow_indirect_csm.hlsl", "ms_6_5", "MSMain", ["TESSY_ATLAS_MS=1", "TESSY_VIEW=1"], "tessy-view"),
    ("shadow_indirect_csm.hlsl", "ps_6_5", "PSMain", ["TESSY_ATLAS_MS=1", "TESSY_VIEW=1"], "tessy-view"),
    ("shadow_indirect_csm.hlsl", "ms_6_5", "MSMain", ["TESSY_ATLAS_MS=1", "TESSY_VIEW=1", "SHADOW_MASKED=1"], "tessy-view-masked"),
    ("shadow_indirect_csm.hlsl", "ps_6_5", "PSMain", ["TESSY_ATLAS_MS=1", "TESSY_VIEW=1", "SHADOW_MASKED=1"], "tessy-view-masked"),
    ("shadow_indirect_csm.hlsl", "ms_6_6", "MSMain", ["TESSY_ATLAS_MS=1", "TESSY_VIEW=1", "SHADOW_MASKED=1", "GBUFFER_BINDLESS=1"], "tessy-view-masked-bindless"),
    ("shadow_indirect_csm.hlsl", "ps_6_6", "PSMain", ["TESSY_ATLAS_MS=1", "TESSY_VIEW=1", "SHADOW_MASKED=1", "GBUFFER_BINDLESS=1"], "tessy-view-masked-bindless"),
    # Occlusion plan S5b: the cascade-tile permutation of the depth pyramid build (one define
    # selects it -- the atlas rect source and the 1 - z store). A compute shader in this list
    # because only this list carries defines.
    ("hzb_build_cs.hlsl", "cs_6_0", "CSMain", ["HZB_LIGHT=1"], "light"),
    # Tessy N5: the camera row's cluster cull, 1024 threads a group.
    ("tessy_atlas_cull_cs.hlsl", "cs_6_0", "CSMain", ["TESSY_CULL_THREADS=1024"], "camera"),
    # The Legacy ATLAS pair of the shadow depth shader -- the pair SDSM also draws with (S15 needs
    # no permutation there: its projection arrives as an ordinary b1 root CBV, from a block the
    # analyze pass wrote). Listed because the PerView layout in it is a mirror of
    # scene_internal::PerViewCB and drifts silently.
    ("shadow_indirect_csm.hlsl", "vs_6_0", "VSMain", ["SHADOW_DEPTH_BIAS=1"], "atlas"),
    ("shadow_indirect_csm.hlsl", "ps_6_0", "PSMain", ["SHADOW_DEPTH_BIAS=1"], "atlas"),
    ("shadow_indirect_csm.hlsl", "vs_6_0", "VSMain", ["SHADOW_DEPTH_BIAS=1", "SHADOW_MASKED=1"], "atlas-masked"),
    ("shadow_indirect_csm.hlsl", "ps_6_0", "PSMain", ["SHADOW_DEPTH_BIAS=1", "SHADOW_MASKED=1"], "atlas-masked"),
]


def engine_defines() -> list[str]:
    """Material::EngineShaderDefines -- the layout counts every runtime compile takes first (vsm_addressing.hlsli
    stops with an #error without them). Read from the C++ constants they come from, so the two cannot drift; every
    VSM shader failed here on that #error from plan S10a until this existed."""
    import re

    def const(header: str, name: str) -> int:
        text = (PROJECT_ROOT / header).read_text(encoding="utf-8", errors="ignore")
        m = re.search(rf"\b{name}\s*=\s*(\d+)u?\s*;", text)
        if not m:
            raise SystemExit(f"check_shaders: {name} not found in {header}")
        return int(m.group(1))

    rc = "sources/rendering/core/RenderConstants.h"
    cascades = const(rc, "kShadowViewCascades")
    spots = const(rc, "kShadowViewVsmSpots")
    points = const(rc, "kShadowViewVsmPoints")
    levels = const(rc, "kShadowViewClipmapLevels")
    prefix = cascades + spots + 6 * points + levels
    ceiling = prefix + (const(rc, "kShadowSpotsCeiling") - spots) + 6 * (const(rc, "kShadowPointsCeiling") - points)
    return [
        f"TC_SHADOW_CASCADE_VIEWS={cascades}",
        f"TC_SHADOW_VIEW_CEILING={ceiling}",
        f"TC_VSM_PREFIX_SPOTS={spots}",
        f"TC_VSM_CLIPMAP_FIRST={spots + 6 * points}",
        f"TC_VSM_CLIPMAP_LEVELS={levels}",
        f"TC_MAX_SHADOW_LODS={const('sources/rendering/meshes/LodSelect.h', 'kMaxShadowLods')}",
    ]


def find_dxc() -> Path | None:
    roots = [
        Path(r"C:\Program Files (x86)\Windows Kits\10\bin"),
        Path(r"C:\Program Files\Windows Kits\10\bin"),
    ]
    found = []
    for root in roots:
        if root.is_dir():
            found.extend(root.glob("*/x64/dxc.exe"))
            found.extend(root.glob("*/x86/dxc.exe"))
    return sorted(found)[-1] if found else None


def main() -> int:
    dxc = find_dxc()
    if dxc is None:
        print("dxc.exe not found in the Windows SDK; cannot check shaders")
        return 2

    needle = sys.argv[1].lower() if len(sys.argv) > 1 else ""
    failures = 0
    checked = 0
    edefs = [arg for d in engine_defines() for arg in ("-D", d)]
    for name, entry in COMPUTE_ENTRIES:
        if needle and needle not in name.lower():
            continue
        path = SHADERS / name
        if not path.exists():
            print(f"SKIP  {name} (missing)")
            continue
        checked += 1
        result = subprocess.run(
            [str(dxc), "-T", "cs_6_0", "-E", entry, *edefs, str(path), "-Fo", "NUL"],
            capture_output=True, text=True, cwd=SHADERS,
        )
        if result.returncode == 0:
            # COMPILING IS NOT ENOUGH. dxc accepts a compute entry with no [RootSignature]
            # attribute; the engine does not -- Material::CreateCompute fails to build the PSO,
            # keeps the Material object, and leaves its pipeline state null. The pass then
            # dispatches with no PSO. P8 lost a debug session to exactly that with this tool
            # reporting a clean 22/22, so the attribute is checked here rather than trusted.
            src = path.read_text(encoding="utf-8", errors="ignore")
            if f"void {entry}(" in src and "[RootSignature(" not in src:
                failures += 1
                print(f"FAIL  {name}:{entry} -- compiles, but has no [RootSignature] attribute;"
                      f" the engine cannot build a PSO from it")
            else:
                print(f"ok    {name}:{entry}")
        else:
            failures += 1
            print(f"FAIL  {name}:{entry}")
            for line in (result.stderr or result.stdout).splitlines()[:12]:
                print(f"      {line}")

    for name, entry in COMPUTE_ENTRIES_SM66:
        if needle and needle not in name.lower():
            continue
        path = SHADERS / name
        if not path.exists():
            print(f"SKIP  {name} (missing)")
            continue
        checked += 1
        result = subprocess.run(
            [str(dxc), "-T", "cs_6_6", "-E", entry, *edefs, str(path), "-Fo", "NUL"],
            capture_output=True, text=True, cwd=SHADERS,
        )
        if result.returncode == 0:
            src = path.read_text(encoding="utf-8", errors="ignore")
            if f"void {entry}(" in src and "[RootSignature(" not in src:
                failures += 1
                print(f"FAIL  {name}:{entry} -- compiles, but has no [RootSignature] attribute;"
                      f" the engine cannot build a PSO from it")
            else:
                print(f"ok    {name}:{entry} [sm6.6]")
        else:
            failures += 1
            print(f"FAIL  {name}:{entry} [sm6.6]")
            for line in (result.stderr or result.stdout).splitlines()[:12]:
                print(f"      {line}")

    for name, target, entry, defines, label in GRAPHICS_ENTRIES:
        if needle and needle not in name.lower():
            continue
        path = SHADERS / name
        if not path.exists():
            print(f"SKIP  {name} (missing)")
            continue
        checked += 1
        cmd = [str(dxc), "-T", target, "-E", entry, *edefs]
        for d in defines:
            cmd += ["-D", d]
        cmd += [str(path), "-Fo", "NUL"]
        result = subprocess.run(cmd, capture_output=True, text=True, cwd=SHADERS)
        tag = f"{name}:{entry}[{label}]"
        if result.returncode == 0:
            print(f"ok    {tag}")
        else:
            failures += 1
            print(f"FAIL  {tag}")
            for line in (result.stderr or result.stdout).splitlines()[:12]:
                print(f"      {line}")

    # R5.2: the cook's record -- every permutation a shipped build compiles -- minus what the lists above already did.
    done = {(name, entry, ()) for name, entry in COMPUTE_ENTRIES + COMPUTE_ENTRIES_SM66}
    done |= {(name, entry, tuple(sorted(defines))) for name, _t, entry, defines, _l in GRAPHICS_ENTRIES}
    record = []
    for line in SHADER_LIST.read_text(encoding="utf-8").splitlines():
        if not line.startswith("shaders/"):
            continue
        path, entry, stage, defs = (line.split("|") + ["", "", ""])[:4]
        name = path[len("shaders/"):]
        defines = tuple(sorted(d for d in defs.split(";") if d))
        if (name, entry, defines) in done or (needle and needle not in name.lower()):
            continue
        done.add((name, entry, defines))
        record.append((name, entry, stage, defines))

    def compile_record(item):
        name, entry, stage, defines = item
        cmd = [str(dxc), "-T", f"{stage}_{RECORD_MODEL}", "-E", entry, *edefs]
        for d in defines:
            cmd += ["-D", d]
        cmd += [str(SHADERS / name), "-Fo", "NUL"]
        return item, subprocess.run(cmd, capture_output=True, text=True, cwd=SHADERS)

    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, (os.cpu_count() or 4) - 2)) as pool:
        results = list(pool.map(compile_record, record))
    for (name, entry, stage, defines), result in results:
        checked += 1
        tag = f"{name}:{entry}[{stage}{' ' + ';'.join(defines) if defines else ''}] (record)"
        if not (SHADERS / name).exists():
            failures += 1
            print(f"FAIL  {tag} -- the record names a file that is not there")
        elif result.returncode == 0:
            print(f"ok    {tag}")
        else:
            failures += 1
            print(f"FAIL  {tag}")
            for line in (result.stderr or result.stdout).splitlines()[:12]:
                print(f"      {line}")

    print(f"\n{checked - failures}/{checked} compiled ({len(record)} from the cook's record)")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())

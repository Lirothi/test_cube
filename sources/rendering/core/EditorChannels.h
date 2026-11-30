#pragma once
// Architecture plan R11 (docs/architecture_review_plan.md): the editor's part of the frame. The ONE place rendering/ asks
// whether the build has the editor (WITH_EDITOR: Debug and Release_Editor); what follows from it is code every build
// compiles, switched by these constants -- a disabled branch is dead code the optimizer drops, not another program per
// configuration (tools/check_layers.py keeps `WITH_EDITOR` out of the rest of rendering/):
//   - the object-id channel: one more render target in the G-buffer and the forward passes (EDITOR_OBJECT_ID in their
//     shaders); the editor's click-to-select reads the id under the cursor back (Renderer::RequestObjectIdPick);
//   - the selection outline: the selected objects' stencil and the outline drawn over them (Main_SelectionOutline);
//   - the editor's object ids on the renderables, and a mesh's CPU copy for the editor's ray picks.
#include <cstdint>

namespace render
{
#if WITH_EDITOR
inline constexpr bool kEditorBuild = true;
#else
inline constexpr bool kEditorBuild = false;
#endif
// The object-id channel and the render targets it adds to a pass's layout (0 or 1).
inline constexpr bool kObjectIdChannel = kEditorBuild;
inline constexpr std::uint32_t kObjectIdTargets = kObjectIdChannel ? 1u : 0u;
// The selection outline and the selected objects' stencil.
inline constexpr bool kSelectionOutline = kEditorBuild;
// A mesh keeps a CPU copy of its base LOD's positions for the editor's ray picks.
inline constexpr bool kMeshRaycastCopy = kEditorBuild;
}

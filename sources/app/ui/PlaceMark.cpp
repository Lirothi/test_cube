// The mark over a place of the world a job sends the player to: a cargo's zones and boxes (app/ui/JobUi.cpp), a chase's
// runaway (app/ui/RaceUi.cpp).
#include "app/ui/PlaceMark.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>

#include <DirectXMath.h>

#include "imgui.h"
#include "rendering/view/Camera.h"

namespace game
{
// A mark over a place of the world when it is on screen, else an arrow at the screen's edge toward it; its label, and how far
// it lies from `from`.
void MarkPlace(const Camera& camera, const Math::float3& target, const Math::float3& from, const char* label, unsigned int colour)
{
    const float metres = std::hypot(target.x - from.x, target.z - from.z);
    DirectX::XMFLOAT4 clip{};
    DirectX::XMStoreFloat4(&clip, DirectX::XMVector4Transform(DirectX::XMVectorSet(target.x, target.y, target.z, 1.0f), camera.GetViewProjMatrixNoJitter().xm()));
    const ImGuiIO& io = ImGui::GetIO();
    const ImVec2 half(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f);
    const float w = std::fabs(clip.w) > 1.0e-4f ? std::fabs(clip.w) : 1.0e-4f;
    float x = clip.x / w;
    float y = -clip.y / w; // screen y grows down
    const bool behind = clip.w <= 0.05f;
    // What lies behind is pointed to along the bottom edge, on its own side: w is taken absolute, so clip.x's sign is already
    // the side (mirrored, a zone behind on the right was pointed to on the left, and a chase camera's pitch put it on the top
    // edge, over the HUD's lines: 2026-12-11).
    if (behind) { y = std::max(1.0f, std::fabs(x)); }
    ImDrawList* list = ImGui::GetForegroundDrawList();
    char text[64];
    std::snprintf(text, sizeof(text), "%s %.0f m", label, metres);
    ImFont* font = ImGui::GetFont();
    const float size = ImGui::GetFontSize() * 1.3f;
    const ImVec2 textSize = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
    constexpr float kMargin = 0.88f;
    if (!behind && std::fabs(x) <= kMargin && std::fabs(y) <= kMargin)
    {
        const ImVec2 at(half.x + x * half.x, half.y + y * half.y);
        list->AddTriangleFilled(ImVec2(at.x - 12.0f, at.y - 22.0f), ImVec2(at.x + 12.0f, at.y - 22.0f), ImVec2(at.x, at.y - 4.0f), colour);
        list->AddText(font, size, ImVec2(at.x - 0.5f * textSize.x, at.y - 26.0f - textSize.y), colour, text);
        return;
    }
    const float reach = std::max(std::fabs(x), std::fabs(y)) / kMargin;
    const ImVec2 edge(half.x + x / reach * half.x, half.y + y / reach * half.y);
    const float length = std::sqrt(x * x + y * y);
    const ImVec2 d(x / length, y / length);
    const ImVec2 n(-d.y, d.x);
    list->AddTriangleFilled(ImVec2(edge.x + d.x * 26.0f, edge.y + d.y * 26.0f), ImVec2(edge.x + n.x * 14.0f, edge.y + n.y * 14.0f),
                            ImVec2(edge.x - n.x * 14.0f, edge.y - n.y * 14.0f), colour);
    list->AddText(font, size, ImVec2(edge.x - d.x * (0.5f * textSize.x + 20.0f) - 0.5f * textSize.x, edge.y - d.y * (0.5f * textSize.y + 20.0f) - 0.5f * textSize.y),
                  colour, text);
}
} // namespace game

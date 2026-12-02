#include "editor/ui/ImportPanelInternal.h"
#if WITH_EDITOR

#include <algorithm>
#include <cstdio>
#include <fstream>

#include "rendering/meshes/MeshManager.h" // CountSubmeshes for the slot count; ParseFileCpu to size an .obj
#include <cfloat>
#include "third_party/cgltf/cgltf.h"

// R21.3: what a staging source holds: texture roles, licences, a glTF's and an .obj's description, the nodes a
// glTF splits into, the leaves a split plans.
namespace importpanel
{
    // Best-effort role guess from the filename, for the import dialog's display only (the backend
    // does its own classification). Mirrors the backend's substring heuristics.
    std::string GuessTextureRole(const fs::path& p)
    {
        std::string s = p.stem().string();
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        auto has = [&](const char* k) { return s.find(k) != std::string::npos; };
        if (has("albedo") || has("basecolor") || has("base_color") || has("diffuse") || has("_diff") || has("_col")) { return "albedo"; }
        if (has("normal") || has("_nor") || has("_nrm")) { return "normal"; }
        if (has("rough") || has("_rgh")) { return "roughness"; }
        if (has("metal") || has("_met")) { return "metallic"; }
        if (has("metallicroughness") || has("_mr")) { return "metal/rough"; }
        if (has("_ao") || has("ambientocclusion") || has("occlusion")) { return "AO"; }
        if (has("height") || has("_disp") || has("displac") || has("bump")) { return "height"; }
        if (has("emiss") || has("_emit")) { return "emissive"; }
        if (has("opacity") || has("alpha")) { return "opacity"; }
        return "";
    }

    // The WHOLE source/license text file (lines trimmed, blank runs collapsed to one): it is what
    // CREDITS.md records, and a Sketchfab license.txt names the license only after its first blank
    // line -- the old 4-line excerpt credited title/author/link and dropped "CC-BY-4.0".
    std::string ReadLicense(const fs::path& dir)
    {
        for (const char* name : { "source.txt", "license.txt", "License.txt", "credits.txt" })
        {
            std::ifstream f(dir / name);
            if (!f) { continue; }
            std::string out, line;
            bool pendingBlank = false;
            while (std::getline(f, line))
            {
                const size_t a = line.find_first_not_of(" \t\r\n");
                if (a == std::string::npos) { pendingBlank = !out.empty(); continue; }
                const size_t b = line.find_last_not_of(" \t\r\n");
                if (pendingBlank) { out += '\n'; pendingBlank = false; }
                out += line.substr(a, b - a + 1);
                out += '\n';
            }
            if (!out.empty()) { return out; }
        }
        return {};
    }

    // One short label for a license text: the license itself when the file names it
    // ("license type: CC-BY-4.0 (...)" from Sketchfab, "License: CC0 1.0" from Poly Haven), else "".
    std::string LicenseSummary(const std::string& text)
    {
        std::istringstream in(text);
        std::string line;
        while (std::getline(in, line))
        {
            std::string lower = line;
            std::transform(lower.begin(), lower.end(), lower.begin(),
                [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            size_t at = lower.find("license type:");
            size_t skip = 13;
            if (at == std::string::npos && lower.rfind("license:", 0) == 0) { at = 0; skip = 8; }
            if (at == std::string::npos) { continue; }
            std::string value = line.substr(at + skip);
            const size_t paren = value.find(" (");
            if (paren != std::string::npos) { value.resize(paren); }
            const size_t a = value.find_first_not_of(" \t");
            if (a != std::string::npos) { return value.substr(a); }
        }
        return {};
    }

    // Light cgltf parse for the row summary + copyright fallback. No buffers loaded — the
    // world-space size comes from POSITION accessor min/max (stored in the JSON) transformed
    // by each referencing node's world matrix. glTF has no unit guarantee: Sketchfab assets
    // are frequently cm-authored (a "rock" ends up ~115 m at scale 1.0), so the row surfaces
    // the baked size and the table warns when it is implausible for a prop.
    // .obj carries no metadata and no cgltf; size it from the parsed geometry so the "normalize
    // spawn scale" control still works, and report the triangle count as the meta line.
    void DescribeObj(const fs::path& objPath, std::string& metaOut, float& maxDimOut)
    {
        maxDimOut = 0.0f;
        MeshCpuData cpu;
        MeshLoadOptions opt;
        opt.generateTangentSpace = true;
        opt.wantCW = false; // match the runtime/bake winding
        MeshManager mm;
        if (!mm.ParseFileCpu(objPath.string(), cpu, opt) || cpu.vertices.empty())
        {
            metaOut = "(unreadable OBJ)";
            return;
        }
        float mn[3] = { FLT_MAX, FLT_MAX, FLT_MAX };
        float mx[3] = { -FLT_MAX, -FLT_MAX, -FLT_MAX };
        for (const VertexPNTUV& v : cpu.vertices)
        {
            const float p[3] = { v.position.x, v.position.y, v.position.z };
            for (int k = 0; k < 3; ++k)
            {
                if (p[k] < mn[k]) { mn[k] = p[k]; }
                if (p[k] > mx[k]) { mx[k] = p[k]; }
            }
        }
        for (int k = 0; k < 3; ++k) { maxDimOut = std::max(maxDimOut, mx[k] - mn[k]); }
        char buf[160];
        std::snprintf(buf, sizeof(buf), "OBJ - %zu verts, %zu tris (no embedded materials)",
            cpu.vertices.size(), cpu.indices.size() / 3);
        metaOut = buf;
    }

    void DescribeGltf(const fs::path& gltf, std::string& metaOut, std::string& copyrightOut,
        float& maxDimOut)
    {
        maxDimOut = 0.0f;
        if (LowerExt(gltf) == ".obj") { DescribeObj(gltf, metaOut, maxDimOut); return; }
        cgltf_options opt{};
        cgltf_data* data = nullptr;
        if (cgltf_parse_file(&opt, gltf.string().c_str(), &data) != cgltf_result_success)
        {
            metaOut = "(unreadable glTF)";
            return;
        }
        size_t tris = 0;
        for (cgltf_size m = 0; m < data->meshes_count; ++m)
        {
            for (cgltf_size p = 0; p < data->meshes[m].primitives_count; ++p)
            {
                const cgltf_primitive& prim = data->meshes[m].primitives[p];
                if (prim.indices) { tris += prim.indices->count / 3; }
            }
        }

        // World-space bounding box: union of every node-instanced primitive's
        // POSITION min/max, transformed through the node's world matrix -- and into the engine's
        // left-handed frame, X negated, as MeshManager::ParseGltfFile bakes it (the size it reports
        // does not change; the box's place does).
        float bbMin[3] = { FLT_MAX, FLT_MAX, FLT_MAX };
        float bbMax[3] = { -FLT_MAX, -FLT_MAX, -FLT_MAX };
        bool anyBounds = false;
        for (cgltf_size n = 0; n < data->nodes_count; ++n)
        {
            const cgltf_node& node = data->nodes[n];
            if (!node.mesh) { continue; }
            float world[16];
            cgltf_node_transform_world(&node, world);
            for (cgltf_size p = 0; p < node.mesh->primitives_count; ++p)
            {
                const cgltf_primitive& prim = node.mesh->primitives[p];
                for (cgltf_size a = 0; a < prim.attributes_count; ++a)
                {
                    const cgltf_attribute& attr = prim.attributes[a];
                    if (attr.type != cgltf_attribute_type_position || !attr.data ||
                        !attr.data->has_min || !attr.data->has_max)
                    {
                        continue;
                    }
                    for (int corner = 0; corner < 8; ++corner)
                    {
                        const float local[3] = {
                            (corner & 1) ? attr.data->max[0] : attr.data->min[0],
                            (corner & 2) ? attr.data->max[1] : attr.data->min[1],
                            (corner & 4) ? attr.data->max[2] : attr.data->min[2]
                        };
                        for (int axis = 0; axis < 3; ++axis)
                        {
                            const float glTF = world[0 + axis] * local[0] +
                                               world[4 + axis] * local[1] +
                                               world[8 + axis] * local[2] +
                                               world[12 + axis];
                            const float v = axis == 0 ? -glTF : glTF;
                            bbMin[axis] = std::min(bbMin[axis], v);
                            bbMax[axis] = std::max(bbMax[axis], v);
                            anyBounds = true;
                        }
                    }
                }
            }
        }

        std::ostringstream os;
        os << data->materials_count << " material" << (data->materials_count == 1 ? "" : "s")
           << ", " << tris << " tris";
        if (anyBounds)
        {
            const float dims[3] = { bbMax[0] - bbMin[0], bbMax[1] - bbMin[1], bbMax[2] - bbMin[2] };
            maxDimOut = std::max(dims[0], std::max(dims[1], dims[2]));
            char size[32];
            if (maxDimOut >= 10.0f) { snprintf(size, sizeof(size), ", ~%.0f m", maxDimOut); }
            else { snprintf(size, sizeof(size), ", ~%.1f m", maxDimOut); }
            os << size;
        }
        metaOut = os.str();
        if (data->asset.copyright) { copyrightOut = data->asset.copyright; }
        cgltf_free(data);
    }

    bool GltfNodeSubtreeHasMesh(const cgltf_node* root)
    {
        if (!root) { return false; }
        std::vector<const cgltf_node*> stack{ root };
        while (!stack.empty())
        {
            const cgltf_node* node = stack.back();
            stack.pop_back();
            if (node->mesh) { return true; }
            for (cgltf_size i = 0; i < node->children_count; ++i)
            {
                stack.push_back(node->children[i]);
            }
        }
        return false;
    }

    std::vector<std::string> ListSplittableTopLevelNodes(const fs::path& gltf)
    {
        std::vector<std::string> result;
        if (!IsGltfSource(LowerExt(gltf))) { return result; } // .obj has no node graph to split
        cgltf_options options{};
        cgltf_data* data = nullptr;
        if (cgltf_parse_file(&options, gltf.string().c_str(), &data) != cgltf_result_success)
        {
            return result;
        }

        std::vector<const cgltf_node*> roots;
        const cgltf_scene* scene = data->scene ? data->scene :
            (data->scenes_count > 0 ? &data->scenes[0] : nullptr);
        if (scene)
        {
            for (cgltf_size i = 0; i < scene->nodes_count; ++i)
            {
                if (GltfNodeSubtreeHasMesh(scene->nodes[i])) { roots.push_back(scene->nodes[i]); }
            }
        }
        else
        {
            for (cgltf_size i = 0; i < data->nodes_count; ++i)
            {
                const cgltf_node* node = &data->nodes[i];
                if (!node->parent && GltfNodeSubtreeHasMesh(node)) { roots.push_back(node); }
            }
        }

        // Blender/exporter scene wrappers are often a single meshless root.
        // Peel those containers so the actual prop nodes become the split units.
        while (roots.size() == 1 && !roots[0]->mesh && roots[0]->children_count > 0)
        {
            std::vector<const cgltf_node*> children;
            for (cgltf_size i = 0; i < roots[0]->children_count; ++i)
            {
                if (GltfNodeSubtreeHasMesh(roots[0]->children[i]))
                {
                    children.push_back(roots[0]->children[i]);
                }
            }
            if (children.empty()) { break; }
            roots = std::move(children);
        }

        std::set<std::string> names;
        std::set<std::string> duplicates;
        for (const cgltf_node* node : roots)
        {
            if (!node->name || !*node->name) { continue; }
            const std::string name(node->name);
            if (!names.insert(name).second) { duplicates.insert(name); }
        }
        for (const cgltf_node* node : roots)
        {
            if (!node->name || !*node->name || duplicates.count(node->name) != 0) { continue; }
            result.emplace_back(node->name);
        }
        cgltf_free(data);
        return result;
    }

    // Mesh sidecar names are filesystem-safe while retaining readable glTF node names.
    std::string MeshAssetFileComponent(const std::string& text)
    {
        std::string result;
        result.reserve(text.size());
        for (const unsigned char ch : text)
        {
            if (std::isalnum(ch) || ch == '_' || ch == '-')
            {
                result.push_back(static_cast<char>(ch));
            }
            else if (result.empty() || result.back() != '_')
            {
                result.push_back('_');
            }
        }
        while (!result.empty() && result.back() == '_') { result.pop_back(); }
        return result.empty() ? std::string("node") : result;
    }

    // The glTF material index behind each submesh slot of `geometry` (-1 = a null-material slot).
    std::vector<int> SlotMaterialIndices(const std::string& geometry)
    {
        const size_t slots = std::max<size_t>(1, MeshManager::CountSubmeshes(geometry));
        std::vector<int> out(slots, -1);
        for (size_t i = 0; i < slots; ++i)
        {
            const GltfMaterialDesc d = MeshManager::DescribeGltfMaterial(geometry, static_cast<int>(i));
            out[i] = d.valid ? d.materialIndex : -1;
        }
        return out;
    }
} // namespace importpanel

#endif // WITH_EDITOR

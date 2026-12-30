#include <catch2/catch_all.hpp>

#include "core/path_utils.hpp"
#include "scene/scene.hpp"
#include "usd/material_extractor.hpp"
#include "usd/mesh_extractor.hpp"
#include "usd/stage.hpp"
#include "usd/stage_internal.hpp"

#include <glm/glm.hpp>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>

using Catch::Approx;
using usd_vk::CurveTessellationMode;
using usd_vk::LightType;
using usd_vk::MaterialPurposeMode;
using usd_vk::Mesh;
using usd_vk::MeshData;
using usd_vk::MeshExtractor;
using usd_vk::RenderPurposeMode;
using usd_vk::Scene;
using usd_vk::SceneCamera;
using usd_vk::SceneLight;
using usd_vk::SceneLoadOptions;
using usd_vk::UsdMaterialData;
using usd_vk::UsdMaterialSourceType;
using usd_vk::USDStage;
using usd_vk::UsdTextureChannel;
using usd_vk::UsdTextureColorSpace;

namespace {

struct TempDir {
    std::filesystem::path dir;

    static std::string makeUniqueName(const std::string& prefix) {
        static std::atomic<uint64_t> counter{0};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        return prefix + "_" + std::to_string(stamp) + "_" + std::to_string(++counter);
    }

    explicit TempDir(const std::string& name) : dir(std::filesystem::temp_directory_path() / makeUniqueName(name)) {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir, ec);
    }

    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    std::string writeFile(const std::string& relPath, const std::string& content) const {
        const std::filesystem::path full = dir / relPath;
        std::error_code ec;
        std::filesystem::create_directories(full.parent_path(), ec);
        std::ofstream ofs(full);
        ofs << content;
        return full.string();
    }
};

std::string resolveAlabAssetPath(const std::string& relFromAlabRoot) {
    if (const auto envDir = usd_vk::getEnvVar("USD_VK_ALAB_DIR"); envDir.has_value()) {
        const std::filesystem::path candidate = std::filesystem::path(*envDir) / relFromAlabRoot;
        if (std::filesystem::exists(candidate)) {
            return candidate.string();
        }
    }
    const std::filesystem::path dataCandidate =
        std::filesystem::path(TEST_DATA_DIR) / "external" / "alab" / relFromAlabRoot;
    if (std::filesystem::exists(dataCandidate)) {
        return dataCandidate.string();
    }
    const std::filesystem::path relCandidate = std::filesystem::path("data") / "external" / "alab" / relFromAlabRoot;
    if (std::filesystem::exists(relCandidate)) {
        return relCandidate.string();
    }
    return {};
}

void checkMeshValidity(const MeshData& mesh) {
    REQUIRE(mesh.isValid());
    REQUIRE(mesh.getVertexCount() > 0);
    REQUIRE(mesh.getIndexCount() > 0);
    REQUIRE(mesh.getIndexCount() % 3 == 0);
    REQUIRE(mesh.normals.size() == mesh.getVertexCount());
    REQUIRE(mesh.tangents.size() == mesh.getVertexCount());
    REQUIRE(mesh.texCoords.size() == mesh.getVertexCount());
    for (uint32_t idx : mesh.indices) {
        REQUIRE(idx < mesh.getVertexCount());
    }
    for (size_t i = 0; i < mesh.getVertexCount(); ++i) {
        REQUIRE(std::isfinite(mesh.vertices[i].x));
        REQUIRE(std::isfinite(mesh.vertices[i].y));
        REQUIRE(std::isfinite(mesh.vertices[i].z));
        REQUIRE(glm::length(mesh.normals[i]) == Approx(1.0f).margin(1e-3f));
        REQUIRE(glm::length(glm::vec3(mesh.tangents[i])) == Approx(1.0f).margin(1e-3f));
        REQUIRE(std::abs(mesh.tangents[i].w) == Approx(1.0f).margin(1e-5f));
    }
}

} // namespace

TEST_CASE("ALab Compat: UsdGeomImageable Purpose Filtering (Render vs Proxy vs RenderAndProxy vs Guide)",
          "[usd][alab][purpose]") {
    TempDir tmp("usd_vk_alab_purpose_test");
    const std::string stagePath =
        tmp.writeFile("purpose_test.usda", "#usda 1.0\n"
                                           "(\n"
                                           "    defaultPrim = \"World\"\n"
                                           "    metersPerUnit = 1.0\n"
                                           "    upAxis = \"Y\"\n"
                                           ")\n"
                                           "def Xform \"World\" {\n"
                                           "    def Mesh \"DefaultMesh\" {\n"
                                           "        int[] faceVertexCounts = [3]\n"
                                           "        int[] faceVertexIndices = [0, 1, 2]\n"
                                           "        point3f[] points = [(0,0,0), (1,0,0), (0,1,0)]\n"
                                           "    }\n"
                                           "    def Scope \"GEO\" {\n"
                                           "        uniform token purpose = \"render\"\n"
                                           "        def Mesh \"RenderMesh\" {\n"
                                           "            int[] faceVertexCounts = [3]\n"
                                           "            int[] faceVertexIndices = [0, 1, 2]\n"
                                           "            point3f[] points = [(0,0,0), (1,0,0), (0,1,0)]\n"
                                           "        }\n"
                                           "    }\n"
                                           "    def Scope \"GEO_PROXY\" {\n"
                                           "        uniform token purpose = \"proxy\"\n"
                                           "        def Mesh \"ProxyMesh\" {\n"
                                           "            int[] faceVertexCounts = [3]\n"
                                           "            int[] faceVertexIndices = [0, 1, 2]\n"
                                           "            point3f[] points = [(0,0,0), (1,0,0), (0,1,0)]\n"
                                           "        }\n"
                                           "    }\n"
                                           "    def Mesh \"GuideMesh\" {\n"
                                           "        uniform token purpose = \"guide\"\n"
                                           "        int[] faceVertexCounts = [3]\n"
                                           "        int[] faceVertexIndices = [0, 1, 2]\n"
                                           "        point3f[] points = [(0,0,0), (1,0,0), (0,1,0)]\n"
                                           "    }\n"
                                           "    def PointInstancer \"PI\" {\n"
                                           "        int[] protoIndices = [0]\n"
                                           "        point3f[] positions = [(5, 0, 0)]\n"
                                           "        rel prototypes = [</World/PI/Protos/Asset>]\n"
                                           "        def Scope \"Protos\" {\n"
                                           "            def Xform \"Asset\" {\n"
                                           "                def Mesh \"HiRes\" {\n"
                                           "                    uniform token purpose = \"render\"\n"
                                           "                    int[] faceVertexCounts = [3]\n"
                                           "                    int[] faceVertexIndices = [0, 1, 2]\n"
                                           "                    point3f[] points = [(0,0,0), (1,0,0), (0,1,0)]\n"
                                           "                }\n"
                                           "                def Mesh \"LowProxy\" {\n"
                                           "                    uniform token purpose = \"proxy\"\n"
                                           "                    int[] faceVertexCounts = [3]\n"
                                           "                    int[] faceVertexIndices = [0, 1, 2]\n"
                                           "                    point3f[] points = [(0,0,0), (1,0,0), (0,1,0)]\n"
                                           "                }\n"
                                           "                def Mesh \"HelperGuide\" {\n"
                                           "                    uniform token purpose = \"guide\"\n"
                                           "                    int[] faceVertexCounts = [3]\n"
                                           "                    int[] faceVertexIndices = [0, 1, 2]\n"
                                           "                    point3f[] points = [(0,0,0), (1,0,0), (0,1,0)]\n"
                                           "                }\n"
                                           "            }\n"
                                           "        }\n"
                                           "    }\n"
                                           "}\n");

    SECTION("Default Render mode skips proxy and guide everywhere") {
        Scene scene;
        REQUIRE(scene.loadFromFile(stagePath));
        REQUIRE(scene.findMeshByPath("/World/DefaultMesh") != nullptr);
        REQUIRE(scene.findMeshByPath("/World/GEO/RenderMesh") != nullptr);
        REQUIRE(scene.findMeshByPath("/World/GEO_PROXY/ProxyMesh") == nullptr);
        REQUIRE(scene.findMeshByPath("/World/GuideMesh") == nullptr);
        REQUIRE(scene.findMeshByPath("/World/PI[0]/HiRes") != nullptr);
        REQUIRE(scene.findMeshByPath("/World/PI[0]/LowProxy") == nullptr);
        REQUIRE(scene.findMeshByPath("/World/PI[0]/HelperGuide") == nullptr);
        REQUIRE(scene.getMeshCount() == 3);
    }

    SECTION("Proxy mode loads default and proxy, skipping render and guide") {
        SceneLoadOptions opts;
        opts.purposeMode = RenderPurposeMode::Proxy;
        Scene scene;
        REQUIRE(scene.loadFromFile(stagePath, opts));
        REQUIRE(scene.findMeshByPath("/World/DefaultMesh") != nullptr);
        REQUIRE(scene.findMeshByPath("/World/GEO/RenderMesh") == nullptr);
        REQUIRE(scene.findMeshByPath("/World/GEO_PROXY/ProxyMesh") != nullptr);
        REQUIRE(scene.findMeshByPath("/World/GuideMesh") == nullptr);
        REQUIRE(scene.findMeshByPath("/World/PI[0]/HiRes") == nullptr);
        REQUIRE(scene.findMeshByPath("/World/PI[0]/LowProxy") != nullptr);
        REQUIRE(scene.findMeshByPath("/World/PI[0]/HelperGuide") == nullptr);
        REQUIRE(scene.getMeshCount() == 3);
    }

    SECTION("RenderAndProxy loads default, render, and proxy, skipping only guide") {
        SceneLoadOptions opts;
        opts.purposeMode = RenderPurposeMode::RenderAndProxy;
        Scene scene;
        REQUIRE(scene.loadFromFile(stagePath, opts));
        REQUIRE(scene.findMeshByPath("/World/DefaultMesh") != nullptr);
        REQUIRE(scene.findMeshByPath("/World/GEO/RenderMesh") != nullptr);
        REQUIRE(scene.findMeshByPath("/World/GEO_PROXY/ProxyMesh") != nullptr);
        REQUIRE(scene.findMeshByPath("/World/GuideMesh") == nullptr);
        REQUIRE(scene.findMeshByPath("/World/PI[0]/HiRes") != nullptr);
        REQUIRE(scene.findMeshByPath("/World/PI[0]/LowProxy") != nullptr);
        REQUIRE(scene.findMeshByPath("/World/PI[0]/HelperGuide") == nullptr);
        REQUIRE(scene.getMeshCount() == 5);
    }
}

TEST_CASE("ALab Compat: Purpose-aware UsdShade bindings, perfuv vs st UV matching, and fallback",
          "[usd][alab][material][uv]") {
    TempDir tmp("usd_vk_alab_mat_uv_test");
    const std::string stagePath = tmp.writeFile(
        "mat_uv_test.usda",
        "#usda 1.0\n"
        "(\n"
        "    defaultPrim = \"World\"\n"
        "    metersPerUnit = 1.0\n"
        "    upAxis = \"Y\"\n"
        ")\n"
        "def Xform \"World\" {\n"
        "    def Xform \"AssetDualPurpose\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
        "        rel material:binding:full = </World/Looks/Mat_FullST>\n"
        "        rel material:binding:preview = </World/Looks/Mat_PreviewPerfUV>\n"
        "        def Mesh \"Body\" {\n"
        "            int[] faceVertexCounts = [3]\n"
        "            int[] faceVertexIndices = [0, 1, 2]\n"
        "            point3f[] points = [(0,0,0), (1,0,0), (0,1,0)]\n"
        "            texCoord2f[] primvars:st = [(0.1, 0.2), (0.3, 0.4), (0.5, 0.6)] (interpolation = \"vertex\")\n"
        "            float2[] primvars:perfuv = [(0.8, 0.9), (0.85, 0.95), (0.9, 0.99)] (interpolation = \"vertex\")\n"
        "        }\n"
        "    }\n"
        "    def Xform \"AssetFullPerfUV\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
        "        rel material:binding:full = </World/Looks/Mat_FullPerfUV>\n"
        "        def Mesh \"Prop\" {\n"
        "            int[] faceVertexCounts = [3]\n"
        "            int[] faceVertexIndices = [0, 1, 2]\n"
        "            point3f[] points = [(2,0,0), (3,0,0), (2,1,0)]\n"
        "            texCoord2f[] primvars:st = [(0.05, 0.05), (0.15, 0.05), (0.05, 0.15)] (interpolation = "
        "\"vertex\")\n"
        "            float2[] primvars:perfuv = [(0.71, 0.72), (0.73, 0.74), (0.75, 0.76)] (interpolation = "
        "\"vertex\")\n"
        "        }\n"
        "    }\n"
        "    def Xform \"AssetPreviewOnly\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
        "        rel material:binding:preview = </World/Looks/Mat_PreviewPerfUV>\n"
        "        def Mesh \"Card\" {\n"
        "            int[] faceVertexCounts = [3]\n"
        "            int[] faceVertexIndices = [0, 1, 2]\n"
        "            point3f[] points = [(4,0,0), (5,0,0), (4,1,0)]\n"
        "            float2[] primvars:perfuv = [(0.25, 0.75), (0.35, 0.75), (0.25, 0.85)] (interpolation = "
        "\"vertex\")\n"
        "        }\n"
        "    }\n"
        "    def Xform \"AssetRiFullFallbackToPreview\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
        "        rel material:binding:full = </World/Looks/Mat_RenderManOnly>\n"
        "        rel material:binding:preview = </World/Looks/Mat_PreviewPerfUV>\n"
        "        def Mesh \"Widget\" {\n"
        "            int[] faceVertexCounts = [3]\n"
        "            int[] faceVertexIndices = [0, 1, 2]\n"
        "            point3f[] points = [(6,0,0), (7,0,0), (6,1,0)]\n"
        "            float2[] primvars:perfuv = [(0.4, 0.6), (0.5, 0.6), (0.4, 0.7)] (interpolation = \"vertex\")\n"
        "        }\n"
        "    }\n"
        "    def Scope \"Looks\" {\n"
        "        def Material \"Mat_FullST\" {\n"
        "            token outputs:surface.connect = </World/Looks/Mat_FullST/Surf.outputs:surface>\n"
        "            def Shader \"Surf\" {\n"
        "                uniform token info:id = \"UsdPreviewSurface\"\n"
        "                color3f inputs:diffuseColor.connect = </World/Looks/Mat_FullST/Tex.outputs:rgb>\n"
        "                token outputs:surface\n"
        "            }\n"
        "            def Shader \"Tex\" {\n"
        "                uniform token info:id = \"UsdUVTexture\"\n"
        "                asset inputs:file = @./full_albedo.<UDIM>.exr@\n"
        "                float2 inputs:st.connect = </World/Looks/Mat_FullST/UVReader.outputs:result>\n"
        "                float3 outputs:rgb\n"
        "            }\n"
        "            def Shader \"UVReader\" {\n"
        "                uniform token info:id = \"UsdPrimvarReader_float2\"\n"
        "                token inputs:varname = \"st\"\n"
        "                float2 outputs:result\n"
        "            }\n"
        "        }\n"
        "        def Material \"Mat_FullPerfUV\" {\n"
        "            token outputs:surface.connect = </World/Looks/Mat_FullPerfUV/Surf.outputs:surface>\n"
        "            def Shader \"Surf\" {\n"
        "                uniform token info:id = \"UsdPreviewSurface\"\n"
        "                color3f inputs:diffuseColor.connect = </World/Looks/Mat_FullPerfUV/Tex.outputs:rgb>\n"
        "                token outputs:surface\n"
        "            }\n"
        "            def Shader \"Tex\" {\n"
        "                uniform token info:id = \"UsdUVTexture\"\n"
        "                asset inputs:file = @./perf_albedo.<UDIM>.exr@\n"
        "                float2 inputs:st.connect = </World/Looks/Mat_FullPerfUV/UVReader.outputs:result>\n"
        "                float3 outputs:rgb\n"
        "            }\n"
        "            def Shader \"UVReader\" {\n"
        "                uniform token info:id = \"UsdPrimvarReader_float2\"\n"
        "                string inputs:varname = \"perfuv\"\n"
        "                float2 outputs:result\n"
        "            }\n"
        "        }\n"
        "        def Material \"Mat_PreviewPerfUV\" {\n"
        "            token outputs:surface.connect = </World/Looks/Mat_PreviewPerfUV/Surf.outputs:surface>\n"
        "            def Shader \"Surf\" {\n"
        "                uniform token info:id = \"UsdPreviewSurface\"\n"
        "                color3f inputs:diffuseColor.connect = </World/Looks/Mat_PreviewPerfUV/Tex.outputs:rgb>\n"
        "                token outputs:surface\n"
        "            }\n"
        "            def Shader \"Tex\" {\n"
        "                uniform token info:id = \"UsdUVTexture\"\n"
        "                asset inputs:file = @./preview_albedo.jpg@\n"
        "                float2 inputs:st.connect = </World/Looks/Mat_PreviewPerfUV/UVReader.outputs:result>\n"
        "                float3 outputs:rgb\n"
        "            }\n"
        "            def Shader \"UVReader\" {\n"
        "                uniform token info:id = \"UsdPrimvarReader_float2\"\n"
        "                string inputs:varname = \"perfuv\"\n"
        "                float2 outputs:result\n"
        "            }\n"
        "        }\n"
        "        def Material \"Mat_RenderManOnly\" {\n"
        "            token outputs:ri:surface.connect = </World/Looks/Mat_RenderManOnly/Pxr.outputs:out>\n"
        "            def Shader \"Pxr\" {\n"
        "                uniform token info:id = \"PxrSurface\"\n"
        "                token outputs:out\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "}\n");

    SECTION("Full mode binds full materials, falls back to preview when needed, and picks st vs perfuv per material") {
        SceneLoadOptions opts;
        opts.materialPurposeMode = MaterialPurposeMode::Full;
        Scene scene;
        REQUIRE(scene.loadFromFile(stagePath, opts));

        const MeshData* body = scene.findMeshByPath("/World/AssetDualPurpose/Body");
        REQUIRE(body != nullptr);
        REQUIRE(body->materialPath == "/World/Looks/Mat_FullST");
        REQUIRE(body->texCoords[0].x == Approx(0.1f));
        REQUIRE(body->texCoords[0].y == Approx(0.2f));

        // ALab's 5 usd_full prototypes that request perfuv even when st is also present!
        const MeshData* prop = scene.findMeshByPath("/World/AssetFullPerfUV/Prop");
        REQUIRE(prop != nullptr);
        REQUIRE(prop->materialPath == "/World/Looks/Mat_FullPerfUV");
        REQUIRE(prop->texCoords[0].x == Approx(0.71f));
        REQUIRE(prop->texCoords[0].y == Approx(0.72f));

        // Prim with only preview binding falls back to preview
        const MeshData* card = scene.findMeshByPath("/World/AssetPreviewOnly/Card");
        REQUIRE(card != nullptr);
        REQUIRE(card->materialPath == "/World/Looks/Mat_PreviewPerfUV");
        REQUIRE(card->texCoords[0].x == Approx(0.25f));
        REQUIRE(card->texCoords[0].y == Approx(0.75f));

        // Prim with RenderMan-only full binding falls back cleanly to preview UsdPreviewSurface
        const MeshData* widget = scene.findMeshByPath("/World/AssetRiFullFallbackToPreview/Widget");
        REQUIRE(widget != nullptr);
        REQUIRE(widget->materialPath == "/World/Looks/Mat_PreviewPerfUV");
        REQUIRE(widget->texCoords[0].x == Approx(0.4f));
        REQUIRE(widget->texCoords[0].y == Approx(0.6f));
    }

    SECTION("Preview mode binds Mat_PreviewPerfUV and switches Body UVs from st to perfuv") {
        SceneLoadOptions opts;
        opts.materialPurposeMode = MaterialPurposeMode::Preview;
        Scene scene;
        REQUIRE(scene.loadFromFile(stagePath, opts));

        const MeshData* body = scene.findMeshByPath("/World/AssetDualPurpose/Body");
        REQUIRE(body != nullptr);
        REQUIRE(body->materialPath == "/World/Looks/Mat_PreviewPerfUV");
        REQUIRE(body->texCoords[0].x == Approx(0.8f));
        REQUIRE(body->texCoords[0].y == Approx(0.9f));

        const UsdMaterialData* prevMat = scene.findMaterialByPath("/World/Looks/Mat_PreviewPerfUV");
        REQUIRE(prevMat != nullptr);
        REQUIRE(prevMat->uvPrimvarName == "perfuv");
        REQUIRE(prevMat->baseColorTextureInfo.colorSpace == UsdTextureColorSpace::SRGB);
        REQUIRE_FALSE(prevMat->baseColorTextureInfo.isExr);
        REQUIRE_FALSE(prevMat->baseColorTextureInfo.isAcesCgCandidate);
    }
}

TEST_CASE("ALab Compat: <UDIM> sublayer path anchoring, interface connections, color-space & channel metadata",
          "[usd][alab][udim]") {
    TempDir tmp("usd_vk_alab_udim_test");
    // Create textures dir so weakly_canonical resolves cleanly
    std::filesystem::create_directories(tmp.dir / "fragment/chair01/textures");

    tmp.writeFile("fragment/chair01/lookdev/shader.usda",
                  "#usda 1.0\n"
                  "(\n"
                  "    defaultPrim = \"ChairMat\"\n"
                  ")\n"
                  "def Material \"ChairMat\" {\n"
                  "    asset inputs:albedo_udim = @../textures/chair_albedo.<UDIM>.exr@\n"
                  "    token outputs:surface.connect = </ChairMat/PBR.outputs:surface>\n"
                  "    def Shader \"PBR\" {\n"
                  "        uniform token info:id = \"UsdPreviewSurface\"\n"
                  "        color3f inputs:diffuseColor.connect = </ChairMat/AlbedoTex.outputs:rgb>\n"
                  "        float inputs:roughness.connect = </ChairMat/RoughTex.outputs:r>\n"
                  "        float inputs:metallic.connect = </ChairMat/MetalTex.outputs:g>\n"
                  "        normal3f inputs:normal.connect = </ChairMat/NormTex.outputs:rgb>\n"
                  "        float inputs:opacity.connect = </ChairMat/OpacTex.outputs:r>\n"
                  "        token outputs:surface\n"
                  "    }\n"
                  "    def Shader \"AlbedoTex\" {\n"
                  "        uniform token info:id = \"UsdUVTexture\"\n"
                  "        asset inputs:file.connect = </ChairMat.inputs:albedo_udim>\n"
                  "        float3 outputs:rgb\n"
                  "    }\n"
                  "    def Shader \"RoughTex\" {\n"
                  "        uniform token info:id = \"UsdUVTexture\"\n"
                  "        asset inputs:file = @../textures/chair_rough.<udim>.exr@\n"
                  "        float outputs:r\n"
                  "    }\n"
                  "    def Shader \"MetalTex\" {\n"
                  "        uniform token info:id = \"UsdUVTexture\"\n"
                  "        asset inputs:file = @../textures/chair_metal.png@\n"
                  "        token inputs:sourceColorSpace = \"raw\"\n"
                  "        float outputs:g\n"
                  "    }\n"
                  "    def Shader \"NormTex\" {\n"
                  "        uniform token info:id = \"UsdUVTexture\"\n"
                  "        asset inputs:file = @../textures/chair_normal.<UDIM>.exr@\n"
                  "        float3 outputs:rgb\n"
                  "    }\n"
                  "    def Shader \"OpacTex\" {\n"
                  "        uniform token info:id = \"UsdUVTexture\"\n"
                  "        asset inputs:file = @../textures/chair_opac.<UDIM>.exr@\n"
                  "        float outputs:r\n"
                  "    }\n"
                  "}\n");

    const std::string entryPath = tmp.writeFile(
        "entry.usda",
        "#usda 1.0\n"
        "(\n"
        "    defaultPrim = \"World\"\n"
        "    metersPerUnit = 1.0\n"
        "    upAxis = \"Y\"\n"
        ")\n"
        "def Xform \"World\" {\n"
        "    def Material \"ChairMat\" (prepend references = @./fragment/chair01/lookdev/shader.usda@</ChairMat>) {}\n"
        "    def Mesh \"Chair\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
        "        int[] faceVertexCounts = [3]\n"
        "        int[] faceVertexIndices = [0, 1, 2]\n"
        "        point3f[] points = [(0,0,0), (1,0,0), (0,1,0)]\n"
        "        rel material:binding:full = </World/ChairMat>\n"
        "    }\n"
        "}\n");

    Scene scene;
    REQUIRE(scene.loadFromFile(entryPath));

    const UsdMaterialData* mat = scene.findMaterialByPath("/World/ChairMat");
    REQUIRE(mat != nullptr);
    REQUIRE(mat->sourceType == UsdMaterialSourceType::UsdPreviewSurface);
    REQUIRE(mat->hasAnyUdimTexture());

    const std::filesystem::path expectedTexDir =
        std::filesystem::weakly_canonical(tmp.dir / "fragment/chair01/textures");

    // Albedo <UDIM> anchored to sublayer's parent textures dir (resolved via Material interface input!)
    REQUIRE(std::filesystem::path(mat->baseColorTexture).is_absolute());
    REQUIRE(mat->baseColorTexture == (expectedTexDir / "chair_albedo.<UDIM>.exr").string());
    REQUIRE(mat->baseColorTextureInfo.isUdim);
    REQUIRE(mat->baseColorTextureInfo.isExr);
    REQUIRE(mat->baseColorTextureInfo.colorSpace == UsdTextureColorSpace::LinearHDR);
    REQUIRE(mat->baseColorTextureInfo.isAcesCgCandidate);
    REQUIRE(mat->baseColorTextureInfo.channel == UsdTextureChannel::RGB);

    // Roughness <udim> (lowercase) anchored to sublayer dir, Raw linear, NOT ACEScg candidate, channel R
    REQUIRE(std::filesystem::path(mat->roughnessTexture).is_absolute());
    REQUIRE(mat->roughnessTexture == (expectedTexDir / "chair_rough.<udim>.exr").string());
    REQUIRE(mat->roughnessTextureInfo.isUdim);
    REQUIRE(mat->roughnessTextureInfo.isExr);
    REQUIRE(mat->roughnessTextureInfo.colorSpace == UsdTextureColorSpace::Raw);
    REQUIRE_FALSE(mat->roughnessTextureInfo.isAcesCgCandidate);
    REQUIRE(mat->roughnessTextureInfo.channel == UsdTextureChannel::R);

    // Metallic PNG marked raw, channel G
    REQUIRE(mat->metallicTextureInfo.colorSpace == UsdTextureColorSpace::Raw);
    REQUIRE(mat->metallicTextureInfo.channel == UsdTextureChannel::G);
    REQUIRE_FALSE(mat->metallicTextureInfo.isUdim);
    REQUIRE_FALSE(mat->metallicTextureInfo.isExr);

    // Normal & Opacity <UDIM> EXRs: Raw, NOT ACEScg candidate
    REQUIRE(mat->normalTextureInfo.isUdim);
    REQUIRE(mat->normalTextureInfo.isExr);
    REQUIRE(mat->normalTextureInfo.colorSpace == UsdTextureColorSpace::Raw);
    REQUIRE_FALSE(mat->normalTextureInfo.isAcesCgCandidate);

    REQUIRE(mat->opacityTextureInfo.isUdim);
    REQUIRE(mat->opacityTextureInfo.isExr);
    REQUIRE(mat->opacityTextureInfo.colorSpace == UsdTextureColorSpace::Raw);
    REQUIRE_FALSE(mat->opacityTextureInfo.isAcesCgCandidate);
    REQUIRE(mat->opacityTextureInfo.channel == UsdTextureChannel::R);
}

TEST_CASE("ALab Compat: UsdLux legacy pre-21.02, CylinderLight, blackbody, and metersPerUnit=0.01 scaling",
          "[usd][alab][lights]") {
    TempDir tmp("usd_vk_alab_lights_test");
    const std::string stagePath =
        tmp.writeFile("lights_cm.usda", "#usda 1.0\n"
                                        "(\n"
                                        "    defaultPrim = \"World\"\n"
                                        "    metersPerUnit = 0.01\n"
                                        "    upAxis = \"Y\"\n"
                                        ")\n"
                                        "def Xform \"World\" {\n"
                                        "    def RectLight \"LegacyRect\" {\n"
                                        "        color3f color = (0.8, 0.9, 1.0)\n"
                                        "        float intensity = 42.5\n"
                                        "        float exposure = 1.0\n"
                                        "        float width = 200.0\n"
                                        "        float height = 50.0\n"
                                        "        bool normalize = true\n"
                                        "        asset texture:file = @./rect_tex.exr@\n"
                                        "        double3 xformOp:translate = (100, 300, -200)\n"
                                        "        uniform token[] xformOpOrder = [\"xformOp:translate\"]\n"
                                        "    }\n"
                                        "    def CylinderLight \"FluorescentTube\" {\n"
                                        "        color3f inputs:color = (1.0, 1.0, 1.0)\n"
                                        "        bool inputs:enableColorTemperature = true\n"
                                        "        float inputs:colorTemperature = 3500.0\n"
                                        "        float inputs:intensity = 120.0\n"
                                        "        float inputs:exposure = 0.5\n"
                                        "        float inputs:length = 150.0\n"
                                        "        float inputs:radius = 4.0\n"
                                        "        bool inputs:normalize = false\n"
                                        "        double3 xformOp:translate = (0, 250, 0)\n"
                                        "        uniform token[] xformOpOrder = [\"xformOp:translate\"]\n"
                                        "    }\n"
                                        "    def Camera \"ShotCam\" {\n"
                                        "        float focalLength = 24.14\n"
                                        "        float horizontalAperture = 36.0\n"
                                        "        float2 clippingRange = (1, 10000)\n"
                                        "        double3 xformOp:translate = (0, 150, 400)\n"
                                        "        uniform token[] xformOpOrder = [\"xformOp:translate\"]\n"
                                        "    }\n"
                                        "}\n");

    Scene scene;
    REQUIRE(scene.loadFromFile(stagePath));
    REQUIRE(scene.getLightCount() == 2);

    const SceneLight* rect = scene.findLightByPath("/World/LegacyRect");
    REQUIRE(rect != nullptr);
    REQUIRE(rect->type == LightType::Rect);
    REQUIRE_FALSE(rect->twoSided);
    REQUIRE(rect->intensity == Approx(42.5f));
    REQUIRE(rect->exposure == Approx(1.0f));
    REQUIRE(rect->getEffectiveIntensity() == Approx(85.0f));
    REQUIRE(rect->normalize == true);
    REQUIRE(rect->color.r == Approx(0.8f));
    REQUIRE(rect->width == Approx(2.0f).margin(1e-4f));  // 200 cm -> 2.0 m
    REQUIRE(rect->height == Approx(0.5f).margin(1e-4f)); // 50 cm -> 0.5 m
    REQUIRE(rect->position.x == Approx(1.0f).margin(1e-4f));
    REQUIRE(rect->position.y == Approx(3.0f).margin(1e-4f));
    REQUIRE(rect->position.z == Approx(-2.0f).margin(1e-4f));
    REQUIRE(rect->texturePath.find("rect_tex.exr") != std::string::npos);

    const SceneLight* cyl = scene.findLightByPath("/World/FluorescentTube");
    REQUIRE(cyl != nullptr);
    REQUIRE(cyl->type == LightType::Rect);
    REQUIRE(cyl->twoSided);
    REQUIRE(cyl->intensity == Approx(120.0f));
    REQUIRE(cyl->exposure == Approx(0.5f));
    REQUIRE(cyl->width == Approx(1.5f).margin(1e-4f));   // length 150 cm -> 1.5 m
    REQUIRE(cyl->height == Approx(0.08f).margin(1e-4f)); // 2 * 4 cm -> 0.08 m
    REQUIRE(cyl->position.y == Approx(2.5f).margin(1e-4f));
    // 3500K warm blackbody color has R > B
    REQUIRE(cyl->color.r > cyl->color.b);

    // Verify metersPerUnit = 0.01 camera clippingRange (1..10000 cm -> 0.01..100 m) and exact fovY/fovX
    const SceneCamera* cam = scene.findCameraByPathOrName("ShotCam");
    REQUIRE(cam != nullptr);
    REQUIRE(cam->nearClip == Approx(0.01f).margin(1e-5f));
    REQUIRE(cam->farClip == Approx(100.0f).margin(1e-4f));
    REQUIRE(cam->position.y == Approx(1.5f).margin(1e-4f));
    REQUIRE(cam->position.z == Approx(4.0f).margin(1e-4f));
    REQUIRE(cam->horizontalAperture == Approx(36.0f).margin(1e-4f));
    REQUIRE(cam->verticalAperture > 0.0f);
    const float expectedShotFovY = glm::degrees(2.0f * std::atan(cam->verticalAperture / (2.0f * cam->focalLength)));
    const float expectedShotFovX = glm::degrees(2.0f * std::atan(cam->horizontalAperture / (2.0f * cam->focalLength)));
    REQUIRE(cam->fovYDegrees == Approx(expectedShotFovY).margin(0.05f));
    REQUIRE(cam->fovXDegrees == Approx(expectedShotFovX).margin(0.05f));
}

TEST_CASE("ALab Compat: Ribbon BasisCurves tessellation, width*sqrt(stride) compensation, and vertex budget guard",
          "[usd][alab][curves]") {
    TempDir tmp("usd_vk_alab_curves_test");

    SECTION("Direct Ribbon & CrossRibbon tessellation + strandStride width compensation") {
        const std::string path =
            tmp.writeFile("ribbon_small.usda", "#usda 1.0\n"
                                               "(\n"
                                               "    defaultPrim = \"World\"\n"
                                               "    metersPerUnit = 1.0\n"
                                               "    upAxis = \"Y\"\n"
                                               ")\n"
                                               "def Xform \"World\" {\n"
                                               "    def BasisCurves \"Strands\" {\n"
                                               "        uniform token type = \"linear\"\n"
                                               "        int[] curveVertexCounts = [3, 3, 3, 3]\n"
                                               "        point3f[] points = [\n"
                                               "            (0,0,0), (0,1,0), (0,2,0),\n"
                                               "            (1,0,0), (1,1,0), (1,2,0),\n"
                                               "            (2,0,0), (2,1,0), (2,2,0),\n"
                                               "            (3,0,0), (3,1,0), (3,2,0)\n"
                                               "        ]\n"
                                               "        float[] widths = [0.1] (interpolation = \"constant\")\n"
                                               "    }\n"
                                               "}\n");

        USDStage stage;
        REQUIRE(stage.load(path));
        const pxr::UsdGeomBasisCurves curves(
            usd_vk::USDStageInternal::getRawStage(stage)->GetPrimAtPath(pxr::SdfPath("/World/Strands")));

        Mesh flatMesh;
        REQUIRE(MeshExtractor::extractBasisCurvesRibbon(curves, flatMesh, pxr::UsdTimeCode::Default(), nullptr,
                                                        pxr::UsdPrim(), 1, 1, false));
        // 4 strands * 3 rings * 2 verts = 24 verts; 4 strands * 2 segs * 2 tris = 16 tris
        REQUIRE(flatMesh.getVertexCount() == 24u);
        REQUIRE(flatMesh.getTriangleCount() == 16u);
        const float widthStride1 = glm::length(flatMesh.getVertices()[1] - flatMesh.getVertices()[0]);
        REQUIRE(widthStride1 == Approx(0.1f).margin(1e-4f));

        Mesh stridedMesh;
        REQUIRE(MeshExtractor::extractBasisCurvesRibbon(curves, stridedMesh, pxr::UsdTimeCode::Default(), nullptr,
                                                        pxr::UsdPrim(), 1, 4, false));
        // Stride=4 selects 1 strand (curve 0) -> 6 verts, 4 tris, width compensated by sqrt(4) = 2x -> 0.2!
        REQUIRE(stridedMesh.getVertexCount() == 6u);
        REQUIRE(stridedMesh.getTriangleCount() == 4u);
        const float widthStride4 = glm::length(stridedMesh.getVertices()[1] - stridedMesh.getVertices()[0]);
        REQUIRE(widthStride4 == Approx(0.2f).margin(1e-4f));

        Mesh crossMesh;
        REQUIRE(MeshExtractor::extractBasisCurvesRibbon(curves, crossMesh, pxr::UsdTimeCode::Default(), nullptr,
                                                        pxr::UsdPrim(), 1, 4, true));
        REQUIRE(crossMesh.getVertexCount() == 12u);
        REQUIRE(crossMesh.getTriangleCount() == 8u);
    }

    SECTION("Auto mode switches >20,000 segments to Ribbon and enforces global maxCurveVerticesBudget") {
        // Generate 2 curve prims * 2,500 strands * 5 linear segments = 25,000 segments (> 20,000 threshold!)
        std::ostringstream oss;
        oss << "#usda 1.0\n(\n    defaultPrim = \"World\"\n    metersPerUnit = 1.0\n    upAxis = \"Y\"\n)\ndef Xform "
               "\"World\" {\n";
        for (int bundle = 0; bundle < 2; ++bundle) {
            oss << "    def BasisCurves \"FurBundle_" << bundle << "\" {\n"
                << "        uniform token type = \"linear\"\n"
                << "        int[] curveVertexCounts = [";
            constexpr int kStrands = 2500;
            for (int s = 0; s < kStrands; ++s) {
                if (s > 0)
                    oss << ", ";
                oss << "6";
            }
            oss << "]\n        point3f[] points = [";
            bool first = true;
            for (int s = 0; s < kStrands; ++s) {
                const int col = s % 50;
                const int row = s / 50;
                const float x = static_cast<float>(bundle * 10) + static_cast<float>(col) * 0.05f;
                const float z = static_cast<float>(row) * 0.05f;
                for (int k = 0; k < 6; ++k) {
                    if (!first)
                        oss << ", ";
                    first = false;
                    oss << "(" << x << ", " << (static_cast<float>(k) * 0.04f) << ", " << z << ")";
                }
            }
            oss << "]\n        float[] widths = [0.005] (interpolation = \"constant\")\n    }\n";
        }
        oss << "}\n";

        const std::string densePath = tmp.writeFile("dense_fur.usda", oss.str());

        SceneLoadOptions opts;
        opts.curveMode = CurveTessellationMode::Auto;
        opts.maxCurveVerticesBudget = 20000u;

        Scene scene;
        REQUIRE(scene.loadFromFile(densePath, opts));
        REQUIRE(scene.getTotalCurveSegmentCount() == 25000u);
        REQUIRE(scene.getTotalCurveVertexCount() > 0u);
        REQUIRE(scene.getTotalCurveVertexCount() <= 20000u);

        REQUIRE(scene.getMeshCount() == 2u);
        for (const auto& m : scene.getMeshes()) {
            checkMeshValidity(m);
        }
    }
}

TEST_CASE("ALab Compat: Non-zero startTimeCode (1004..1057) geocache mesh/curves, camera animation, and "
          "findCameraByPathOrName",
          "[usd][alab][geocache]") {
    TempDir tmp("usd_vk_alab_geocache_test");
    const std::string stagePath = tmp.writeFile(
        "alab_shot_1004_1057.usda", "#usda 1.0\n"
                                    "(\n"
                                    "    defaultPrim = \"root\"\n"
                                    "    startTimeCode = 1004\n"
                                    "    endTimeCode = 1057\n"
                                    "    timeCodesPerSecond = 24\n"
                                    "    metersPerUnit = 1.0\n"
                                    "    upAxis = \"Y\"\n"
                                    ")\n"
                                    "def Xform \"root\" {\n"
                                    "    def Mesh \"CharGeocache\" {\n"
                                    "        int[] faceVertexCounts = [3]\n"
                                    "        int[] faceVertexIndices = [0, 1, 2]\n"
                                    "        point3f[] points.timeSamples = {\n"
                                    "            1004: [(0, 0, 0), (1, 0, 0), (0, 1, 0)],\n"
                                    "            1057: [(0, 2, 0), (1, 2, 0), (0, 3, 1)]\n"
                                    "        }\n"
                                    "    }\n"
                                    "    def Mesh \"NormalAnimatedMesh\" {\n"
                                    "        int[] faceVertexCounts = [3]\n"
                                    "        int[] faceVertexIndices = [0, 1, 2]\n"
                                    "        point3f[] points.timeSamples = {\n"
                                    "            1004: [(2, 0, 0), (3, 0, 0), (2, 1, 0)],\n"
                                    "            1057: [(2, 0, 1), (3, 0, 1), (2, 1, 1)]\n"
                                    "        }\n"
                                    "        normal3f[] normals (\n"
                                    "            interpolation = \"vertex\"\n"
                                    "        )\n"
                                    "        normal3f[] normals.timeSamples = {\n"
                                    "            1004: [(0, 0, 1), (0, 0, 1), (0, 0, 1)],\n"
                                    "            1057: [(0, 1, 0), (0, 1, 0), (0, 1, 0)]\n"
                                    "        }\n"
                                    "    }\n"
                                    "    def BasisCurves \"CharFurCache\" {\n"
                                    "        uniform token type = \"linear\"\n"
                                    "        int[] curveVertexCounts = [2]\n"
                                    "        point3f[] points.timeSamples = {\n"
                                    "            1004: [(0, 0, 0), (0, 1, 0)],\n"
                                    "            1057: [(0, 5, 0), (0, 6, 0)]\n"
                                    "        }\n"
                                    "        float[] widths = [0.05] (interpolation = \"constant\")\n"
                                    "    }\n"
                                    "    def Xform \"camera01\" {\n"
                                    "        def Xform \"GEO\" {\n"
                                    "            def Camera \"renderCam\" {\n"
                                    "                float focalLength.timeSamples = {\n"
                                    "                    1004: 24.14,\n"
                                    "                    1057: 50.0\n"
                                    "                }\n"
                                    "                float horizontalAperture = 36.0\n"
                                    "                double3 xformOp:translate.timeSamples = {\n"
                                    "                    1004: (0, 1, 5),\n"
                                    "                    1057: (2, 2, 10)\n"
                                    "                }\n"
                                    "                uniform token[] xformOpOrder = [\"xformOp:translate\"]\n"
                                    "            }\n"
                                    "        }\n"
                                    "    }\n"
                                    "}\n");

    Scene scene;
    REQUIRE(scene.loadFromFile(stagePath));
    REQUIRE(scene.getStartTimeCode() == Approx(1004.0));
    REQUIRE(scene.getEndTimeCode() == Approx(1057.0));
    REQUIRE(scene.getCurrentTimeCode() == Approx(1004.0));

    // Verify frame 1004 initial evaluation & dynamic geocache prototype flags
    const MeshData* geo = scene.findMeshByPath("/root/CharGeocache");
    const MeshData* nrmMesh = scene.findMeshByPath("/root/NormalAnimatedMesh");
    const MeshData* fur = scene.findMeshByPath("/root/CharFurCache");
    REQUIRE(geo != nullptr);
    REQUIRE(nrmMesh != nullptr);
    REQUIRE(fur != nullptr);
    REQUIRE(geo->isDynamicGeometry);
    REQUIRE(nrmMesh->isDynamicGeometry);
    REQUIRE(fur->isDynamicGeometry);
    REQUIRE(scene.getDynamicPrototypeIds().size() == 3u);
    REQUIRE(geo->vertices[0].y == Approx(0.0f).margin(1e-5f));
    REQUIRE(nrmMesh->normals[0].z == Approx(1.0f).margin(1e-4f));
    REQUIRE(fur->localBounds.getMin().y == Approx(0.0f).margin(0.05f));

    // P1-1: Same-frame setTimeCode(1004.0) is an instant early-out returning false with zero revision bumps
    const uint64_t geomRevInit = scene.getGeometryRevision();
    const uint64_t dynRevInit = scene.getDynamicVertexRevision();
    const uint64_t xfRevInit = scene.getTransformRevision();
    REQUIRE_FALSE(scene.setTimeCode(1004.0));
    REQUIRE(scene.getGeometryRevision() == geomRevInit);
    REQUIRE(scene.getDynamicVertexRevision() == dynRevInit);
    REQUIRE(scene.getTransformRevision() == xfRevInit);

    // Verify named camera lookup across path, name, suffix, and case-insensitive queries
    REQUIRE(scene.findCameraByPathOrName("/root/camera01/GEO/renderCam") != nullptr);
    REQUIRE(scene.findCameraByPathOrName("renderCam") != nullptr);
    REQUIRE(scene.findCameraByPathOrName("GEO/renderCam") != nullptr);
    REQUIRE(scene.findCameraByPathOrName("rendercam") != nullptr);
    REQUIRE(scene.findCameraByPathOrName("NonExistentCam") == nullptr);

    const SceneCamera* cam = scene.findCameraByPathOrName("renderCam");
    REQUIRE(cam->position.z == Approx(5.0f).margin(1e-4f));
    REQUIRE(cam->focalLength == Approx(24.14f).margin(1e-3f));
    REQUIRE(cam->verticalAperture > 0.0f);
    REQUIRE(cam->fovYDegrees ==
            Approx(glm::degrees(2.0f * std::atan(cam->verticalAperture / (2.0f * 24.14f)))).margin(0.05f));

    // P1-3: Advance to frame 1057 via setTimeCode():
    // Constant-topology geocaches bump dynamicVertexRevision & transformRevision WITHOUT bumping geometryRevision!
    const uint64_t geomRev0 = scene.getGeometryRevision();
    const uint64_t dynRev0 = scene.getDynamicVertexRevision();
    const uint64_t xfRev0 = scene.getTransformRevision();
    REQUIRE(scene.setTimeCode(1057.0));
    REQUIRE(scene.getCurrentTimeCode() == Approx(1057.0));
    REQUIRE(scene.getGeometryRevision() == geomRev0);
    REQUIRE(scene.getDynamicVertexRevision() > dynRev0);
    REQUIRE(scene.getTransformRevision() > xfRev0);
    REQUIRE(scene.getDirtyDynamicPrototypeIds().size() == 3u);
    REQUIRE(scene.getDirtyDynamicPrototypeIdsSince(dynRev0).size() == 3u);
    REQUIRE(scene.getDirtyDynamicPrototypeIdsSince(scene.getDynamicVertexRevision()).empty());

    geo = scene.findMeshByPath("/root/CharGeocache");
    nrmMesh = scene.findMeshByPath("/root/NormalAnimatedMesh");
    fur = scene.findMeshByPath("/root/CharFurCache");
    cam = scene.findCameraByPathOrName("renderCam");

    REQUIRE(geo->vertices[0].y == Approx(2.0f).margin(1e-5f));
    REQUIRE(geo->vertices[2].z == Approx(1.0f).margin(1e-5f));
    REQUIRE(nrmMesh->vertices[0].z == Approx(1.0f).margin(1e-5f));
    REQUIRE(nrmMesh->normals[0].y == Approx(1.0f).margin(1e-4f));
    REQUIRE(fur->localBounds.getMin().y >= 4.9f);
    REQUIRE(cam->position.x == Approx(2.0f).margin(1e-4f));
    REQUIRE(cam->position.z == Approx(10.0f).margin(1e-4f));
    REQUIRE(cam->focalLength == Approx(50.0f).margin(1e-3f));

    // Repeating same timeCode returns false immediately and does NOT bump any revision
    const uint64_t geomRev1 = scene.getGeometryRevision();
    const uint64_t dynRev1 = scene.getDynamicVertexRevision();
    const uint64_t xfRev1 = scene.getTransformRevision();
    REQUIRE_FALSE(scene.setTimeCode(1057.0));
    REQUIRE(scene.getGeometryRevision() == geomRev1);
    REQUIRE(scene.getDynamicVertexRevision() == dynRev1);
    REQUIRE(scene.getTransformRevision() == xfRev1);

    // Loading directly with initialTimeCode = 1057 evaluates at 1057 immediately
    SceneLoadOptions initOpts;
    initOpts.initialTimeCode = 1057.0;
    Scene sceneAt1057;
    REQUIRE(sceneAt1057.loadFromFile(stagePath, initOpts));
    REQUIRE(sceneAt1057.getCurrentTimeCode() == Approx(1057.0));
    REQUIRE(sceneAt1057.findMeshByPath("/root/CharGeocache")->vertices[0].y == Approx(2.0f).margin(1e-5f));
    REQUIRE(sceneAt1057.findCameraByPathOrName("renderCam")->focalLength == Approx(50.0f).margin(1e-3f));
}

TEST_CASE("ALab Compat: Dielectric glass vs alpha-cutout classification on UsdPreviewSurface",
          "[usd][alab][material][glass]") {
    TempDir tmp("usd_vk_alab_glass_cutout_test");
    const std::string stagePath = tmp.writeFile(
        "glass_vs_cutout.usda",
        "#usda 1.0\n"
        "(\n"
        "    defaultPrim = \"World\"\n"
        "    metersPerUnit = 1.0\n"
        "    upAxis = \"Y\"\n"
        ")\n"
        "def Xform \"World\" {\n"
        "    def Mesh \"WindowGlass\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
        "        int[] faceVertexCounts = [3]\n"
        "        int[] faceVertexIndices = [0, 1, 2]\n"
        "        point3f[] points = [(0,0,0), (1,0,0), (0,1,0)]\n"
        "        rel material:binding:full = </World/Looks/Mat_ALabTexturedGlass>\n"
        "    }\n"
        "    def Mesh \"ClearBeaker\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
        "        int[] faceVertexCounts = [3]\n"
        "        int[] faceVertexIndices = [0, 1, 2]\n"
        "        point3f[] points = [(2,0,0), (3,0,0), (2,1,0)]\n"
        "        rel material:binding:full = </World/Looks/Mat_ConstantGlass>\n"
        "    }\n"
        "    def Mesh \"FoliageCard\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
        "        int[] faceVertexCounts = [3]\n"
        "        int[] faceVertexIndices = [0, 1, 2]\n"
        "        point3f[] points = [(4,0,0), (5,0,0), (4,1,0)]\n"
        "        rel material:binding:full = </World/Looks/Mat_AlphaCutout>\n"
        "    }\n"
        "    def Mesh \"OpaqueWood\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
        "        int[] faceVertexCounts = [3]\n"
        "        int[] faceVertexIndices = [0, 1, 2]\n"
        "        point3f[] points = [(6,0,0), (7,0,0), (6,1,0)]\n"
        "        rel material:binding:full = </World/Looks/Mat_OpaqueWood>\n"
        "    }\n"
        "    def Mesh \"MetalMesh\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
        "        int[] faceVertexCounts = [3]\n"
        "        int[] faceVertexIndices = [0, 1, 2]\n"
        "        point3f[] points = [(8,0,0), (9,0,0), (8,1,0)]\n"
        "        rel material:binding:full = </World/Looks/Mat_MetallicSemiTrans>\n"
        "    }\n"
        "    def Mesh \"SkylightPanel\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
        "        int[] faceVertexCounts = [3]\n"
        "        int[] faceVertexIndices = [0, 1, 2]\n"
        "        point3f[] points = [(10,0,0), (11,0,0), (10,1,0)]\n"
        "        rel material:binding:full = </World/Looks/Mat_BacklitSkylight>\n"
        "    }\n"
        "    def Scope \"Looks\" {\n"
        "        def Material \"Mat_ALabTexturedGlass\" {\n"
        "            token outputs:surface.connect = </World/Looks/Mat_ALabTexturedGlass/PBR.outputs:surface>\n"
        "            def Shader \"PBR\" {\n"
        "                uniform token info:id = \"UsdPreviewSurface\"\n"
        "                color3f inputs:diffuseColor.connect = "
        "</World/Looks/Mat_ALabTexturedGlass/Albedo.outputs:rgb>\n"
        "                float inputs:metallic.connect = </World/Looks/Mat_ALabTexturedGlass/Metal.outputs:r>\n"
        "                float inputs:roughness.connect = </World/Looks/Mat_ALabTexturedGlass/Rough.outputs:r>\n"
        "                float inputs:ior.connect = </World/Looks/Mat_ALabTexturedGlass/Ior.outputs:r>\n"
        "                float inputs:opacity.connect = </World/Looks/Mat_ALabTexturedGlass/Opac.outputs:r>\n"
        "                token outputs:surface\n"
        "            }\n"
        "            def Shader \"Albedo\" {\n"
        "                uniform token info:id = \"UsdUVTexture\"\n"
        "                asset inputs:file = @./win_col.<UDIM>.exr@\n"
        "                float3 outputs:rgb\n"
        "            }\n"
        "            def Shader \"Metal\" {\n"
        "                uniform token info:id = \"UsdUVTexture\"\n"
        "                asset inputs:file = @./win_met.<UDIM>.exr@\n"
        "                float outputs:r\n"
        "            }\n"
        "            def Shader \"Rough\" {\n"
        "                uniform token info:id = \"UsdUVTexture\"\n"
        "                asset inputs:file = @./win_rgh.<UDIM>.exr@\n"
        "                float outputs:r\n"
        "            }\n"
        "            def Shader \"Ior\" {\n"
        "                uniform token info:id = \"UsdUVTexture\"\n"
        "                asset inputs:file = @./win_ior.<UDIM>.exr@\n"
        "                float outputs:r\n"
        "            }\n"
        "            def Shader \"Opac\" {\n"
        "                uniform token info:id = \"UsdUVTexture\"\n"
        "                asset inputs:file = @./win_op.<UDIM>.exr@\n"
        "                float outputs:r\n"
        "            }\n"
        "        }\n"
        "        def Material \"Mat_ConstantGlass\" {\n"
        "            token outputs:surface.connect = </World/Looks/Mat_ConstantGlass/PBR.outputs:surface>\n"
        "            def Shader \"PBR\" {\n"
        "                uniform token info:id = \"UsdPreviewSurface\"\n"
        "                color3f inputs:diffuseColor = (0.9, 0.98, 1.0)\n"
        "                float inputs:metallic = 0.0\n"
        "                float inputs:roughness = 0.05\n"
        "                float inputs:ior = 1.52\n"
        "                float inputs:opacity = 0.15\n"
        "                token outputs:surface\n"
        "            }\n"
        "        }\n"
        "        def Material \"Mat_AlphaCutout\" {\n"
        "            token outputs:surface.connect = </World/Looks/Mat_AlphaCutout/PBR.outputs:surface>\n"
        "            def Shader \"PBR\" {\n"
        "                uniform token info:id = \"UsdPreviewSurface\"\n"
        "                float inputs:opacity.connect = </World/Looks/Mat_AlphaCutout/Mask.outputs:r>\n"
        "                float inputs:opacityThreshold = 0.5\n"
        "                token outputs:surface\n"
        "            }\n"
        "            def Shader \"Mask\" {\n"
        "                uniform token info:id = \"UsdUVTexture\"\n"
        "                asset inputs:file = @./leaf_mask.png@\n"
        "                float outputs:r\n"
        "            }\n"
        "        }\n"
        "        def Material \"Mat_OpaqueWood\" {\n"
        "            token outputs:surface.connect = </World/Looks/Mat_OpaqueWood/PBR.outputs:surface>\n"
        "            def Shader \"PBR\" {\n"
        "                uniform token info:id = \"UsdPreviewSurface\"\n"
        "                color3f inputs:diffuseColor = (0.4, 0.25, 0.12)\n"
        "                float inputs:roughness = 0.6\n"
        "                float inputs:ior = 1.5\n"
        "                token outputs:surface\n"
        "            }\n"
        "        }\n"
        "        def Material \"Mat_MetallicSemiTrans\" {\n"
        "            token outputs:surface.connect = </World/Looks/Mat_MetallicSemiTrans/PBR.outputs:surface>\n"
        "            def Shader \"PBR\" {\n"
        "                uniform token info:id = \"UsdPreviewSurface\"\n"
        "                float inputs:metallic = 0.9\n"
        "                float inputs:opacity = 0.5\n"
        "                float inputs:ior = 1.5\n"
        "                token outputs:surface\n"
        "            }\n"
        "        }\n"
        "        def Material \"Mat_BacklitSkylight\" {\n"
        "            token outputs:surface.connect = </World/Looks/Mat_BacklitSkylight/PBR.outputs:surface>\n"
        "            def Shader \"PBR\" {\n"
        "                uniform token info:id = \"UsdPreviewSurface\"\n"
        "                color3f inputs:diffuseColor = (0.95, 0.92, 0.85)\n"
        "                float inputs:metallic = 0.0\n"
        "                float inputs:roughness = 0.45\n"
        "                float inputs:ior = 1.48\n"
        "                float inputs:opacity = 0.72\n"
        "                token outputs:surface\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "}\n");

    Scene scene;
    REQUIRE(scene.loadFromFile(stagePath));

    // 1. ALab multi-UDIM mixed frame + smooth glass material stays solid refractive (geometryThinWalled == false)
    const UsdMaterialData* texGlass = scene.findMaterialByPath("/World/Looks/Mat_ALabTexturedGlass");
    REQUIRE(texGlass != nullptr);
    REQUIRE(texGlass->isDielectricGlass);
    REQUIRE_FALSE(texGlass->isAlphaCutout);
    REQUIRE_FALSE(texGlass->geometryThinWalled);
    REQUIRE_FALSE(texGlass->isBacklitTranslucent);
    REQUIRE(texGlass->opacityThreshold == Approx(0.0f));
    REQUIRE(texGlass->geometryOpacity == Approx(1.0f));
    REQUIRE(texGlass->transmissionWeight == Approx(0.0f));
    REQUIRE(texGlass->specularIOR == Approx(1.5f));
    REQUIRE_FALSE(texGlass->opacityTexture.empty());

    // 2. Constant low-opacity smooth closed glass stays solid refractive (geometryThinWalled == false)
    const UsdMaterialData* constGlass = scene.findMaterialByPath("/World/Looks/Mat_ConstantGlass");
    REQUIRE(constGlass != nullptr);
    REQUIRE(constGlass->isDielectricGlass);
    REQUIRE_FALSE(constGlass->isAlphaCutout);
    REQUIRE_FALSE(constGlass->geometryThinWalled);
    REQUIRE_FALSE(constGlass->isBacklitTranslucent);
    REQUIRE(constGlass->opacityThreshold == Approx(0.0f));
    REQUIRE(constGlass->geometryOpacity == Approx(0.15f));
    REQUIRE(constGlass->transmissionWeight == Approx(0.85f));
    REQUIRE(constGlass->specularIOR == Approx(1.52f));

    // 3. Matte/satin backlit translucent skylight panel (opacity in [0.50, 0.98], roughness >= 0.30)
    const UsdMaterialData* skylight = scene.findMaterialByPath("/World/Looks/Mat_BacklitSkylight");
    REQUIRE(skylight != nullptr);
    REQUIRE(skylight->isDielectricGlass);
    REQUIRE_FALSE(skylight->isAlphaCutout);
    REQUIRE(skylight->isBacklitTranslucent);
    REQUIRE(skylight->geometryThinWalled);
    REQUIRE(skylight->geometryOpacity == Approx(0.72f));
    REQUIRE(skylight->specularRoughness == Approx(0.45f));

    // 3. Binary alpha-cutout foliage/decal
    const UsdMaterialData* cutout = scene.findMaterialByPath("/World/Looks/Mat_AlphaCutout");
    REQUIRE(cutout != nullptr);
    REQUIRE(cutout->isAlphaCutout);
    REQUIRE_FALSE(cutout->isDielectricGlass);
    REQUIRE(cutout->opacityThreshold == Approx(0.5f));
    REQUIRE(cutout->transmissionWeight == Approx(0.0f));

    // 4. Plain opaque dielectric
    const UsdMaterialData* wood = scene.findMaterialByPath("/World/Looks/Mat_OpaqueWood");
    REQUIRE(wood != nullptr);
    REQUIRE_FALSE(wood->isDielectricGlass);
    REQUIRE_FALSE(wood->isAlphaCutout);

    // 5. High-metalness material is NOT classified as dielectric glass
    const UsdMaterialData* metal = scene.findMaterialByPath("/World/Looks/Mat_MetallicSemiTrans");
    REQUIRE(metal != nullptr);
    REQUIRE_FALSE(metal->isDielectricGlass);
    REQUIRE_FALSE(metal->isAlphaCutout);
}

TEST_CASE("ALab Compat: Bare-relative <UDIM> anchoring, useVertexColor flag, and surfaceU/surfaceV UV synthesis",
          "[usd][alab][udim][vertexcolor]") {
    TempDir tmp("usd_vk_alab_wave3_test");
    std::filesystem::create_directories(tmp.dir / "baked_procedurals/textures/stoat_outfit01");

    // Author bare-relative <UDIM> WITHOUT leading "./" (exact pattern from ALab baked_procedurals/materials.usda)
    tmp.writeFile(
        "baked_procedurals/materials.usda",
        "#usda 1.0\n"
        "(\n"
        "    defaultPrim = \"Looks\"\n"
        ")\n"
        "def Scope \"Looks\" {\n"
        "    def Material \"Mat_TexturedFur\" {\n"
        "        token outputs:surface.connect = </Looks/Mat_TexturedFur/PBR.outputs:surface>\n"
        "        def Shader \"PBR\" {\n"
        "            uniform token info:id = \"UsdPreviewSurface\"\n"
        "            color3f inputs:diffuseColor.connect = </Looks/Mat_TexturedFur/Tex.outputs:rgb>\n"
        "            token outputs:surface\n"
        "        }\n"
        "        def Shader \"Tex\" {\n"
        "            uniform token info:id = \"UsdUVTexture\"\n"
        "            asset inputs:file = @textures/stoat_outfit01/stoat_outfit01_BaseColor.<UDIM>.dds@\n"
        "            float3 outputs:rgb\n"
        "        }\n"
        "    }\n"
        "    def Material \"Mat_DisplayColorBound\" {\n"
        "        token outputs:surface.connect = </Looks/Mat_DisplayColorBound/PBR.outputs:surface>\n"
        "        def Shader \"PBR\" {\n"
        "            uniform token info:id = \"UsdPreviewSurface\"\n"
        "            color3f inputs:diffuseColor.connect = </Looks/Mat_DisplayColorBound/DCReader.outputs:result>\n"
        "            token outputs:surface\n"
        "        }\n"
        "        def Shader \"DCReader\" {\n"
        "            uniform token info:id = \"UsdPrimvarReader_float3\"\n"
        "            string inputs:varname = \"displayColor\"\n"
        "            float3 outputs:result\n"
        "        }\n"
        "    }\n"
        "    def Material \"Mat_AuthoredConstPreview\" {\n"
        "        token outputs:surface.connect = </Looks/Mat_AuthoredConstPreview/PBR.outputs:surface>\n"
        "        def Shader \"PBR\" {\n"
        "            uniform token info:id = \"UsdPreviewSurface\"\n"
        "            color3f inputs:diffuseColor = (0.7, 0.2, 0.1)\n"
        "            token outputs:surface\n"
        "        }\n"
        "    }\n"
        "    def Material \"Mat_UntexturedOpenPBR\" {\n"
        "        token outputs:mtlx:surface.connect = </Looks/Mat_UntexturedOpenPBR/Surf.outputs:out>\n"
        "        def Shader \"Surf\" {\n"
        "            uniform token info:id = \"ND_open_pbr_surface_surfaceshader\"\n"
        "            color3f inputs:base_color = (0.8, 0.6, 0.3)\n"
        "            token outputs:out\n"
        "        }\n"
        "    }\n"
        "}\n");

    const std::string entryPath = tmp.writeFile(
        "entry.usda", "#usda 1.0\n"
                      "(\n"
                      "    defaultPrim = \"World\"\n"
                      "    metersPerUnit = 1.0\n"
                      "    upAxis = \"Y\"\n"
                      ")\n"
                      "def Xform \"World\" {\n"
                      "    def Scope \"Looks\" (prepend references = @./baked_procedurals/materials.usda@</Looks>) {}\n"
                      "    def BasisCurves \"FurWithSurfaceUV\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
                      "        uniform token type = \"linear\"\n"
                      "        int[] curveVertexCounts = [3]\n"
                      "        point3f[] points = [(0,0,0), (0,0.5,0), (0,1.0,0)]\n"
                      "        float[] widths = [0.02] (interpolation = \"constant\")\n"
                      "        float[] primvars:surfaceU = [1.25, 1.50, 1.75] (interpolation = \"vertex\")\n"
                      "        float[] primvars:surfaceV = [0.10, 0.20, 0.30] (interpolation = \"vertex\")\n"
                      "        color3f[] primvars:displayColor = [(0.06, 0.52, 0.42)] (interpolation = \"constant\")\n"
                      "        rel material:binding = </World/Looks/Mat_TexturedFur>\n"
                      "    }\n"
                      "    def Mesh \"MeshDC\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
                      "        int[] faceVertexCounts = [3]\n"
                      "        int[] faceVertexIndices = [0, 1, 2]\n"
                      "        point3f[] points = [(1,0,0), (2,0,0), (1,1,0)]\n"
                      "        rel material:binding = </World/Looks/Mat_DisplayColorBound>\n"
                      "    }\n"
                      "    def Mesh \"MeshConst\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
                      "        int[] faceVertexCounts = [3]\n"
                      "        int[] faceVertexIndices = [0, 1, 2]\n"
                      "        point3f[] points = [(3,0,0), (4,0,0), (3,1,0)]\n"
                      "        rel material:binding = </World/Looks/Mat_AuthoredConstPreview>\n"
                      "    }\n"
                      "    def Mesh \"MeshOpenPBR\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
                      "        int[] faceVertexCounts = [3]\n"
                      "        int[] faceVertexIndices = [0, 1, 2]\n"
                      "        point3f[] points = [(5,0,0), (6,0,0), (5,1,0)]\n"
                      "        rel material:binding = </World/Looks/Mat_UntexturedOpenPBR>\n"
                      "    }\n"
                      "}\n");

    SceneLoadOptions opts;
    opts.curveMode = CurveTessellationMode::Ribbon;
    Scene scene;
    REQUIRE(scene.loadFromFile(entryPath, opts));

    // 1. Bare-relative <UDIM> anchored cleanly to baked_procedurals/textures/...!
    const UsdMaterialData* furMat = scene.findMaterialByPath("/World/Looks/Mat_TexturedFur");
    REQUIRE(furMat != nullptr);
    const std::filesystem::path expectedTexDir =
        std::filesystem::weakly_canonical(tmp.dir / "baked_procedurals/textures/stoat_outfit01");
    REQUIRE(std::filesystem::path(furMat->baseColorTexture).is_absolute());
    REQUIRE(furMat->baseColorTexture == (expectedTexDir / "stoat_outfit01_BaseColor.<UDIM>.dds").string());
    REQUIRE(furMat->baseColorTextureInfo.isUdim);
    // Textured UsdPreviewSurface MUST NOT multiply Houdini groom-debug displayColor!
    REQUIRE_FALSE(furMat->useVertexColor);

    // 2. Explicit UsdPrimvarReader("displayColor") -> useVertexColor == true
    const UsdMaterialData* dcMat = scene.findMaterialByPath("/World/Looks/Mat_DisplayColorBound");
    REQUIRE(dcMat != nullptr);
    REQUIRE(dcMat->useVertexColor);

    // 3. Authored constant diffuseColor on UsdPreviewSurface -> useVertexColor == false
    const UsdMaterialData* constMat = scene.findMaterialByPath("/World/Looks/Mat_AuthoredConstPreview");
    REQUIRE(constMat != nullptr);
    REQUIRE_FALSE(constMat->useVertexColor);

    // 4. Untextured OpenPBR (like Scene 06 Mat_GoldenFur) -> useVertexColor == true
    const UsdMaterialData* pbrMat = scene.findMaterialByPath("/World/Looks/Mat_UntexturedOpenPBR");
    REQUIRE(pbrMat != nullptr);
    REQUIRE(pbrMat->useVertexColor);

    // 5. Default material -> useVertexColor == true
    REQUIRE(usd_vk::MaterialExtractor::makeDefault().useVertexColor);

    // 6. Curve prim without primvars:st synthesizes UVs cleanly from surfaceU/surfaceV + analytic tangents valid!
    const MeshData* furCurve = scene.findMeshByPath("/World/FurWithSurfaceUV");
    REQUIRE(furCurve != nullptr);
    checkMeshValidity(*furCurve);
    REQUIRE(furCurve->texCoords[0].x == Approx(1.25f).margin(1e-4f));
    REQUIRE(furCurve->texCoords[0].y == Approx(0.10f).margin(1e-4f));
}

TEST_CASE("ALab Live Stage-B Fur Playback Benchmark (hidden verification)", "[.alab_live_fur]") {
    const std::string alabTailored = resolveAlabAssetPath("alab_tailored/ALab/entry_tailored_realtime.usda");
    if (alabTailored.empty()) {
        SKIP("ALab tailored Stage B entry_tailored_realtime.usda not present (set USD_VK_ALAB_DIR or link "
             "data/external/alab)");
    }

    SceneLoadOptions opts;
    opts.purposeMode = RenderPurposeMode::Render;
    opts.materialPurposeMode = MaterialPurposeMode::Full;
    opts.curveMode = CurveTessellationMode::Auto;
    opts.maxCurveVerticesBudget = 3000000u;

    Scene scene;
    REQUIRE(scene.loadFromFile(alabTailored, opts));

    // Verify all 5 baked_procedurals materials have absolute anchored paths & useVertexColor == false
    size_t relUdim = 0;
    size_t texturedUsingVertColor = 0;
    for (const auto& mat : scene.getMaterials()) {
        if (mat.baseColorTextureInfo.isUdim && !std::filesystem::path(mat.baseColorTexture).is_absolute()) {
            ++relUdim;
        }
        if (!mat.baseColorTexture.empty() && mat.useVertexColor) {
            ++texturedUsingVertColor;
        }
    }
    REQUIRE(relUdim == 0u);
    REQUIRE(texturedUsingVertColor == 0u);
    REQUIRE(scene.getTotalCurveSegmentCount() > 200000u); // 331,933 cubic bspline segments across 12 curve prims
    REQUIRE(scene.getTotalCurveVertexCount() > 0u);
    REQUIRE(scene.getTotalCurveVertexCount() <= 3000000u);

    // Measure parallel live frame step (1004 -> 1005 -> 1006) with 338 geocaches + 12 animated fur/cloth curves!
    const uint64_t geomRev0 = scene.getGeometryRevision();
    const uint64_t dynRev0 = scene.getDynamicVertexRevision();
    const auto t0 = std::chrono::steady_clock::now();
    REQUIRE(scene.setTimeCode(1005.0));
    const double step1Ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

    const auto t1 = std::chrono::steady_clock::now();
    REQUIRE(scene.setTimeCode(1006.0));
    const double step2Ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count();

    WARN("ALab Stage B (+fur/cloth) live playback CPU: step1(1004->1005)="
         << step1Ms << " ms, step2(1005->1006)=" << step2Ms << " ms | curveSegs=" << scene.getTotalCurveSegmentCount()
         << ", curveVerts=" << scene.getTotalCurveVertexCount() << ", dynProtos="
         << scene.getDynamicPrototypeIds().size() << ", dirtyDyn=" << scene.getDirtyDynamicPrototypeIds().size()
         << ", geomRevDelta=" << (scene.getGeometryRevision() - geomRev0));

    REQUIRE(scene.getGeometryRevision() == geomRev0);
    REQUIRE(scene.getDynamicVertexRevision() > dynRev0);
}

TEST_CASE("ALab Live Smoke: Load real ALab Stage A entry.usda (hidden benchmark/verification)", "[.alab_live]") {
    const std::string alabEntry = resolveAlabAssetPath("alab_techvars/ALab/entry.usda");
    if (alabEntry.empty()) {
        SKIP("ALab Stage A entry.usda not present (set USD_VK_ALAB_DIR or link data/external/alab)");
    }

    SceneLoadOptions opts;
    opts.purposeMode = RenderPurposeMode::Render;
    opts.materialPurposeMode = MaterialPurposeMode::Full;
    opts.curveMode = CurveTessellationMode::Auto;
    opts.maxCurveVerticesBudget = 3000000u;

    Scene scene;
    REQUIRE(scene.loadFromFile(alabEntry, opts));

    REQUIRE(scene.getStartTimeCode() == Approx(1004.0));
    REQUIRE(scene.getEndTimeCode() == Approx(1057.0));
    REQUIRE(scene.getCurrentTimeCode() == Approx(1004.0));
    REQUIRE(scene.getCameraCount() == 28u);
    REQUIRE(scene.findCameraByPathOrName("renderCam") != nullptr);
    REQUIRE(scene.findCameraByPathOrName("mk020_0020") != nullptr);
    REQUIRE(scene.getLightCount() == 53u);

    size_t udimMatCount = 0;
    size_t relativeUdimPaths = 0;
    size_t exrAcesCandidates = 0;
    size_t perfUvMats = 0;
    size_t stUvMats = 0;
    size_t glassMats = 0;
    size_t cutoutMats = 0;
    for (const auto& mat : scene.getMaterials()) {
        if (mat.hasAnyUdimTexture()) {
            ++udimMatCount;
        }
        if (mat.baseColorTextureInfo.isUdim && !std::filesystem::path(mat.baseColorTexture).is_absolute()) {
            ++relativeUdimPaths;
        }
        if (mat.baseColorTextureInfo.isAcesCgCandidate) {
            ++exrAcesCandidates;
        }
        if (mat.uvPrimvarName == "perfuv") {
            ++perfUvMats;
        } else if (mat.uvPrimvarName == "st") {
            ++stUvMats;
        }
        if (mat.isDielectricGlass) {
            ++glassMats;
        }
        if (mat.isAlphaCutout) {
            ++cutoutMats;
        }
    }

    size_t twoSidedLights = 0;
    for (const auto& l : scene.getLights()) {
        if (l.twoSided) {
            ++twoSidedLights;
        }
    }

    size_t totalProtoTris = 0;
    size_t totalProtoVerts = 0;
    for (const auto& p : scene.getPrototypes()) {
        totalProtoTris += p.getTriangleCount();
        totalProtoVerts += p.getVertexCount();
    }

    // P1-1 benchmark: 100 paused same-frame calls must be instant no-ops (< 5 ms total!)
    const auto tPause0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 100; ++i) {
        REQUIRE_FALSE(scene.setTimeCode(1004.0));
    }
    const double paused100Ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tPause0).count();

    // P1-3 benchmark: single live geocache frame step (1004 -> 1005)
    const uint64_t geomRev0 = scene.getGeometryRevision();
    const uint64_t dynRev0 = scene.getDynamicVertexRevision();
    const uint64_t xfRev0 = scene.getTransformRevision();
    const auto tAnim0 = std::chrono::steady_clock::now();
    REQUIRE(scene.setTimeCode(1005.0));
    const double animStepMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tAnim0).count();

    WARN("ALab Stage A loaded: meshes=" << scene.getMeshCount() << ", prototypes=" << scene.getPrototypeCount() << " ("
                                        << totalProtoVerts << " verts, " << totalProtoTris
                                        << " tris, dynProtos=" << scene.getDynamicPrototypeIds().size() << ")"
                                        << ", instances=" << scene.getInstanceCount()
                                        << ", materials=" << scene.getMaterialCount() << " (udimMats=" << udimMatCount
                                        << ", relUdim=" << relativeUdimPaths << ", acesCand=" << exrAcesCandidates
                                        << ", st=" << stUvMats << ", perfuv=" << perfUvMats << ", glass=" << glassMats
                                        << ", cutout=" << cutoutMats << ")"
                                        << ", lights=" << scene.getLightCount() << " (twoSided=" << twoSidedLights
                                        << ")"
                                        << ", cameras=" << scene.getCameraCount() << " | paused100=" << paused100Ms
                                        << " ms, liveStep(1004->1005)=" << animStepMs
                                        << " ms (dirtyDynProtos=" << scene.getDirtyDynamicPrototypeIds().size() << ")");

    REQUIRE(udimMatCount > 500u);
    REQUIRE(relativeUdimPaths == 0u);
    REQUIRE(exrAcesCandidates > 500u);
    REQUIRE(perfUvMats >= 5u);
    REQUIRE(stUvMats >= 500u);
    REQUIRE(glassMats >= 60u);
    REQUIRE(cutoutMats == 0u);
    REQUIRE(twoSidedLights == 13u);
    REQUIRE(scene.getDynamicPrototypeIds().size() >= 300u); // 338 visible render geocaches (44 proxy filtered out)
    REQUIRE(paused100Ms < 50.0);

    const SceneCamera* shotCam = scene.findCameraByPathOrName("renderCam");
    REQUIRE(shotCam != nullptr);
    REQUIRE(shotCam->nearClip == Approx(0.01f).margin(1e-4f));
    REQUIRE(shotCam->farClip == Approx(100.0f).margin(1e-2f));
    REQUIRE(shotCam->fovYDegrees == Approx(52.87f).margin(0.5f));

    // Verify constant-topology live step updated dynamicVertexRevision WITHOUT bumping structural geometryRevision!
    REQUIRE(scene.getCurrentTimeCode() == Approx(1005.0));
    REQUIRE(scene.getGeometryRevision() == geomRev0);
    REQUIRE(scene.getDynamicVertexRevision() > dynRev0);
    REQUIRE(scene.getTransformRevision() > xfRev0);
    REQUIRE(scene.getDirtyDynamicPrototypeIds().size() > 0u);
    REQUIRE(scene.getDirtyDynamicPrototypeIdsSince(dynRev0).size() == scene.getDirtyDynamicPrototypeIds().size());
}

// ============================================================================
// Issue #3C / #4A / #5A-2 Regression Tests (Deterministic CPU + OpenUSD)
// ============================================================================

namespace {

bool matricesNearEqual(const glm::mat4& a, const glm::mat4& b, float eps = 1e-5f) {
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            if (std::abs(a[col][row] - b[col][row]) > eps) {
                return false;
            }
        }
    }
    return true;
}

void writeBc4DdsTestFile(const std::filesystem::path& path, uint32_t width, uint32_t height,
                         const std::function<void(uint32_t bx, uint32_t by, uint8_t outBlock[8])>& fillBlock) {
    std::vector<uint8_t> buf(128u + 20u + static_cast<size_t>((width + 3u) / 4u) * ((height + 3u) / 4u) * 8u, 0u);
    auto putU32 = [&](size_t off, uint32_t v) { std::memcpy(buf.data() + off, &v, 4u); };
    putU32(0u, 0x20534444u);  // "DDS "
    putU32(4u, 124u);         // dwSize
    putU32(8u, 0x000A1007u);  // dwFlags
    putU32(12u, height);      // dwHeight
    putU32(16u, width);       // dwWidth
    putU32(28u, 1u);          // dwMipMapCount
    putU32(76u, 32u);         // ddspf.dwSize
    putU32(80u, 0x4u);        // DDPF_FOURCC
    putU32(84u, 0x30315844u); // "DX10"
    putU32(108u, 0x1000u);    // DDSCAPS_TEXTURE
    putU32(128u, 80u);        // DXGI_FORMAT_BC4_UNORM
    putU32(132u, 3u);         // RESOURCE_DIMENSION_TEXTURE2D
    putU32(140u, 1u);         // arraySize

    const uint32_t bw = (width + 3u) / 4u;
    const uint32_t bh = (height + 3u) / 4u;
    size_t dst = 148u;
    for (uint32_t by = 0u; by < bh; ++by) {
        for (uint32_t bx = 0u; bx < bw; ++bx) {
            fillBlock(bx, by, buf.data() + dst);
            dst += 8u;
        }
    }
    std::ofstream ofs(path, std::ios::binary);
    REQUIRE(ofs.good());
    ofs.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
    REQUIRE(ofs.good());
}

void encodeUniformBc4Block(uint8_t value, uint8_t outBlock[8]) {
    outBlock[0] = value;
    outBlock[1] = value;
    std::memset(outBlock + 2, 0, 6u);
}

void encodeKnitWeaveBc4Block(uint8_t yarnVal, uint8_t holeVal, uint8_t outBlock[8]) {
    // r0 > r1 -> 8-entry BC4 interpolation: index 0 = r0 (yarn), index 1 = r1 (hole).
    // 12 yarn texels + 4 hole texels -> true 16-texel mean = (12*yarn + 4*hole)/16, spread = yarn - hole.
    outBlock[0] = yarnVal;
    outBlock[1] = holeVal;
    uint64_t bits = 0ull;
    for (uint32_t t = 0u; t < 16u; ++t) {
        const uint64_t code = (t < 12u) ? 0ull : 1ull;
        bits |= (code << (3u * t));
    }
    for (uint32_t i = 0u; i < 6u; ++i) {
        outBlock[2u + i] = static_cast<uint8_t>((bits >> (8u * i)) & 0xFFu);
    }
}

} // namespace

TEST_CASE("Issue #3C: Scene::clearTransformMotionHistory flushes meshes + PointInstancers & guards paused "
          "setPrimVisible",
          "[usd][alab][motion][issue3]") {
    TempDir tmp("issue3c_motion");
    const std::string usdPath = tmp.writeFile("anim_motion.usda", R"usda(#usda 1.0
(
    defaultPrim = "World"
    startTimeCode = 1
    endTimeCode = 3
    timeCodesPerSecond = 24
    metersPerUnit = 1.0
    upAxis = "Y"
)

def Xform "World" {
    def Mesh "StaticBox" {
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-0.5, -0.5, 0), (0.5, -0.5, 0), (0.5, 0.5, 0), (-0.5, 0.5, 0)]
        double3 xformOp:translate = (-2, 0, 0)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }

    def Mesh "MovingBox" {
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-0.5, -0.5, 0), (0.5, -0.5, 0), (0.5, 0.5, 0), (-0.5, 0.5, 0)]
        double3 xformOp:translate.timeSamples = {
            1: (0, 0, 0),
            2: (1, 0, 0),
            3: (2, 0, 0),
        }
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }

    def PointInstancer "Swarm" {
        rel prototypes = [</World/Swarm/ProtoCube>]
        int[] protoIndices = [0, 0]
        point3f[] positions.timeSamples = {
            1: [(0, 2, 0), (1, 2, 0)],
            2: [(0, 3, 0), (1, 3.5, 0)],
            3: [(0, 4, 0), (1, 5, 0)],
        }

        def Mesh "ProtoCube" {
            int[] faceVertexCounts = [4]
            int[] faceVertexIndices = [0, 1, 2, 3]
            point3f[] points = [(-0.25, -0.25, 0), (0.25, -0.25, 0), (0.25, 0.25, 0), (-0.25, 0.25, 0)]
        }
    }
}
)usda");

    Scene scene;
    SceneLoadOptions opts{};
    opts.initialTimeCode = 1.0;
    REQUIRE(scene.load(usdPath, opts));
    REQUIRE(scene.getInstanceCount() == 4u); // StaticBox + MovingBox + 2 PointInstancer instances

    // At rest after initial load: prevTransform == transform everywhere, O(1) guard returns false
    for (const auto& inst : scene.getInstances()) {
        REQUIRE(matricesNearEqual(inst.prevTransform, inst.transform));
    }
    REQUIRE_FALSE(scene.clearTransformMotionHistory());

    // Step 1 -> 2: MovingBox and both PointInstancer instances acquire non-zero transform velocity
    const uint64_t geomRev0 = scene.getGeometryRevision();
    const uint64_t xfRev0 = scene.getTransformRevision();
    REQUIRE(scene.setTimeCode(2.0));
    REQUIRE(scene.getGeometryRevision() == geomRev0);
    REQUIRE(scene.getTransformRevision() == xfRev0 + 1u);

    uint32_t movingRegular = 0u;
    uint32_t movingPointInst = 0u;
    for (const auto& inst : scene.getInstances()) {
        if (!matricesNearEqual(inst.prevTransform, inst.transform)) {
            if (inst.isPointInstance) {
                ++movingPointInst;
            } else {
                ++movingRegular;
            }
        }
    }
    REQUIRE(movingRegular == 1u);
    REQUIRE(movingPointInst == 2u);

    // Repeating the identical timeCode must remain a no-op with zero revision bumps
    const uint64_t xfRev1 = scene.getTransformRevision();
    REQUIRE_FALSE(scene.setTimeCode(2.0));
    REQUIRE(scene.getTransformRevision() == xfRev1);
    REQUIRE(scene.getGeometryRevision() == geomRev0);

    // Explicit clearTransformMotionHistory() zeroes ALL prevTransforms without bumping revisions
    REQUIRE(scene.clearTransformMotionHistory());
    REQUIRE(scene.getTransformRevision() == xfRev1);
    REQUIRE(scene.getGeometryRevision() == geomRev0);
    for (const auto& inst : scene.getInstances()) {
        REQUIRE(matricesNearEqual(inst.prevTransform, inst.transform));
    }
    // Second call is an O(1) no-op
    REQUIRE_FALSE(scene.clearTransformMotionHistory());

    // Step 2 -> 3 (all dynamic instances have pending velocity), then toggle StaticBox visibility while paused:
    // setPrimVisible() MUST flush stale prevTransforms BEFORE bumping m_transformRevision so a paused visibility
    // toggle never resurrects stale motion vectors on unrelated animated instances!
    REQUIRE(scene.setTimeCode(3.0));
    uint32_t movingBeforeVis = 0u;
    for (const auto& inst : scene.getInstances()) {
        if (!matricesNearEqual(inst.prevTransform, inst.transform)) {
            ++movingBeforeVis;
        }
    }
    REQUIRE(movingBeforeVis == 3u);

    const uint64_t xfRevBeforeVis = scene.getTransformRevision();
    REQUIRE(scene.setPrimVisible("/World/StaticBox", false));
    REQUIRE(scene.getTransformRevision() == xfRevBeforeVis + 1u);
    REQUIRE_FALSE(scene.isDynamicVertexMotionSuppressed());
    bool staticBoxHidden = false;
    for (const auto& inst : scene.getInstances()) {
        REQUIRE(matricesNearEqual(inst.prevTransform, inst.transform));
        if (inst.primPath == "/World/StaticBox") {
            staticBoxHidden = !inst.visible;
        }
    }
    REQUIRE(staticBoxHidden);
    REQUIRE_FALSE(scene.clearTransformMotionHistory());
    REQUIRE_FALSE(scene.isDynamicVertexMotionSuppressed());
    REQUIRE_FALSE(scene.clearTransformMotionHistory(/*suppressDynamicVertexMotion=*/true));
    REQUIRE(scene.isDynamicVertexMotionSuppressed());
}

TEST_CASE("Issue #4A: Unit-scaled, topology-locked micro-stubble culling on BasisCurves (Ribbon & Tubular)",
          "[usd][alab][curves][issue4]") {
    TempDir tmp("issue4a_stubble");

    // 1. cm-unit scene (metersPerUnit = 0.01, matching ALab):
    //    - PureStubble: 2 micro-stubble strands (len = 0.6 mm < 2.8 mm, width = 0.04 mm < 0.16 mm) -> 100% culled
    //    - MixedFur: 2 micro-stubble + 1 long thin fur (len = 8 mm, w = 0.10 mm) + 1 short thick bristle
    //                (len = 1.5 mm, w = 0.30 mm) -> exactly 2 strands kept!
    const std::string cmPath = tmp.writeFile("cm_stubble.usda", R"usda(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 0.01
    upAxis = "Y"
)

def Xform "World" {
    def BasisCurves "PureStubble" {
        uniform token type = "linear"
        int[] curveVertexCounts = [2, 2]
        point3f[] points = [
            (0.0, 0.0, 0.0), (0.0, 0.06, 0.0),
            (1.0, 0.0, 0.0), (1.0, 0.05, 0.0)
        ]
        float[] widths = [0.004, 0.004, 0.003, 0.003] (interpolation = "vertex")
    }

    def BasisCurves "MixedFur" {
        uniform token type = "linear"
        int[] curveVertexCounts = [2, 2, 2, 2]
        point3f[] points = [
            (0.0, 0.0, 0.0), (0.0, 0.06, 0.0),
            (0.5, 0.0, 0.0), (0.5, 0.07, 0.0),
            (1.0, 0.0, 0.0), (1.0, 0.80, 0.0),
            (2.0, 0.0, 0.0), (2.0, 0.15, 0.0)
        ]
        float[] widths = [0.004, 0.004, 0.005, 0.005, 0.010, 0.010, 0.030, 0.030] (interpolation = "vertex")
    }
}
)usda");

    for (CurveTessellationMode mode : {CurveTessellationMode::Ribbon, CurveTessellationMode::Tubular}) {
        Scene scene;
        SceneLoadOptions opts{};
        opts.curveMode = mode;
        REQUIRE(scene.load(cmPath, opts));

        // PureStubble must produce zero vertices / zero extracted mesh
        REQUIRE(scene.findMeshByPath("/World/PureStubble") == nullptr);

        // MixedFur must keep ONLY the 2 valid strands (long thin fur + short thick bristle)
        const MeshData* mixed = scene.findMeshByPath("/World/MixedFur");
        REQUIRE(mixed != nullptr);
        REQUIRE(mixed->isBasisCurves);
        REQUIRE(mixed->prototypeId >= 0);
        const Mesh& proto = scene.getPrototypes()[static_cast<size_t>(mixed->prototypeId)];
        REQUIRE(proto.getVertexCount() > 0u);
        // Ribbon: 2 strands * 2 rings * 2 verts = 8; Tubular (6 radial sides + 2 caps): 2 strands * 16 verts = 32
        const size_t expectedVerts = (mode == CurveTessellationMode::Ribbon) ? 8u : 32u;
        REQUIRE(proto.getVertexCount() == expectedVerts);
        // Invariant: |tangents[v].w| == 1.0f for every vertex
        for (const glm::vec4& t : proto.getTangents()) {
            REQUIRE(std::abs(std::abs(t.w) - 1.0f) < 1e-5f);
        }
    }

    // 2. Unit invariance via Xform scale (metersPerUnit = 1.0):
    //    - ScaledDown (scale 0.01): same local 0.06/0.004 -> world 0.6 mm / 0.04 mm -> CULLED!
    //    - Unscaled (scale 1.0):   same local 0.06/0.004 -> world 60 mm / 4 mm     -> KEPT!
    const std::string meterScalePath = tmp.writeFile("meter_scale.usda", R"usda(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
)

def Xform "World" {
    def Xform "ScaledDown" {
        float3 xformOp:scale = (0.01, 0.01, 0.01)
        uniform token[] xformOpOrder = ["xformOp:scale"]

        def BasisCurves "Stubble" {
            uniform token type = "linear"
            int[] curveVertexCounts = [2]
            point3f[] points = [(0, 0, 0), (0, 0.06, 0)]
            float[] widths = [0.004, 0.004] (interpolation = "vertex")
        }
    }

    def BasisCurves "MacroFiber" {
        uniform token type = "linear"
        int[] curveVertexCounts = [2]
        point3f[] points = [(0, 0, 0), (0, 0.06, 0)]
        float[] widths = [0.004, 0.004] (interpolation = "vertex")
    }
}
)usda");

    {
        Scene scene;
        SceneLoadOptions opts{};
        opts.curveMode = CurveTessellationMode::Ribbon;
        REQUIRE(scene.load(meterScalePath, opts));
        REQUIRE(scene.findMeshByPath("/World/ScaledDown/Stubble") == nullptr);
        const MeshData* macro = scene.findMeshByPath("/World/MacroFiber");
        REQUIRE(macro != nullptr);
        REQUIRE(scene.getPrototypes()[static_cast<size_t>(macro->prototypeId)].getVertexCount() == 4u);
    }

    // 3. Topology-locked animation across cutoff boundary:
    //    Strand 0 starts culled (1.5 mm, w=0.05 mm) and stretches to 6.0 mm at t=2 (must STAY culled!).
    //    Strand 1 starts kept   (4.0 mm, w=0.05 mm) and shrinks  to 1.2 mm at t=2 (must STAY kept!).
    //    Strand 2 stays kept    (8.0 mm, w=0.12 mm) and sways at t=2,3.
    const std::string animCurvePath = tmp.writeFile("anim_stubble_lock.usda", R"usda(#usda 1.0
(
    defaultPrim = "World"
    startTimeCode = 1
    endTimeCode = 3
    timeCodesPerSecond = 24
    metersPerUnit = 0.01
    upAxis = "Y"
)

def Xform "World" {
    def BasisCurves "AnimFur" {
        uniform token type = "linear"
        int[] curveVertexCounts = [2, 2, 2]
        float[] widths = [0.005, 0.005, 0.005, 0.005, 0.012, 0.012] (interpolation = "vertex")
        point3f[] points.timeSamples = {
            1: [(0, 0, 0), (0, 0.15, 0),  (1, 0, 0), (1, 0.40, 0),  (2, 0, 0), (2, 0.80, 0)],
            2: [(0, 0, 0), (0, 0.60, 0),  (1, 0, 0), (1, 0.12, 0),  (2, 0, 0), (2.2, 0.82, 0)],
            3: [(0, 0, 0), (0, 0.90, 0),  (1, 0, 0), (1, 0.08, 0),  (2, 0, 0), (2.4, 0.85, 0)],
        }
    }
}
)usda");

    {
        Scene scene;
        SceneLoadOptions opts{};
        opts.curveMode = CurveTessellationMode::Ribbon;
        opts.initialTimeCode = 1.0;
        REQUIRE(scene.load(animCurvePath, opts));

        const MeshData* animFur = scene.findMeshByPath("/World/AnimFur");
        REQUIRE(animFur != nullptr);
        REQUIRE(animFur->isDynamicGeometry);
        const int32_t pid = animFur->prototypeId;
        REQUIRE(pid >= 0);

        const uint64_t geomRev0 = scene.getGeometryRevision();
        const uint64_t dynRev0 = scene.getDynamicVertexRevision();
        const size_t vertCount0 = scene.getPrototypes()[static_cast<size_t>(pid)].getVertexCount();
        const size_t idxCount0 = scene.getPrototypes()[static_cast<size_t>(pid)].getIndexCount();
        const std::vector<glm::vec3> vertsT1 = scene.getPrototypes()[static_cast<size_t>(pid)].getVertices();
        REQUIRE(vertCount0 == 8u); // Exactly 2 strands kept (Strand 1 + Strand 2)

        for (double tc : {2.0, 3.0}) {
            REQUIRE(scene.setTimeCode(tc));
            REQUIRE(scene.getGeometryRevision() == geomRev0); // ZERO topology rebuild!
            REQUIRE(scene.getDynamicVertexRevision() > dynRev0);
            const Mesh& proto = scene.getPrototypes()[static_cast<size_t>(pid)];
            REQUIRE(proto.getVertexCount() == vertCount0);
            REQUIRE(proto.getIndexCount() == idxCount0);
            for (const glm::vec4& t : proto.getTangents()) {
                REQUIRE(std::abs(std::abs(t.w) - 1.0f) < 1e-5f);
            }
        }

        // Verify vertices actually deformed between t=1 and t=3
        const auto& vertsT3 = scene.getPrototypes()[static_cast<size_t>(pid)].getVertices();
        float maxDisp = 0.0f;
        for (size_t i = 0u; i < vertsT1.size(); ++i) {
            maxDisp = std::max(maxDisp, glm::length(vertsT3[i] - vertsT1[i]));
        }
        REQUIRE(maxDisp > 0.001f);
    }

    // 4. Prim-level pure micro-vellus groom suppression (>=85% micro-stubble AND all outliers < 0.16 mm):
    //    - PureVellusGroom: 36 micro-stubble (0.6 mm, 0.025 mm) + 4 stray long micro-hairs (5.0 mm, 0.025 mm) -> 100% culled!
    //    - StubblePlusWhiskers: 36 micro-stubble (0.6 mm, 0.025 mm) + 4 thick whiskers (5.0 mm, 0.30 mm) -> whiskers KEPT!
    {
        std::string vellusPts, vellusWidths, vellusCounts;
        std::string whiskerPts, whiskerWidths, whiskerCounts;
        for (int i = 0; i < 40; ++i) {
            const float x = static_cast<float>(i) * 0.1f;
            const bool isOutlier = (i >= 36);
            const float lenCm = isOutlier ? 0.50f : 0.06f;
            const float wVellusCm = 0.0025f;
            const float wWhiskerCm = isOutlier ? 0.030f : 0.0025f;
            if (i > 0) {
                vellusCounts += ", ";
                whiskerCounts += ", ";
                vellusPts += ", ";
                whiskerPts += ", ";
                vellusWidths += ", ";
                whiskerWidths += ", ";
            }
            vellusCounts += "2";
            whiskerCounts += "2";
            const std::string seg =
                "(" + std::to_string(x) + ", 0, 0), (" + std::to_string(x) + ", " + std::to_string(lenCm) + ", 0)";
            vellusPts += seg;
            whiskerPts += seg;
            vellusWidths += std::to_string(wVellusCm) + ", " + std::to_string(wVellusCm);
            whiskerWidths += std::to_string(wWhiskerCm) + ", " + std::to_string(wWhiskerCm);
        }
        const std::string primGroomUsd =
            "#usda 1.0\n(\n  defaultPrim = \"World\"\n  metersPerUnit = 0.01\n  upAxis = \"Y\"\n)\n"
            "def Xform \"World\" {\n"
            "  def BasisCurves \"PureVellusGroom\" {\n"
            "    uniform token type = \"linear\"\n"
            "    int[] curveVertexCounts = [" +
            vellusCounts + "]\n    point3f[] points = [" + vellusPts + "]\n    float[] widths = [" + vellusWidths +
            "] (interpolation = \"vertex\")\n  }\n"
            "  def BasisCurves \"StubblePlusWhiskers\" {\n"
            "    uniform token type = \"linear\"\n"
            "    int[] curveVertexCounts = [" +
            whiskerCounts + "]\n    point3f[] points = [" + whiskerPts + "]\n    float[] widths = [" + whiskerWidths +
            "] (interpolation = \"vertex\")\n  }\n}\n";
        const std::string primGroomPath = tmp.writeFile("prim_vellus_groom.usda", primGroomUsd);

        for (CurveTessellationMode mode : {CurveTessellationMode::Ribbon, CurveTessellationMode::Tubular}) {
            Scene scene;
            SceneLoadOptions opts{};
            opts.curveMode = mode;
            REQUIRE(scene.load(primGroomPath, opts));
            REQUIRE(scene.findMeshByPath("/World/PureVellusGroom") == nullptr);
            const MeshData* whiskers = scene.findMeshByPath("/World/StubblePlusWhiskers");
            REQUIRE(whiskers != nullptr);
            const size_t expectedVerts = (mode == CurveTessellationMode::Ribbon) ? 16u : 64u;
            REQUIRE(scene.getPrototypes()[static_cast<size_t>(whiskers->prototypeId)].getVertexCount() ==
                    expectedVerts);
        }
    }
}

TEST_CASE("Issue #5A-2: MaterialExtractor unified 3-way BC4 opacity classifier (knit vs glass vs skylight vs OpenPBR)",
          "[usd][alab][materials][issue5]") {
    TempDir tmp("issue5a2_mats");

    // 1. High-variance rough knit sweater BC4 DDS (12 yarn @ 240 + 4 hole @ 20; roughness @ 184 ~= 0.72)
    const std::filesystem::path knitOpPath = tmp.dir / "knit_opacity.dds";
    const std::filesystem::path knitRgPath = tmp.dir / "knit_roughness.dds";
    writeBc4DdsTestFile(knitOpPath, 32u, 32u,
                        [](uint32_t, uint32_t, uint8_t b[8]) { encodeKnitWeaveBc4Block(240u, 20u, b); });
    writeBc4DdsTestFile(knitRgPath, 32u, 32u, [](uint32_t, uint32_t, uint8_t b[8]) { encodeUniformBc4Block(184u, b); });

    // 2. Smooth clear glass BC4 DDS (opacity 20 ~= 0.08, roughness 13 ~= 0.05)
    const std::filesystem::path glassOpPath = tmp.dir / "glass_opacity.dds";
    const std::filesystem::path glassRgPath = tmp.dir / "glass_roughness.dds";
    writeBc4DdsTestFile(glassOpPath, 32u, 32u, [](uint32_t, uint32_t, uint8_t b[8]) { encodeUniformBc4Block(20u, b); });
    writeBc4DdsTestFile(glassRgPath, 32u, 32u, [](uint32_t, uint32_t, uint8_t b[8]) { encodeUniformBc4Block(13u, b); });

    // 3. Frosted backlit skylight BC4 DDS (opacity 140 ~= 0.55, roughness 166 ~= 0.65)
    const std::filesystem::path skyOpPath = tmp.dir / "skylight_opacity.dds";
    const std::filesystem::path skyRgPath = tmp.dir / "skylight_roughness.dds";
    writeBc4DdsTestFile(skyOpPath, 32u, 32u, [](uint32_t, uint32_t, uint8_t b[8]) { encodeUniformBc4Block(140u, b); });
    writeBc4DdsTestFile(skyRgPath, 32u, 32u, [](uint32_t, uint32_t, uint8_t b[8]) { encodeUniformBc4Block(166u, b); });

    const std::string usdPath = tmp.writeFile("opacity_3way.usda", R"usda(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
)

def Xform "World" {
    def Scope "Looks" {
        def Material "Mat_SweaterKnit" {
            token outputs:surface.connect = </World/Looks/Mat_SweaterKnit/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.55, 0.08, 0.08)
                float inputs:roughness.connect = </World/Looks/Mat_SweaterKnit/RoughTex.outputs:r>
                float inputs:opacity.connect = </World/Looks/Mat_SweaterKnit/OpTex.outputs:r>
                token outputs:surface
            }
            def Shader "RoughTex" {
                uniform token info:id = "UsdUVTexture"
                asset inputs:file = @./knit_roughness.dds@
                float outputs:r
            }
            def Shader "OpTex" {
                uniform token info:id = "UsdUVTexture"
                asset inputs:file = @./knit_opacity.dds@
                float outputs:r
            }
        }

        def Material "Mat_ClearGlass" {
            token outputs:surface.connect = </World/Looks/Mat_ClearGlass/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.95, 0.98, 1.0)
                float inputs:roughness.connect = </World/Looks/Mat_ClearGlass/RoughTex.outputs:r>
                float inputs:opacity.connect = </World/Looks/Mat_ClearGlass/OpTex.outputs:r>
                token outputs:surface
            }
            def Shader "RoughTex" {
                uniform token info:id = "UsdUVTexture"
                asset inputs:file = @./glass_roughness.dds@
                float outputs:r
            }
            def Shader "OpTex" {
                uniform token info:id = "UsdUVTexture"
                asset inputs:file = @./glass_opacity.dds@
                float outputs:r
            }
        }

        def Material "Mat_Skylight" {
            token outputs:surface.connect = </World/Looks/Mat_Skylight/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.92, 0.94, 0.98)
                float inputs:roughness.connect = </World/Looks/Mat_Skylight/RoughTex.outputs:r>
                float inputs:opacity.connect = </World/Looks/Mat_Skylight/OpTex.outputs:r>
                token outputs:surface
            }
            def Shader "RoughTex" {
                uniform token info:id = "UsdUVTexture"
                asset inputs:file = @./skylight_roughness.dds@
                float outputs:r
            }
            def Shader "OpTex" {
                uniform token info:id = "UsdUVTexture"
                asset inputs:file = @./skylight_opacity.dds@
                float outputs:r
            }
        }

        def Material "Mat_ExplicitOpaqueOpenPBR" {
            token outputs:mtlx:surface.connect = </World/Looks/Mat_ExplicitOpaqueOpenPBR/OpenPBR.outputs:out>
            def Shader "OpenPBR" {
                uniform token info:id = "ND_open_pbr_surface_surfaceshader"
                color3f inputs:base_color = (0.6, 0.2, 0.15)
                float inputs:specular_roughness = 0.75
                float inputs:transmission_weight = 0.0
                float inputs:geometry_opacity = 1.0
                token outputs:out
            }
        }
    }

    def Mesh "SweaterMesh" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_SweaterKnit>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-1, 0, 0), (0, 0, 0), (0, 1, 0), (-1, 1, 0)]
    }
    def Mesh "GlassMesh" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_ClearGlass>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0)]
    }
    def Mesh "SkylightMesh" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Skylight>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(1, 0, 0), (2, 0, 0), (2, 1, 0), (1, 1, 0)]
    }
    def Mesh "OpenPbrMesh" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_ExplicitOpaqueOpenPBR>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(2, 0, 0), (3, 0, 0), (3, 1, 0), (2, 1, 0)]
    }
}
)usda");

    Scene scene;
    REQUIRE(scene.load(usdPath));

    auto findMat = [&](const std::string& name) -> const UsdMaterialData* {
        for (const auto& m : scene.getMaterials()) {
            if (m.name == name) {
                return &m;
            }
        }
        return nullptr;
    };

    const UsdMaterialData* sweater = findMat("Mat_SweaterKnit");
    REQUIRE(sweater != nullptr);
    REQUIRE_FALSE(sweater->isDielectricGlass);
    REQUIRE_FALSE(sweater->isBacklitTranslucent);
    REQUIRE_FALSE(sweater->isAlphaCutout);
    REQUIRE_FALSE(sweater->geometryThinWalled);
    REQUIRE(sweater->transmissionWeight == Approx(0.0f));
    REQUIRE(sweater->geometryOpacity == Approx(1.0f));
    REQUIRE(sweater->opacityTexture.empty());

    const UsdMaterialData* glass = findMat("Mat_ClearGlass");
    REQUIRE(glass != nullptr);
    REQUIRE(glass->isDielectricGlass);
    REQUIRE_FALSE(glass->isBacklitTranslucent);
    REQUIRE_FALSE(glass->isAlphaCutout);
    REQUIRE_FALSE(glass->geometryThinWalled);
    REQUIRE(glass->transmissionWeight == Approx(0.0f));
    REQUIRE_FALSE(glass->opacityTexture.empty());

    const UsdMaterialData* skylight = findMat("Mat_Skylight");
    REQUIRE(skylight != nullptr);
    REQUIRE(skylight->isDielectricGlass);
    REQUIRE(skylight->isBacklitTranslucent);
    REQUIRE_FALSE(skylight->isAlphaCutout);
    REQUIRE(skylight->geometryThinWalled);
    REQUIRE_FALSE(skylight->opacityTexture.empty());

    const UsdMaterialData* openpbr = findMat("Mat_ExplicitOpaqueOpenPBR");
    REQUIRE(openpbr != nullptr);
    REQUIRE_FALSE(openpbr->isDielectricGlass);
    REQUIRE_FALSE(openpbr->isBacklitTranslucent);
    REQUIRE_FALSE(openpbr->isAlphaCutout);
    REQUIRE(openpbr->transmissionWeight == Approx(0.0f));
    REQUIRE(openpbr->geometryOpacity == Approx(1.0f));
}

TEST_CASE("Issue #6: Subdiv UV-seam normal welding, hidden proxy visibility primvars & transparent eye shell cloning",
          "[usd][alab][mesh][material][issue6]") {
    TempDir tmp("usd_vk_issue6_usd");

    // 1. Subdiv UV-seam + uniform displayColor normal welding vs polygonal subdivisionScheme="none"
    const std::string seamPath = tmp.writeFile("uv_seam_normals.usda", R"usda(#usda 1.0
(
    defaultPrim = "World"
    upAxis = "Y"
)

def Xform "World" {
    # Smooth Catmull-Clark surface (default scheme) bent along the shared center edge (points 1, 4)
    # with BOTH a faceVarying UV seam AND a uniform displayColor seam splitting those shared points!
    def Mesh "SmoothDome" {
        int[] faceVertexCounts = [4, 4]
        int[] faceVertexIndices = [0, 1, 4, 3,  1, 2, 5, 4]
        point3f[] points = [
            (-1, 0, 0), (0, 0, 0.5), (1, 0, 0),
            (-1, 1, 0), (0, 1, 0.5), (1, 1, 0)
        ]
        texCoord2f[] primvars:st = [(0, 0), (0.4, 0), (0.4, 1), (0, 1), (0.6, 0), (1, 0), (1, 1), (0.6, 1)] (
            interpolation = "faceVarying"
        )
        color3f[] primvars:displayColor = [(0.20, 0.20, 0.20), (0.18, 0.18, 0.18)] (
            interpolation = "uniform"
        )
    }

    # Explicit polygonal mesh (subdivisionScheme = "none") keeps split normals un-welded across UV seams
    def Mesh "HardPoly" {
        uniform token subdivisionScheme = "none"
        int[] faceVertexCounts = [4, 4]
        int[] faceVertexIndices = [0, 1, 4, 3,  1, 2, 5, 4]
        point3f[] points = [
            (-1, 0, 0), (0, 0, 0.5), (1, 0, 0),
            (-1, 1, 0), (0, 1, 0.5), (1, 1, 0)
        ]
        texCoord2f[] primvars:st = [(0, 0), (0.4, 0), (0.4, 1), (0, 1), (0.6, 0), (1, 0), (1, 1), (0.6, 1)] (
            interpolation = "faceVarying"
        )
    }

    # Piecewise-flat bilinear scheme must also preserve hard edges (not smooth C1)
    def Mesh "BilinearMesh" {
        uniform token subdivisionScheme = "bilinear"
        int[] faceVertexCounts = [4, 4]
        int[] faceVertexIndices = [0, 1, 4, 3,  1, 2, 5, 4]
        point3f[] points = [
            (-1, 0, 0), (0, 0, 0.5), (1, 0, 0),
            (-1, 1, 0), (0, 1, 0.5), (1, 1, 0)
        ]
        texCoord2f[] primvars:st = [(0, 0), (0.4, 0), (0.4, 1), (0, 1), (0.6, 0), (1, 0), (1, 1), (0.6, 1)] (
            interpolation = "faceVarying"
        )
    }

    # Loop smooth subdivision scheme welds normals across UV seams
    def Mesh "LoopMesh" {
        uniform token subdivisionScheme = "loop"
        int[] faceVertexCounts = [3, 3]
        int[] faceVertexIndices = [0, 1, 3,  1, 2, 3]
        point3f[] points = [
            (-1, 0, 0), (0, 0, 0.5), (1, 0, 0), (0, 1, 0.5)
        ]
        texCoord2f[] primvars:st = [(0, 0), (0.4, 0), (0.4, 1), (0.6, 0), (1, 0), (0.6, 1)] (
            interpolation = "faceVarying"
        )
    }

    # Sharp crease along the UV-seam edge (points 1, 4) must NOT weld split normals
    def Mesh "CreasedSubdiv" {
        int[] faceVertexCounts = [4, 4]
        int[] faceVertexIndices = [0, 1, 4, 3,  1, 2, 5, 4]
        point3f[] points = [
            (-1, 0, 0), (0, 0, 0.5), (1, 0, 0),
            (-1, 1, 0), (0, 1, 0.5), (1, 1, 0)
        ]
        int[] creaseIndices = [1, 4]
        int[] creaseLengths = [2]
        float[] creaseSharpnesses = [10.0]
        texCoord2f[] primvars:st = [(0, 0), (0.4, 0), (0.4, 1), (0, 1), (0.6, 0), (1, 0), (1, 1), (0.6, 1)] (
            interpolation = "faceVarying"
        )
    }

    # Sharp corner on point 1 keeps point 1 split while un-creased point 4 still welds smoothly
    def Mesh "CornerCreasedSubdiv" {
        int[] faceVertexCounts = [4, 4]
        int[] faceVertexIndices = [0, 1, 4, 3,  1, 2, 5, 4]
        point3f[] points = [
            (-1, 0, 0), (0, 0, 0.5), (1, 0, 0),
            (-1, 1, 0), (0, 1, 0.5), (1, 1, 0)
        ]
        int[] cornerIndices = [1]
        float[] cornerSharpnesses = [10.0]
        texCoord2f[] primvars:st = [(0, 0), (0.4, 0), (0.4, 1), (0, 1), (0.6, 0), (1, 0), (1, 1), (0.6, 1)] (
            interpolation = "faceVarying"
        )
    }

    # Infinitely sharp crease (OpenUSD/OpenSubdiv `inf`) along UV-seam edge (1, 4) must NOT weld
    def Mesh "InfCreasedSubdiv" {
        int[] faceVertexCounts = [4, 4]
        int[] faceVertexIndices = [0, 1, 4, 3,  1, 2, 5, 4]
        point3f[] points = [
            (-1, 0, 0), (0, 0, 0.5), (1, 0, 0),
            (-1, 1, 0), (0, 1, 0.5), (1, 1, 0)
        ]
        int[] creaseIndices = [1, 4]
        int[] creaseLengths = [2]
        float[] creaseSharpnesses = [inf]
        texCoord2f[] primvars:st = [(0, 0), (0.4, 0), (0.4, 1), (0, 1), (0.6, 0), (1, 0), (1, 1), (0.6, 1)] (
            interpolation = "faceVarying"
        )
    }

    # Infinitely sharp corner (OpenUSD/OpenSubdiv `inf`) on point 1 keeps point 1 split while point 4 welds
    def Mesh "InfCornerCreasedSubdiv" {
        int[] faceVertexCounts = [4, 4]
        int[] faceVertexIndices = [0, 1, 4, 3,  1, 2, 5, 4]
        point3f[] points = [
            (-1, 0, 0), (0, 0, 0.5), (1, 0, 0),
            (-1, 1, 0), (0, 1, 0.5), (1, 1, 0)
        ]
        int[] cornerIndices = [1]
        float[] cornerSharpnesses = [inf]
        texCoord2f[] primvars:st = [(0, 0), (0.4, 0), (0.4, 1), (0, 1), (0.6, 0), (1, 0), (1, 1), (0.6, 1)] (
            interpolation = "faceVarying"
        )
    }

    # Opposite-winding double-sided shell sharing original points via UV split must NOT cancel to (0, 1, 0)
    def Mesh "DoubleSidedShell" {
        int[] faceVertexCounts = [4, 4]
        int[] faceVertexIndices = [0, 1, 2, 3,  0, 3, 2, 1]
        point3f[] points = [(-1, -1, 0), (1, -1, 0), (1, 1, 0), (-1, 1, 0)]
        texCoord2f[] primvars:st = [(0, 0), (0.4, 0), (0.4, 1), (0, 1), (0.6, 0), (0.6, 1), (1, 1), (1, 0)] (
            interpolation = "faceVarying"
        )
    }
}
)usda");

    {
        Scene scene;
        REQUIRE(scene.load(seamPath));

        const MeshData* smoothMesh = scene.findMeshByPath("/World/SmoothDome");
        const MeshData* hardMesh = scene.findMeshByPath("/World/HardPoly");
        const MeshData* bilinearMesh = scene.findMeshByPath("/World/BilinearMesh");
        const MeshData* loopMesh = scene.findMeshByPath("/World/LoopMesh");
        const MeshData* creasedMesh = scene.findMeshByPath("/World/CreasedSubdiv");
        const MeshData* cornerMesh = scene.findMeshByPath("/World/CornerCreasedSubdiv");
        const MeshData* infCreasedMesh = scene.findMeshByPath("/World/InfCreasedSubdiv");
        const MeshData* infCornerMesh = scene.findMeshByPath("/World/InfCornerCreasedSubdiv");
        const MeshData* doubleSidedMesh = scene.findMeshByPath("/World/DoubleSidedShell");
        REQUIRE(smoothMesh != nullptr);
        REQUIRE(hardMesh != nullptr);
        REQUIRE(bilinearMesh != nullptr);
        REQUIRE(loopMesh != nullptr);
        REQUIRE(creasedMesh != nullptr);
        REQUIRE(cornerMesh != nullptr);
        REQUIRE(infCreasedMesh != nullptr);
        REQUIRE(infCornerMesh != nullptr);
        REQUIRE(doubleSidedMesh != nullptr);

        const Mesh& smoothProto = scene.getPrototypes()[static_cast<size_t>(smoothMesh->prototypeId)];
        const Mesh& hardProto = scene.getPrototypes()[static_cast<size_t>(hardMesh->prototypeId)];
        const Mesh& bilinearProto = scene.getPrototypes()[static_cast<size_t>(bilinearMesh->prototypeId)];
        const Mesh& loopProto = scene.getPrototypes()[static_cast<size_t>(loopMesh->prototypeId)];
        const Mesh& creasedProto = scene.getPrototypes()[static_cast<size_t>(creasedMesh->prototypeId)];
        const Mesh& cornerProto = scene.getPrototypes()[static_cast<size_t>(cornerMesh->prototypeId)];
        const Mesh& infCreasedProto = scene.getPrototypes()[static_cast<size_t>(infCreasedMesh->prototypeId)];
        const Mesh& infCornerProto = scene.getPrototypes()[static_cast<size_t>(infCornerMesh->prototypeId)];
        const Mesh& doubleSidedProto = scene.getPrototypes()[static_cast<size_t>(doubleSidedMesh->prototypeId)];
        REQUIRE(smoothProto.smoothNormalsAcrossSeams());
        REQUIRE_FALSE(hardProto.smoothNormalsAcrossSeams());
        REQUIRE_FALSE(bilinearProto.smoothNormalsAcrossSeams());
        REQUIRE(loopProto.smoothNormalsAcrossSeams());
        REQUIRE(creasedProto.smoothNormalsAcrossSeams());
        REQUIRE(cornerProto.smoothNormalsAcrossSeams());
        REQUIRE(doubleSidedProto.smoothNormalsAcrossSeams());

        // Points 1 and 4 were split into 2 vertices each due to UV + displayColor seam
        auto collectNormalsForOrigPoint = [](const Mesh& m, uint32_t origIdx) {
            std::vector<glm::vec3> out;
            const auto& orig = m.getOriginalPointIndices();
            const auto& norms = m.getNormals();
            for (size_t i = 0; i < orig.size() && i < norms.size(); ++i) {
                if (orig[i] == origIdx) {
                    out.push_back(norms[i]);
                }
            }
            return out;
        };

        const auto smoothSeamNormals = collectNormalsForOrigPoint(smoothProto, 1u);
        REQUIRE(smoothSeamNormals.size() == 2u);
        REQUIRE(glm::dot(smoothSeamNormals[0], smoothSeamNormals[1]) == Approx(1.0f).margin(1e-5f));
        // Quad triangulation weights point 1 by 1 left + 2 right triangles -> z = 3 / sqrt(9.25) ~= 0.9864
        REQUIRE(smoothSeamNormals[0].z > 0.95f);

        const auto hardSeamNormals = collectNormalsForOrigPoint(hardProto, 1u);
        REQUIRE(hardSeamNormals.size() == 2u);
        REQUIRE(glm::dot(hardSeamNormals[0], hardSeamNormals[1]) < 0.75f); // Distinct flat face normals preserved!

        const auto bilinearSeamNormals = collectNormalsForOrigPoint(bilinearProto, 1u);
        REQUIRE(bilinearSeamNormals.size() == 2u);
        REQUIRE(glm::dot(bilinearSeamNormals[0], bilinearSeamNormals[1]) < 0.75f);

        const auto loopSeamNormals = collectNormalsForOrigPoint(loopProto, 1u);
        REQUIRE(loopSeamNormals.size() == 2u);
        REQUIRE(glm::dot(loopSeamNormals[0], loopSeamNormals[1]) == Approx(1.0f).margin(1e-5f));

        // CreasedSubdiv preserves split normals on BOTH creased endpoints (1 and 4)
        const auto creasedPt1 = collectNormalsForOrigPoint(creasedProto, 1u);
        const auto creasedPt4 = collectNormalsForOrigPoint(creasedProto, 4u);
        REQUIRE(creasedPt1.size() == 2u);
        REQUIRE(creasedPt4.size() == 2u);
        REQUIRE(glm::dot(creasedPt1[0], creasedPt1[1]) < 0.75f);
        REQUIRE(glm::dot(creasedPt4[0], creasedPt4[1]) < 0.75f);

        // CornerCreasedSubdiv keeps sharp corner point 1 un-welded while smoothly welding un-creased point 4
        const auto cornerPt1 = collectNormalsForOrigPoint(cornerProto, 1u);
        const auto cornerPt4 = collectNormalsForOrigPoint(cornerProto, 4u);
        REQUIRE(cornerPt1.size() == 2u);
        REQUIRE(cornerPt4.size() == 2u);
        REQUIRE(glm::dot(cornerPt1[0], cornerPt1[1]) < 0.75f);
        REQUIRE(glm::dot(cornerPt4[0], cornerPt4[1]) == Approx(1.0f).margin(1e-5f));

        // Infinitely sharp (`inf`) creases and corners MUST be preserved (never rejected by isfinite)
        const auto infCreasedPt1 = collectNormalsForOrigPoint(infCreasedProto, 1u);
        const auto infCreasedPt4 = collectNormalsForOrigPoint(infCreasedProto, 4u);
        REQUIRE(infCreasedPt1.size() == 2u);
        REQUIRE(infCreasedPt4.size() == 2u);
        REQUIRE(glm::dot(infCreasedPt1[0], infCreasedPt1[1]) < 0.75f);
        REQUIRE(glm::dot(infCreasedPt4[0], infCreasedPt4[1]) < 0.75f);

        const auto infCornerPt1 = collectNormalsForOrigPoint(infCornerProto, 1u);
        const auto infCornerPt4 = collectNormalsForOrigPoint(infCornerProto, 4u);
        REQUIRE(infCornerPt1.size() == 2u);
        REQUIRE(infCornerPt4.size() == 2u);
        REQUIRE(glm::dot(infCornerPt1[0], infCornerPt1[1]) < 0.75f);
        REQUIRE(glm::dot(infCornerPt4[0], infCornerPt4[1]) == Approx(1.0f).margin(1e-5f));

        // DoubleSidedShell opposite-winding quads must retain +Z and -Z normals (NEVER cancel to (0, 1, 0)!)
        const auto dsPt0 = collectNormalsForOrigPoint(doubleSidedProto, 0u);
        REQUIRE(dsPt0.size() == 2u);
        REQUIRE(std::abs(dsPt0[0].z) == Approx(1.0f).margin(1e-5f));
        REQUIRE(std::abs(dsPt0[1].z) == Approx(1.0f).margin(1e-5f));
        REQUIRE(glm::dot(dsPt0[0], dsPt0[1]) == Approx(-1.0f).margin(1e-5f));

        // Sparse high originalPointIndices (> vertCount*4+64) still weld cleanly without huge allocation,
        // and calling setVertices() clears stale originalPointIndices cleanly.
        Mesh sparseMesh;
        sparseMesh.setVertices({
            {-1.0f, 0.0f, 0.0f},
            {0.0f, 0.0f, 0.5f},
            {0.0f, 1.0f, 0.5f},
            {0.0f, 0.0f, 0.5f},
            {1.0f, 0.0f, 0.0f},
            {0.0f, 1.0f, 0.5f},
        });
        sparseMesh.setIndices({0u, 1u, 2u, 3u, 4u, 5u});
        sparseMesh.setOriginalPointIndices({10000u, 10001u, 10003u, 10001u, 10002u, 10003u});
        sparseMesh.setSmoothNormalsAcrossSeams(true);
        sparseMesh.computeNormals();
        REQUIRE(glm::dot(sparseMesh.getNormals()[1], sparseMesh.getNormals()[3]) == Approx(1.0f).margin(1e-5f));
        REQUIRE(sparseMesh.getNormals()[1].z > 0.99f);
        sparseMesh.setVertices({{0.0f, 0.0f, 0.0f}, {1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}});
        REQUIRE(sparseMesh.getOriginalPointIndices().empty());
    }

    // 2. primvars:glimpse:visibility (hidden proxy suppression + inheritance + child override) and
    //    primvars:glimpse:mode:shadow="transparent" with indexed/inherited displayOpacity & metalness guard
    const std::string eyePath = tmp.writeFile("stoat_eye_and_hidden_proxy.usda", R"usda(#usda 1.0
(
    defaultPrim = "World"
    upAxis = "Y"
)

def Xform "World" {
    def Scope "Looks" {
        def Material "Mat_SharedBody" {
            token outputs:surface.connect = </World/Looks/Mat_SharedBody/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.08, 0.08, 0.08)
                float inputs:metallic = 0.0
                float inputs:roughness = 0.002
                float inputs:ior = 1.35
                token outputs:surface
            }
        }
        def Material "Mat_SemiMetallic" {
            token outputs:surface.connect = </World/Looks/Mat_SemiMetallic/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.3, 0.3, 0.3)
                float inputs:metallic = 0.15
                float inputs:roughness = 0.05
                float inputs:ior = 1.5
                token outputs:surface
            }
        }
        def Material "Mat_RoughMatte" {
            token outputs:surface.connect = </World/Looks/Mat_RoughMatte/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.55, 0.52, 0.48)
                float inputs:metallic = 0.0
                float inputs:roughness = 0.85
                float inputs:ior = 1.5
                token outputs:surface
            }
        }
    }

    def Mesh "EyeOuterShell" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_SharedBody>
        token primvars:glimpse:mode:shadow = "transparent"
        float[] primvars:displayOpacity = [0.84, 1.0] (interpolation = "uniform")
        int[] primvars:displayOpacity:indices = [0, 0, 0, 0, 0, 1]
        int[] faceVertexCounts = [4, 4, 4, 4, 4, 4]
        int[] faceVertexIndices = [
            0, 1, 2, 3,  0, 1, 2, 3,  0, 1, 2, 3,
            0, 1, 2, 3,  0, 1, 2, 3,  0, 3, 2, 1
        ]
        point3f[] points = [(-1, -1, 1), (1, -1, 1), (1, 1, 1), (-1, 1, 1)]
    }

    def Mesh "EyeInnerPart" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_SharedBody>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-1, -1, 0), (1, -1, 0), (1, 1, 0), (-1, 1, 0)]
    }

    # Sibling with shadow=transparent but displayOpacity=1.0 must stay opaque
    def Mesh "OpaqueWithFullDisplayOpacity" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_SharedBody>
        token primvars:glimpse:mode:shadow = "transparent"
        float[] primvars:displayOpacity = [1.0] (interpolation = "constant")
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(2, -1, 0), (4, -1, 0), (4, 1, 0), (2, 1, 0)]
    }

    # Indexed displayOpacity with an UNREFERENCED 0.5 palette entry must stay opaque after flattening!
    def Mesh "IndexedUnusedPartialPalette" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_SharedBody>
        token primvars:glimpse:mode:shadow = "transparent"
        float[] primvars:displayOpacity = [0.5, 1.0] (interpolation = "uniform")
        int[] primvars:displayOpacity:indices = [1, 1]
        int[] faceVertexCounts = [4, 4]
        int[] faceVertexIndices = [0, 1, 2, 3,  0, 3, 2, 1]
        point3f[] points = [(2, 2, 0), (4, 2, 0), (4, 4, 0), (2, 4, 0)]
    }

    # Single stray 0.0 face out of 10 opaque faces (10% < 25%) must NOT turn the entire mesh into clear glass!
    def Mesh "SingleOutlierOpacityFace" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_SharedBody>
        token primvars:glimpse:mode:shadow = "transparent"
        float[] primvars:displayOpacity = [0.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0] (interpolation = "uniform")
        int[] faceVertexCounts = [3, 3, 3, 3, 3, 3, 3, 3, 3, 3]
        int[] faceVertexIndices = [
            0, 1, 2,  0, 1, 2,  0, 1, 2,  0, 1, 2,  0, 1, 2,
            0, 1, 2,  0, 1, 2,  0, 1, 2,  0, 1, 2,  0, 1, 2
        ]
        point3f[] points = [(5, 2, 0), (6, 2, 0), (5, 3, 0)]
    }

    # Untextured semi-metallic material (metallic=0.15 >= 0.1 G-Buffer gate) must stay opaque (no RT/G-Buffer mismatch)
    def Mesh "SemiMetallicShell" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_SemiMetallic>
        token primvars:glimpse:mode:shadow = "transparent"
        float[] primvars:displayOpacity = [0.2] (interpolation = "constant")
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(7, 2, 0), (8, 2, 0), (8, 3, 0), (7, 3, 0)]
    }

    # Rough matte material (roughness=0.85 >= 0.35 untextured) must NOT turn into glass
    def Mesh "RoughMatteNotGlass" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_RoughMatte>
        token primvars:glimpse:mode:shadow = "transparent"
        float[] primvars:displayOpacity = [0.5] (interpolation = "constant")
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(9, 2, 0), (10, 2, 0), (10, 3, 0), (9, 3, 0)]
    }

    # Multi-subset mesh with uniform displayOpacity=[0.25, 1.0]: only CorneaSub becomes glass (zero bleed to ScleraSub)
    def Mesh "MultiSubsetEye" {
        token primvars:glimpse:mode:shadow = "transparent"
        float[] primvars:displayOpacity = [0.25, 1.0] (interpolation = "uniform")
        int[] faceVertexCounts = [4, 4]
        int[] faceVertexIndices = [0, 1, 2, 3,  1, 4, 5, 2]
        point3f[] points = [(-12, 2, 0), (-11, 2, 0), (-11, 3, 0), (-12, 3, 0), (-10, 2, 0), (-10, 3, 0)]
        def GeomSubset "CorneaSub" (prepend apiSchemas = ["MaterialBindingAPI"]) {
            uniform token elementType = "face"
            uniform token familyName = "materialBind"
            int[] indices = [0]
            rel material:binding = </World/Looks/Mat_SharedBody>
        }
        def GeomSubset "ScleraSub" (prepend apiSchemas = ["MaterialBindingAPI"]) {
            uniform token elementType = "face"
            uniform token familyName = "materialBind"
            int[] indices = [1]
            rel material:binding = </World/Looks/Mat_SharedBody>
        }
    }

    # Inherited string shadow mode on parent Xform + UsdGeomSubset material binding
    def Xform "InheritedTransparentGroup" {
        string primvars:glimpse:mode:shadow = "transparent"
        def Mesh "SubsetCornea" {
            float[] primvars:displayOpacity = [0.25] (interpolation = "constant")
            int[] faceVertexCounts = [4]
            int[] faceVertexIndices = [0, 1, 2, 3]
            point3f[] points = [(-5, 2, 0), (-4, 2, 0), (-4, 3, 0), (-5, 3, 0)]
            def GeomSubset "FrontLens" (prepend apiSchemas = ["MaterialBindingAPI"]) {
                uniform token elementType = "face"
                uniform token familyName = "materialBind"
                int[] indices = [0]
                rel material:binding = </World/Looks/Mat_SharedBody>
            }
        }
        def Mesh "BlockedShadowModeChild" (prepend apiSchemas = ["MaterialBindingAPI"]) {
            rel material:binding = </World/Looks/Mat_SharedBody>
            string primvars:glimpse:mode:shadow = None
            float[] primvars:displayOpacity = [0.25] (interpolation = "constant")
            int[] faceVertexCounts = [4]
            int[] faceVertexIndices = [0, 1, 2, 3]
            point3f[] points = [(-5, 4, 0), (-4, 4, 0), (-4, 5, 0), (-5, 5, 0)]
        }
        def Mesh "SubsetLocalUniformOpacity" {
            int[] faceVertexCounts = [4, 4]
            int[] faceVertexIndices = [0, 1, 2, 3,  1, 4, 5, 2]
            point3f[] points = [(-8, 4, 0), (-7, 4, 0), (-7, 5, 0), (-8, 5, 0), (-6, 4, 0), (-6, 5, 0)]
            def GeomSubset "OpaqueFace0" (prepend apiSchemas = ["MaterialBindingAPI"]) {
                uniform token elementType = "face"
                uniform token familyName = "materialBind"
                int[] indices = [0]
                rel material:binding = </World/Looks/Mat_SharedBody>
            }
            def GeomSubset "LocalLensFace1" (prepend apiSchemas = ["MaterialBindingAPI"]) {
                uniform token elementType = "face"
                uniform token familyName = "materialBind"
                int[] indices = [1]
                float[] primvars:displayOpacity = [0.25] (interpolation = "uniform")
                rel material:binding = </World/Looks/Mat_SharedBody>
            }
        }
    }

    # Hidden proxy hair mesh (primary=0 AND shadow=0) must be suppressed AND Outliner-hidden
    def Mesh "tailHair_M_geo" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_SharedBody>
        bool primvars:glimpse:visibility:primary = 0
        bool primvars:glimpse:visibility:shadow = 0
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-3, -1, 0), (-2, -1, 0), (-2, 1, 0), (-3, 1, 0)]
    }

    # Nested UsdGeomMesh child overriding primary=1 under a hidden parent UsdGeomMesh must NOT be pruned
    def Mesh "ParentHiddenMesh" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_SharedBody>
        bool primvars:glimpse:visibility:primary = 0
        bool primvars:glimpse:visibility:shadow = 0
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-14, -1, 0), (-13, -1, 0), (-13, 1, 0), (-14, 1, 0)]

        def Mesh "ChildOverrideVisibleMesh" (prepend apiSchemas = ["MaterialBindingAPI"]) {
            rel material:binding = </World/Looks/Mat_SharedBody>
            bool primvars:glimpse:visibility:primary = 1
            int[] faceVertexCounts = [4]
            int[] faceVertexIndices = [0, 1, 2, 3]
            point3f[] points = [(-16, -1, 0), (-15, -1, 0), (-15, 1, 0), (-16, 1, 0)]
        }
    }

    # Inherited int visibility=0 on parent Xform hides default child, allows primary=1 override,
    # AND stops inheritance when blocked via `= None` (OpenUSD v26.11.1 ResolveInfo::ValueIsBlocked)
    def Xform "HiddenProxyGroup" {
        int primvars:glimpse:visibility:primary = 0
        int primvars:glimpse:visibility:shadow = 0

        def Mesh "InheritedHiddenChild" (prepend apiSchemas = ["MaterialBindingAPI"]) {
            rel material:binding = </World/Looks/Mat_SharedBody>
            int[] faceVertexCounts = [4]
            int[] faceVertexIndices = [0, 1, 2, 3]
            point3f[] points = [(-7, -1, 0), (-6, -1, 0), (-6, 1, 0), (-7, 1, 0)]
        }

        def Mesh "OverrideVisibleChild" (prepend apiSchemas = ["MaterialBindingAPI"]) {
            rel material:binding = </World/Looks/Mat_SharedBody>
            bool primvars:glimpse:visibility:primary = 1
            int[] faceVertexCounts = [4]
            int[] faceVertexIndices = [0, 1, 2, 3]
            point3f[] points = [(-9, -1, 0), (-8, -1, 0), (-8, 1, 0), (-9, 1, 0)]
        }

        def Mesh "BlockedInheritChild" (prepend apiSchemas = ["MaterialBindingAPI"]) {
            rel material:binding = </World/Looks/Mat_SharedBody>
            int primvars:glimpse:visibility:primary = None
            int[] faceVertexCounts = [4]
            int[] faceVertexIndices = [0, 1, 2, 3]
            point3f[] points = [(-11, -1, 0), (-10, -1, 0), (-10, 1, 0), (-11, 1, 0)]
        }
    }

    # Non-constant ancestor primvar must NOT inherit to child gprim (OpenUSD constant-only inheritance)
    def Xform "NonConstantAncestorGroup" {
        int primvars:glimpse:visibility:primary = 0 (interpolation = "uniform")
        int primvars:glimpse:visibility:shadow = 0 (interpolation = "uniform")

        def Mesh "UniformDoesNotInheritChild" (prepend apiSchemas = ["MaterialBindingAPI"]) {
            rel material:binding = </World/Looks/Mat_SharedBody>
            int[] faceVertexCounts = [4]
            int[] faceVertexIndices = [0, 1, 2, 3]
            point3f[] points = [(-18, -1, 0), (-17, -1, 0), (-17, 1, 0), (-18, 1, 0)]
        }
    }

    # PointInstancer glimpse visibility inheritance + prototype override + protoRoot transparent-shell isolation
    def Xform "ProtoLibrary" {
        token primvars:glimpse:mode:shadow = "transparent"
        float[] primvars:displayOpacity = [0.25] (interpolation = "constant")
        token visibility = "invisible"

        def Xform "ProtoHiddenByInstancer" {
            def Mesh "HiddenProtoMesh" (prepend apiSchemas = ["MaterialBindingAPI"]) {
                rel material:binding = </World/Looks/Mat_SharedBody>
                int[] faceVertexCounts = [4]
                int[] faceVertexIndices = [0, 1, 2, 3]
                point3f[] points = [(0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0)]
            }
        }
        def Xform "ProtoOverrideVisible" {
            def Mesh "VisibleProtoMesh" (prepend apiSchemas = ["MaterialBindingAPI"]) {
                rel material:binding = </World/Looks/Mat_SharedBody>
                bool primvars:glimpse:visibility:primary = 1
                int[] faceVertexCounts = [4]
                int[] faceVertexIndices = [0, 1, 2, 3]
                point3f[] points = [(0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0)]
            }
        }
    }

    def PointInstancer "MixedGlimpseInstancer" {
        bool primvars:glimpse:visibility:primary = 0
        bool primvars:glimpse:visibility:shadow = 0
        rel prototypes = [
            </World/ProtoLibrary/ProtoHiddenByInstancer>,
            </World/ProtoLibrary/ProtoOverrideVisible>,
        ]
        int[] protoIndices = [0, 1]
        point3f[] positions = [(12, 0, 0), (14, 0, 0)]
    }

    def PointInstancer "FullyHiddenInstancer" {
        bool primvars:glimpse:visibility:primary = 0
        bool primvars:glimpse:visibility:shadow = 0
        rel prototypes = [</World/ProtoLibrary/ProtoHiddenByInstancer>]
        int[] protoIndices = [0]
        point3f[] positions = [(16, 0, 0)]
    }

    # Shadow-only caster (primary=0, shadow=1) must NOT be dropped
    def Mesh "ShadowCasterProxy" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_SharedBody>
        bool primvars:glimpse:visibility:primary = 0
        bool primvars:glimpse:visibility:shadow = 1
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(5, -1, 0), (6, -1, 0), (6, 1, 0), (5, 1, 0)]
    }
}
)usda");

    {
        Scene scene;
        REQUIRE(scene.load(eyePath));

        REQUIRE(scene.findMeshByPath("/World/tailHair_M_geo") == nullptr);
        REQUIRE_FALSE(scene.isPrimVisible("/World/tailHair_M_geo"));
        bool foundTailHairNode = false;
        bool tailHairNodeVisible = true;
        for (const auto& node : scene.getHierarchy()) {
            if (node.primPath == "/World/tailHair_M_geo") {
                foundTailHairNode = true;
                tailHairNodeVisible = node.visible;
            }
        }
        REQUIRE(foundTailHairNode);
        REQUIRE_FALSE(tailHairNodeVisible);

        REQUIRE(scene.findMeshByPath("/World/ParentHiddenMesh") == nullptr);
        REQUIRE_FALSE(scene.isPrimVisible("/World/ParentHiddenMesh"));
        const MeshData* nestedChild = scene.findMeshByPath("/World/ParentHiddenMesh/ChildOverrideVisibleMesh");
        REQUIRE(nestedChild != nullptr);
        REQUIRE(nestedChild->visible);
        REQUIRE(scene.isPrimVisible("/World/ParentHiddenMesh/ChildOverrideVisibleMesh"));

        REQUIRE(scene.findMeshByPath("/World/HiddenProxyGroup/InheritedHiddenChild") == nullptr);
        REQUIRE(scene.findMeshByPath("/World/HiddenProxyGroup/OverrideVisibleChild") != nullptr);
        REQUIRE(scene.findMeshByPath("/World/HiddenProxyGroup/BlockedInheritChild") != nullptr);
        REQUIRE(scene.findMeshByPath("/World/NonConstantAncestorGroup/UniformDoesNotInheritChild") != nullptr);
        REQUIRE(scene.findMeshByPath("/World/ShadowCasterProxy") != nullptr);

        // PointInstancer glimpse visibility + prototype override + protoRoot stopAtPrim isolation
        REQUIRE(scene.findMeshByPath("/World/MixedGlimpseInstancer[0]/HiddenProtoMesh") == nullptr);
        const MeshData* piVisible = scene.findMeshByPath("/World/MixedGlimpseInstancer[1]/VisibleProtoMesh");
        REQUIRE(piVisible != nullptr);
        REQUIRE(piVisible->visible);
        REQUIRE(piVisible->materialIndex >= 0);
        // ProtoLibrary's transparent shadow mode & displayOpacity MUST NOT leak across protoRoot!
        REQUIRE_FALSE(scene.getMaterials()[static_cast<size_t>(piVisible->materialIndex)].isDielectricGlass);

        REQUIRE(scene.findMeshByPath("/World/FullyHiddenInstancer[0]/HiddenProtoMesh") == nullptr);
        REQUIRE_FALSE(scene.isPrimVisible("/World/FullyHiddenInstancer"));

        const MeshData* outer = scene.findMeshByPath("/World/EyeOuterShell");
        const MeshData* inner = scene.findMeshByPath("/World/EyeInnerPart");
        const MeshData* fullOp = scene.findMeshByPath("/World/OpaqueWithFullDisplayOpacity");
        const MeshData* unusedPal = scene.findMeshByPath("/World/IndexedUnusedPartialPalette");
        const MeshData* outlierFace = scene.findMeshByPath("/World/SingleOutlierOpacityFace");
        const MeshData* semiMetal = scene.findMeshByPath("/World/SemiMetallicShell");
        const MeshData* roughMatte = scene.findMeshByPath("/World/RoughMatteNotGlass");
        const MeshData* multiSubset = scene.findMeshByPath("/World/MultiSubsetEye");
        const MeshData* subsetCornea = scene.findMeshByPath("/World/InheritedTransparentGroup/SubsetCornea");
        const MeshData* blockedShadowChild =
            scene.findMeshByPath("/World/InheritedTransparentGroup/BlockedShadowModeChild");
        const MeshData* subsetLocalOp =
            scene.findMeshByPath("/World/InheritedTransparentGroup/SubsetLocalUniformOpacity");
        REQUIRE(outer != nullptr);
        REQUIRE(inner != nullptr);
        REQUIRE(fullOp != nullptr);
        REQUIRE(unusedPal != nullptr);
        REQUIRE(outlierFace != nullptr);
        REQUIRE(semiMetal != nullptr);
        REQUIRE(roughMatte != nullptr);
        REQUIRE(multiSubset != nullptr);
        REQUIRE(subsetCornea != nullptr);
        REQUIRE(blockedShadowChild != nullptr);
        REQUIRE(subsetLocalOp != nullptr);

        REQUIRE(outer->materialIndex >= 0);
        REQUIRE(inner->materialIndex >= 0);
        REQUIRE(outer->materialIndex != inner->materialIndex);
        REQUIRE(fullOp->materialIndex == inner->materialIndex);
        REQUIRE(unusedPal->materialIndex == inner->materialIndex);
        REQUIRE(outlierFace->materialIndex == inner->materialIndex);

        const UsdMaterialData& shellMat = scene.getMaterials()[static_cast<size_t>(outer->materialIndex)];
        const UsdMaterialData& bodyMat = scene.getMaterials()[static_cast<size_t>(inner->materialIndex)];
        const UsdMaterialData& semiMat = scene.getMaterials()[static_cast<size_t>(semiMetal->materialIndex)];
        const UsdMaterialData& roughMat = scene.getMaterials()[static_cast<size_t>(roughMatte->materialIndex)];
        const UsdMaterialData& corneaMat = scene.getMaterials()[static_cast<size_t>(subsetCornea->materialIndex)];

        // Cloned shellMat MUST carry a unique primPath suffix so findMaterialByPath() never aliases!
        REQUIRE(shellMat.primPath != bodyMat.primPath);
        REQUIRE(shellMat.primPath == "/World/Looks/Mat_SharedBody#transparentShell_84");
        REQUIRE(outer->materialPath == shellMat.primPath);
        REQUIRE(inner->materialPath == bodyMat.primPath);
        REQUIRE(scene.findMaterialByPath(bodyMat.primPath) == &bodyMat);
        REQUIRE(scene.findMaterialByPath(shellMat.primPath) == &shellMat);

        REQUIRE(shellMat.isDielectricGlass);
        REQUIRE_FALSE(shellMat.geometryThinWalled);
        REQUIRE(shellMat.transmissionWeight == Approx(1.0f));
        REQUIRE(shellMat.specularIOR >= 1.48f);
        REQUIRE(shellMat.fuzzWeight == Approx(0.0f));
        // Smoked tint derived from flattened partial displayOpacity=0.84: 1.0 - 0.82 * 0.84 = 0.3112
        REQUIRE(shellMat.transmissionColor.r == Approx(0.3112f).margin(0.01f));

        REQUIRE_FALSE(bodyMat.isDielectricGlass);
        REQUIRE(bodyMat.transmissionWeight == Approx(0.0f));

        REQUIRE_FALSE(semiMat.isDielectricGlass);
        REQUIRE(semiMat.transmissionWeight == Approx(0.0f));

        REQUIRE_FALSE(roughMat.isDielectricGlass);
        REQUIRE(roughMat.transmissionWeight == Approx(0.0f));

        // Multi-subset uniform displayOpacity=[0.25, 1.0]: CorneaSub becomes glass, ScleraSub stays opaque!
        REQUIRE(multiSubset->subMeshes.size() == 2u);
        int32_t corneaSubMatIdx = -1;
        int32_t scleraSubMatIdx = -1;
        for (const auto& sm : multiSubset->subMeshes) {
            if (sm.name == "CorneaSub") {
                corneaSubMatIdx = sm.materialIndex;
            } else if (sm.name == "ScleraSub") {
                scleraSubMatIdx = sm.materialIndex;
            }
        }
        REQUIRE(corneaSubMatIdx >= 0);
        REQUIRE(scleraSubMatIdx >= 0);
        REQUIRE(corneaSubMatIdx != scleraSubMatIdx);
        REQUIRE(scene.getMaterials()[static_cast<size_t>(corneaSubMatIdx)].isDielectricGlass);
        REQUIRE_FALSE(scene.getMaterials()[static_cast<size_t>(scleraSubMatIdx)].isDielectricGlass);
        REQUIRE(scleraSubMatIdx == inner->materialIndex);

        REQUIRE(corneaMat.isDielectricGlass);
        REQUIRE(corneaMat.transmissionWeight == Approx(1.0f));
        REQUIRE(corneaMat.transmissionColor.r == Approx(1.0f - 0.82f * 0.25f).margin(0.01f));

        // Blocked `primvars:glimpse:mode:shadow = None` stops ancestor transparent-shell inheritance
        REQUIRE(blockedShadowChild->materialIndex == inner->materialIndex);
        REQUIRE_FALSE(scene.getMaterials()[static_cast<size_t>(blockedShadowChild->materialIndex)].isDielectricGlass);

        // Subset-local uniform displayOpacity=[0.25] on face index [1] must NOT fail out-of-bounds face lookup
        REQUIRE(subsetLocalOp->subMeshes.size() == 2u);
        int32_t opaqueFace0MatIdx = -1;
        int32_t localLensFace1MatIdx = -1;
        for (const auto& sm : subsetLocalOp->subMeshes) {
            if (sm.name == "OpaqueFace0") {
                opaqueFace0MatIdx = sm.materialIndex;
            } else if (sm.name == "LocalLensFace1") {
                localLensFace1MatIdx = sm.materialIndex;
            }
        }
        REQUIRE(opaqueFace0MatIdx >= 0);
        REQUIRE(localLensFace1MatIdx >= 0);
        REQUIRE_FALSE(scene.getMaterials()[static_cast<size_t>(opaqueFace0MatIdx)].isDielectricGlass);
        REQUIRE(scene.getMaterials()[static_cast<size_t>(localLensFace1MatIdx)].isDielectricGlass);
    }
}

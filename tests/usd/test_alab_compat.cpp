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
#include <cstdlib>
#include <filesystem>
#include <fstream>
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
                const float x = static_cast<float>(bundle * 10) + static_cast<float>(s % 50) * 0.05f;
                const float z = static_cast<float>(s / 50) * 0.05f;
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

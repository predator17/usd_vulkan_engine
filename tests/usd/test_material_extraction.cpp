#include <catch2/catch_all.hpp>

#include "scene/scene.hpp"
#include "usd/material_extractor.hpp"
#include "usd/stage.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

using Catch::Approx;
using usd_vk::MaterialExtractor;
using usd_vk::MeshData;
using usd_vk::Scene;
using usd_vk::UsdMaterialData;
using usd_vk::UsdMaterialSourceType;
using usd_vk::USDStage;

namespace {

std::string dataPath(const std::string& relative) {
    return std::string(TEST_DATA_DIR) + "/" + relative;
}

struct TempUsda {
    std::string path;
    TempUsda(const std::string& filename, const std::string& content)
        : path((std::filesystem::temp_directory_path() / filename).string()) {
        std::ofstream ofs(path);
        ofs << content;
    }
    ~TempUsda() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

} // namespace

TEST_CASE("MaterialExtractor: Scene 01 OpenPBR v1.1.2 dielectric, conductor, and emissive materials",
          "[usd][material][tier1]") {
    Scene scene;
    REQUIRE(scene.load(dataPath("scenes/01_cornell_box_gi.usda")));
    REQUIRE(scene.getMaterialCount() == 6);

    const UsdMaterialData* red = scene.findMaterialByPath("/World/Looks/Mat_Red");
    REQUIRE(red != nullptr);
    REQUIRE(red->sourceType == UsdMaterialSourceType::OpenPBR);
    REQUIRE(red->hasMaterialXConfig);
    REQUIRE(red->mtlxConfigVersion == "1.39");
    REQUIRE(red->baseColor.r == Approx(0.65f));
    REQUIRE(red->baseColor.g == Approx(0.05f));
    REQUIRE(red->baseColor.b == Approx(0.05f));
    REQUIRE(red->specularWeight == Approx(0.0f));
    REQUIRE_FALSE(red->isEmissive());

    const UsdMaterialData* chrome = scene.findMaterialByPath("/World/Looks/Mat_Chrome");
    REQUIRE(chrome != nullptr);
    REQUIRE(chrome->sourceType == UsdMaterialSourceType::OpenPBR);
    REQUIRE(chrome->baseMetalness == Approx(1.0f));
    REQUIRE(chrome->specularRoughness == Approx(0.04f));

    const UsdMaterialData* emissive = scene.findMaterialByPath("/World/Looks/Mat_EmissiveBlue");
    REQUIRE(emissive != nullptr);
    REQUIRE(emissive->sourceType == UsdMaterialSourceType::OpenPBR);
    REQUIRE(emissive->baseWeight == Approx(0.0f));
    REQUIRE(emissive->specularWeight == Approx(0.0f));
    REQUIRE(emissive->emissionLuminance == Approx(2500.0f));
    REQUIRE(emissive->emissionColor.r == Approx(0.2f));
    REQUIRE(emissive->emissionColor.g == Approx(0.55f));
    REQUIRE(emissive->emissionColor.b == Approx(1.0f));
    REQUIRE(emissive->isEmissive());
}

TEST_CASE("MaterialExtractor: Scene 02 OpenPBR v1.1.2 8x6 calibration matrix lobes", "[usd][material][tier1]") {
    Scene scene;
    REQUIRE(scene.load(dataPath("scenes/02_openpbr_calibration_matrix.usda")));
    REQUIRE(scene.getMaterialCount() >= 48);

    // Row 0: Metalness sweep
    const UsdMaterialData* m0 = scene.findMaterialByPath("/World/Looks/Mat_R0_Metalness_C0");
    const UsdMaterialData* m5 = scene.findMaterialByPath("/World/Looks/Mat_R0_Metalness_C5");
    REQUIRE(m0 != nullptr);
    REQUIRE(m5 != nullptr);
    REQUIRE(m0->baseMetalness == Approx(0.0f));
    REQUIRE(m5->baseMetalness == Approx(1.0f));

    // Row 2: Specular IOR sweep
    const UsdMaterialData* ior0 = scene.findMaterialByPath("/World/Looks/Mat_R2_SpecularIOR_C0");
    const UsdMaterialData* ior5 = scene.findMaterialByPath("/World/Looks/Mat_R2_SpecularIOR_C5");
    REQUIRE(ior0 != nullptr);
    REQUIRE(ior5 != nullptr);
    REQUIRE(ior5->specularIOR > ior0->specularIOR);

    // Row 3: Transmission sweep
    const UsdMaterialData* tr0 = scene.findMaterialByPath("/World/Looks/Mat_R3_Transmission_C0");
    const UsdMaterialData* tr5 = scene.findMaterialByPath("/World/Looks/Mat_R3_Transmission_C5");
    REQUIRE(tr0 != nullptr);
    REQUIRE(tr5 != nullptr);
    REQUIRE(tr5->transmissionWeight > tr0->transmissionWeight);

    // Row 4: Coat sweep
    const UsdMaterialData* coat0 = scene.findMaterialByPath("/World/Looks/Mat_R4_Coat_C0");
    const UsdMaterialData* coat5 = scene.findMaterialByPath("/World/Looks/Mat_R4_Coat_C5");
    REQUIRE(coat0 != nullptr);
    REQUIRE(coat5 != nullptr);
    REQUIRE(coat5->coatWeight > coat0->coatWeight);

    // Row 5: Fuzz sweep
    const UsdMaterialData* fuzz0 = scene.findMaterialByPath("/World/Looks/Mat_R5_Fuzz_C0");
    const UsdMaterialData* fuzz5 = scene.findMaterialByPath("/World/Looks/Mat_R5_Fuzz_C5");
    REQUIRE(fuzz0 != nullptr);
    REQUIRE(fuzz5 != nullptr);
    REQUIRE(fuzz5->fuzzWeight > fuzz0->fuzzWeight);

    // Row 6: Thin-film thickness sweep (micrometers)
    const UsdMaterialData* tf0 = scene.findMaterialByPath("/World/Looks/Mat_R6_ThinFilm_C0");
    const UsdMaterialData* tf1 = scene.findMaterialByPath("/World/Looks/Mat_R6_ThinFilm_C1");
    const UsdMaterialData* tf5 = scene.findMaterialByPath("/World/Looks/Mat_R6_ThinFilm_C5");
    REQUIRE(tf0 != nullptr);
    REQUIRE(tf1 != nullptr);
    REQUIRE(tf5 != nullptr);
    REQUIRE(tf0->thinFilmWeight == Approx(0.0f));
    REQUIRE(tf1->thinFilmWeight == Approx(1.0f));
    REQUIRE(tf1->thinFilmThickness == Approx(0.25f));
    REQUIRE(tf5->thinFilmThickness == Approx(0.75f));
    REQUIRE(tf5->thinFilmIOR == Approx(1.4f));

    // Row 7: Linear HDR emission sweep (0 .. 10000 nits)
    const UsdMaterialData* em0 = scene.findMaterialByPath("/World/Looks/Mat_R7_Emission_C0");
    const UsdMaterialData* em3 = scene.findMaterialByPath("/World/Looks/Mat_R7_Emission_C3");
    const UsdMaterialData* em5 = scene.findMaterialByPath("/World/Looks/Mat_R7_Emission_C5");
    REQUIRE(em0 != nullptr);
    REQUIRE(em3 != nullptr);
    REQUIRE(em5 != nullptr);
    REQUIRE_FALSE(em0->isEmissive());
    REQUIRE(em0->emissionLuminance == Approx(0.0f));
    REQUIRE(em3->isEmissive());
    REQUIRE(em3->emissionLuminance == Approx(500.0f));
    REQUIRE(em5->emissionLuminance == Approx(10000.0f));
    REQUIRE(em5->emissionColor.r == Approx(1.0f));
    REQUIRE(em5->emissionColor.g == Approx(0.78f));
    REQUIRE(em5->emissionColor.b == Approx(0.45f));
}

TEST_CASE("MaterialExtractor: Scene 03 external MaterialX .mtlx vs inline_usdshade variant",
          "[usd][material][mtlx][tier1]") {
    Scene scene;
    REQUIRE(scene.load(dataPath("scenes/03_materialx_nodegraph_showcase.usda")));

    const std::string showcaseNames[4] = {"Mtlx_ProceduralChecker", "Mtlx_FractalNoiseMarble",
                                          "Mtlx_NormalPerturbedBrushed", "Mtlx_LayeredPatinaCopper"};

    SECTION("Default variant 'external_mtlx' resolves external procedural_showcase.mtlx reference") {
        for (const auto& matName : showcaseNames) {
            const UsdMaterialData* mat = scene.findMaterialByPath("/World/Looks/" + matName);
            REQUIRE(mat != nullptr);
            REQUIRE(mat->sourceType == UsdMaterialSourceType::MaterialXFile);
            REQUIRE(mat->hasMaterialXConfig);
            REQUIRE(mat->mtlxConfigVersion == "1.39");
            REQUIRE(mat->mtlxMaterialName == matName);
            REQUIRE(mat->mtlxFilePath.find("procedural_showcase.mtlx") != std::string::npos);
            REQUIRE(std::filesystem::exists(mat->mtlxFilePath));
        }

        // Non-external inline OpenPBR floor/plinth remain UsdMaterialSourceType::OpenPBR
        const UsdMaterialData* floorMat = scene.findMaterialByPath("/World/Looks/Mat_StudioFloor");
        REQUIRE(floorMat != nullptr);
        REQUIRE(floorMat->sourceType == UsdMaterialSourceType::OpenPBR);
    }

    SECTION("Variant 'inline_usdshade' resolves inline OpenPBR + UsdShade NodeGraphs") {
        REQUIRE(scene.setVariantSelection("/World", "mtlxBindingMode", "inline_usdshade"));

        const UsdMaterialData* checker = scene.findMaterialByPath("/World/Looks/Mtlx_ProceduralChecker");
        REQUIRE(checker != nullptr);
        REQUIRE(checker->sourceType == UsdMaterialSourceType::OpenPBR);
        REQUIRE(checker->hasProceduralGraph);
        REQUIRE(checker->nodeGraphPrimPath == "/World/Looks/Mtlx_ProceduralChecker/NG_ProceduralChecker");
        REQUIRE(checker->shaderPrimPath == "/World/Looks/Mtlx_ProceduralChecker/OpenPBRShader");
        REQUIRE(checker->isInputConnected("base_color"));
        REQUIRE(checker->isInputConnected("specular_roughness"));

        const UsdMaterialData* brushed = scene.findMaterialByPath("/World/Looks/Mtlx_NormalPerturbedBrushed");
        REQUIRE(brushed != nullptr);
        REQUIRE(brushed->sourceType == UsdMaterialSourceType::OpenPBR);
        REQUIRE(brushed->hasProceduralGraph);
        REQUIRE(brushed->baseMetalness == Approx(0.85f));
        REQUIRE(brushed->coatWeight == Approx(0.80f));
        REQUIRE(brushed->coatRoughness == Approx(0.05f));
        REQUIRE(brushed->coatIOR == Approx(1.60f));
        REQUIRE(brushed->isInputConnected("geometry_normal"));

        const UsdMaterialData* patina = scene.findMaterialByPath("/World/Looks/Mtlx_LayeredPatinaCopper");
        REQUIRE(patina != nullptr);
        REQUIRE(patina->hasProceduralGraph);
        REQUIRE(patina->isInputConnected("base_color"));
        REQUIRE(patina->isInputConnected("base_metalness"));
        REQUIRE(patina->isInputConnected("specular_roughness"));
        REQUIRE(patina->isInputConnected("fuzz_weight"));
        REQUIRE(patina->fuzzColor.r == Approx(0.45f));
        REQUIRE(patina->fuzzColor.g == Approx(0.72f));
        REQUIRE(patina->fuzzColor.b == Approx(0.65f));
        REQUIRE(patina->fuzzRoughness == Approx(0.70f));
    }
}

TEST_CASE("MaterialExtractor: UsdPreviewSurface fallback, shadingVariant switch, and UsdUVTexture extraction",
          "[usd][material][tier1]") {
    SECTION("Scene 04 PreviewOnly_Terracotta and shadingVariant switch") {
        Scene scene;
        REQUIRE(scene.load(dataPath("scenes/04_usd_composition_instancing.usda")));

        const UsdMaterialData* terracotta = scene.findMaterialByPath("/World/Looks/PreviewOnly_Terracotta");
        REQUIRE(terracotta != nullptr);
        REQUIRE(terracotta->sourceType == UsdMaterialSourceType::UsdPreviewSurface);
        REQUIRE(terracotta->baseColor.r == Approx(0.78f));
        REQUIRE(terracotta->baseColor.g == Approx(0.28f));
        REQUIRE(terracotta->baseColor.b == Approx(0.16f));
        REQUIRE(terracotta->baseMetalness == Approx(0.0f));
        REQUIRE(terracotta->specularRoughness == Approx(0.35f));
        REQUIRE(terracotta->coatWeight == Approx(0.5f));
        REQUIRE(terracotta->coatRoughness == Approx(0.1f));

        // Default ReferencedHero shadingVariant is openpbr_gold
        const MeshData* heroOrn = scene.findMeshByPath("/World/ReferencedHero/Ornament");
        REQUIRE(heroOrn != nullptr);
        REQUIRE(heroOrn->materialIndex >= 0);
        const UsdMaterialData& goldMat = scene.getMaterials()[static_cast<size_t>(heroOrn->materialIndex)];
        REQUIRE(goldMat.sourceType == UsdMaterialSourceType::OpenPBR);
        REQUIRE(goldMat.baseMetalness == Approx(1.0f));
        REQUIRE(goldMat.baseColor.r == Approx(1.0f));
        REQUIRE(goldMat.baseColor.g == Approx(0.78f));

        // Switch shadingVariant -> preview_fallback
        REQUIRE(scene.setVariantSelection("/World/ReferencedHero", "shadingVariant", "preview_fallback"));
        heroOrn = scene.findMeshByPath("/World/ReferencedHero/Ornament");
        REQUIRE(heroOrn != nullptr);
        REQUIRE(heroOrn->materialIndex >= 0);
        const UsdMaterialData& fallbackMat = scene.getMaterials()[static_cast<size_t>(heroOrn->materialIndex)];
        REQUIRE(fallbackMat.sourceType == UsdMaterialSourceType::UsdPreviewSurface);
        REQUIRE(fallbackMat.baseColor.r == Approx(0.78f));
    }

    SECTION("Synthetic UsdPreviewSurface with UsdUVTexture bindings") {
        TempUsda texUsda(
            "usd_vk_test_preview_textures.usda",
            "#usda 1.0\n"
            "(\n"
            "    defaultPrim = \"World\"\n"
            "    metersPerUnit = 1.0\n"
            "    upAxis = \"Y\"\n"
            ")\n"
            "def Xform \"World\" {\n"
            "    def Mesh \"Quad\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
            "        int[] faceVertexCounts = [3]\n"
            "        int[] faceVertexIndices = [0, 1, 2]\n"
            "        point3f[] points = [(0,0,0), (1,0,0), (0,1,0)]\n"
            "        rel material:binding = </World/Looks/TexturedPreview>\n"
            "    }\n"
            "    def Scope \"Looks\" {\n"
            "        def Material \"TexturedPreview\" {\n"
            "            token outputs:surface.connect = </World/Looks/TexturedPreview/PBR.outputs:surface>\n"
            "            def Shader \"PBR\" {\n"
            "                uniform token info:id = \"UsdPreviewSurface\"\n"
            "                color3f inputs:diffuseColor.connect = "
            "</World/Looks/TexturedPreview/AlbedoTex.outputs:rgb>\n"
            "                float inputs:roughness.connect = </World/Looks/TexturedPreview/RoughTex.outputs:r>\n"
            "                normal3f inputs:normal.connect = </World/Looks/TexturedPreview/NormTex.outputs:rgb>\n"
            "                color3f inputs:emissiveColor = (2.0, 4.0, 1.0)\n"
            "                float inputs:ior = 1.45\n"
            "                float inputs:opacity = 0.85\n"
            "                token outputs:surface\n"
            "            }\n"
            "            def Shader \"AlbedoTex\" {\n"
            "                uniform token info:id = \"UsdUVTexture\"\n"
            "                asset inputs:file = @./albedo_map.png@\n"
            "                float3 outputs:rgb\n"
            "            }\n"
            "            def Shader \"RoughTex\" {\n"
            "                uniform token info:id = \"UsdUVTexture\"\n"
            "                asset inputs:file = @./roughness_map.png@\n"
            "                float outputs:r\n"
            "            }\n"
            "            def Shader \"NormTex\" {\n"
            "                uniform token info:id = \"UsdUVTexture\"\n"
            "                asset inputs:file = @./normal_map.png@\n"
            "                float3 outputs:rgb\n"
            "            }\n"
            "        }\n"
            "    }\n"
            "}\n");

        Scene scene;
        REQUIRE(scene.load(texUsda.path));
        const UsdMaterialData* mat = scene.findMaterialByPath("/World/Looks/TexturedPreview");
        REQUIRE(mat != nullptr);
        REQUIRE(mat->sourceType == UsdMaterialSourceType::UsdPreviewSurface);
        REQUIRE(mat->baseColorTexture.find("albedo_map.png") != std::string::npos);
        REQUIRE(mat->roughnessTexture.find("roughness_map.png") != std::string::npos);
        REQUIRE(mat->normalTexture.find("normal_map.png") != std::string::npos);
        REQUIRE(mat->specularIOR == Approx(1.45f));
        REQUIRE(mat->geometryOpacity == Approx(0.85f));
        REQUIRE(mat->isEmissive());
        // UsdPreviewSurface linear emissiveColor is normalized into OpenPBR nits (* 100.0f)
        REQUIRE(mat->emissionLuminance == Approx(400.0f));
        REQUIRE(mat->emissionColor.r == Approx(0.5f));
        REQUIRE(mat->emissionColor.g == Approx(1.0f));
        REQUIRE(mat->emissionColor.b == Approx(0.25f));
    }
}

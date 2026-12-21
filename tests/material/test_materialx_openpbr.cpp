#include <catch2/catch_all.hpp>

#include "material/material.hpp"
#include "material/materialx_compiler.hpp"
#include "material/openpbr_material.hpp"
#include "render/material_pipeline_cache.hpp"
#include "render/shader_compiler.hpp"
#include "render/texture_manager.hpp"
#include "render/vulkan_context.hpp"
#include "render/glfw_test_fixture.hpp"

#include <stb_image_write.h>
#include <tinyexr.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

using namespace usd_vk;
namespace fs = std::filesystem;

struct TempDirGuard {
    fs::path path;

    explicit TempDirGuard(const std::string& prefix) {
        static std::atomic<uint64_t> counter{0};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() /
               (prefix + "_" + std::to_string(stamp) + "_" + std::to_string(counter++));
        std::error_code ec;
        fs::create_directories(path, ec);
    }

    ~TempDirGuard() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

fs::path getDataDir() {
#ifdef TEST_DATA_DIR
    return fs::path(TEST_DATA_DIR);
#else
    return fs::path("data");
#endif
}

fs::path getShaderSourceDir() {
#ifdef TEST_SHADER_SOURCE_DIR
    return fs::path(TEST_SHADER_SOURCE_DIR);
#else
    return fs::path("src/shaders");
#endif
}

fs::path getRepoRootDir() {
#ifdef TEST_REPO_ROOT
    return fs::path(TEST_REPO_ROOT);
#else
    return fs::current_path();
#endif
}

void verifySpirvModuleOnGpu(VulkanContext& ctx,
                            const std::vector<uint32_t>& spirv,
                            const std::string& label) {
    INFO("Creating VkShaderModule for " << label << " (" << spirv.size() * 4 << " bytes)");
    REQUIRE(!spirv.empty());
    REQUIRE(spirv[0] == 0x07230203u);

    vk::ShaderModuleCreateInfo info{};
    info.setCodeSize(spirv.size() * sizeof(uint32_t));
    info.setPCode(spirv.data());

    vk::ShaderModule mod;
    vk::Result res = ctx.getDevice().createShaderModule(&info, nullptr, &mod);
    REQUIRE(res == vk::Result::eSuccess);
    REQUIRE(static_cast<bool>(mod));

    ctx.getDevice().destroyShaderModule(mod);
}

OpenPBRParams makeAllEightLobesOpenPBR() {
    OpenPBRParams p{};
    // 1. Base
    p.baseWeight           = 0.95f;
    p.baseColor            = glm::vec3(0.72f, 0.28f, 0.16f);
    p.baseDiffuseRoughness = 0.45f;
    p.baseMetalness        = 0.35f;
    // 2. Specular
    p.specularWeight       = 0.9f;
    p.specularColor        = glm::vec3(0.95f, 0.92f, 0.88f);
    p.specularRoughness    = 0.22f;
    p.specularIOR          = 1.54f;
    p.specularAnisotropy   = 0.4f;
    p.specularRotation     = 0.25f;
    // 3. Transmission
    p.transmissionWeight   = 0.25f;
    p.transmissionColor    = glm::vec3(0.75f, 0.92f, 0.88f);
    p.transmissionDepth    = 0.35f;
    // 4. Coat + Darkening
    p.coatWeight           = 0.85f;
    p.coatColor            = glm::vec3(0.98f, 0.95f, 0.90f);
    p.coatRoughness        = 0.06f;
    p.coatIOR              = 1.62f;
    p.coatDarkening        = 0.9f;
    // 5. Fuzz / Sheen
    p.fuzzWeight           = 0.30f;
    p.fuzzColor            = glm::vec3(0.85f, 0.82f, 0.95f);
    p.fuzzRoughness        = 0.60f;
    // 6. Thin-Film (in micrometers)
    p.thinFilmWeight       = 0.70f;
    p.thinFilmThickness    = 0.42f; // 420 nm = 0.42 um
    p.thinFilmIOR          = 1.48f;
    // 7. Emission (linear HDR nits)
    p.emissionLuminance    = 12.5f;
    p.emissionColor        = glm::vec3(1.0f, 0.65f, 0.25f);
    // 8. Geometry
    p.opacity              = 0.95f;
    p.thinWalled           = false;
    p.normalScale          = 1.2f;
    return p;
}

} // namespace

// ============================================================================
// 1. OpenPBR v1.1.2 CPU/GPU Contract & UsdPreviewSurface Translation
// ============================================================================

TEST_CASE("OpenPBR v1.1.2 GPU POD layout and packing", "[material][openpbr]") {
    REQUIRE(sizeof(GpuOpenPBRMaterial) == 240);
    REQUIRE(sizeof(GpuOpenPBRMaterial) % 16 == 0);
    REQUIRE(std::is_trivially_copyable_v<GpuOpenPBRMaterial>);
    REQUIRE(std::is_standard_layout_v<GpuOpenPBRMaterial>);

    // Default unbound texture slots must be -1
    GpuOpenPBRMaterial defaultGpu{};
    REQUIRE(defaultGpu.texIndices0 == glm::ivec4(-1, -1, -1, -1));
    REQUIRE(defaultGpu.texIndices1 == glm::ivec4(-1, -1, -1, -1));

    OpenPBRParams params = makeAllEightLobesOpenPBR();
    params.thinWalled         = true;
    params.hasProceduralGraph = true;
    params.sourceKind         = MaterialSourceKind::MaterialXGraph;

    OpenPBRTextureSlots slots{};
    slots.baseColorTex     = 4;
    slots.normalTex        = 5;
    slots.coatRoughnessTex = 6;
    slots.opacityTex       = 7;

    GpuOpenPBRMaterial packed = packGpuOpenPBRMaterial(params, slots, 11u, 42u);

    REQUIRE(packed.baseColorWeight.x == Catch::Approx(0.72f));
    REQUIRE(packed.baseColorWeight.w == Catch::Approx(0.95f));
    REQUIRE(packed.baseRoughMetalSpecWeightIor.x == Catch::Approx(0.45f));
    REQUIRE(packed.baseRoughMetalSpecWeightIor.y == Catch::Approx(0.35f));
    REQUIRE(packed.baseRoughMetalSpecWeightIor.z == Catch::Approx(0.9f));
    REQUIRE(packed.baseRoughMetalSpecWeightIor.w == Catch::Approx(1.54f));
    REQUIRE(packed.specularAnisoTransWeightDepth.x == Catch::Approx(0.4f));
    REQUIRE(packed.specularAnisoTransWeightDepth.y == Catch::Approx(0.25f));
    REQUIRE(packed.specularAnisoTransWeightDepth.z == Catch::Approx(0.25f));
    REQUIRE(packed.specularAnisoTransWeightDepth.w == Catch::Approx(0.35f));
    REQUIRE(packed.coatColorWeight.w == Catch::Approx(0.85f));
    REQUIRE(packed.coatRoughIorDarkAniso.y == Catch::Approx(1.62f));
    REQUIRE(packed.coatRoughIorDarkAniso.z == Catch::Approx(0.9f));
    REQUIRE(packed.fuzzColorWeight.w == Catch::Approx(0.30f));
    REQUIRE(packed.fuzzRoughThinFilm.y == Catch::Approx(0.70f));
    REQUIRE(packed.fuzzRoughThinFilm.z == Catch::Approx(0.42f));
    REQUIRE(packed.fuzzRoughThinFilm.w == Catch::Approx(1.48f));
    REQUIRE(packed.emissionColorLuminance.w == Catch::Approx(12.5f));
    REQUIRE(packed.texIndices0 == glm::ivec4(4, -1, -1, 5));
    REQUIRE(packed.texIndices1 == glm::ivec4(-1, 6, -1, 7));

    REQUIRE((packed.flags.x & kOpenPBRFlagThinWalled) != 0u);
    REQUIRE((packed.flags.x & kOpenPBRFlagProcedural) != 0u);
    REQUIRE((packed.flags.x & kOpenPBRFlagEmissive) != 0u);
    REQUIRE((packed.flags.x & kOpenPBRFlagTransmissive) != 0u);
    REQUIRE((packed.flags.x & kOpenPBRFlagAlphaCutout) != 0u);
    REQUIRE(packed.flags.y == static_cast<uint32_t>(MaterialSourceKind::MaterialXGraph));
    REQUIRE(packed.flags.z == 11u);
    REQUIRE(packed.flags.w == 42u);

    // Deterministic content hash changes when parameters mutate
    const uint64_t h0 = params.computeContentHash();
    params.thinFilmThickness = 0.65f;
    const uint64_t h1 = params.computeContentHash();
    REQUIRE(h0 != h1);
}

TEST_CASE("UsdPreviewSurface to OpenPBR v1.1.2 physically calibrated translation", "[material][openpbr]") {
    SECTION("Metallic workflow with clearcoat and HDR emission") {
        UsdPreviewSurfaceParams usd{};
        usd.diffuseColor       = glm::vec3(0.95f, 0.64f, 0.54f);
        usd.metallic           = 0.9f;
        usd.roughness          = 0.18f;
        usd.clearcoat          = 0.75f;
        usd.clearcoatRoughness = 0.04f;
        usd.ior                = 1.52f;
        usd.emissiveColor      = glm::vec3(20.0f, 10.0f, 5.0f);
        usd.diffuseColorTex    = "textures/copper_albedo.png";
        usd.normalTex          = "textures/copper_normal.png";

        OpenPBRParams p = translateUsdPreviewSurfaceToOpenPBR(usd);
        REQUIRE(p.sourceKind == MaterialSourceKind::UsdPreviewSurface);
        REQUIRE(p.baseColor.r == Catch::Approx(0.95f));
        REQUIRE(p.baseMetalness == Catch::Approx(0.9f));
        REQUIRE(p.specularRoughness == Catch::Approx(0.18f));
        REQUIRE(p.coatWeight == Catch::Approx(0.75f));
        REQUIRE(p.coatRoughness == Catch::Approx(0.04f));
        REQUIRE(p.coatIOR == Catch::Approx(1.52f));
        // HDR emission exact product preservation
        REQUIRE(p.emissionLuminance == Catch::Approx(20.0f));
        REQUIRE(p.emissionColor.r == Catch::Approx(1.0f));
        REQUIRE(p.emissionColor.g == Catch::Approx(0.5f));
        REQUIRE(p.emissionColor.b == Catch::Approx(0.25f));
        REQUIRE(p.baseColorTex == "textures/copper_albedo.png");
        REQUIRE(p.normalTex == "textures/copper_normal.png");
    }

    SECTION("Specular workflow F0 -> dielectric IOR calibration") {
        UsdPreviewSurfaceParams usd{};
        usd.useSpecularWorkflow = true;
        usd.diffuseColor        = glm::vec3(0.2f, 0.3f, 0.4f);
        // F0 = 0.04 corresponds closely to IOR = 1.5
        usd.specularColor       = glm::vec3(0.04f, 0.04f, 0.04f);
        usd.roughness           = 0.25f;

        OpenPBRParams p = translateUsdPreviewSurfaceToOpenPBR(usd);
        REQUIRE(p.baseMetalness == Catch::Approx(0.0f));
        REQUIRE(p.specularWeight == Catch::Approx(1.0f));
        REQUIRE(p.specularIOR == Catch::Approx(1.5f).margin(0.01f));
        REQUIRE(p.specularColor.r == Catch::Approx(1.0f));
    }

    SECTION("Transparent mode to transmission weight mapping") {
        UsdPreviewSurfaceParams usd{};
        usd.opacity = 0.2f;
        usd.ior     = 1.5f;
        usd.mapTransparentToTransmission = true;

        OpenPBRParams p = translateUsdPreviewSurfaceToOpenPBR(usd);
        REQUIRE(p.transmissionWeight == Catch::Approx(0.8f));
        REQUIRE(p.opacity == Catch::Approx(1.0f));
    }
}

// ============================================================================
// 2. Shared OpenPBR v1.1.2 GLSL BSDF Library Compilation + Live VkShaderModule
// ============================================================================

TEST_CASE("openpbr_bsdf.glsl compiles cleanly to Vulkan 1.3 SPIR-V 1.6 for Fragment & Compute",
          "[material][glsl][vulkan]") {
    REQUIRE(ShaderCompiler::isCompilerAvailable());

    const fs::path shaderDir = getShaderSourceDir();
    REQUIRE(fs::exists(shaderDir / "openpbr_bsdf.glsl"));

    const std::string fragHarness = R"GLSL(
#version 460
#include "openpbr_bsdf.glsl"

layout(location = 0) in vec3 vNormal;
layout(location = 1) in vec3 vView;
layout(location = 2) in vec3 vLight;
layout(location = 0) out vec4 outRadiance;

layout(std430, set = 0, binding = 0) readonly buffer MaterialTable {
    GpuOpenPBRMaterial materials[];
} gMaterials;

layout(push_constant) uniform Push {
    uint materialIndex;
} pc;

void main() {
    GpuOpenPBRMaterial mat = gMaterials.materials[pc.materialIndex];
    vec3 N = normalize(vNormal);
    vec3 V = normalize(vView);
    vec3 L = normalize(vLight);
    vec3 T, B;
    openpbrBuildONB(N, T, B);

    OpenPBREvalResult evalRes = evalOpenPBR(mat, N, T, B, V, L);
    vec3 emissive = evalOpenPBREmission(mat, N, V);
    vec3 simple   = evalOpenPBRSimple(mat, N, V, L);
    OpenPBRSample smp = sampleOpenPBR(mat, N, T, B, V, vec3(0.37, 0.71, 0.42));

    vec3 color = emissive + evalRes.bsdf * max(dot(N, L), 0.0) + 0.001 * simple + 0.001 * smp.weight;
    outRadiance = vec4(color, mat.transmissionColorOpacity.a);
}
)GLSL";

    const std::string compHarness = R"GLSL(
#version 460
#include "openpbr_bsdf.glsl"

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(std430, set = 0, binding = 0) readonly buffer MaterialTable {
    GpuOpenPBRMaterial materials[];
};

layout(std430, set = 0, binding = 1) writeonly buffer EvalOutput {
    vec4 results[];
};

void main() {
    uint idx = gl_GlobalInvocationID.x;
    GpuOpenPBRMaterial mat = materials[idx];
    vec3 N = vec3(0.0, 1.0, 0.0);
    vec3 T = vec3(1.0, 0.0, 0.0);
    vec3 B = vec3(0.0, 0.0, 1.0);
    vec3 V = normalize(vec3(0.2, 0.9, 0.3));
    OpenPBRSample s = sampleOpenPBR(mat, N, T, B, V, vec3(0.25, 0.65, 0.15));
    vec3 em = evalOpenPBREmission(mat, N, V);
    results[idx] = vec4(em + s.weight, s.pdf);
}
)GLSL";

    const std::vector<std::string> includes = {shaderDir.string()};
    ShaderCompiler::CompileResult fragRes =
        ShaderCompiler::compileGLSL(fragHarness, Shader::Stage::Fragment, "openpbr_frag_harness.frag", includes, false);
    INFO("Fragment compile error: " << fragRes.errorMessage);
    REQUIRE(fragRes.success);
    REQUIRE(!fragRes.spirvCode.empty());

    ShaderCompiler::CompileResult compRes =
        ShaderCompiler::compileGLSL(compHarness, Shader::Stage::Compute, "openpbr_comp_harness.comp", includes, false);
    INFO("Compute compile error: " << compRes.errorMessage);
    REQUIRE(compRes.success);
    REQUIRE(!compRes.spirvCode.empty());

    // Verify Phase 3C hardware-RT ray_query + bindless non-uniform indexing compatibility
    const std::string rayQueryHarness = R"GLSL(
#version 460
#extension GL_EXT_ray_query : require
#extension GL_EXT_nonuniform_qualifier : require
#include "openpbr_bsdf.glsl"

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0) uniform accelerationStructureEXT topLevelAS;
layout(set = 0, binding = 1) uniform sampler2D bindlessTextures[];
layout(std430, set = 0, binding = 2) readonly buffer MaterialTable {
    GpuOpenPBRMaterial materials[];
};
layout(std430, set = 0, binding = 3) writeonly buffer RadianceOut {
    vec4 radiance[];
};

void main() {
    uint idx = gl_GlobalInvocationID.x;
    GpuOpenPBRMaterial mat = materials[idx];
    if (mat.texIndices0.x >= 0) {
        mat.baseColorWeight.rgb *= texture(bindlessTextures[nonuniformEXT(mat.texIndices0.x)], vec2(0.5)).rgb;
    }
    vec3 N = vec3(0.0, 1.0, 0.0);
    vec3 T, B;
    openpbrBuildONB(N, T, B);
    vec3 V = normalize(vec3(0.1, 0.9, 0.2));
    OpenPBRSample s = sampleOpenPBR(mat, N, T, B, V, vec3(0.4, 0.6, 0.3));

    rayQueryEXT rq;
    rayQueryInitializeEXT(rq, topLevelAS, gl_RayFlagsTerminateOnFirstHitEXT, 0xFF,
                          vec3(0.0, 0.01, 0.0), 0.001, s.L, 100.0);
    while (rayQueryProceedEXT(rq)) {}
    float vis = (rayQueryGetIntersectionTypeEXT(rq, true) == gl_RayQueryCommittedIntersectionNoneEXT) ? 1.0 : 0.0;
    radiance[idx] = vec4(evalOpenPBREmission(mat, N, V) + s.weight * vis, s.pdf);
}
)GLSL";

    ShaderCompiler::CompileResult rqRes = ShaderCompiler::compileGLSL(
        rayQueryHarness, Shader::Stage::Compute, "openpbr_rayquery_harness.comp", includes, false);
    INFO("RayQuery compute compile error: " << rqRes.errorMessage);
    REQUIRE(rqRes.success);
    REQUIRE(!rqRes.spirvCode.empty());

    // Live RTX 3080 vkCreateShaderModule verification
    usd_vk::test::ScopedVulkanTestContext vkFixture(256, 256, true, "openpbr_glsl_test");
    SKIP_IF_NO_DISPLAY(vkFixture);
    REQUIRE(vkFixture.ready());

    verifySpirvModuleOnGpu(vkFixture.context, fragRes.spirvCode, "openpbr_bsdf fragment harness");
    verifySpirvModuleOnGpu(vkFixture.context, compRes.spirvCode, "openpbr_bsdf compute harness");
    if (vkFixture.context.supportsRayTracing()) {
        verifySpirvModuleOnGpu(vkFixture.context, rqRes.spirvCode, "openpbr_bsdf ray_query compute harness");
    }
    REQUIRE(vkFixture.context.getValidationErrorCount() == 0);
}

// ============================================================================
// 3. Official MaterialX v1.39.6 VkShaderGenerator -> shaderc -> RTX 3080
// ============================================================================

TEST_CASE("MaterialX v1.39.6 compiles all 4 procedural_showcase.mtlx graphs to live VkShaderModules",
          "[material][materialx][vulkan]") {
    MaterialXCompiler compiler;
    REQUIRE(compiler.initialize());
    REQUIRE(fs::exists(compiler.getStdlibPath() / "bxdf" / "open_pbr_surface.mtlx"));

    const fs::path mtlxPath = getDataDir() / "materials" / "procedural_showcase.mtlx";
    REQUIRE(fs::exists(mtlxPath));

    std::vector<std::string> listed = compiler.listMaterialsInFile(mtlxPath);
    REQUIRE(listed.size() == 4);

    const std::vector<std::string> expectedMaterials = {
        "Mtlx_ProceduralChecker",
        "Mtlx_FractalNoiseMarble",
        "Mtlx_NormalPerturbedBrushed",
        "Mtlx_LayeredPatinaCopper"
    };

    usd_vk::test::ScopedVulkanTestContext vkFixture(256, 256, true, "mtlx_procedural_test");
    SKIP_IF_NO_DISPLAY(vkFixture);
    REQUIRE(vkFixture.ready());

    for (const std::string& matName : expectedMaterials) {
        DYNAMIC_SECTION("Procedural graph: " << matName) {
            MaterialCompiledArtifact art = compiler.compileFromFile(mtlxPath, matName);
            INFO("MaterialX error: " << art.errorMessage);
            REQUIRE(art.success);
            REQUIRE(art.materialName == matName);
            REQUIRE(art.contentHash != 0);
            REQUIRE(art.contentHashHex.size() == 16);
            REQUIRE(art.vertexGlsl.find("#version 450") != std::string::npos);
            REQUIRE(art.fragmentGlsl.find("#version 450") != std::string::npos);
            REQUIRE(art.hasValidSpirv());
            REQUIRE(!art.vertexInputs.empty());
            REQUIRE(!art.uniformBlocks.empty());
            REQUIRE(art.hasExtractedOpenPBR);
            REQUIRE(art.extractedOpenPBR.hasProceduralGraph);
            REQUIRE(art.extractedOpenPBR.sourceKind == MaterialSourceKind::MaterialXGraph);
            REQUIRE(!art.surfaceEvalGlsl.empty());

            verifySpirvModuleOnGpu(vkFixture.context, art.vertexSpirv, matName + ".vert");
            verifySpirvModuleOnGpu(vkFixture.context, art.fragmentSpirv, matName + ".frag");
        }
    }

    // Verify high-level Material wrapper loads & reflects procedural_showcase.mtlx cleanly
    Material copperMat = Material::fromMaterialXFile(compiler, mtlxPath, "Mtlx_LayeredPatinaCopper");
    REQUIRE(copperMat.hasCompiledArtifact());
    REQUIRE(copperMat.getParams().hasProceduralGraph);
    REQUIRE((copperMat.getGpuData().flags.x & kOpenPBRFlagProcedural) != 0u);

    REQUIRE(vkFixture.context.getValidationErrorCount() == 0);
}

TEST_CASE("MaterialX v1.39.6 compiles programmatic 8-lobe OpenPBR, UsdPreviewSurface, raw XML, and ASWF OpenPbr examples",
          "[material][materialx][openpbr][vulkan]") {
    MaterialXCompiler compiler;
    REQUIRE(compiler.initialize());

    usd_vk::test::ScopedVulkanTestContext vkFixture(256, 256, true, "mtlx_openpbr_lobes_test");
    SKIP_IF_NO_DISPLAY(vkFixture);
    REQUIRE(vkFixture.ready());

    SECTION("Programmatic OpenPBR exercising all 8 lobes") {
        OpenPBRParams allLobes = makeAllEightLobesOpenPBR();
        MaterialCompiledArtifact art = compiler.compileFromOpenPBR(allLobes, "AllEightLobesOpenPBR");
        INFO("Error: " << art.errorMessage);
        REQUIRE(art.success);
        REQUIRE(art.hasValidSpirv());
        REQUIRE(art.isTransparent); // transmission_weight > 0 and opacity < 1
        REQUIRE(!art.surfaceEvalGlsl.empty());

        verifySpirvModuleOnGpu(vkFixture.context, art.vertexSpirv, "AllEightLobes.vert");
        verifySpirvModuleOnGpu(vkFixture.context, art.fragmentSpirv, "AllEightLobes.frag");

        // Ensure synthesized surfaceEvalGlsl itself compiles cleanly alongside openpbr_bsdf.glsl
        const std::string evalTestShader =
            "#version 460\n#include \"openpbr_bsdf.glsl\"\n" + art.surfaceEvalGlsl + R"GLSL(
layout(location = 0) out vec4 outColor;
void main() {
    GpuOpenPBRMaterial m = eval_AllEightLobesOpenPBR();
    vec3 c = evalOpenPBRSimple(m, vec3(0,1,0), vec3(0,1,0), normalize(vec3(0.4,0.8,0.4)));
    outColor = vec4(c + evalOpenPBREmission(m, vec3(0,1,0), vec3(0,1,0)), 1.0);
}
)GLSL";
        ShaderCompiler::CompileResult evalRes = ShaderCompiler::compileGLSL(
            evalTestShader, Shader::Stage::Fragment, "surface_eval_check.frag",
            {getShaderSourceDir().string()}, false);
        INFO("surfaceEvalGlsl compile error: " << evalRes.errorMessage);
        REQUIRE(evalRes.success);
        verifySpirvModuleOnGpu(vkFixture.context, evalRes.spirvCode, "surface_eval_check.frag");
    }

    SECTION("UsdPreviewSurface translation compiled via VkShaderGenerator -> shaderc -> VkShaderModule") {
        UsdPreviewSurfaceParams usd{};
        usd.diffuseColor       = glm::vec3(0.12f, 0.45f, 0.78f);
        usd.metallic           = 0.15f;
        usd.roughness          = 0.24f;
        usd.clearcoat          = 0.8f;
        usd.clearcoatRoughness = 0.05f;
        usd.ior                = 1.52f;
        usd.emissiveColor      = glm::vec3(2.0f, 0.5f, 0.1f);

        MaterialCompiledArtifact art = compiler.compileFromUsdPreviewSurface(usd, "TranslatedUsdPreview");
        INFO("Error: " << art.errorMessage);
        REQUIRE(art.success);
        REQUIRE(art.hasValidSpirv());
        REQUIRE(art.hasExtractedOpenPBR);
        REQUIRE(art.extractedOpenPBR.sourceKind == MaterialSourceKind::UsdPreviewSurface);

        verifySpirvModuleOnGpu(vkFixture.context, art.vertexSpirv, "TranslatedUsdPreview.vert");
        verifySpirvModuleOnGpu(vkFixture.context, art.fragmentSpirv, "TranslatedUsdPreview.frag");
    }

    SECTION("Raw XML string compilation") {
        const std::string rawXml = R"XML(<?xml version="1.0"?>
<materialx version="1.39" colorspace="lin_rec709">
  <open_pbr_surface name="SR_InlineGold" type="surfaceshader">
    <input name="base_weight" type="float" value="1.0" />
    <input name="base_color" type="color3" value="1.0, 0.78, 0.34" />
    <input name="base_metalness" type="float" value="1.0" />
    <input name="specular_roughness" type="float" value="0.14" />
    <input name="thin_film_weight" type="float" value="0.35" />
    <input name="thin_film_thickness" type="float" value="0.55" />
    <input name="thin_film_ior" type="float" value="1.45" />
  </open_pbr_surface>
  <surfacematerial name="Mtlx_InlineGold" type="material">
    <input name="surfaceshader" type="surfaceshader" nodename="SR_InlineGold" />
  </surfacematerial>
</materialx>)XML";

        MaterialCompiledArtifact art = compiler.compileFromXmlString(rawXml, "Mtlx_InlineGold");
        INFO("Error: " << art.errorMessage);
        REQUIRE(art.success);
        REQUIRE(art.hasValidSpirv());
        REQUIRE(art.hasExtractedOpenPBR);
        REQUIRE(art.extractedOpenPBR.baseMetalness == Catch::Approx(1.0f));
        REQUIRE(art.extractedOpenPBR.thinFilmThickness == Catch::Approx(0.55f));

        verifySpirvModuleOnGpu(vkFixture.context, art.vertexSpirv, "InlineGold.vert");
        verifySpirvModuleOnGpu(vkFixture.context, art.fragmentSpirv, "InlineGold.frag");
    }

    SECTION("Textured OpenPBR nodegraph generation, reflection, and live VkShaderModule") {
        OpenPBRParams textured = makeAllEightLobesOpenPBR();
        textured.baseColorTex     = "textures/albedo.png";
        textured.metallicTex      = "textures/metallic.png";
        textured.roughnessTex     = "textures/roughness.png";
        textured.normalTex        = "textures/normal.png";
        textured.emissionTex      = "textures/emission.png";
        textured.coatRoughnessTex = "textures/coat_rough.png";
        textured.transmissionTex  = "textures/transmission.png";
        textured.opacityTex       = "textures/opacity.png";

        MaterialCompiledArtifact art = compiler.compileFromOpenPBR(textured, "TexturedOpenPBR");
        INFO("Textured OpenPBR error: " << art.errorMessage);
        REQUIRE(art.success);
        REQUIRE(art.hasValidSpirv());
        REQUIRE(art.samplerBindings.size() >= 8);
        REQUIRE(art.referencedTextures.size() >= 8);

        verifySpirvModuleOnGpu(vkFixture.context, art.vertexSpirv, "TexturedOpenPBR.vert");
        verifySpirvModuleOnGpu(vkFixture.context, art.fragmentSpirv, "TexturedOpenPBR.frag");
    }

    SECTION("Official ASWF MaterialX v1.39.6 OpenPbr examples (when source tree present)") {
        const fs::path examplesDir =
            getRepoRootDir() / "OpenUSD" / "deps" / "src" / "materialx-1.39.6" /
            "resources" / "Materials" / "Examples" / "OpenPbr";
        if (fs::is_directory(examplesDir)) {
            const std::vector<std::string> exampleFiles = {
                "open_pbr_carpaint.mtlx",
                "open_pbr_glass.mtlx",
                "open_pbr_velvet.mtlx",
                "open_pbr_soapbubble.mtlx",
                "open_pbr_aluminum_brushed.mtlx",
                "open_pbr_lightbulb.mtlx",
                "open_pbr_pearl.mtlx",
                "open_pbr_default.mtlx"
            };
            size_t compiledCount = 0;
            for (const auto& filename : exampleFiles) {
                const fs::path filePath = examplesDir / filename;
                if (!fs::exists(filePath)) {
                    continue;
                }
                MaterialCompiledArtifact art = compiler.compileFromFile(filePath);
                INFO("ASWF example " << filename << " error: " << art.errorMessage);
                REQUIRE(art.success);
                REQUIRE(art.hasValidSpirv());
                verifySpirvModuleOnGpu(vkFixture.context, art.vertexSpirv, filename + ".vert");
                verifySpirvModuleOnGpu(vkFixture.context, art.fragmentSpirv, filename + ".frag");
                ++compiledCount;
            }
            REQUIRE(compiledCount == 8);
        }
    }

    REQUIRE(vkFixture.context.getValidationErrorCount() == 0);
}

// ============================================================================
// 4. MaterialPipelineCache In-Memory & On-Disk SPIR-V Cache Verification
// ============================================================================

TEST_CASE("MaterialPipelineCache caches VkShaderModules in memory and persists SPIR-V on disk",
          "[material][cache][vulkan]") {
    MaterialXCompiler compiler;
    REQUIRE(compiler.initialize());

    usd_vk::test::ScopedVulkanTestContext vkFixture(256, 256, true, "mtlx_cache_test");
    SKIP_IF_NO_DISPLAY(vkFixture);
    REQUIRE(vkFixture.ready());

    TempDirGuard cacheDir("usd_vk_spv_cache");
    const fs::path mtlxPath = getDataDir() / "materials" / "procedural_showcase.mtlx";
    REQUIRE(fs::exists(mtlxPath));

    MaterialPipelineCache cache;
    REQUIRE(cache.initialize(vkFixture.context, cacheDir.path));

    // First request -> miss + compile + disk save
    const CachedMaterialShaders* first =
        cache.getOrCompileFromFile(vkFixture.context, compiler, mtlxPath, "Mtlx_ProceduralChecker");
    REQUIRE(first != nullptr);
    REQUIRE(first->valid());

    const std::vector<uint32_t> expectedVert = first->vertexSpirv;
    const std::vector<uint32_t> expectedFrag = first->fragmentSpirv;
    const std::string hashHex                = first->contentHashHex;

    REQUIRE(fs::exists(cacheDir.path / (hashHex + ".vert.spv")));
    REQUIRE(fs::exists(cacheDir.path / (hashHex + ".frag.spv")));

    MaterialCacheStats stats = cache.getStats();
    REQUIRE(stats.misses == 1);
    REQUIRE(stats.compilations == 1);
    REQUIRE(stats.memoryHits == 0);
    REQUIRE(stats.diskHits == 0);
    REQUIRE(stats.cachedEntries == 1);

    // Second request -> in-memory hit with identical shader modules & bytecode
    const CachedMaterialShaders* second =
        cache.getOrCompileFromFile(vkFixture.context, compiler, mtlxPath, "Mtlx_ProceduralChecker");
    REQUIRE(second == first);
    REQUIRE(second->vertexSpirv == expectedVert);
    REQUIRE(second->fragmentSpirv == expectedFrag);

    stats = cache.getStats();
    REQUIRE(stats.memoryHits == 1);
    REQUIRE(stats.compilations == 1);

    // Clear in-memory cache -> third request must hit ON-DISK SPIR-V cache with identical bytecode!
    cache.clearMemoryCache(vkFixture.context);
    REQUIRE(cache.getStats().cachedEntries == 0);

    const CachedMaterialShaders* fromDisk =
        cache.getOrCompileFromFile(vkFixture.context, compiler, mtlxPath, "Mtlx_ProceduralChecker");
    REQUIRE(fromDisk != nullptr);
    REQUIRE(fromDisk->valid());
    REQUIRE(fromDisk->vertexSpirv == expectedVert);
    REQUIRE(fromDisk->fragmentSpirv == expectedFrag);

    stats = cache.getStats();
    REQUIRE(stats.diskHits == 1);
    REQUIRE(stats.compilations == 1); // Zero recompilations!

    // Also verify programmatic OpenPBR caching hit
    OpenPBRParams p = makeAllEightLobesOpenPBR();
    const CachedMaterialShaders* p1 = cache.getOrCompileFromOpenPBR(vkFixture.context, compiler, p, "CachedPBR");
    REQUIRE(p1 != nullptr);
    REQUIRE(p1->valid());
    const CachedMaterialShaders* p2 = cache.getOrCompileFromOpenPBR(vkFixture.context, compiler, p, "CachedPBR");
    REQUIRE(p2 == p1);
    REQUIRE(cache.getStats().memoryHits == 2);

    // Also verify direct GLSL path through MaterialPipelineCache + ShaderCompiler
    const std::string simpleVert = R"GLSL(
#version 450
layout(location = 0) in vec3 inPos;
void main() { gl_Position = vec4(inPos, 1.0); }
)GLSL";
    const std::string simpleFrag = R"GLSL(
#version 450
layout(location = 0) out vec4 outColor;
void main() { outColor = vec4(0.2, 0.6, 0.9, 1.0); }
)GLSL";
    const CachedMaterialShaders* g1 =
        cache.getOrCompileFromGLSL(vkFixture.context, 0, "InlineGLSL", simpleVert, simpleFrag);
    REQUIRE(g1 != nullptr);
    REQUIRE(g1->valid());
    const CachedMaterialShaders* g2 =
        cache.getOrCompileFromGLSL(vkFixture.context, g1->contentHash, "InlineGLSL", simpleVert, simpleFrag);
    REQUIRE(g2 == g1);

    cache.cleanup(vkFixture.context);
    REQUIRE(!cache.isInitialized());
    REQUIRE(vkFixture.context.getValidationErrorCount() == 0);
}

// ============================================================================
// 5. TextureManager: GPU Upload, Mipmaps, PNG/HDR/EXR (fp16+fp32), Bindless, VMA Cleanup
// ============================================================================

TEST_CASE("TextureManager loads PNG, Radiance HDR, EXR fp16 & fp32 with mipmaps and bindless descriptors",
          "[material][texture][vulkan]") {
    usd_vk::test::ScopedVulkanTestContext vkFixture(256, 256, true, "texture_manager_test");
    SKIP_IF_NO_DISPLAY(vkFixture);
    REQUIRE(vkFixture.ready());

    TempDirGuard tmpDir("usd_vk_tex_assets");

    // 1. Write synthetic 32x32 PNG via stb_image_write
    const fs::path pngPath = tmpDir.path / "checker_32x32.png";
    {
        constexpr int kW = 32, kH = 32;
        std::vector<uint8_t> pixels(static_cast<size_t>(kW) * kH * 4u);
        for (int y = 0; y < kH; ++y) {
            for (int x = 0; x < kW; ++x) {
                const bool odd = (((x / 4) + (y / 4)) & 1) != 0;
                const size_t idx = (static_cast<size_t>(y) * kW + x) * 4u;
                pixels[idx + 0] = odd ? 230 : 40;
                pixels[idx + 1] = odd ? 180 : 90;
                pixels[idx + 2] = odd ? 60 : 210;
                pixels[idx + 3] = 255;
            }
        }
        REQUIRE(stbi_write_png(pngPath.string().c_str(), kW, kH, 4, pixels.data(), kW * 4) != 0);
    }

    // 2. Write synthetic 32x16 Radiance .hdr via stb_image_write (with >1.0 HDR sun peak)
    const fs::path hdrPath = tmpDir.path / "studio_env_32x16.hdr";
    {
        constexpr int kW = 32, kH = 16;
        std::vector<float> rgb(static_cast<size_t>(kW) * kH * 3u);
        for (int y = 0; y < kH; ++y) {
            for (int x = 0; x < kW; ++x) {
                const size_t idx = (static_cast<size_t>(y) * kW + x) * 3u;
                const bool sun = (x >= 14 && x <= 17 && y >= 2 && y <= 4);
                rgb[idx + 0] = sun ? 18.0f : 0.35f;
                rgb[idx + 1] = sun ? 15.0f : 0.42f;
                rgb[idx + 2] = sun ? 11.0f : 0.65f;
            }
        }
        REQUIRE(stbi_write_hdr(hdrPath.string().c_str(), kW, kH, 3, rgb.data()) != 0);
    }

    // 3. Write synthetic 16x16 EXR (fp16) and 16x16 EXR (fp32) via tinyexr SaveEXR
    const fs::path exr16Path = tmpDir.path / "env_half_16x16.exr";
    const fs::path exr32Path = tmpDir.path / "env_float_16x16.exr";
    {
        constexpr int kW = 16, kH = 16;
        std::vector<float> rgba(static_cast<size_t>(kW) * kH * 4u);
        for (int y = 0; y < kH; ++y) {
            for (int x = 0; x < kW; ++x) {
                const size_t idx = (static_cast<size_t>(y) * kW + x) * 4u;
                rgba[idx + 0] = 0.25f + 4.0f * (static_cast<float>(x) / static_cast<float>(kW));
                rgba[idx + 1] = 0.50f + 2.0f * (static_cast<float>(y) / static_cast<float>(kH));
                rgba[idx + 2] = 1.25f;
                rgba[idx + 3] = 1.0f;
            }
        }
        const char* err = nullptr;
        int ret16 = SaveEXR(rgba.data(), kW, kH, 4, 1, exr16Path.string().c_str(), &err);
        if (err) {
            INFO("SaveEXR fp16 error: " << err);
            FreeEXRErrorMessage(err);
            err = nullptr;
        }
        REQUIRE(ret16 == TINYEXR_SUCCESS);

        int ret32 = SaveEXR(rgba.data(), kW, kH, 4, 0, exr32Path.string().c_str(), &err);
        if (err) {
            INFO("SaveEXR fp32 error: " << err);
            FreeEXRErrorMessage(err);
            err = nullptr;
        }
        REQUIRE(ret32 == TINYEXR_SUCCESS);
    }

    TextureManager texMgr;
    REQUIRE(texMgr.initialize(vkFixture.context));

    // Verify 4 default fallback textures
    REQUIRE(texMgr.getDefaultWhiteSlot() == 0u);
    REQUIRE(texMgr.getDefaultNormalSlot() == 1u);
    REQUIRE(texMgr.getDefaultBlackSlot() == 2u);
    REQUIRE(texMgr.getDefaultEnvSlot() == 3u);
    REQUIRE(texMgr.getTextureCount() == 4u);

    const GpuTexture* whiteTex = texMgr.getTexture(texMgr.getDefaultWhiteSlot());
    REQUIRE(whiteTex != nullptr);
    REQUIRE(whiteTex->valid());
    REQUIRE(whiteTex->format == vk::Format::eR8G8B8A8Srgb);

    const GpuTexture* normalTex = texMgr.getTexture(texMgr.getDefaultNormalSlot());
    REQUIRE(normalTex != nullptr);
    REQUIRE(normalTex->valid());
    REQUIRE(normalTex->format == vk::Format::eR8G8B8A8Unorm);

    const GpuTexture* defaultEnv = texMgr.getTexture(texMgr.getDefaultEnvSlot());
    REQUIRE(defaultEnv != nullptr);
    REQUIRE(defaultEnv->valid());
    REQUIRE(defaultEnv->isHDR);
    REQUIRE(defaultEnv->format == vk::Format::eR16G16B16A16Sfloat);
    REQUIRE(defaultEnv->mipLevels == TextureManager::computeMipLevels(16, 8));

    // Load PNG as sRGB and as Linear (distinct formats & distinct slots, deduped on reload)
    TextureCreateParams srgbParams{};
    srgbParams.colorSpace      = TextureColorSpace::SRGB;
    srgbParams.generateMipmaps = true;
    const uint32_t pngSrgbSlot = texMgr.loadTexture(vkFixture.context, pngPath, srgbParams);
    REQUIRE(pngSrgbSlot != TextureManager::kInvalidSlot);
    const GpuTexture* pngSrgb = texMgr.getTexture(pngSrgbSlot);
    REQUIRE(pngSrgb != nullptr);
    REQUIRE(pngSrgb->format == vk::Format::eR8G8B8A8Srgb);
    REQUIRE(pngSrgb->isSRGB);
    REQUIRE(pngSrgb->width == 32);
    REQUIRE(pngSrgb->height == 32);
    REQUIRE(pngSrgb->mipLevels == 6); // 32 -> 16 -> 8 -> 4 -> 2 -> 1

    // Reloading identical path + params hits path deduplication cache
    REQUIRE(texMgr.loadTexture(vkFixture.context, pngPath, srgbParams) == pngSrgbSlot);

    TextureCreateParams linParams{};
    linParams.colorSpace      = TextureColorSpace::Linear;
    linParams.generateMipmaps = true;
    const uint32_t pngLinSlot = texMgr.loadTexture(vkFixture.context, pngPath, linParams);
    REQUIRE(pngLinSlot != TextureManager::kInvalidSlot);
    REQUIRE(pngLinSlot != pngSrgbSlot);
    const GpuTexture* pngLin = texMgr.getTexture(pngLinSlot);
    REQUIRE(pngLin != nullptr);
    REQUIRE(pngLin->format == vk::Format::eR8G8B8A8Unorm);
    REQUIRE(!pngLin->isSRGB);
    REQUIRE(pngLin->mipLevels == 6);

    // Load Radiance .hdr via loadEnvironmentHDR
    const uint32_t hdrSlot = texMgr.loadEnvironmentHDR(vkFixture.context, hdrPath, true, false);
    REQUIRE(hdrSlot != TextureManager::kInvalidSlot);
    const GpuTexture* hdrTex = texMgr.getTexture(hdrSlot);
    REQUIRE(hdrTex != nullptr);
    REQUIRE(hdrTex->valid());
    REQUIRE(hdrTex->isHDR);
    REQUIRE(hdrTex->format == vk::Format::eR16G16B16A16Sfloat);
    REQUIRE(hdrTex->width == 32);
    REQUIRE(hdrTex->height == 16);
    REQUIRE(hdrTex->mipLevels == 6);

    // Load EXR fp16 -> RGBA16F
    TextureCreateParams exr16Params{};
    exr16Params.colorSpace      = TextureColorSpace::Linear;
    exr16Params.generateMipmaps = true;
    exr16Params.preferFloat32   = false;
    const uint32_t exr16Slot = texMgr.loadTexture(vkFixture.context, exr16Path, exr16Params);
    REQUIRE(exr16Slot != TextureManager::kInvalidSlot);
    const GpuTexture* exr16Tex = texMgr.getTexture(exr16Slot);
    REQUIRE(exr16Tex != nullptr);
    REQUIRE(exr16Tex->valid());
    REQUIRE(exr16Tex->isHDR);
    REQUIRE(exr16Tex->format == vk::Format::eR16G16B16A16Sfloat);
    REQUIRE(exr16Tex->mipLevels == 5); // 16 -> 8 -> 4 -> 2 -> 1

    // Load EXR fp32 -> RGBA32F
    TextureCreateParams exr32Params{};
    exr32Params.colorSpace      = TextureColorSpace::Linear;
    exr32Params.generateMipmaps = true;
    exr32Params.preferFloat32   = true;
    const uint32_t exr32Slot = texMgr.loadTexture(vkFixture.context, exr32Path, exr32Params);
    REQUIRE(exr32Slot != TextureManager::kInvalidSlot);
    const GpuTexture* exr32Tex = texMgr.getTexture(exr32Slot);
    REQUIRE(exr32Tex != nullptr);
    REQUIRE(exr32Tex->valid());
    REQUIRE(exr32Tex->isHDR);
    REQUIRE(exr32Tex->format == vk::Format::eR32G32B32A32Sfloat);
    REQUIRE(exr32Tex->mipLevels == 5);

    // Export bindless descriptor infos & execute live vkUpdateDescriptorSets on RTX 3080
    constexpr uint32_t kBindlessCapacity = 16;
    std::vector<vk::DescriptorImageInfo> descInfos = texMgr.getDescriptorImageInfos(kBindlessCapacity);
    REQUIRE(descInfos.size() == kBindlessCapacity);
    for (const auto& di : descInfos) {
        REQUIRE(static_cast<bool>(di.imageView));
        REQUIRE(static_cast<bool>(di.sampler));
        REQUIRE(di.imageLayout == vk::ImageLayout::eShaderReadOnlyOptimal);
    }

    vk::Device device = vkFixture.context.getDevice();
    vk::DescriptorSetLayoutBinding binding{};
    binding.setBinding(0);
    binding.setDescriptorType(vk::DescriptorType::eCombinedImageSampler);
    binding.setDescriptorCount(kBindlessCapacity);
    binding.setStageFlags(vk::ShaderStageFlagBits::eFragment | vk::ShaderStageFlagBits::eCompute);

    vk::DescriptorSetLayoutCreateInfo dslInfo{};
    dslInfo.setBindingCount(1);
    dslInfo.setPBindings(&binding);
    vk::DescriptorSetLayout dsl;
    REQUIRE(device.createDescriptorSetLayout(&dslInfo, nullptr, &dsl) == vk::Result::eSuccess);

    vk::DescriptorPoolSize poolSize(vk::DescriptorType::eCombinedImageSampler, kBindlessCapacity);
    vk::DescriptorPoolCreateInfo poolInfo{};
    poolInfo.setMaxSets(1);
    poolInfo.setPoolSizeCount(1);
    poolInfo.setPPoolSizes(&poolSize);
    vk::DescriptorPool pool;
    REQUIRE(device.createDescriptorPool(&poolInfo, nullptr, &pool) == vk::Result::eSuccess);

    vk::DescriptorSetAllocateInfo allocInfo{};
    allocInfo.setDescriptorPool(pool);
    allocInfo.setDescriptorSetCount(1);
    allocInfo.setPSetLayouts(&dsl);
    vk::DescriptorSet set;
    REQUIRE(device.allocateDescriptorSets(&allocInfo, &set) == vk::Result::eSuccess);

    vk::WriteDescriptorSet write{};
    write.setDstSet(set);
    write.setDstBinding(0);
    write.setDstArrayElement(0);
    write.setDescriptorCount(kBindlessCapacity);
    write.setDescriptorType(vk::DescriptorType::eCombinedImageSampler);
    write.setPImageInfo(descInfos.data());
    device.updateDescriptorSets(1, &write, 0, nullptr);

    device.destroyDescriptorPool(pool);
    device.destroyDescriptorSetLayout(dsl);

    // Graceful failure on nonexistent texture path
    REQUIRE(texMgr.loadTexture(vkFixture.context, tmpDir.path / "does_not_exist.png") ==
            TextureManager::kInvalidSlot);

    // Clean VMA teardown with 0 leaks & 0 Vulkan validation errors
    texMgr.cleanup(vkFixture.context);
    REQUIRE(!texMgr.isInitialized());
    REQUIRE(texMgr.getTextureCount() == 0);
    REQUIRE(vkFixture.context.getValidationErrorCount() == 0);
}

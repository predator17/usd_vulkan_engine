#include <catch2/catch_all.hpp>

#include "material/material.hpp"
#include "material/materialx_compiler.hpp"
#include "material/openpbr_material.hpp"
#include "render/gi/gi_types.hpp"
#include "render/gi/temporal_upscaler.hpp"
#include "render/glfw_test_fixture.hpp"
#include "render/material_pipeline_cache.hpp"
#include "render/shader_compiler.hpp"
#include "render/texture_manager.hpp"
#include "render/vulkan_buffer.hpp"
#include "render/vulkan_context.hpp"

#include <glm/gtc/packing.hpp>
#include <stb_image_write.h>
#include <tinyexr.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <set>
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
        path = fs::temp_directory_path() / (prefix + "_" + std::to_string(stamp) + "_" + std::to_string(counter++));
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

fs::path findMaterialXOpenPbrExamplesDir() {
    const std::array<fs::path, 3> candidates = {
        getRepoRootDir() / "third_party" / "openusd" / "deps" / "src" / "materialx-1.39.6" / "resources" / "Materials" /
            "Examples" / "OpenPbr",
        getDataDir() / "external" / "materialx-resources" / "resources" / "Materials" / "Examples" / "OpenPbr",
        getRepoRootDir() / "OpenUSD" / "deps" / "src" / "materialx-1.39.6" / "resources" / "Materials" / "Examples" /
            "OpenPbr",
    };
    std::error_code ec;
    for (const auto& dir : candidates) {
        if (fs::is_directory(dir, ec) && !ec) {
            return dir;
        }
    }
    return {};
}

void verifySpirvModuleOnGpu(VulkanContext& ctx, const std::vector<uint32_t>& spirv, const std::string& label) {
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
    p.baseWeight = 0.95f;
    p.baseColor = glm::vec3(0.72f, 0.28f, 0.16f);
    p.baseDiffuseRoughness = 0.45f;
    p.baseMetalness = 0.35f;
    // 2. Specular
    p.specularWeight = 0.9f;
    p.specularColor = glm::vec3(0.95f, 0.92f, 0.88f);
    p.specularRoughness = 0.22f;
    p.specularIOR = 1.54f;
    p.specularAnisotropy = 0.4f;
    p.specularRotation = 0.25f;
    // 3. Transmission
    p.transmissionWeight = 0.25f;
    p.transmissionColor = glm::vec3(0.75f, 0.92f, 0.88f);
    p.transmissionDepth = 0.35f;
    // 4. Coat + Darkening
    p.coatWeight = 0.85f;
    p.coatColor = glm::vec3(0.98f, 0.95f, 0.90f);
    p.coatRoughness = 0.06f;
    p.coatIOR = 1.62f;
    p.coatDarkening = 0.9f;
    // 5. Fuzz / Sheen
    p.fuzzWeight = 0.30f;
    p.fuzzColor = glm::vec3(0.85f, 0.82f, 0.95f);
    p.fuzzRoughness = 0.60f;
    // 6. Thin-Film (in micrometers)
    p.thinFilmWeight = 0.70f;
    p.thinFilmThickness = 0.42f; // 420 nm = 0.42 um
    p.thinFilmIOR = 1.48f;
    // 7. Emission (linear HDR nits)
    p.emissionLuminance = 12.5f;
    p.emissionColor = glm::vec3(1.0f, 0.65f, 0.25f);
    // 8. Geometry
    p.opacity = 0.95f;
    p.thinWalled = false;
    p.normalScale = 1.2f;
    return p;
}

} // namespace

// ============================================================================
// 1. OpenPBR v1.1.2 CPU/GPU Contract & UsdPreviewSurface Translation
// ============================================================================

TEST_CASE("OpenPBR v1.1.2 GPU POD layout and packing", "[material][openpbr]") {
    REQUIRE(sizeof(GpuOpenPBRMaterial) == 304);
    REQUIRE(sizeof(GpuOpenPBRMaterial) % 16 == 0);
    REQUIRE(std::is_trivially_copyable_v<GpuOpenPBRMaterial>);
    REQUIRE(std::is_standard_layout_v<GpuOpenPBRMaterial>);

    // Default unbound texture slots must be -1
    GpuOpenPBRMaterial defaultGpu{};
    REQUIRE(defaultGpu.texIndices0 == glm::ivec4(-1, -1, -1, -1));
    REQUIRE(defaultGpu.texIndices1 == glm::ivec4(-1, -1, -1, -1));
    REQUIRE(defaultGpu.texIndices2 == glm::ivec4(-1, -1, -1, -1));

    OpenPBRParams params = makeAllEightLobesOpenPBR();
    params.thinWalled = true;
    params.hasProceduralGraph = true;
    params.coatRotation = 0.375f;
    params.transmissionDispersionScale = 0.6f;
    params.transmissionDispersionAbbe = 32.0f;
    params.transmissionScatter = glm::vec3(0.2f, 0.4f, 0.6f);
    params.transmissionScatterAnisotropy = 0.35f;
    params.subsurfaceRadiusScale = glm::vec3(1.2f, 0.6f, 0.3f);
    params.sourceKind = MaterialSourceKind::MaterialXGraph;

    OpenPBRTextureSlots slots{};
    slots.baseColorTex = 4;
    slots.normalTex = 5;
    slots.coatRoughnessTex = 6;
    slots.opacityTex = 7;
    slots.transmissionColorTex = 8;
    slots.specularColorTex = 9;
    slots.iorTex = 10;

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
    REQUIRE(packed.texIndices2 == glm::ivec4(8, 9, 10, -1));
    REQUIRE(packed.transmissionScatterAniso.x == Catch::Approx(0.2f));
    REQUIRE(packed.transmissionScatterAniso.w == Catch::Approx(0.35f));
    REQUIRE(packed.subsurfaceRadiusDispersion.x == Catch::Approx(1.2f));
    REQUIRE(packed.subsurfaceRadiusDispersion.w == Catch::Approx(0.6f));
    REQUIRE(packed.dispersionCoatRotFabric.x == Catch::Approx(32.0f));
    REQUIRE(packed.dispersionCoatRotFabric.y == Catch::Approx(0.375f));
    REQUIRE(packed.dispersionCoatRotFabric.z == Catch::Approx(0.0f));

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
        usd.diffuseColor = glm::vec3(0.95f, 0.64f, 0.54f);
        usd.metallic = 0.9f;
        usd.roughness = 0.18f;
        usd.clearcoat = 0.75f;
        usd.clearcoatRoughness = 0.04f;
        usd.ior = 1.52f;
        usd.emissiveColor = glm::vec3(20.0f, 10.0f, 5.0f);
        usd.diffuseColorTex = "textures/copper_albedo.png";
        usd.normalTex = "textures/copper_normal.png";

        OpenPBRParams p = translateUsdPreviewSurfaceToOpenPBR(usd);
        REQUIRE(p.sourceKind == MaterialSourceKind::UsdPreviewSurface);
        REQUIRE(p.baseColor.r == Catch::Approx(0.95f));
        REQUIRE(p.baseMetalness == Catch::Approx(0.9f));
        REQUIRE(p.specularRoughness == Catch::Approx(0.18f));
        REQUIRE(p.coatWeight == Catch::Approx(0.75f));
        REQUIRE(p.coatRoughness == Catch::Approx(0.04f));
        REQUIRE(p.coatIOR == Catch::Approx(1.52f));
        // HDR emission normalized from UsdPreviewSurface radiance into OpenPBR nits (* 100.0f)
        REQUIRE(p.emissionLuminance == Catch::Approx(2000.0f));
        REQUIRE(p.emissionColor.r == Catch::Approx(1.0f));
        REQUIRE(p.emissionColor.g == Catch::Approx(0.5f));
        REQUIRE(p.emissionColor.b == Catch::Approx(0.25f));
        REQUIRE(p.baseColorTex == "textures/copper_albedo.png");
        REQUIRE(p.normalTex == "textures/copper_normal.png");
    }

    SECTION("Specular workflow F0 -> dielectric IOR calibration") {
        UsdPreviewSurfaceParams usd{};
        usd.useSpecularWorkflow = true;
        usd.diffuseColor = glm::vec3(0.2f, 0.3f, 0.4f);
        // F0 = 0.04 corresponds closely to IOR = 1.5
        usd.specularColor = glm::vec3(0.04f, 0.04f, 0.04f);
        usd.roughness = 0.25f;

        OpenPBRParams p = translateUsdPreviewSurfaceToOpenPBR(usd);
        REQUIRE(p.baseMetalness == Catch::Approx(0.0f));
        REQUIRE(p.specularWeight == Catch::Approx(1.0f));
        REQUIRE(p.specularIOR == Catch::Approx(1.5f).margin(0.01f));
        REQUIRE(p.specularColor.r == Catch::Approx(1.0f));
    }

    SECTION("Transparent mode to transmission weight mapping") {
        UsdPreviewSurfaceParams usd{};
        usd.opacity = 0.2f;
        usd.ior = 1.5f;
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

    ShaderCompiler::CompileResult rqRes = ShaderCompiler::compileGLSL(rayQueryHarness, Shader::Stage::Compute,
                                                                      "openpbr_rayquery_harness.comp", includes, false);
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

    const std::vector<std::string> expectedMaterials = {"Mtlx_ProceduralChecker", "Mtlx_FractalNoiseMarble",
                                                        "Mtlx_NormalPerturbedBrushed", "Mtlx_LayeredPatinaCopper"};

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

TEST_CASE(
    "MaterialX v1.39.6 compiles programmatic 8-lobe OpenPBR, UsdPreviewSurface, raw XML, and ASWF OpenPbr examples",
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
            evalTestShader, Shader::Stage::Fragment, "surface_eval_check.frag", {getShaderSourceDir().string()}, false);
        INFO("surfaceEvalGlsl compile error: " << evalRes.errorMessage);
        REQUIRE(evalRes.success);
        verifySpirvModuleOnGpu(vkFixture.context, evalRes.spirvCode, "surface_eval_check.frag");
    }

    SECTION("UsdPreviewSurface translation compiled via VkShaderGenerator -> shaderc -> VkShaderModule") {
        UsdPreviewSurfaceParams usd{};
        usd.diffuseColor = glm::vec3(0.12f, 0.45f, 0.78f);
        usd.metallic = 0.15f;
        usd.roughness = 0.24f;
        usd.clearcoat = 0.8f;
        usd.clearcoatRoughness = 0.05f;
        usd.ior = 1.52f;
        usd.emissiveColor = glm::vec3(2.0f, 0.5f, 0.1f);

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
        textured.baseColorTex = "textures/albedo.png";
        textured.metallicTex = "textures/metallic.png";
        textured.roughnessTex = "textures/roughness.png";
        textured.normalTex = "textures/normal.png";
        textured.emissionTex = "textures/emission.png";
        textured.coatRoughnessTex = "textures/coat_rough.png";
        textured.transmissionTex = "textures/transmission.png";
        textured.opacityTex = "textures/opacity.png";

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
        const fs::path examplesDir = findMaterialXOpenPbrExamplesDir();
        if (examplesDir.empty()) {
            SKIP("MaterialX v1.39.6 Examples/OpenPbr directory not present on host");
        }
        const std::vector<std::string> exampleFiles = {"open_pbr_carpaint.mtlx",
                                                       "open_pbr_glass.mtlx",
                                                       "open_pbr_velvet.mtlx",
                                                       "open_pbr_soapbubble.mtlx",
                                                       "open_pbr_aluminum_brushed.mtlx",
                                                       "open_pbr_lightbulb.mtlx",
                                                       "open_pbr_pearl.mtlx",
                                                       "open_pbr_default.mtlx"};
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
    const std::string hashHex = first->contentHashHex;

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
    srgbParams.colorSpace = TextureColorSpace::SRGB;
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
    linParams.colorSpace = TextureColorSpace::Linear;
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
    exr16Params.colorSpace = TextureColorSpace::Linear;
    exr16Params.generateMipmaps = true;
    exr16Params.preferFloat32 = false;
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
    exr32Params.colorSpace = TextureColorSpace::Linear;
    exr32Params.generateMipmaps = true;
    exr32Params.preferFloat32 = true;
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
    REQUIRE(texMgr.loadTexture(vkFixture.context, tmpDir.path / "does_not_exist.png") == TextureManager::kInvalidSlot);

    // Clean VMA teardown with 0 leaks & 0 Vulkan validation errors
    texMgr.cleanup(vkFixture.context);
    REQUIRE(!texMgr.isInitialized());
    REQUIRE(texMgr.getTextureCount() == 0);
    REQUIRE(vkFixture.context.getValidationErrorCount() == 0);
}

// ============================================================================
// 6. Wave 2B: BC7 / BC6H Direct Streaming (DDS DX10 & KTX2), UDIM & VRAM Budget
// ============================================================================

namespace {

void writeBitsLE(std::array<uint8_t, 16>& dst, uint32_t bitOffset, uint32_t bitCount, uint32_t value) {
    for (uint32_t i = 0; i < bitCount; ++i) {
        if ((value >> i) & 1u) {
            const uint32_t pos = bitOffset + i;
            dst[pos / 8u] |= static_cast<uint8_t>(1u << (pos % 8u));
        }
    }
}

// Encode a valid solid-color BC7 Mode 6 4x4 block (exact 7-bit endpoints + 1-bit P-bit = 8-bit RGBA)
std::array<uint8_t, 16> makeSolidBC7Mode6Block(uint8_t r7, uint8_t g7, uint8_t b7, uint8_t a7, uint8_t pBit) {
    std::array<uint8_t, 16> blk{};
    writeBitsLE(blk, 0, 7, 0x40u); // Mode 6: 0b1000000
    writeBitsLE(blk, 7, 7, r7);
    writeBitsLE(blk, 14, 7, r7);
    writeBitsLE(blk, 21, 7, g7);
    writeBitsLE(blk, 28, 7, g7);
    writeBitsLE(blk, 35, 7, b7);
    writeBitsLE(blk, 42, 7, b7);
    writeBitsLE(blk, 49, 7, a7);
    writeBitsLE(blk, 56, 7, a7);
    writeBitsLE(blk, 63, 1, pBit);
    writeBitsLE(blk, 64, 1, pBit);
    // Remaining 63 index bits = 0 -> every texel decodes cleanly to endpoint 0
    return blk;
}

// Encode a valid solid-color BC6H UF16 Mode 11 (5-bit mode 0b00011, 10-bit untransformed endpoints)
std::array<uint8_t, 16> makeSolidBC6HMode11Block(uint16_t r10, uint16_t g10, uint16_t b10) {
    std::array<uint8_t, 16> blk{};
    writeBitsLE(blk, 0, 5, 0x03u); // Mode 11 (1 subset, 10-bit raw endpoints, no delta)
    writeBitsLE(blk, 5, 10, r10);
    writeBitsLE(blk, 15, 10, g10);
    writeBitsLE(blk, 25, 10, b10);
    writeBitsLE(blk, 35, 10, r10);
    writeBitsLE(blk, 45, 10, g10);
    writeBitsLE(blk, 55, 10, b10);
    // Remaining 63 index bits = 0 -> every texel decodes to (r10, g10, b10) HDR half-float
    return blk;
}

void appendU32LE(std::vector<uint8_t>& buf, uint32_t v) {
    const size_t off = buf.size();
    buf.resize(off + 4u);
    std::memcpy(buf.data() + off, &v, 4u);
}

void appendU64LE(std::vector<uint8_t>& buf, uint64_t v) {
    const size_t off = buf.size();
    buf.resize(off + 8u);
    std::memcpy(buf.data() + off, &v, 8u);
}

std::vector<uint8_t> buildSyntheticDdsDx10(uint32_t width, uint32_t height, uint32_t mipCount, uint32_t dxgiFormat,
                                           const std::array<uint8_t, 16>& blockPattern) {
    std::vector<uint8_t> out;
    out.reserve(148u + 4096u);

    // 4-byte magic "DDS "
    appendU32LE(out, 0x20534444u);
    // 124-byte DDS_HEADER
    appendU32LE(out, 124u);                                               // dwSize
    appendU32LE(out, 0x1u | 0x2u | 0x4u | 0x1000u | 0x20000u | 0x80000u); // dwFlags
    appendU32LE(out, height);                                             // dwHeight
    appendU32LE(out, width);                                              // dwWidth
    appendU32LE(out, ((width + 3u) / 4u) * ((height + 3u) / 4u) * 16u);   // dwPitchOrLinearSize
    appendU32LE(out, 1u);                                                 // dwDepth
    appendU32LE(out, mipCount);                                           // dwMipMapCount
    for (int i = 0; i < 11; ++i)
        appendU32LE(out, 0u); // dwReserved1[11]
    // 32-byte DDS_PIXELFORMAT
    appendU32LE(out, 32u);         // dwSize
    appendU32LE(out, 0x4u);        // DDPF_FOURCC
    appendU32LE(out, 0x30315844u); // "DX10"
    for (int i = 0; i < 5; ++i)
        appendU32LE(out, 0u);
    // Caps + Reserved2
    appendU32LE(out, 0x401008u); // dwCaps (TEXTURE | MIPMAP | COMPLEX)
    for (int i = 0; i < 4; ++i)
        appendU32LE(out, 0u);
    // 20-byte DDS_HEADER_DXT10
    appendU32LE(out, dxgiFormat);
    appendU32LE(out, 3u); // DDS_DIMENSION_TEXTURE2D
    appendU32LE(out, 0u); // miscFlag
    appendU32LE(out, 1u); // arraySize
    appendU32LE(out, 0u); // miscFlags2

    uint32_t mw = width;
    uint32_t mh = height;
    for (uint32_t m = 0; m < mipCount; ++m) {
        const uint32_t bx = (mw + 3u) / 4u;
        const uint32_t by = (mh + 3u) / 4u;
        for (uint32_t b = 0; b < bx * by; ++b) {
            out.insert(out.end(), blockPattern.begin(), blockPattern.end());
        }
        mw = std::max(1u, mw >> 1u);
        mh = std::max(1u, mh >> 1u);
    }
    return out;
}

std::vector<uint8_t> buildSyntheticKtx2(uint32_t width, uint32_t height, uint32_t mipCount, vk::Format vkFormat,
                                        const std::array<uint8_t, 16>& blockPattern) {
    std::vector<uint8_t> out;
    const std::array<uint8_t, 12> kMagic = {0xABu, 0x4Bu, 0x54u, 0x58u, 0x20u, 0x32u,
                                            0x30u, 0xBBu, 0x0Du, 0x0Au, 0x1Au, 0x0Au};
    out.insert(out.end(), kMagic.begin(), kMagic.end());

    // Header (68 bytes -> total 80 bytes)
    appendU32LE(out, static_cast<uint32_t>(vkFormat)); // vkFormat
    appendU32LE(out, 1u);                              // typeSize
    appendU32LE(out, width);                           // pixelWidth
    appendU32LE(out, height);                          // pixelHeight
    appendU32LE(out, 0u);                              // pixelDepth (2D)
    appendU32LE(out, 0u);                              // layerCount
    appendU32LE(out, 1u);                              // faceCount
    appendU32LE(out, mipCount);                        // levelCount
    appendU32LE(out, 0u);                              // supercompressionScheme (None)
    // DFD/KVD/SGD offsets & lengths (all 0)
    appendU32LE(out, 0u);
    appendU32LE(out, 0u);
    appendU32LE(out, 0u);
    appendU32LE(out, 0u);
    appendU64LE(out, 0u);
    appendU64LE(out, 0u);

    // Precompute mip payload sizes & offsets (aligned to 16 bytes after level index)
    const uint64_t indexEnd = 80ull + static_cast<uint64_t>(mipCount) * 24ull;
    uint64_t dataCursor = (indexEnd + 15ull) & ~15ull;

    std::vector<uint64_t> offsets(mipCount);
    std::vector<uint64_t> lengths(mipCount);
    uint32_t mw = width;
    uint32_t mh = height;
    for (uint32_t m = 0; m < mipCount; ++m) {
        const uint64_t bytes = static_cast<uint64_t>((mw + 3u) / 4u) * static_cast<uint64_t>((mh + 3u) / 4u) * 16ull;
        offsets[m] = dataCursor;
        lengths[m] = bytes;
        dataCursor += bytes;
        mw = std::max(1u, mw >> 1u);
        mh = std::max(1u, mh >> 1u);
    }

    for (uint32_t m = 0; m < mipCount; ++m) {
        appendU64LE(out, offsets[m]);
        appendU64LE(out, lengths[m]);
        appendU64LE(out, lengths[m]);
    }
    while (out.size() < offsets[0]) {
        out.push_back(0u);
    }
    for (uint32_t m = 0; m < mipCount; ++m) {
        const size_t blockCount = static_cast<size_t>(lengths[m] / 16ull);
        for (size_t b = 0; b < blockCount; ++b) {
            out.insert(out.end(), blockPattern.begin(), blockPattern.end());
        }
    }
    return out;
}

// Helper: sample a GPU texture at UV (0.5, 0.5) using a tiny compute shader and read back RGBA32F
glm::vec4 sampleTextureOnGpu(VulkanContext& ctx, const GpuTexture& tex) {
    const std::string compSrc = R"GLSL(
#version 460
layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;
layout(set = 0, binding = 0) uniform sampler2D uTex;
layout(std430, set = 0, binding = 1) writeonly buffer OutBuf { vec4 result; };
void main() {
    result = textureLod(uTex, vec2(0.5, 0.5), 0.0);
}
)GLSL";
    auto compiled = ShaderCompiler::compileGLSL(compSrc, Shader::Stage::Compute, "sample_bc_test.comp", {}, false);
    REQUIRE(compiled.success);

    vk::Device dev = ctx.getDevice();
    vk::ShaderModuleCreateInfo smci{{}, compiled.spirvCode.size() * sizeof(uint32_t), compiled.spirvCode.data()};
    vk::ShaderModule sm;
    REQUIRE(dev.createShaderModule(&smci, nullptr, &sm) == vk::Result::eSuccess);

    std::array<vk::DescriptorSetLayoutBinding, 2> bindings = {{
        {0, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
        {1, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
    }};
    vk::DescriptorSetLayoutCreateInfo dslInfo{{}, static_cast<uint32_t>(bindings.size()), bindings.data()};
    vk::DescriptorSetLayout dsl;
    REQUIRE(dev.createDescriptorSetLayout(&dslInfo, nullptr, &dsl) == vk::Result::eSuccess);

    vk::PipelineLayoutCreateInfo plInfo{{}, 1, &dsl};
    vk::PipelineLayout pl;
    REQUIRE(dev.createPipelineLayout(&plInfo, nullptr, &pl) == vk::Result::eSuccess);

    vk::ComputePipelineCreateInfo cpci{};
    cpci.setStage(vk::PipelineShaderStageCreateInfo{{}, vk::ShaderStageFlagBits::eCompute, sm, "main"});
    cpci.setLayout(pl);
    auto [pRes, pipe] = dev.createComputePipeline(nullptr, cpci);
    dev.destroyShaderModule(sm);
    REQUIRE(pRes == vk::Result::eSuccess);

    VulkanBuffer outBuf;
    REQUIRE(outBuf.createVma(ctx, sizeof(glm::vec4),
                             vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferSrc,
                             VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE));

    std::array<vk::DescriptorPoolSize, 2> poolSizes = {{
        {vk::DescriptorType::eCombinedImageSampler, 1},
        {vk::DescriptorType::eStorageBuffer, 1},
    }};
    vk::DescriptorPoolCreateInfo poolInfo{{}, 1, static_cast<uint32_t>(poolSizes.size()), poolSizes.data()};
    vk::DescriptorPool pool;
    REQUIRE(dev.createDescriptorPool(&poolInfo, nullptr, &pool) == vk::Result::eSuccess);

    vk::DescriptorSetAllocateInfo allocInfo{pool, 1, &dsl};
    vk::DescriptorSet dset;
    REQUIRE(dev.allocateDescriptorSets(&allocInfo, &dset) == vk::Result::eSuccess);

    vk::DescriptorImageInfo imgInfo{tex.sampler, tex.view, vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::DescriptorBufferInfo bufInfo{outBuf.getBuffer(), 0, sizeof(glm::vec4)};
    std::array<vk::WriteDescriptorSet, 2> writes{};
    writes[0]
        .setDstSet(dset)
        .setDstBinding(0)
        .setDescriptorCount(1)
        .setDescriptorType(vk::DescriptorType::eCombinedImageSampler)
        .setPImageInfo(&imgInfo);
    writes[1]
        .setDstSet(dset)
        .setDstBinding(1)
        .setDescriptorCount(1)
        .setDescriptorType(vk::DescriptorType::eStorageBuffer)
        .setPBufferInfo(&bufInfo);
    dev.updateDescriptorSets(static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);

    vk::CommandBuffer cmd = ctx.beginSingleTimeCommands();
    REQUIRE(static_cast<bool>(cmd));
    cmd.bindPipeline(vk::PipelineBindPoint::eCompute, pipe);
    cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, pl, 0, 1, &dset, 0, nullptr);
    cmd.dispatch(1, 1, 1);
    REQUIRE(ctx.endSingleTimeCommands(cmd));

    glm::vec4 sampled(0.0f);
    REQUIRE(outBuf.readback(ctx, &sampled, sizeof(glm::vec4)));

    outBuf.cleanup(ctx);
    dev.destroyDescriptorPool(pool);
    dev.destroyPipeline(pipe);
    dev.destroyPipelineLayout(pl);
    dev.destroyDescriptorSetLayout(dsl);
    return sampled;
}

// Reusable compute shader reader that samples every texel center of a GPU texture mip level
class GpuTextureGridReader {
public:
    bool initialize(VulkanContext& ctx) {
        const std::string compSrc = R"GLSL(
#version 460
layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;
layout(set = 0, binding = 0) uniform sampler2D uTex;
layout(std430, set = 0, binding = 1) writeonly buffer OutBuf { vec4 texels[]; };
layout(push_constant) uniform Push {
    uint width;
    uint height;
    float lod;
} pc;
void main() {
    uint x = gl_GlobalInvocationID.x;
    uint y = gl_GlobalInvocationID.y;
    if (x < pc.width && y < pc.height) {
        vec2 uv = (vec2(float(x), float(y)) + vec2(0.5)) / vec2(float(pc.width), float(pc.height));
        texels[y * pc.width + x] = textureLod(uTex, uv, pc.lod);
    }
}
)GLSL";
        auto compiled =
            ShaderCompiler::compileGLSL(compSrc, Shader::Stage::Compute, "sample_tex_grid_test.comp", {}, false);
        if (!compiled.success) {
            return false;
        }

        m_device = ctx.getDevice();
        vk::ShaderModuleCreateInfo smci{{}, compiled.spirvCode.size() * sizeof(uint32_t), compiled.spirvCode.data()};
        vk::ShaderModule sm;
        if (m_device.createShaderModule(&smci, nullptr, &sm) != vk::Result::eSuccess) {
            return false;
        }

        const std::array<vk::DescriptorSetLayoutBinding, 2> bindings = {{
            {0, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {1, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
        }};
        vk::DescriptorSetLayoutCreateInfo dslInfo{{}, static_cast<uint32_t>(bindings.size()), bindings.data()};
        if (m_device.createDescriptorSetLayout(&dslInfo, nullptr, &m_dsl) != vk::Result::eSuccess) {
            m_device.destroyShaderModule(sm);
            return false;
        }

        vk::PushConstantRange pcRange{vk::ShaderStageFlagBits::eCompute, 0u, 12u};
        vk::PipelineLayoutCreateInfo plInfo{{}, 1u, &m_dsl, 1u, &pcRange};
        if (m_device.createPipelineLayout(&plInfo, nullptr, &m_layout) != vk::Result::eSuccess) {
            m_device.destroyShaderModule(sm);
            cleanup();
            return false;
        }

        vk::ComputePipelineCreateInfo cpci{};
        cpci.setStage(vk::PipelineShaderStageCreateInfo{{}, vk::ShaderStageFlagBits::eCompute, sm, "main"});
        cpci.setLayout(m_layout);
        auto [pRes, pipe] = m_device.createComputePipeline(nullptr, cpci);
        m_device.destroyShaderModule(sm);
        if (pRes != vk::Result::eSuccess) {
            cleanup();
            return false;
        }
        m_pipeline = pipe;

        const std::array<vk::DescriptorPoolSize, 2> poolSizes = {{
            {vk::DescriptorType::eCombinedImageSampler, 1u},
            {vk::DescriptorType::eStorageBuffer, 1u},
        }};
        vk::DescriptorPoolCreateInfo poolInfo{{}, 1u, static_cast<uint32_t>(poolSizes.size()), poolSizes.data()};
        if (m_device.createDescriptorPool(&poolInfo, nullptr, &m_pool) != vk::Result::eSuccess) {
            cleanup();
            return false;
        }
        return true;
    }

    std::vector<glm::vec4> readMip(VulkanContext& ctx, const GpuTexture& tex, uint32_t mipLevel = 0u) {
        const uint32_t mipW = std::max(1u, tex.width >> mipLevel);
        const uint32_t mipH = std::max(1u, tex.height >> mipLevel);
        const size_t texelCount = static_cast<size_t>(mipW) * static_cast<size_t>(mipH);
        const vk::DeviceSize byteSize = static_cast<vk::DeviceSize>(texelCount * sizeof(glm::vec4));

        VulkanBuffer outBuf;
        REQUIRE(outBuf.createVma(ctx, byteSize,
                                 vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferSrc,
                                 VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE));

        m_device.resetDescriptorPool(m_pool);
        vk::DescriptorSetAllocateInfo allocInfo{m_pool, 1u, &m_dsl};
        vk::DescriptorSet dset;
        REQUIRE(m_device.allocateDescriptorSets(&allocInfo, &dset) == vk::Result::eSuccess);

        vk::DescriptorImageInfo imgInfo{tex.sampler, tex.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        vk::DescriptorBufferInfo bufInfo{outBuf.getBuffer(), 0u, byteSize};
        std::array<vk::WriteDescriptorSet, 2> writes{};
        writes[0]
            .setDstSet(dset)
            .setDstBinding(0u)
            .setDescriptorCount(1u)
            .setDescriptorType(vk::DescriptorType::eCombinedImageSampler)
            .setPImageInfo(&imgInfo);
        writes[1]
            .setDstSet(dset)
            .setDstBinding(1u)
            .setDescriptorCount(1u)
            .setDescriptorType(vk::DescriptorType::eStorageBuffer)
            .setPBufferInfo(&bufInfo);
        m_device.updateDescriptorSets(static_cast<uint32_t>(writes.size()), writes.data(), 0u, nullptr);

        struct PushData {
            uint32_t width;
            uint32_t height;
            float lod;
        } pc{mipW, mipH, static_cast<float>(mipLevel)};

        vk::CommandBuffer cmd = ctx.beginSingleTimeCommands();
        REQUIRE(static_cast<bool>(cmd));
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, m_pipeline);
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, m_layout, 0u, 1u, &dset, 0u, nullptr);
        cmd.pushConstants(m_layout, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(PushData), &pc);
        cmd.dispatch(mipW, mipH, 1u);

        vk::BufferMemoryBarrier barrier{};
        barrier.setSrcAccessMask(vk::AccessFlagBits::eShaderWrite)
            .setDstAccessMask(vk::AccessFlagBits::eTransferRead)
            .setSrcQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED)
            .setDstQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED)
            .setBuffer(outBuf.getBuffer())
            .setOffset(0u)
            .setSize(byteSize);
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eTransfer, {}, 0u,
                            nullptr, 1u, &barrier, 0u, nullptr);
        REQUIRE(ctx.endSingleTimeCommands(cmd));

        std::vector<glm::vec4> out(texelCount, glm::vec4(0.0f));
        REQUIRE(outBuf.readback(ctx, out.data(), static_cast<size_t>(byteSize)));
        outBuf.cleanup(ctx);
        return out;
    }

    void cleanup() {
        if (!m_device) {
            return;
        }
        if (m_pool) {
            m_device.destroyDescriptorPool(m_pool);
            m_pool = vk::DescriptorPool();
        }
        if (m_pipeline) {
            m_device.destroyPipeline(m_pipeline);
            m_pipeline = vk::Pipeline();
        }
        if (m_layout) {
            m_device.destroyPipelineLayout(m_layout);
            m_layout = vk::PipelineLayout();
        }
        if (m_dsl) {
            m_device.destroyDescriptorSetLayout(m_dsl);
            m_dsl = vk::DescriptorSetLayout();
        }
        m_device = vk::Device();
    }

    ~GpuTextureGridReader() { cleanup(); }

private:
    vk::Device m_device;
    vk::DescriptorSetLayout m_dsl;
    vk::PipelineLayout m_layout;
    vk::Pipeline m_pipeline;
    vk::DescriptorPool m_pool;
};

bool writeSingleChannelScalarExr(const fs::path& path, int width, int height, const std::vector<float>& plane,
                                 bool saveAsHalf) {
    if (width <= 0 || height <= 0 || plane.size() != static_cast<size_t>(width) * static_cast<size_t>(height)) {
        return false;
    }

    EXRHeader header{};
    InitEXRHeader(&header);
    EXRImage image{};
    InitEXRImage(&image);

    float* ptr = const_cast<float*>(plane.data());
    image.num_channels = 1;
    image.width = width;
    image.height = height;
    image.images = reinterpret_cast<unsigned char**>(&ptr);

    EXRChannelInfo chInfo{};
    std::memcpy(chInfo.name, "rgb.R", 6u);
    int pixelType = TINYEXR_PIXELTYPE_FLOAT;
    int reqPixelType = saveAsHalf ? TINYEXR_PIXELTYPE_HALF : TINYEXR_PIXELTYPE_FLOAT;

    header.num_channels = 1;
    header.channels = &chInfo;
    header.pixel_types = &pixelType;
    header.requested_pixel_types = &reqPixelType;
    header.compression_type = TINYEXR_COMPRESSIONTYPE_ZIP;

    const char* err = nullptr;
    const int ret = SaveEXRImageToFile(&image, &header, path.string().c_str(), &err);
    if (err) {
        FreeEXRErrorMessage(err);
    }
    return ret == TINYEXR_SUCCESS;
}

float srgbDecodeChannel(float s) {
    return (s <= 0.04045f) ? (s / 12.92f) : std::pow((s + 0.055f) / 1.055f, 2.4f);
}

float srgbEncodeChannel(float c) {
    c = std::clamp(c, 0.0f, 1.0f);
    return (c <= 0.0031308f) ? (12.92f * c) : (1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f);
}

} // namespace

TEST_CASE("TextureManager streams BC7/BC6H DDS DX10 & KTX2 directly to GPU and samples cleanly",
          "[material][texture][bc7][bc6h][vulkan]") {
    usd_vk::test::ScopedVulkanTestContext vkFixture(256, 256, true, "bc7_bc6h_stream_test");
    SKIP_IF_NO_DISPLAY(vkFixture);
    REQUIRE(vkFixture.ready());

    TextureManager texMgr;
    REQUIRE(texMgr.initialize(vkFixture.context));

    // 1. Synthetic DDS DX10 BC7 UNORM (linear) & BC7 SRGB, 32x32 with 6 mip levels (down to 1x1)
    const auto bc7Block = makeSolidBC7Mode6Block(100, 50, 20, 127, 1);         // RGBA8 ~(201, 101, 41, 255)
    const auto ddsBc7Linear = buildSyntheticDdsDx10(32, 32, 6, 98u, bc7Block); // DXGI_FORMAT_BC7_UNORM
    const auto ddsBc7Srgb = buildSyntheticDdsDx10(32, 32, 6, 99u, bc7Block);   // DXGI_FORMAT_BC7_UNORM_SRGB

    const uint32_t bc7LinSlot = texMgr.loadCompressedFromMemory(vkFixture.context, "synth_bc7_lin.dds",
                                                                ddsBc7Linear.data(), ddsBc7Linear.size());
    REQUIRE(bc7LinSlot != TextureManager::kInvalidSlot);
    const GpuTexture* bc7Lin = texMgr.getTexture(bc7LinSlot);
    REQUIRE(bc7Lin != nullptr);
    REQUIRE(bc7Lin->valid());
    REQUIRE(bc7Lin->isCompressed);
    REQUIRE(!bc7Lin->isSRGB);
    REQUIRE(!bc7Lin->isHDR);
    REQUIRE(bc7Lin->format == vk::Format::eBc7UnormBlock);
    REQUIRE(bc7Lin->width == 32u);
    REQUIRE(bc7Lin->height == 32u);
    REQUIRE(bc7Lin->mipLevels == 6u);

    const uint32_t bc7SrgbSlot =
        texMgr.loadCompressedFromMemory(vkFixture.context, "synth_bc7_srgb.dds", ddsBc7Srgb.data(), ddsBc7Srgb.size());
    REQUIRE(bc7SrgbSlot != TextureManager::kInvalidSlot);
    const GpuTexture* bc7Srgb = texMgr.getTexture(bc7SrgbSlot);
    REQUIRE(bc7Srgb != nullptr);
    REQUIRE(bc7Srgb->valid());
    REQUIRE(bc7Srgb->isCompressed);
    REQUIRE(bc7Srgb->isSRGB);
    REQUIRE(bc7Srgb->format == vk::Format::eBc7SrgbBlock);
    REQUIRE(bc7Srgb->mipLevels == 6u);

    // 2. Synthetic DDS DX10 BC6H UF16 (HDR float > 1.0), 16x16 with 5 mip levels
    const auto bc6hBlock = makeSolidBC6HMode11Block(560u, 512u, 480u);
    const auto ddsBc6h = buildSyntheticDdsDx10(16, 16, 5, 95u, bc6hBlock); // DXGI_FORMAT_BC6H_UF16

    const uint32_t bc6hSlot =
        texMgr.loadCompressedFromMemory(vkFixture.context, "synth_bc6h_hdr.dds", ddsBc6h.data(), ddsBc6h.size());
    REQUIRE(bc6hSlot != TextureManager::kInvalidSlot);
    const GpuTexture* bc6hTex = texMgr.getTexture(bc6hSlot);
    REQUIRE(bc6hTex != nullptr);
    REQUIRE(bc6hTex->valid());
    REQUIRE(bc6hTex->isCompressed);
    REQUIRE(bc6hTex->isHDR);
    REQUIRE(bc6hTex->format == vk::Format::eBc6HUfloatBlock);
    REQUIRE(bc6hTex->width == 16u);
    REQUIRE(bc6hTex->height == 16u);
    REQUIRE(bc6hTex->mipLevels == 5u);

    // 3. Synthetic KTX2 BC7 SRGB, 32x32 with 6 mip levels (memory AND on-disk auto-detection via loadTexture)
    const auto ktx2Bc7 = buildSyntheticKtx2(32, 32, 6, vk::Format::eBc7SrgbBlock, bc7Block);
    const uint32_t ktx2Slot =
        texMgr.loadCompressedFromMemory(vkFixture.context, "synth_bc7_srgb.ktx2", ktx2Bc7.data(), ktx2Bc7.size());
    REQUIRE(ktx2Slot != TextureManager::kInvalidSlot);
    const GpuTexture* ktx2Tex = texMgr.getTexture(ktx2Slot);
    REQUIRE(ktx2Tex != nullptr);
    REQUIRE(ktx2Tex->valid());
    REQUIRE(ktx2Tex->isCompressed);
    REQUIRE(ktx2Tex->isSRGB);
    REQUIRE(ktx2Tex->format == vk::Format::eBc7SrgbBlock);
    REQUIRE(ktx2Tex->mipLevels == 6u);

    // Also verify on-disk .dds & .ktx2 auto-detection via loadTexture()
    TempDirGuard diskDir("usd_vk_bc_disk");
    const fs::path ddsDiskPath = diskDir.path / "albedo_bc7.dds";
    const fs::path ktx2DiskPath = diskDir.path / "albedo_bc7.ktx2";
    {
        std::ofstream f1(ddsDiskPath, std::ios::binary);
        f1.write(reinterpret_cast<const char*>(ddsBc7Srgb.data()), static_cast<std::streamsize>(ddsBc7Srgb.size()));
        std::ofstream f2(ktx2DiskPath, std::ios::binary);
        f2.write(reinterpret_cast<const char*>(ktx2Bc7.data()), static_cast<std::streamsize>(ktx2Bc7.size()));
    }
    const uint32_t diskDdsSlot = texMgr.loadTexture(vkFixture.context, ddsDiskPath);
    const uint32_t diskKtx2Slot = texMgr.loadTexture(vkFixture.context, ktx2DiskPath);
    REQUIRE(diskDdsSlot != TextureManager::kInvalidSlot);
    REQUIRE(diskKtx2Slot != TextureManager::kInvalidSlot);
    REQUIRE(texMgr.getTexture(diskDdsSlot)->format == vk::Format::eBc7SrgbBlock);
    REQUIRE(texMgr.getTexture(diskKtx2Slot)->format == vk::Format::eBc7SrgbBlock);

    // 4. Live GPU compute shader sampling verification of BC7 linear, BC7 sRGB, KTX2 BC7, and HDR BC6H
    // Re-fetch texture descriptors by slot index (m_textures may reallocate on loadTexture)
    const glm::vec4 linSample = sampleTextureOnGpu(vkFixture.context, *texMgr.getTexture(bc7LinSlot));
    const glm::vec4 srgbSample = sampleTextureOnGpu(vkFixture.context, *texMgr.getTexture(bc7SrgbSlot));
    const glm::vec4 ktxSample = sampleTextureOnGpu(vkFixture.context, *texMgr.getTexture(ktx2Slot));
    const glm::vec4 hdrSample = sampleTextureOnGpu(vkFixture.context, *texMgr.getTexture(bc6hSlot));

    REQUIRE(linSample.r == Catch::Approx(201.0f / 255.0f).margin(0.02f));
    REQUIRE(linSample.g == Catch::Approx(101.0f / 255.0f).margin(0.02f));
    REQUIRE(linSample.b == Catch::Approx(41.0f / 255.0f).margin(0.02f));
    REQUIRE(linSample.a == Catch::Approx(1.0f).margin(0.02f));

    // Hardware sRGB decode must yield strictly darker linear values than raw UNORM for midtones
    REQUIRE(srgbSample.r < linSample.r - 0.1f);
    REQUIRE(srgbSample.r == Catch::Approx(ktxSample.r).margin(0.01f));
    REQUIRE(srgbSample.g == Catch::Approx(ktxSample.g).margin(0.01f));

    // BC6H HDR sample must be strictly finite and > 1.0 in red channel
    REQUIRE(std::isfinite(hdrSample.r));
    REQUIRE(std::isfinite(hdrSample.g));
    REQUIRE(std::isfinite(hdrSample.b));
    REQUIRE(hdrSample.r > 2.0f);
    REQUIRE(hdrSample.g > 0.5f);

    texMgr.cleanup(vkFixture.context);
    REQUIRE(vkFixture.context.getValidationErrorCount() == 0);
}

TEST_CASE("TextureManager resolves UDIM tiles and enforces VRAM budget mip clamping",
          "[material][texture][udim][vram][vulkan]") {
    usd_vk::test::ScopedVulkanTestContext vkFixture(256, 256, true, "udim_vram_test");
    SKIP_IF_NO_DISPLAY(vkFixture);
    REQUIRE(vkFixture.ready());

    TempDirGuard tmpDir("usd_vk_udim_tiles");

    auto writeTinyPng = [](const fs::path& p, uint8_t r, uint8_t g, uint8_t b) {
        std::vector<uint8_t> px(16u * 16u * 4u);
        for (size_t i = 0; i < px.size(); i += 4u) {
            px[i + 0] = r;
            px[i + 1] = g;
            px[i + 2] = b;
            px[i + 3] = 255u;
        }
        REQUIRE(stbi_write_png(p.string().c_str(), 16, 16, 4, px.data(), 16 * 4) != 0);
    };

    writeTinyPng(tmpDir.path / "hero_albedo.1001.png", 220, 60, 40);
    writeTinyPng(tmpDir.path / "hero_albedo.1002.png", 40, 220, 60);
    writeTinyPng(tmpDir.path / "hero_albedo.1011.png", 40, 60, 220);
    // Non-UDIM decoy file should be ignored
    writeTinyPng(tmpDir.path / "hero_albedo.2025.png", 128, 128, 128);

    // 1. Resolve via <UDIM> pattern AND numbered tile pattern
    const std::string udimPattern = (tmpDir.path / "hero_albedo.<UDIM>.png").string();
    const auto resolvedTag = TextureManager::resolveUdimTiles(udimPattern);
    REQUIRE(resolvedTag.size() == 3u);
    REQUIRE(resolvedTag.count(1001u) == 1u);
    REQUIRE(resolvedTag.count(1002u) == 1u);
    REQUIRE(resolvedTag.count(1011u) == 1u);

    const auto resolvedNum = TextureManager::resolveUdimTiles((tmpDir.path / "hero_albedo.1001.png").string());
    REQUIRE(resolvedNum.size() == 3u);

    TextureManager texMgr;
    REQUIRE(texMgr.initialize(vkFixture.context));

    const UdimTextureSet udimSet = texMgr.loadUdimTextureSet(vkFixture.context, udimPattern);
    REQUIRE(udimSet.valid());
    REQUIRE(udimSet.tileSlots.size() == 3u);
    REQUIRE(udimSet.baseSlot == udimSet.tileSlots.at(1001u));
    for (const auto& [tileId, slot] : udimSet.tileSlots) {
        INFO("UDIM tile " << tileId);
        const GpuTexture* t = texMgr.getTexture(slot);
        REQUIRE(t != nullptr);
        REQUIRE(t->valid());
        REQUIRE(t->width == 16u);
    }

    // 2. Enforce tight VRAM budget + maxTextureDimension -> measurable mip dropping while staying under cap!
    const uint64_t usageBeforeBudget = texMgr.getVramUsageBytes();
    const uint64_t tightBudget = usageBeforeBudget + 32ull * 1024ull; // Only +32 KiB headroom
    texMgr.setVramBudgetBytes(tightBudget);

    // Upload a 256x256 RGBA8 texture (~341 KiB full mip chain -> MUST drop top mips to stay <= +32 KiB!)
    std::vector<uint8_t> bigPixels(256u * 256u * 4u, 180u);
    TextureCreateParams bigParams{};
    bigParams.colorSpace = TextureColorSpace::SRGB;
    bigParams.generateMipmaps = true;
    bigParams.debugName = "budget_clamped_256";
    const uint32_t bigSlot = texMgr.createTextureRGBA8(vkFixture.context, 256, 256, bigPixels.data(), bigParams);
    REQUIRE(bigSlot != TextureManager::kInvalidSlot);

    const GpuTexture* clampedTex = texMgr.getTexture(bigSlot);
    REQUIRE(clampedTex != nullptr);
    REQUIRE(clampedTex->valid());
    REQUIRE(clampedTex->originalWidth == 256u);
    REQUIRE(clampedTex->originalHeight == 256u);
    REQUIRE(clampedTex->firstResidentMip >= 2u);
    REQUIRE(clampedTex->width < 256u);
    REQUIRE(texMgr.getDroppedMipLevelsCount() >= 2u);
    REQUIRE(texMgr.getVramUsageBytes() <= tightBudget);

    // Also verify compressed BC7 DDS top-mip skipping under maxTextureDimension cap
    texMgr.setVramBudgetBytes(TextureManager::kDefaultVramBudgetBytes);
    texMgr.setMaxTextureDimension(32u);
    const auto bc7Block = makeSolidBC7Mode6Block(90, 90, 90, 127, 1);
    const auto bigDds = buildSyntheticDdsDx10(128, 128, 8, 98u, bc7Block);
    const uint32_t ddsSlot =
        texMgr.loadCompressedFromMemory(vkFixture.context, "capped_128_bc7.dds", bigDds.data(), bigDds.size());
    REQUIRE(ddsSlot != TextureManager::kInvalidSlot);
    const GpuTexture* cappedDds = texMgr.getTexture(ddsSlot);
    REQUIRE(cappedDds != nullptr);
    REQUIRE(cappedDds->valid());
    REQUIRE(cappedDds->originalWidth == 128u);
    REQUIRE(cappedDds->width == 32u);
    REQUIRE(cappedDds->height == 32u);
    REQUIRE(cappedDds->firstResidentMip == 2u); // Skipped 128x128 and 64x64 mips!
    REQUIRE(cappedDds->mipLevels == 6u);        // 32 -> 16 -> 8 -> 4 -> 2 -> 1

    const TextureResidencyStats stats = texMgr.getResidencyStats();
    REQUIRE(stats.residentTextureCount == texMgr.getTextureCount());
    REQUIRE(stats.droppedMipLevels >= 4u);
    REQUIRE(stats.maxTextureDimension == 32u);

    texMgr.cleanup(vkFixture.context);
    REQUIRE(texMgr.getVramUsageBytes() == 0u);
    REQUIRE(vkFixture.context.getValidationErrorCount() == 0);
}

TEST_CASE("TextureManager GPU texel readback: all 6 uncompressed formats with valueScale/valueBias and mip cap",
          "[material][texture][readback][vulkan]") {
    usd_vk::test::ScopedVulkanTestContext vkFixture(256, 256, true, "tex_typed_readback_test");
    SKIP_IF_NO_DISPLAY(vkFixture);
    REQUIRE(vkFixture.ready());

    TextureManager texMgr;
    REQUIRE(texMgr.initialize(vkFixture.context));
    // Cap 8x8 uploads down to 4x4 (1 dropped top mip) to exercise residency clamping end-to-end
    texMgr.setMaxTextureDimension(4u);

    GpuTextureGridReader reader;
    REQUIRE(reader.initialize(vkFixture.context));

    TempDirGuard tmpDir("usd_vk_tex_readback");

    // 1. Rgba8Unorm: spatially varying 8x8 with non-commuting scale/bias + extraSkipMips=1 inside uploadTypedImage
    {
        std::vector<uint8_t> rgba8(8u * 8u * 4u, 0u);
        for (uint32_t y = 0; y < 8u; ++y) {
            for (uint32_t x = 0; x < 8u; ++x) {
                const size_t idx = (static_cast<size_t>(y) * 8u + x) * 4u;
                rgba8[idx + 0u] = static_cast<uint8_t>((23u + x * 31u + y * 17u) % 256u);
                rgba8[idx + 1u] = static_cast<uint8_t>((41u + x * 19u + y * 29u) % 256u);
                rgba8[idx + 2u] = static_cast<uint8_t>((180u + x * 13u + y * 23u) % 256u);
                rgba8[idx + 3u] = static_cast<uint8_t>((60u + x * 21u + y * 11u) % 256u);
            }
        }
        // Top-left 2x2 block in R = {0, 0, 200, 255}: with scale=2.0, bias=-0.6:
        //   Transform-first -> {0, 0, 247, 255} -> avg = 126 (~0.494)
        //   Wrong-order downsample-first -> avg 114 -> transform = 75 (~0.294)
        rgba8[(0u * 8u + 0u) * 4u + 0u] = 0u;
        rgba8[(0u * 8u + 1u) * 4u + 0u] = 0u;
        rgba8[(1u * 8u + 0u) * 4u + 0u] = 200u;
        rgba8[(1u * 8u + 1u) * 4u + 0u] = 255u;

        TextureCreateParams tp{};
        tp.colorSpace = TextureColorSpace::Linear;
        tp.generateMipmaps = true;
        tp.valueScale = {2.0f, 0.5f, -1.0f, 1.2f};
        tp.valueBias = {-0.6f, 0.25f, 1.0f, -0.1f};
        tp.debugName = "readback_rgba8_unorm";

        const uint32_t slot = texMgr.createTextureRGBA8(vkFixture.context, 8u, 8u, rgba8.data(), tp);
        REQUIRE(slot != TextureManager::kInvalidSlot);
        const GpuTexture* tex = texMgr.getTexture(slot);
        REQUIRE(tex != nullptr);
        REQUIRE(tex->format == vk::Format::eR8G8B8A8Unorm);
        REQUIRE(tex->originalWidth == 8u);
        REQUIRE(tex->originalHeight == 8u);
        REQUIRE(tex->width == 4u);
        REQUIRE(tex->height == 4u);
        REQUIRE(tex->firstResidentMip == 1u);
        REQUIRE(tex->mipLevels == 3u);

        // Independent CPU expected bytes: transform 8x8 -> box downsample 4x4
        std::vector<uint8_t> transformed(8u * 8u * 4u, 0u);
        for (size_t i = 0; i < 64u; ++i) {
            for (size_t c = 0; c < 4u; ++c) {
                const float v = std::clamp(
                    static_cast<float>(rgba8[i * 4u + c]) / 255.0f * tp.valueScale[c] + tp.valueBias[c], 0.0f, 1.0f);
                transformed[i * 4u + c] = static_cast<uint8_t>(std::clamp(v * 255.0f + 0.5f, 0.0f, 255.0f));
            }
        }

        const std::vector<glm::vec4> gpuMip0 = reader.readMip(vkFixture.context, *tex, 0u);
        REQUIRE(gpuMip0.size() == 16u);
        for (uint32_t y = 0; y < 4u; ++y) {
            for (uint32_t x = 0; x < 4u; ++x) {
                const glm::vec4& got = gpuMip0[static_cast<size_t>(y) * 4u + x];
                for (size_t c = 0; c < 4u; ++c) {
                    const uint32_t sum =
                        static_cast<uint32_t>(transformed[(static_cast<size_t>(y * 2u) * 8u + x * 2u) * 4u + c]) +
                        static_cast<uint32_t>(transformed[(static_cast<size_t>(y * 2u) * 8u + x * 2u + 1u) * 4u + c]) +
                        static_cast<uint32_t>(transformed[(static_cast<size_t>(y * 2u + 1u) * 8u + x * 2u) * 4u + c]) +
                        static_cast<uint32_t>(
                            transformed[(static_cast<size_t>(y * 2u + 1u) * 8u + x * 2u + 1u) * 4u + c]);
                    const uint8_t rounded = static_cast<uint8_t>((sum + 2u) / 4u);
                    const float expected = static_cast<float>(rounded) / 255.0f;
                    REQUIRE(got[static_cast<glm::length_t>(c)] == Catch::Approx(expected).margin(0.01f));
                }
            }
        }
        // Explicit non-commuting order assertion on GPU texel (0,0).r (~126/255 = 0.494, NOT ~75/255 = 0.294)
        REQUIRE(gpuMip0[0].r == Catch::Approx(126.0f / 255.0f).margin(0.01f));
    }

    // 2. Rgba8Srgb: hardware sRGB decode + linear-space valueScale/valueBias + extraSkipMips=1
    {
        std::vector<uint8_t> rgba8(8u * 8u * 4u, 0u);
        for (uint32_t y = 0; y < 8u; ++y) {
            for (uint32_t x = 0; x < 8u; ++x) {
                const size_t idx = (static_cast<size_t>(y) * 8u + x) * 4u;
                rgba8[idx + 0u] = static_cast<uint8_t>(40u + x * 28u);
                rgba8[idx + 1u] = static_cast<uint8_t>(60u + y * 24u);
                rgba8[idx + 2u] = static_cast<uint8_t>(220u - x * 20u);
                rgba8[idx + 3u] = static_cast<uint8_t>(80u + y * 20u);
            }
        }

        TextureCreateParams tp{};
        tp.colorSpace = TextureColorSpace::SRGB;
        tp.generateMipmaps = true;
        tp.valueScale = {1.5f, 0.5f, 0.8f, 0.75f};
        tp.valueBias = {-0.05f, 0.10f, 0.05f, 0.15f};
        tp.debugName = "readback_rgba8_srgb";

        const uint32_t slot = texMgr.createTextureRGBA8(vkFixture.context, 8u, 8u, rgba8.data(), tp);
        REQUIRE(slot != TextureManager::kInvalidSlot);
        const GpuTexture* tex = texMgr.getTexture(slot);
        REQUIRE(tex != nullptr);
        REQUIRE(tex->format == vk::Format::eR8G8B8A8Srgb);
        REQUIRE(tex->width == 4u);
        REQUIRE(tex->height == 4u);
        REQUIRE(tex->firstResidentMip == 1u);
        REQUIRE(tex->mipLevels == 3u);

        std::vector<uint8_t> transformed(8u * 8u * 4u, 0u);
        for (size_t i = 0; i < 64u; ++i) {
            for (size_t c = 0; c < 4u; ++c) {
                float v = static_cast<float>(rgba8[i * 4u + c]) / 255.0f;
                if (c < 3u) {
                    v = srgbDecodeChannel(v);
                }
                v = std::clamp(v * tp.valueScale[c] + tp.valueBias[c], 0.0f, 1.0f);
                if (c < 3u) {
                    v = srgbEncodeChannel(v);
                }
                transformed[i * 4u + c] = static_cast<uint8_t>(std::clamp(v * 255.0f + 0.5f, 0.0f, 255.0f));
            }
        }

        const std::vector<glm::vec4> gpuMip0 = reader.readMip(vkFixture.context, *tex, 0u);
        REQUIRE(gpuMip0.size() == 16u);
        glm::vec4 mip0Mean(0.0f);
        for (uint32_t y = 0; y < 4u; ++y) {
            for (uint32_t x = 0; x < 4u; ++x) {
                const glm::vec4& got = gpuMip0[static_cast<size_t>(y) * 4u + x];
                mip0Mean += got;
                for (size_t c = 0; c < 4u; ++c) {
                    const uint32_t sum =
                        static_cast<uint32_t>(transformed[(static_cast<size_t>(y * 2u) * 8u + x * 2u) * 4u + c]) +
                        static_cast<uint32_t>(transformed[(static_cast<size_t>(y * 2u) * 8u + x * 2u + 1u) * 4u + c]) +
                        static_cast<uint32_t>(transformed[(static_cast<size_t>(y * 2u + 1u) * 8u + x * 2u) * 4u + c]) +
                        static_cast<uint32_t>(
                            transformed[(static_cast<size_t>(y * 2u + 1u) * 8u + x * 2u + 1u) * 4u + c]);
                    const uint8_t rounded = static_cast<uint8_t>((sum + 2u) / 4u);
                    const float byteNorm = static_cast<float>(rounded) / 255.0f;
                    const float expected = (c < 3u) ? srgbDecodeChannel(byteNorm) : byteNorm;
                    REQUIRE(got[static_cast<glm::length_t>(c)] == Catch::Approx(expected).margin(0.015f));
                }
            }
        }
        mip0Mean *= (1.0f / 16.0f);
        // Verify spatial gradient survived end-to-end and GPU mip 2 (1x1) matches linear mean of mip 0
        REQUIRE(gpuMip0[3].r > gpuMip0[0].r + 0.3f);
        const std::vector<glm::vec4> gpuMip2 = reader.readMip(vkFixture.context, *tex, 2u);
        REQUIRE(gpuMip2.size() == 1u);
        REQUIRE(gpuMip2[0].r == Catch::Approx(mip0Mean.r).margin(0.025f));
        REQUIRE(gpuMip2[0].g == Catch::Approx(mip0Mean.g).margin(0.025f));
        REQUIRE(gpuMip2[0].b == Catch::Approx(mip0Mean.b).margin(0.025f));
        REQUIRE(gpuMip2[0].a == Catch::Approx(mip0Mean.a).margin(0.025f));
    }

    // 2b. Rgba8Unorm Normal Map: ignores valueScale/valueBias and masks (0,0,0) gutters on GPU
    {
        std::vector<uint8_t> nrm(8u * 8u * 4u, 0u);
        for (uint32_t y = 0; y < 8u; ++y) {
            for (uint32_t x = 0; x < 8u; ++x) {
                const size_t idx = (static_cast<size_t>(y) * 8u + x) * 4u;
                if (x < 4u && y < 4u) {
                    // 3 tilted (+1,0,0) + 1 (0,0,0) gutter per 2x2 cell
                    const bool isGutter = ((x & 1u) == 1u && (y & 1u) == 1u);
                    nrm[idx + 0u] = isGutter ? 0u : 255u;
                    nrm[idx + 1u] = isGutter ? 0u : 128u;
                    nrm[idx + 2u] = isGutter ? 0u : 128u;
                    nrm[idx + 3u] = 255u;
                } else {
                    // All-gutter region -> remapped to flat (128, 128, 255)
                    nrm[idx + 0u] = 0u;
                    nrm[idx + 1u] = 0u;
                    nrm[idx + 2u] = 0u;
                    nrm[idx + 3u] = 255u;
                }
            }
        }
        TextureCreateParams tp{};
        tp.colorSpace = TextureColorSpace::Linear;
        tp.generateMipmaps = true;
        tp.isNormalMap = true;
        tp.valueScale = {4.0f, -2.0f, 0.2f, 2.0f};
        tp.valueBias = {0.5f, 0.5f, -0.5f, 0.0f};
        tp.debugName = "readback_rgba8_normal_gutter";

        const uint32_t slot = texMgr.createTextureRGBA8(vkFixture.context, 8u, 8u, nrm.data(), tp);
        REQUIRE(slot != TextureManager::kInvalidSlot);
        const GpuTexture* tex = texMgr.getTexture(slot);
        REQUIRE(tex != nullptr);
        REQUIRE(tex->width == 4u);
        REQUIRE(tex->firstResidentMip == 1u);

        const std::vector<glm::vec4> gpuMip0 = reader.readMip(vkFixture.context, *tex, 0u);
        REQUIRE(gpuMip0.size() == 16u);
        // Top-left 2x2 texels: gutter masked -> pure (+1, 0, 0) = (1.0, ~0.5, ~0.5)
        REQUIRE(gpuMip0[0].r == Catch::Approx(1.0f).margin(0.01f));
        REQUIRE(gpuMip0[0].g == Catch::Approx(128.0f / 255.0f).margin(0.01f));
        REQUIRE(gpuMip0[0].b == Catch::Approx(128.0f / 255.0f).margin(0.01f));
        // Bottom-right texel: all-gutter -> flat (0.5, 0.5, 1.0)
        REQUIRE(gpuMip0[15].r == Catch::Approx(128.0f / 255.0f).margin(0.01f));
        REQUIRE(gpuMip0[15].g == Catch::Approx(128.0f / 255.0f).margin(0.01f));
        REQUIRE(gpuMip0[15].b == Catch::Approx(1.0f).margin(0.01f));
    }

    // 3. Rgba16F: spatially varying HDR 8x8 -> 4x4 cap + valueScale/valueBias + clampNonNegative
    {
        std::vector<float> rgba(8u * 8u * 4u, 0.0f);
        for (uint32_t y = 0; y < 8u; ++y) {
            for (uint32_t x = 0; x < 8u; ++x) {
                const size_t idx = (static_cast<size_t>(y) * 8u + x) * 4u;
                rgba[idx + 0u] = -0.5f + 0.4f * static_cast<float>(x);
                rgba[idx + 1u] = 0.2f + 0.25f * static_cast<float>(y);
                rgba[idx + 2u] = 2.0f - 0.3f * static_cast<float>(x) + 0.2f * static_cast<float>(y);
                rgba[idx + 3u] = 0.5f + 0.05f * static_cast<float>(x + y);
            }
        }

        TextureCreateParams tp{};
        tp.colorSpace = TextureColorSpace::Linear;
        tp.preferFloat32 = false;
        tp.generateMipmaps = true;
        tp.clampNonNegative = true;
        tp.valueScale = {1.5f, 0.5f, 2.0f, 1.0f};
        tp.valueBias = {-0.25f, 0.40f, -0.50f, 0.0f};
        tp.debugName = "readback_rgba16f";

        const uint32_t slot = texMgr.createTextureRGBAFloat(vkFixture.context, 8u, 8u, rgba.data(), tp);
        REQUIRE(slot != TextureManager::kInvalidSlot);
        const GpuTexture* tex = texMgr.getTexture(slot);
        REQUIRE(tex != nullptr);
        REQUIRE(tex->format == vk::Format::eR16G16B16A16Sfloat);
        REQUIRE(tex->originalWidth == 8u);
        REQUIRE(tex->width == 4u);
        REQUIRE(tex->height == 4u);
        REQUIRE(tex->firstResidentMip == 1u);
        REQUIRE(tex->mipLevels == 3u);

        const std::vector<glm::vec4> gpuMip0 = reader.readMip(vkFixture.context, *tex, 0u);
        REQUIRE(gpuMip0.size() == 16u);
        for (uint32_t y = 0; y < 4u; ++y) {
            for (uint32_t x = 0; x < 4u; ++x) {
                const glm::vec4& got = gpuMip0[static_cast<size_t>(y) * 4u + x];
                for (size_t c = 0; c < 4u; ++c) {
                    const float avg = 0.25f * (rgba[(static_cast<size_t>(y * 2u) * 8u + x * 2u) * 4u + c] +
                                               rgba[(static_cast<size_t>(y * 2u) * 8u + x * 2u + 1u) * 4u + c] +
                                               rgba[(static_cast<size_t>(y * 2u + 1u) * 8u + x * 2u) * 4u + c] +
                                               rgba[(static_cast<size_t>(y * 2u + 1u) * 8u + x * 2u + 1u) * 4u + c]);
                    const float expected = std::max(avg * tp.valueScale[c] + tp.valueBias[c], 0.0f);
                    REQUIRE(got[static_cast<glm::length_t>(c)] == Catch::Approx(expected).margin(0.015f));
                }
            }
        }
        // Negative R clamped to 0.0 at x=0, while HDR R > 2.5 preserved at x=3
        REQUIRE(gpuMip0[0].r == 0.0f);
        REQUIRE(gpuMip0[3].r > 2.5f);
    }

    // 4. Rgba32F: spatially varying 8x8 -> 4x4 cap + unclamped signed & >65504 HDR float32 precision + mip 2 check
    {
        std::vector<float> rgba(8u * 8u * 4u, 0.0f);
        for (uint32_t y = 0; y < 8u; ++y) {
            for (uint32_t x = 0; x < 8u; ++x) {
                const size_t idx = (static_cast<size_t>(y) * 8u + x) * 4u;
                rgba[idx + 0u] = -2.0f + 0.75f * static_cast<float>(x) + 0.25f * static_cast<float>(y);
                rgba[idx + 1u] = 100.0f + 10.0f * static_cast<float>(x) + 3.0f * static_cast<float>(y);
                rgba[idx + 2u] = 0.125f * static_cast<float>(x) - 0.5f * static_cast<float>(y);
                rgba[idx + 3u] = 0.25f + 0.1f * static_cast<float>(x);
            }
        }

        TextureCreateParams tp{};
        tp.colorSpace = TextureColorSpace::Linear;
        tp.preferFloat32 = true;
        tp.generateMipmaps = true;
        tp.clampNonNegative = false;
        tp.valueScale = {1.25f, 1000.0f, -0.5f, 0.75f};
        tp.valueBias = {0.125f, 500.0f, 1.0f, 0.25f};
        tp.debugName = "readback_rgba32f";

        const uint32_t slot = texMgr.createTextureRGBAFloat(vkFixture.context, 8u, 8u, rgba.data(), tp);
        REQUIRE(slot != TextureManager::kInvalidSlot);
        const GpuTexture* tex = texMgr.getTexture(slot);
        REQUIRE(tex != nullptr);
        REQUIRE(tex->format == vk::Format::eR32G32B32A32Sfloat);
        REQUIRE(tex->originalWidth == 8u);
        REQUIRE(tex->width == 4u);
        REQUIRE(tex->height == 4u);
        REQUIRE(tex->firstResidentMip == 1u);
        REQUIRE(tex->mipLevels == 3u);

        const std::vector<glm::vec4> gpuMip0 = reader.readMip(vkFixture.context, *tex, 0u);
        REQUIRE(gpuMip0.size() == 16u);
        glm::vec4 expectedMean(0.0f);
        for (uint32_t y = 0; y < 4u; ++y) {
            for (uint32_t x = 0; x < 4u; ++x) {
                const glm::vec4& got = gpuMip0[static_cast<size_t>(y) * 4u + x];
                for (size_t c = 0; c < 4u; ++c) {
                    const float avg = 0.25f * (rgba[(static_cast<size_t>(y * 2u) * 8u + x * 2u) * 4u + c] +
                                               rgba[(static_cast<size_t>(y * 2u) * 8u + x * 2u + 1u) * 4u + c] +
                                               rgba[(static_cast<size_t>(y * 2u + 1u) * 8u + x * 2u) * 4u + c] +
                                               rgba[(static_cast<size_t>(y * 2u + 1u) * 8u + x * 2u + 1u) * 4u + c]);
                    const float expected = avg * tp.valueScale[c] + tp.valueBias[c];
                    expectedMean[static_cast<glm::length_t>(c)] += expected;
                    REQUIRE(got[static_cast<glm::length_t>(c)] == Catch::Approx(expected).epsilon(1e-4f).margin(1e-3f));
                }
            }
        }
        // Negative R and >100,000 G confirm genuine float32 upload (not fp16!)
        REQUIRE(gpuMip0[0].r < -1.0f);
        REQUIRE(gpuMip0[15].g > 150000.0f);

        expectedMean *= (1.0f / 16.0f);
        const std::vector<glm::vec4> gpuMip2 = reader.readMip(vkFixture.context, *tex, 2u);
        REQUIRE(gpuMip2.size() == 1u);
        for (glm::length_t c = 0; c < 4; ++c) {
            REQUIRE(gpuMip2[0][c] == Catch::Approx(expectedMean[c]).epsilon(1e-3f).margin(1e-2f));
        }
    }

    // 5. R16F: single-channel 8x8 EXR -> 4x4 cap + valueScale[0]/valueBias[0] + clampUnitRange + R->RRR1 swizzle
    {
        std::vector<float> plane(8u * 8u, 0.0f);
        for (uint32_t y = 0; y < 8u; ++y) {
            for (uint32_t x = 0; x < 8u; ++x) {
                plane[static_cast<size_t>(y) * 8u + x] =
                    0.05f + 0.09f * static_cast<float>(x) + 0.035f * static_cast<float>(y);
            }
        }
        const fs::path r16ExrPath = tmpDir.path / "scalar_r16f_8x8.exr";
        REQUIRE(writeSingleChannelScalarExr(r16ExrPath, 8, 8, plane, /*saveAsHalf=*/true));

        TextureCreateParams tp{};
        tp.colorSpace = TextureColorSpace::Linear;
        tp.preferFloat32 = false;
        tp.generateMipmaps = true;
        tp.clampUnitRange = true;
        // Channels 1..3 deliberately hostile to verify scalar path reads ONLY channel 0
        tp.valueScale = {2.0f, 99.0f, -99.0f, 0.0f};
        tp.valueBias = {-0.40f, 99.0f, -99.0f, 99.0f};
        tp.debugName = "readback_r16f";

        const uint32_t slot = texMgr.loadTexture(vkFixture.context, r16ExrPath, tp);
        REQUIRE(slot != TextureManager::kInvalidSlot);
        const GpuTexture* tex = texMgr.getTexture(slot);
        REQUIRE(tex != nullptr);
        REQUIRE(tex->format == vk::Format::eR16Sfloat);
        REQUIRE(tex->originalWidth == 8u);
        REQUIRE(tex->width == 4u);
        REQUIRE(tex->height == 4u);
        REQUIRE(tex->firstResidentMip == 1u);

        const std::vector<glm::vec4> gpuMip0 = reader.readMip(vkFixture.context, *tex, 0u);
        REQUIRE(gpuMip0.size() == 16u);
        for (uint32_t y = 0; y < 4u; ++y) {
            for (uint32_t x = 0; x < 4u; ++x) {
                const float avg = 0.25f * (plane[static_cast<size_t>(y * 2u) * 8u + x * 2u] +
                                           plane[static_cast<size_t>(y * 2u) * 8u + x * 2u + 1u] +
                                           plane[static_cast<size_t>(y * 2u + 1u) * 8u + x * 2u] +
                                           plane[static_cast<size_t>(y * 2u + 1u) * 8u + x * 2u + 1u]);
                const float expected = std::clamp(avg * tp.valueScale[0] + tp.valueBias[0], 0.0f, 1.0f);
                const glm::vec4& got = gpuMip0[static_cast<size_t>(y) * 4u + x];
                REQUIRE(got.r == Catch::Approx(expected).margin(0.01f));
                REQUIRE(got.g == Catch::Approx(expected).margin(0.01f));
                REQUIRE(got.b == Catch::Approx(expected).margin(0.01f));
                REQUIRE(got.a == Catch::Approx(1.0f).margin(1e-4f));
            }
        }
        REQUIRE(gpuMip0[0].r == 0.0f);
        REQUIRE(gpuMip0[15].r == Catch::Approx(1.0f).margin(0.01f));
    }

    // 6. R32F: single-channel 8x8 fp32 EXR -> 4x4 cap + valueScale[0]/valueBias[0] + clampNonNegative + R->RRR1 swizzle
    {
        std::vector<float> plane(8u * 8u, 0.0f);
        for (uint32_t y = 0; y < 8u; ++y) {
            for (uint32_t x = 0; x < 8u; ++x) {
                plane[static_cast<size_t>(y) * 8u + x] =
                    0.10f + 0.25f * static_cast<float>(x) + 0.15f * static_cast<float>(y);
            }
        }
        const fs::path r32ExrPath = tmpDir.path / "scalar_r32f_8x8.exr";
        REQUIRE(writeSingleChannelScalarExr(r32ExrPath, 8, 8, plane, /*saveAsHalf=*/false));

        TextureCreateParams tp{};
        tp.colorSpace = TextureColorSpace::Linear;
        tp.preferFloat32 = true;
        tp.generateMipmaps = true;
        tp.clampNonNegative = true;
        tp.valueScale = {1.5f, -50.0f, 50.0f, 0.0f};
        tp.valueBias = {-0.60f, 50.0f, -50.0f, 1.0f};
        tp.debugName = "readback_r32f";

        const uint32_t slot = texMgr.loadTexture(vkFixture.context, r32ExrPath, tp);
        REQUIRE(slot != TextureManager::kInvalidSlot);
        const GpuTexture* tex = texMgr.getTexture(slot);
        REQUIRE(tex != nullptr);
        const auto r32Props = vkFixture.context.getPhysicalDevice().getFormatProperties(vk::Format::eR32Sfloat);
        const auto r32Req = vk::FormatFeatureFlagBits::eSampledImage |
                            vk::FormatFeatureFlagBits::eSampledImageFilterLinear | vk::FormatFeatureFlagBits::eBlitSrc |
                            vk::FormatFeatureFlagBits::eBlitDst;
        if ((r32Props.optimalTilingFeatures & r32Req) == r32Req) {
            REQUIRE(tex->format == vk::Format::eR32Sfloat);
        } else {
            REQUIRE(tex->format == vk::Format::eR32G32B32A32Sfloat);
        }
        REQUIRE(tex->originalWidth == 8u);
        REQUIRE(tex->width == 4u);
        REQUIRE(tex->height == 4u);
        REQUIRE(tex->firstResidentMip == 1u);
        REQUIRE(tex->mipLevels >= 1u);

        const std::vector<glm::vec4> gpuMip0 = reader.readMip(vkFixture.context, *tex, 0u);
        REQUIRE(gpuMip0.size() == 16u);
        for (uint32_t y = 0; y < 4u; ++y) {
            for (uint32_t x = 0; x < 4u; ++x) {
                const float avg = 0.25f * (plane[static_cast<size_t>(y * 2u) * 8u + x * 2u] +
                                           plane[static_cast<size_t>(y * 2u) * 8u + x * 2u + 1u] +
                                           plane[static_cast<size_t>(y * 2u + 1u) * 8u + x * 2u] +
                                           plane[static_cast<size_t>(y * 2u + 1u) * 8u + x * 2u + 1u]);
                const float expected = std::max(avg * tp.valueScale[0] + tp.valueBias[0], 0.0f);
                const glm::vec4& got = gpuMip0[static_cast<size_t>(y) * 4u + x];
                REQUIRE(got.r == Catch::Approx(expected).margin(1e-3f));
                REQUIRE(got.g == Catch::Approx(expected).margin(1e-3f));
                REQUIRE(got.b == Catch::Approx(expected).margin(1e-3f));
                REQUIRE(got.a == Catch::Approx(1.0f).margin(1e-4f));
            }
        }
        REQUIRE(gpuMip0[0].r == 0.0f);
        REQUIRE(gpuMip0[15].r > 3.0f);
    }

    // 7. End-to-end NaN/+Inf/-Inf sanitization on GPU for Rgba16F and Rgba32F
    {
        const float qNan = std::numeric_limits<float>::quiet_NaN();
        const float pInf = std::numeric_limits<float>::infinity();
        const float nInf = -std::numeric_limits<float>::infinity();

        std::vector<float> poisoned(4u * 4u * 4u, 0.5f);
        poisoned[0] = qNan;
        poisoned[1] = pInf;
        poisoned[2] = nInf;
        poisoned[3] = 0.75f;

        TextureCreateParams tp{};
        tp.colorSpace = TextureColorSpace::Linear;
        tp.generateMipmaps = false;
        tp.valueScale = {qNan, 1.0f, 2.0f, 1.0f};
        tp.valueBias = {0.0f, pInf, 0.25f, 0.0f};

        for (bool useF32 : {false, true}) {
            tp.preferFloat32 = useF32;
            tp.debugName = useF32 ? "readback_nan_rgba32f" : "readback_nan_rgba16f";
            const uint32_t slot = texMgr.createTextureRGBAFloat(vkFixture.context, 4u, 4u, poisoned.data(), tp);
            REQUIRE(slot != TextureManager::kInvalidSlot);
            const GpuTexture* tex = texMgr.getTexture(slot);
            REQUIRE(tex != nullptr);

            const std::vector<glm::vec4> gpuMip0 = reader.readMip(vkFixture.context, *tex, 0u);
            REQUIRE(gpuMip0.size() == 16u);
            for (const glm::vec4& px : gpuMip0) {
                REQUIRE(std::isfinite(px.r));
                REQUIRE(std::isfinite(px.g));
                REQUIRE(std::isfinite(px.b));
                REQUIRE(std::isfinite(px.a));
                REQUIRE(px.r == 0.0f); // scale=NaN sanitized cleanly
                REQUIRE(px.g == 0.0f); // bias=+Inf sanitized cleanly
            }
            // Texel (0,0) had B=-Inf (sanitized to 0.0 before transform -> 0.0*2 + 0.25 = 0.25);
            // Texel (1,0) had finite B=0.5 -> 0.5*2 + 0.25 = 1.25
            REQUIRE(gpuMip0[0].b == Catch::Approx(0.25f).margin(0.01f));
            REQUIRE(gpuMip0[1].b == Catch::Approx(1.25f).margin(0.01f));
        }
    }

    reader.cleanup();
    texMgr.cleanup(vkFixture.context);
    REQUIRE(texMgr.getVramUsageBytes() == 0u);
    REQUIRE(texMgr.getTextureCount() == 0u);
    REQUIRE(vkFixture.context.getValidationErrorCount() == 0u);
}

// ============================================================================
// 7. Wave 2B: MaterialX Specialized G-Buffer MRT Pipeline + bakeProceduralMaps
// ============================================================================

TEST_CASE("MaterialXCompiler specializes all 4 procedural_showcase.mtlx graphs into live G-Buffer VkPipelines",
          "[material][materialx][gbuffer][vulkan]") {
    MaterialXCompiler compiler;
    REQUIRE(compiler.initialize());

    const fs::path mtlxPath = getDataDir() / "materials" / "procedural_showcase.mtlx";
    REQUIRE(fs::exists(mtlxPath));

    usd_vk::test::ScopedVulkanTestContext vkFixture(256, 256, true, "mtlx_gbuffer_pipeline_test");
    SKIP_IF_NO_DISPLAY(vkFixture);
    REQUIRE(vkFixture.ready());

    vk::Device dev = vkFixture.context.getDevice();

    // Build exact 6-MRT (incl. R32G32_UINT Object/Prim ID) + D32 G-Buffer RenderPass matching LumenGIPipeline
    const std::array<vk::Format, 6> colorFormats = {
        vk::Format::eR32G32B32A32Sfloat, vk::Format::eR16G16B16A16Sfloat, vk::Format::eR16G16B16A16Sfloat,
        vk::Format::eR32G32B32A32Sfloat, vk::Format::eR16G16B16A16Sfloat, vk::Format::eR32G32Uint,
    };
    std::array<vk::AttachmentDescription, 7> attachments{};
    std::array<vk::AttachmentReference, 6> colorRefs{};
    for (uint32_t i = 0; i < 6u; ++i) {
        attachments[i]
            .setFormat(colorFormats[i])
            .setSamples(vk::SampleCountFlagBits::e1)
            .setLoadOp(vk::AttachmentLoadOp::eClear)
            .setStoreOp(vk::AttachmentStoreOp::eStore)
            .setStencilLoadOp(vk::AttachmentLoadOp::eDontCare)
            .setStencilStoreOp(vk::AttachmentStoreOp::eDontCare)
            .setInitialLayout(vk::ImageLayout::eUndefined)
            .setFinalLayout(vk::ImageLayout::eShaderReadOnlyOptimal);
        colorRefs[i] = vk::AttachmentReference{i, vk::ImageLayout::eColorAttachmentOptimal};
    }
    attachments[6]
        .setFormat(vk::Format::eD32Sfloat)
        .setSamples(vk::SampleCountFlagBits::e1)
        .setLoadOp(vk::AttachmentLoadOp::eClear)
        .setStoreOp(vk::AttachmentStoreOp::eStore)
        .setStencilLoadOp(vk::AttachmentLoadOp::eDontCare)
        .setStencilStoreOp(vk::AttachmentStoreOp::eDontCare)
        .setInitialLayout(vk::ImageLayout::eUndefined)
        .setFinalLayout(vk::ImageLayout::eShaderReadOnlyOptimal);
    vk::AttachmentReference depthRef{6, vk::ImageLayout::eDepthStencilAttachmentOptimal};

    vk::SubpassDescription subpass{};
    subpass.setPipelineBindPoint(vk::PipelineBindPoint::eGraphics)
        .setColorAttachmentCount(static_cast<uint32_t>(colorRefs.size()))
        .setPColorAttachments(colorRefs.data())
        .setPDepthStencilAttachment(&depthRef);

    vk::RenderPassCreateInfo rpInfo{};
    rpInfo.setAttachmentCount(static_cast<uint32_t>(attachments.size()))
        .setPAttachments(attachments.data())
        .setSubpassCount(1)
        .setPSubpasses(&subpass);
    vk::RenderPass gbufferRP;
    REQUIRE(dev.createRenderPass(&rpInfo, nullptr, &gbufferRP) == vk::Result::eSuccess);

    // Build exact Set 0 descriptor layout + push constant pipeline layout matching LumenGIPipeline:
    // binding 4: SubMeshRefBuffer (eVertex | eCompute), binding 5: bindlessTextures[], binding 6: UdimTableBuffer
    const auto allStages =
        vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment | vk::ShaderStageFlagBits::eCompute;
    const uint32_t maxBindless = std::min(vkFixture.context.getMaxBindlessTextures(), kMaxBindlessTextures);
    const std::array<vk::DescriptorSetLayoutBinding, 7> set0Bindings = {{
        {0, vk::DescriptorType::eUniformBuffer, 1, allStages},
        {1, vk::DescriptorType::eStorageBuffer, 1,
         vk::ShaderStageFlagBits::eFragment | vk::ShaderStageFlagBits::eCompute},
        {2, vk::DescriptorType::eStorageBuffer, 1,
         vk::ShaderStageFlagBits::eFragment | vk::ShaderStageFlagBits::eCompute},
        {3, vk::DescriptorType::eStorageBuffer, 1, allStages},
        {4, vk::DescriptorType::eStorageBuffer, 1,
         vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eCompute},
        {5, vk::DescriptorType::eCombinedImageSampler, maxBindless,
         vk::ShaderStageFlagBits::eFragment | vk::ShaderStageFlagBits::eCompute},
        {6, vk::DescriptorType::eStorageBuffer, 1,
         vk::ShaderStageFlagBits::eFragment | vk::ShaderStageFlagBits::eCompute},
    }};
    vk::DescriptorBindingFlags bindlessFlags{};
    if (vkFixture.context.supportsDescriptorBindingPartiallyBound()) {
        bindlessFlags |= vk::DescriptorBindingFlagBits::ePartiallyBound;
    }
    if (vkFixture.context.supportsDescriptorBindingSampledImageUpdateAfterBind()) {
        bindlessFlags |= vk::DescriptorBindingFlagBits::eUpdateAfterBind;
    }
    const std::array<vk::DescriptorBindingFlags, 7> bindingFlagsArr = {{
        vk::DescriptorBindingFlags{},
        vk::DescriptorBindingFlags{},
        vk::DescriptorBindingFlags{},
        vk::DescriptorBindingFlags{},
        vk::DescriptorBindingFlags{},
        bindlessFlags,
        vk::DescriptorBindingFlags{},
    }};
    vk::DescriptorSetLayoutBindingFlagsCreateInfo flagsInfo{};
    flagsInfo.setBindingCount(static_cast<uint32_t>(bindingFlagsArr.size())).setPBindingFlags(bindingFlagsArr.data());

    vk::DescriptorSetLayoutCreateInfo dslInfo{{}, static_cast<uint32_t>(set0Bindings.size()), set0Bindings.data()};
    if (bindlessFlags != vk::DescriptorBindingFlags{}) {
        dslInfo.setPNext(&flagsInfo);
    }
    if (vkFixture.context.supportsDescriptorBindingSampledImageUpdateAfterBind()) {
        dslInfo.setFlags(vk::DescriptorSetLayoutCreateFlagBits::eUpdateAfterBindPool);
    }
    vk::DescriptorSetLayout sceneDsl;
    REQUIRE(dev.createDescriptorSetLayout(&dslInfo, nullptr, &sceneDsl) == vk::Result::eSuccess);

    vk::PushConstantRange pcRange{vk::ShaderStageFlagBits::eVertex, 0, 16};
    vk::PipelineLayoutCreateInfo plInfo{};
    plInfo.setSetLayoutCount(1).setPSetLayouts(&sceneDsl).setPushConstantRangeCount(1).setPPushConstantRanges(&pcRange);
    vk::PipelineLayout gbufferPL;
    REQUIRE(dev.createPipelineLayout(&plInfo, nullptr, &gbufferPL) == vk::Result::eSuccess);

    MaterialPipelineCache cache;
    REQUIRE(cache.initialize(vkFixture.context));

    const std::vector<std::string> proceduralMaterials = {"Mtlx_ProceduralChecker", "Mtlx_FractalNoiseMarble",
                                                          "Mtlx_NormalPerturbedBrushed", "Mtlx_LayeredPatinaCopper"};

    for (const std::string& matName : proceduralMaterials) {
        DYNAMIC_SECTION("Specialized G-Buffer pipeline: " << matName) {
            MaterialCompiledArtifact art = compiler.compileGBufferShader(mtlxPath, matName);
            INFO("compileGBufferShader error for " << matName << ": " << art.errorMessage);
            REQUIRE(art.success);
            REQUIRE(art.hasValidSpirv());
            REQUIRE(art.fragmentGlsl.find("#version 460") != std::string::npos);
            REQUIRE(art.fragmentGlsl.find("outWorldPosDepth") != std::string::npos);
            REQUIRE(art.fragmentGlsl.find("outMotionGeoNorm") != std::string::npos);
            REQUIRE(art.fragmentGlsl.find("outObjectId") != std::string::npos);
            REQUIRE(art.vertexGlsl.find("outTriBase") != std::string::npos);

            // Live vkCreateGraphicsPipelines on RTX 3080 via MaterialPipelineCache
            vk::Pipeline pipe1 = cache.getOrCreateGBufferPipeline(vkFixture.context, gbufferRP, gbufferPL,
                                                                  art.contentHash, art.vertexSpirv, art.fragmentSpirv);
            REQUIRE(static_cast<bool>(pipe1));

            // Second lookup hits cached pipeline cleanly
            vk::Pipeline pipe2 = cache.getOrCreateGBufferPipeline(vkFixture.context, gbufferRP, gbufferPL,
                                                                  art.contentHash, art.vertexSpirv, art.fragmentSpirv);
            REQUIRE(pipe2 == pipe1);
            REQUIRE(cache.getCachedPipelineCount() >= 1u);
        }
    }

    // Verify bakeProceduralMaps, inline XML compilation, and Material::compileGBuffer() in one section
    SECTION("bakeProceduralMaps texel variance, inline XML G-Buffer, and Material::compileGBuffer") {
        // Assert baked texels are finite, non-zero, AND spatially varying (not flat/blank buffers!)
        const BakedProceduralMaps copperBaked = compiler.bakeProceduralMaps(mtlxPath, "Mtlx_LayeredPatinaCopper", 64u);
        REQUIRE(copperBaked.valid);
        REQUIRE(copperBaked.resolution == 64u);
        REQUIRE(copperBaked.hasBaseColor);
        REQUIRE(copperBaked.hasMetalness);
        REQUIRE(copperBaked.hasRoughness);
        REQUIRE(copperBaked.hasFuzzWeight);
        REQUIRE(copperBaked.baseColorRgbaFloat.size() == 64u * 64u * 4u);
        REQUIRE(copperBaked.metalnessRgba8.size() == 64u * 64u * 4u);
        REQUIRE(copperBaked.roughnessRgba8.size() == 64u * 64u * 4u);
        REQUIRE(copperBaked.averageFuzzWeight >= 0.0f);
        REQUIRE(copperBaked.averageFuzzWeight <= 1.0f);

        float minLum = 1e9f, maxLum = -1e9f;
        for (size_t i = 0; i < 64u * 64u; ++i) {
            const float r = copperBaked.baseColorRgbaFloat[i * 4u + 0u];
            const float g = copperBaked.baseColorRgbaFloat[i * 4u + 1u];
            const float b = copperBaked.baseColorRgbaFloat[i * 4u + 2u];
            REQUIRE(std::isfinite(r));
            REQUIRE(std::isfinite(g));
            REQUIRE(std::isfinite(b));
            const float lum = 0.2126f * r + 0.7152f * g + 0.0722f * b;
            minLum = std::min(minLum, lum);
            maxLum = std::max(maxLum, lum);
        }
        REQUIRE(maxLum > 0.05f);
        REQUIRE((maxLum - minLum) > 0.02f); // Procedural patina/copper varies across UV space

        uint8_t minMet = 255u, maxMet = 0u;
        uint8_t minRgh = 255u, maxRgh = 0u;
        for (size_t i = 0; i < 64u * 64u; ++i) {
            minMet = std::min(minMet, copperBaked.metalnessRgba8[i * 4u]);
            maxMet = std::max(maxMet, copperBaked.metalnessRgba8[i * 4u]);
            minRgh = std::min(minRgh, copperBaked.roughnessRgba8[i * 4u]);
            maxRgh = std::max(maxRgh, copperBaked.roughnessRgba8[i * 4u]);
        }
        REQUIRE(maxMet > minMet);
        REQUIRE(maxRgh > minRgh);

        const BakedProceduralMaps brushedBaked =
            compiler.bakeProceduralMaps(mtlxPath, "Mtlx_NormalPerturbedBrushed", 64u);
        REQUIRE(brushedBaked.valid);
        REQUIRE(brushedBaked.hasNormal);
        REQUIRE(brushedBaked.normalRgba8.size() == 64u * 64u * 4u);
        uint8_t minNx = 255u, maxNx = 0u, minNy = 255u, maxNy = 0u;
        for (size_t i = 0; i < 64u * 64u; ++i) {
            minNx = std::min(minNx, brushedBaked.normalRgba8[i * 4u + 0u]);
            maxNx = std::max(maxNx, brushedBaked.normalRgba8[i * 4u + 0u]);
            minNy = std::min(minNy, brushedBaked.normalRgba8[i * 4u + 1u]);
            maxNy = std::max(maxNy, brushedBaked.normalRgba8[i * 4u + 1u]);
            REQUIRE(brushedBaked.normalRgba8[i * 4u + 2u] >= 128u); // Tangent-space +Z hemisphere
        }
        REQUIRE(((maxNx - minNx) > 2 || (maxNy - minNy) > 2)); // Non-flat perturbed normal map

        // Also verify compileGBufferFromXml on inline procedural XML
        const std::string inlineXml = R"XML(<?xml version="1.0"?>
<materialx version="1.39" colorspace="lin_rec709">
  <open_pbr_surface name="SR_EmissiveNeon" type="surfaceshader">
    <input name="base_color" type="color3" value="0.1, 0.2, 0.8" />
    <input name="specular_roughness" type="float" value="0.15" />
    <input name="emission_color" type="color3" value="1.0, 0.4, 0.1" />
    <input name="emission_luminance" type="float" value="250.0" />
  </open_pbr_surface>
  <surfacematerial name="Mtlx_EmissiveNeon" type="material">
    <input name="surfaceshader" type="surfaceshader" nodename="SR_EmissiveNeon" />
  </surfacematerial>
</materialx>)XML";
        MaterialCompiledArtifact xmlArt = compiler.compileGBufferFromXml(inlineXml, "Mtlx_EmissiveNeon");
        INFO("compileGBufferFromXml error: " << xmlArt.errorMessage);
        REQUIRE(xmlArt.success);
        REQUIRE(xmlArt.hasValidSpirv());
        vk::Pipeline xmlPipe = cache.getOrCreateGBufferPipeline(
            vkFixture.context, gbufferRP, gbufferPL, xmlArt.contentHash, xmlArt.vertexSpirv, xmlArt.fragmentSpirv);
        REQUIRE(static_cast<bool>(xmlPipe));

        // Verify high-level Material::compileGBuffer() wrapper
        Material checkerMat = Material::fromMaterialXFile(compiler, mtlxPath, "Mtlx_ProceduralChecker");
        REQUIRE(checkerMat.compileGBuffer(compiler));
        REQUIRE(checkerMat.hasCompiledGBufferArtifact());
        REQUIRE(checkerMat.getCompiledGBufferArtifact()->hasValidSpirv());
        REQUIRE(cache.getCachedPipelineCount() >= 1u);
    }

    // Verify ASWF Examples/OpenPbr/*.mtlx also specialize cleanly into G-Buffer MRT pipelines
    SECTION("ASWF Examples/OpenPbr G-Buffer MRT specialization (when source tree present)") {
        const fs::path examplesDir = findMaterialXOpenPbrExamplesDir();
        if (examplesDir.empty()) {
            cache.cleanup(vkFixture.context);
            dev.destroyPipelineLayout(gbufferPL);
            dev.destroyDescriptorSetLayout(sceneDsl);
            dev.destroyRenderPass(gbufferRP);
            SKIP("MaterialX v1.39.6 Examples/OpenPbr directory not present on host");
        }
        size_t compiledExamples = 0u;
        for (const char* filename : {"open_pbr_carpaint.mtlx", "open_pbr_velvet.mtlx", "open_pbr_lightbulb.mtlx"}) {
            const fs::path exPath = examplesDir / filename;
            if (!fs::exists(exPath)) {
                continue;
            }
            MaterialCompiledArtifact exArt = compiler.compileGBufferShader(exPath);
            INFO("ASWF G-Buffer specialization " << filename << " error: " << exArt.errorMessage);
            REQUIRE(exArt.success);
            REQUIRE(exArt.hasValidSpirv());
            vk::Pipeline exPipe = cache.getOrCreateGBufferPipeline(
                vkFixture.context, gbufferRP, gbufferPL, exArt.contentHash, exArt.vertexSpirv, exArt.fragmentSpirv);
            REQUIRE(static_cast<bool>(exPipe));
            ++compiledExamples;
        }
        REQUIRE(compiledExamples == 3u);
        REQUIRE(cache.getCachedPipelineCount() >= 1u);
    }

    cache.cleanup(vkFixture.context);
    REQUIRE(cache.getCachedPipelineCount() == 0u);

    dev.destroyPipelineLayout(gbufferPL);
    dev.destroyDescriptorSetLayout(sceneDsl);
    dev.destroyRenderPass(gbufferRP);

    REQUIRE(vkFixture.context.getValidationErrorCount() == 0);
}

// ============================================================================
// 8. Wave 2B: TemporalUpscaler (Halton Jitter, TAAU 640x360->1280x720, Resize, RCAS)
// ============================================================================

namespace {

struct TestGpuImg {
    vk::Image image;
    VmaAllocation allocation = VK_NULL_HANDLE;
    vk::ImageView view;
    vk::Format format = vk::Format::eUndefined;
    uint32_t width = 0;
    uint32_t height = 0;
};

void createAndUploadTestImage2D(VulkanContext& ctx, uint32_t w, uint32_t h, vk::Format format, const void* data,
                                vk::DeviceSize byteSize, TestGpuImg& out) {
    VkImageCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.extent = {w, h, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.format = static_cast<VkFormat>(format);
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;

    VkImage rawImg = VK_NULL_HANDLE;
    REQUIRE(vmaCreateImage(ctx.getVmaAllocator(), &ci, &ai, &rawImg, &out.allocation, nullptr) == VK_SUCCESS);
    out.image = vk::Image(rawImg);
    out.format = format;
    out.width = w;
    out.height = h;

    VulkanBuffer staging;
    REQUIRE(staging.createVma(ctx, byteSize, vk::BufferUsageFlagBits::eTransferSrc, VMA_MEMORY_USAGE_AUTO,
                              VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                              vk::MemoryPropertyFlagBits::eHostVisible));
    VmaAllocationInfo sInfo{};
    vmaGetAllocationInfo(ctx.getVmaAllocator(), staging.getAllocation(), &sInfo);
    std::memcpy(sInfo.pMappedData, data, static_cast<size_t>(byteSize));
    (void)vmaFlushAllocation(ctx.getVmaAllocator(), staging.getAllocation(), 0, byteSize);

    vk::CommandBuffer cmd = ctx.beginSingleTimeCommands();
    REQUIRE(static_cast<bool>(cmd));

    vk::ImageMemoryBarrier toDst{};
    toDst.setOldLayout(vk::ImageLayout::eUndefined)
        .setNewLayout(vk::ImageLayout::eTransferDstOptimal)
        .setSrcQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED)
        .setDstQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED)
        .setImage(out.image)
        .setSubresourceRange(vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1})
        .setDstAccessMask(vk::AccessFlagBits::eTransferWrite);
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTopOfPipe, vk::PipelineStageFlagBits::eTransfer, {}, 0, nullptr, 0,
                        nullptr, 1, &toDst);

    vk::BufferImageCopy region{};
    region.setImageSubresource(vk::ImageSubresourceLayers{vk::ImageAspectFlagBits::eColor, 0, 0, 1})
        .setImageExtent(vk::Extent3D{w, h, 1});
    cmd.copyBufferToImage(staging.getBuffer(), out.image, vk::ImageLayout::eTransferDstOptimal, 1, &region);

    vk::ImageMemoryBarrier toSample{};
    toSample.setOldLayout(vk::ImageLayout::eTransferDstOptimal)
        .setNewLayout(vk::ImageLayout::eShaderReadOnlyOptimal)
        .setSrcQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED)
        .setDstQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED)
        .setImage(out.image)
        .setSubresourceRange(vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1})
        .setSrcAccessMask(vk::AccessFlagBits::eTransferWrite)
        .setDstAccessMask(vk::AccessFlagBits::eShaderRead);
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eComputeShader, {}, 0, nullptr,
                        0, nullptr, 1, &toSample);

    REQUIRE(ctx.endSingleTimeCommands(cmd));
    staging.cleanup(ctx);

    vk::ImageViewCreateInfo vi{};
    vi.setImage(out.image)
        .setViewType(vk::ImageViewType::e2D)
        .setFormat(format)
        .setSubresourceRange(vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1});
    REQUIRE(ctx.getDevice().createImageView(&vi, nullptr, &out.view) == vk::Result::eSuccess);
}

void destroyTestImage2D(VulkanContext& ctx, TestGpuImg& img) {
    if (ctx.getDevice() && img.view) {
        ctx.getDevice().destroyImageView(img.view);
    }
    if (ctx.getVmaAllocator() != VK_NULL_HANDLE && img.image && img.allocation != VK_NULL_HANDLE) {
        vmaDestroyImage(ctx.getVmaAllocator(), static_cast<VkImage>(img.image), img.allocation);
    }
    img = TestGpuImg{};
}

std::vector<glm::vec4> readbackRgba16fImage(VulkanContext& ctx, vk::Image img, uint32_t w, uint32_t h) {
    const vk::DeviceSize byteSize = static_cast<vk::DeviceSize>(w) * h * 4u * sizeof(uint16_t);
    VulkanBuffer readBuf;
    REQUIRE(readBuf.createVma(ctx, byteSize, vk::BufferUsageFlagBits::eTransferDst, VMA_MEMORY_USAGE_AUTO,
                              VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                              vk::MemoryPropertyFlagBits::eHostVisible));

    vk::CommandBuffer cmd = ctx.beginSingleTimeCommands();
    REQUIRE(static_cast<bool>(cmd));

    vk::ImageMemoryBarrier toSrc{};
    toSrc.setOldLayout(vk::ImageLayout::eShaderReadOnlyOptimal)
        .setNewLayout(vk::ImageLayout::eTransferSrcOptimal)
        .setSrcQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED)
        .setDstQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED)
        .setImage(img)
        .setSubresourceRange(vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1})
        .setSrcAccessMask(vk::AccessFlagBits::eShaderRead)
        .setDstAccessMask(vk::AccessFlagBits::eTransferRead);
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eTransfer, {}, 0, nullptr,
                        0, nullptr, 1, &toSrc);

    vk::BufferImageCopy region{};
    region.setImageSubresource(vk::ImageSubresourceLayers{vk::ImageAspectFlagBits::eColor, 0, 0, 1})
        .setImageExtent(vk::Extent3D{w, h, 1});
    cmd.copyImageToBuffer(img, vk::ImageLayout::eTransferSrcOptimal, readBuf.getBuffer(), 1, &region);

    vk::ImageMemoryBarrier toRead{};
    toRead.setOldLayout(vk::ImageLayout::eTransferSrcOptimal)
        .setNewLayout(vk::ImageLayout::eShaderReadOnlyOptimal)
        .setSrcQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED)
        .setDstQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED)
        .setImage(img)
        .setSubresourceRange(vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1})
        .setSrcAccessMask(vk::AccessFlagBits::eTransferRead)
        .setDstAccessMask(vk::AccessFlagBits::eShaderRead);
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eComputeShader, {}, 0, nullptr,
                        0, nullptr, 1, &toRead);

    REQUIRE(ctx.endSingleTimeCommands(cmd));

    (void)vmaInvalidateAllocation(ctx.getVmaAllocator(), readBuf.getAllocation(), 0, byteSize);
    VmaAllocationInfo rInfo{};
    vmaGetAllocationInfo(ctx.getVmaAllocator(), readBuf.getAllocation(), &rInfo);
    const auto* halfPtr = static_cast<const uint16_t*>(rInfo.pMappedData);

    std::vector<glm::vec4> pixels(static_cast<size_t>(w) * h);
    for (size_t i = 0; i < pixels.size(); ++i) {
        pixels[i] = glm::vec4(glm::unpackHalf1x16(halfPtr[i * 4u + 0u]), glm::unpackHalf1x16(halfPtr[i * 4u + 1u]),
                              glm::unpackHalf1x16(halfPtr[i * 4u + 2u]), glm::unpackHalf1x16(halfPtr[i * 4u + 3u]));
    }
    readBuf.cleanup(ctx);
    return pixels;
}

} // namespace

TEST_CASE("TemporalUpscaler Halton jitter distribution, backend discovery, 640x360->1280x720 TAAU+RCAS & resize",
          "[material][upscaler][taau][vulkan]") {
    // 1. Backend discovery & graceful fallback
    REQUIRE(TemporalUpscaler::isBackendAvailable(UpscalerBackend::None));
    REQUIRE(TemporalUpscaler::isBackendAvailable(UpscalerBackend::BuiltinTAAU));
    REQUIRE(TemporalUpscaler::resolveEffectiveBackend(UpscalerBackend::BuiltinTAAU) == UpscalerBackend::BuiltinTAAU);
    // Optional third-party SDK backends gracefully fall back to BuiltinTAAU when SDK not linked
    for (UpscalerBackend b : {UpscalerBackend::DLSS, UpscalerBackend::FSR, UpscalerBackend::XeSS}) {
        const UpscalerBackend resolved = TemporalUpscaler::resolveEffectiveBackend(b);
        REQUIRE((resolved == b || resolved == UpscalerBackend::BuiltinTAAU));
    }

    const vk::Extent2D scaled = TemporalUpscaler::computeRenderExtent(1280, 720, 0.5f);
    REQUIRE(scaled.width == 640u);
    REQUIRE(scaled.height == 360u);
    const vk::Extent2D clampedLow = TemporalUpscaler::computeRenderExtent(1280, 720, 0.1f);
    REQUIRE(clampedLow.width == 640u);

    // 2. Halton (2, 3) 16-phase sub-pixel jitter distribution checks
    glm::vec2 mean(0.0f);
    std::set<std::pair<int, int>> uniqueSamples;
    for (uint32_t f = 0; f < TemporalUpscaler::kJitterPhaseCount; ++f) {
        const glm::vec2 jp = TemporalUpscaler::computeJitterPixels(f);
        REQUIRE(jp.x >= -0.5f);
        REQUIRE(jp.x <= 0.5f);
        REQUIRE(jp.y >= -0.5f);
        REQUIRE(jp.y <= 0.5f);
        mean += jp;
        uniqueSamples.insert(
            {static_cast<int>(std::lround(jp.x * 10000.0f)), static_cast<int>(std::lround(jp.y * 10000.0f))});

        // Periodic modulo 16
        const glm::vec2 jpWrap = TemporalUpscaler::computeJitterPixels(f + TemporalUpscaler::kJitterPhaseCount);
        REQUIRE(jpWrap.x == Catch::Approx(jp.x));
        REQUIRE(jpWrap.y == Catch::Approx(jp.y));

        // NDC scaling matches 2 * px / renderExtent
        const glm::vec2 ndc = TemporalUpscaler::computeJitterNDC(f, 640u, 360u);
        REQUIRE(ndc.x == Catch::Approx(2.0f * jp.x / 640.0f));
        REQUIRE(ndc.y == Catch::Approx(2.0f * jp.y / 360.0f));
    }
    mean /= static_cast<float>(TemporalUpscaler::kJitterPhaseCount);
    REQUIRE(uniqueSamples.size() == TemporalUpscaler::kJitterPhaseCount);
    REQUIRE(std::abs(mean.x) < 0.08f);
    REQUIRE(std::abs(mean.y) < 0.08f);

    // 3. Live RTX 3080 GPU upscale dispatch: 640x360 -> 1280x720 across 4 frames + RCAS check + resize(960x540 -> 1920x1080)
    usd_vk::test::ScopedVulkanTestContext vkFixture(256, 256, true, "temporal_upscaler_gpu_test");
    SKIP_IF_NO_DISPLAY(vkFixture);
    REQUIRE(vkFixture.ready());

    constexpr uint32_t kRenderW = 640u;
    constexpr uint32_t kRenderH = 360u;
    constexpr uint32_t kDisplayW = 1280u;
    constexpr uint32_t kDisplayH = 720u;

    // Build crisp high-contrast HDR checkerboard input (values 0.15 and 3.5 HDR) + depth + zero motion vectors
    std::vector<uint16_t> colorHalf(static_cast<size_t>(kRenderW) * kRenderH * 4u);
    std::vector<float> depthF32(static_cast<size_t>(kRenderW) * kRenderH, 0.35f);
    std::vector<uint16_t> motionHalf(static_cast<size_t>(kRenderW) * kRenderH * 4u, 0u);
    for (uint32_t y = 0; y < kRenderH; ++y) {
        for (uint32_t x = 0; x < kRenderW; ++x) {
            const bool hi = (((x / 8u) + (y / 8u)) & 1u) != 0u;
            const size_t idx = (static_cast<size_t>(y) * kRenderW + x) * 4u;
            colorHalf[idx + 0u] = glm::packHalf1x16(hi ? 3.5f : 0.15f);
            colorHalf[idx + 1u] = glm::packHalf1x16(hi ? 2.2f : 0.25f);
            colorHalf[idx + 2u] = glm::packHalf1x16(hi ? 1.1f : 0.45f);
            colorHalf[idx + 3u] = glm::packHalf1x16(1.0f);
        }
    }

    TestGpuImg inColor{}, inDepth{}, inMotion{};
    createAndUploadTestImage2D(vkFixture.context, kRenderW, kRenderH, vk::Format::eR16G16B16A16Sfloat, colorHalf.data(),
                               colorHalf.size() * sizeof(uint16_t), inColor);
    createAndUploadTestImage2D(vkFixture.context, kRenderW, kRenderH, vk::Format::eR32Sfloat, depthF32.data(),
                               depthF32.size() * sizeof(float), inDepth);
    createAndUploadTestImage2D(vkFixture.context, kRenderW, kRenderH, vk::Format::eR16G16B16A16Sfloat,
                               motionHalf.data(), motionHalf.size() * sizeof(uint16_t), inMotion);

    UpscalerConfig cfg{};
    cfg.backend = UpscalerBackend::BuiltinTAAU;
    cfg.renderScale = 0.5f;
    cfg.sharpness = 0.5f;
    cfg.enableRCAS = true;

    TemporalUpscaler upscaler;
    REQUIRE(upscaler.initialize(vkFixture.context, kRenderW, kRenderH, kDisplayW, kDisplayH, cfg));
    REQUIRE(upscaler.isInitialized());
    REQUIRE(static_cast<bool>(upscaler.getOutputImage()));
    REQUIRE(static_cast<bool>(upscaler.getOutputImageView()));

    // Dispatch identical 4-frame sequence (Halton phases 0..3) after resetHistory():
    //   Pass A: sharpness = 0.0 (unsharpened)
    //   Pass B: sharpness = 0.0 again (determinism check -> diff must be ~0)
    //   Pass C: sharpness = 0.85 (same exact Halton phase & temporal history -> isolates RCAS!)
    auto runSequence = [&](float sharpness) {
        upscaler.resetHistory();
        for (uint32_t frame = 0; frame < 4u; ++frame) {
            vk::CommandBuffer cmd = vkFixture.context.beginSingleTimeCommands();
            REQUIRE(static_cast<bool>(cmd));
            upscaler.recordUpscale(cmd, inColor.view, inDepth.view, inMotion.view, frame, sharpness);
            REQUIRE(vkFixture.context.endSingleTimeCommands(cmd));
        }
        return readbackRgba16fImage(vkFixture.context, upscaler.getOutputImage(), kDisplayW, kDisplayH);
    };

    const auto outUnsharpened = runSequence(0.0f);
    const auto outUnsharpened2 = runSequence(0.0f);
    const auto outSharpened = runSequence(0.85f);
    REQUIRE(outUnsharpened.size() == static_cast<size_t>(kDisplayW) * kDisplayH);
    REQUIRE(outUnsharpened2.size() == outUnsharpened.size());
    REQUIRE(outSharpened.size() == outUnsharpened.size());

    size_t nonZeroCount = 0u;
    size_t hdrBrightCount = 0u;
    double determinismDiffSum = 0.0;
    double rcasDiffSum = 0.0;
    for (size_t i = 0; i < outSharpened.size(); ++i) {
        const glm::vec4& p = outSharpened[i];
        REQUIRE(std::isfinite(p.r));
        REQUIRE(std::isfinite(p.g));
        REQUIRE(std::isfinite(p.b));
        REQUIRE(p.r >= 0.0f);
        REQUIRE(p.g >= 0.0f);
        REQUIRE(p.b >= 0.0f);
        if (p.r > 0.05f || p.g > 0.05f || p.b > 0.05f) {
            ++nonZeroCount;
        }
        if (p.r > 2.0f) {
            ++hdrBrightCount;
        }
        determinismDiffSum += std::abs(outUnsharpened2[i].r - outUnsharpened[i].r);
        rcasDiffSum += std::abs(p.r - outUnsharpened[i].r);
    }
    REQUIRE(nonZeroCount == outSharpened.size());
    REQUIRE(hdrBrightCount > outSharpened.size() / 4u);
    REQUIRE(determinismDiffSum < 1e-2); // Identical jitter phase & history is deterministic
    REQUIRE(rcasDiffSum > 1.0);         // RCAS at identical jitter phase measurably sharpens edges!

    // 4. Resize to 960x540 -> 1920x1080 and verify clean GPU execution & readback
    constexpr uint32_t kRenderW2 = 960u;
    constexpr uint32_t kRenderH2 = 540u;
    constexpr uint32_t kDisplayW2 = 1920u;
    constexpr uint32_t kDisplayH2 = 1080u;

    destroyTestImage2D(vkFixture.context, inColor);
    destroyTestImage2D(vkFixture.context, inDepth);
    destroyTestImage2D(vkFixture.context, inMotion);

    std::vector<uint16_t> colorHalf2(static_cast<size_t>(kRenderW2) * kRenderH2 * 4u);
    std::vector<float> depthF32_2(static_cast<size_t>(kRenderW2) * kRenderH2, 0.5f);
    std::vector<uint16_t> motionHalf2(static_cast<size_t>(kRenderW2) * kRenderH2 * 4u, 0u);
    for (size_t i = 0; i < static_cast<size_t>(kRenderW2) * kRenderH2; ++i) {
        colorHalf2[i * 4u + 0u] = glm::packHalf1x16(1.8f);
        colorHalf2[i * 4u + 1u] = glm::packHalf1x16(0.9f);
        colorHalf2[i * 4u + 2u] = glm::packHalf1x16(0.45f);
        colorHalf2[i * 4u + 3u] = glm::packHalf1x16(1.0f);
    }
    createAndUploadTestImage2D(vkFixture.context, kRenderW2, kRenderH2, vk::Format::eR16G16B16A16Sfloat,
                               colorHalf2.data(), colorHalf2.size() * sizeof(uint16_t), inColor);
    createAndUploadTestImage2D(vkFixture.context, kRenderW2, kRenderH2, vk::Format::eR32Sfloat, depthF32_2.data(),
                               depthF32_2.size() * sizeof(float), inDepth);
    createAndUploadTestImage2D(vkFixture.context, kRenderW2, kRenderH2, vk::Format::eR16G16B16A16Sfloat,
                               motionHalf2.data(), motionHalf2.size() * sizeof(uint16_t), inMotion);

    REQUIRE(upscaler.resize(vkFixture.context, kRenderW2, kRenderH2, kDisplayW2, kDisplayH2));
    REQUIRE(upscaler.getDisplayExtent().width == kDisplayW2);
    REQUIRE(upscaler.getDisplayExtent().height == kDisplayH2);

    upscaler.resetHistory();
    for (uint32_t frame = 0; frame < 2u; ++frame) {
        vk::CommandBuffer cmd = vkFixture.context.beginSingleTimeCommands();
        REQUIRE(static_cast<bool>(cmd));
        upscaler.recordUpscale(cmd, inColor.view, inDepth.view, inMotion.view, frame, 0.25f);
        REQUIRE(vkFixture.context.endSingleTimeCommands(cmd));
    }

    const auto outResized = readbackRgba16fImage(vkFixture.context, upscaler.getOutputImage(), kDisplayW2, kDisplayH2);
    REQUIRE(outResized.size() == static_cast<size_t>(kDisplayW2) * kDisplayH2);
    // Spot-check center pixel & corners for exact HDR flat color preservation
    const glm::vec4 centerPx = outResized[static_cast<size_t>(kDisplayH2 / 2u) * kDisplayW2 + (kDisplayW2 / 2u)];
    REQUIRE(std::isfinite(centerPx.r));
    REQUIRE(centerPx.r == Catch::Approx(1.8f).margin(0.05f));
    REQUIRE(centerPx.g == Catch::Approx(0.9f).margin(0.05f));
    REQUIRE(centerPx.b == Catch::Approx(0.45f).margin(0.05f));

    destroyTestImage2D(vkFixture.context, inColor);
    destroyTestImage2D(vkFixture.context, inDepth);
    destroyTestImage2D(vkFixture.context, inMotion);
    upscaler.cleanup(vkFixture.context);
    REQUIRE(!upscaler.isInitialized());
    REQUIRE(vkFixture.context.getValidationErrorCount() == 0);
}

// ============================================================================
// Unified 3-Way Opacity Classifier Parity Across DDS (BC4), EXR, PNG & UDIM
// ============================================================================

TEST_CASE("Issue #5A-2: classifyOpacityRoughnessFromTextures matches identically across DDS (BC4), EXR, PNG, and UDIM",
          "[material][opacity][classifier]") {
    TempDirGuard tmpDir("usd_vk_opacity_classifier_parity");

    auto writeBc4Dds = [&](const fs::path& p, uint32_t w, uint32_t h,
                           const std::function<void(uint32_t bx, uint32_t by, uint8_t block[8])>& fillBlock) {
        const uint32_t bw = std::max(1u, (w + 3u) / 4u);
        const uint32_t bh = std::max(1u, (h + 3u) / 4u);
        const uint32_t linSize = bw * bh * 8u;
        uint8_t hdr[148]{};
        auto put32 = [&](size_t off, uint32_t v) { std::memcpy(hdr + off, &v, sizeof(uint32_t)); };
        put32(0, 0x20534444u); // "DDS "
        put32(4, 124u);
        put32(8, 0x00081007u);
        put32(12, h);
        put32(16, w);
        put32(20, linSize);
        put32(28, 1u);
        put32(76, 32u);
        put32(80, 0x4u);
        put32(84, 0x30315844u); // "DX10"
        put32(108, 0x1000u);
        put32(128, 80u); // DXGI_FORMAT_BC4_UNORM
        put32(132, 3u);
        put32(140, 1u);

        std::vector<uint8_t> data(static_cast<size_t>(linSize), 0u);
        for (uint32_t by = 0; by < bh; ++by) {
            for (uint32_t bx = 0; bx < bw; ++bx) {
                fillBlock(bx, by, data.data() + static_cast<size_t>((by * bw + bx) * 8u));
            }
        }
        std::ofstream ofs(p, std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(hdr), sizeof(hdr));
        ofs.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    };

    auto writePngAndExr = [&](const fs::path& pngPath, const fs::path& exrPath, int w, int h,
                              const std::function<float(int x, int y)>& evalVal) {
        std::vector<uint8_t> pngData(static_cast<size_t>(w) * h);
        std::vector<float> exrRgba(static_cast<size_t>(w) * h * 4u);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const float v = std::clamp(evalVal(x, y), 0.0f, 1.0f);
                const size_t idx = static_cast<size_t>(y) * w + x;
                pngData[idx] = static_cast<uint8_t>(std::lround(v * 255.0f));
                exrRgba[idx * 4u + 0u] = v;
                exrRgba[idx * 4u + 1u] = v;
                exrRgba[idx * 4u + 2u] = v;
                exrRgba[idx * 4u + 3u] = 1.0f;
            }
        }
        REQUIRE(stbi_write_png(pngPath.string().c_str(), w, h, 1, pngData.data(), w) != 0);
        const char* err = nullptr;
        const int ret = SaveEXR(exrRgba.data(), w, h, 4, 0, exrPath.string().c_str(), &err);
        if (err) {
            FreeEXRErrorMessage(err);
        }
        REQUIRE(ret == TINYEXR_SUCCESS);
    };

    constexpr int kDim = 96; // 24x24 exact 4x4 blocks

    // 1. OpaqueFabric: high-variance knit weave (12 yarn pixels = 1.0, 4 gap pixels = 0.12 -> mean=0.78, spread=0.88)
    //    paired with rough matte wool (roughness = 0.80)
    const fs::path fabOpDds = tmpDir.path / "fab_op.1001.dds";
    const fs::path fabRgDds = tmpDir.path / "fab_rg.1001.dds";
    writeBc4Dds(fabOpDds, kDim, kDim, [](uint32_t, uint32_t, uint8_t b[8]) {
        b[0] = 255;
        b[1] = 30;
        uint64_t bits = 0u;
        for (int k = 12; k < 16; ++k) {
            bits |= (1ull << (3u * static_cast<uint32_t>(k)));
        }
        for (int i = 0; i < 6; ++i) {
            b[2 + i] = static_cast<uint8_t>((bits >> (8 * i)) & 0xFFu);
        }
    });
    writeBc4Dds(fabRgDds, kDim, kDim, [](uint32_t, uint32_t, uint8_t b[8]) {
        b[0] = 208;
        b[1] = 200;
        std::memset(b + 2, 0, 6);
    });
    const fs::path fabOpPng = tmpDir.path / "fab_op.png";
    const fs::path fabOpExr = tmpDir.path / "fab_op.exr";
    const fs::path fabRgPng = tmpDir.path / "fab_rg.png";
    const fs::path fabRgExr = tmpDir.path / "fab_rg.exr";
    writePngAndExr(fabOpPng, fabOpExr, kDim, kDim, [](int, int y) { return ((y % 4) == 3) ? 0.12f : 1.0f; });
    writePngAndExr(fabRgPng, fabRgExr, kDim, kDim, [](int, int) { return 0.80f; });

    REQUIRE(classifyOpacityRoughnessFromTextures((tmpDir.path / "fab_op.<UDIM>.dds").string(),
                                                 (tmpDir.path / "fab_rg.<UDIM>.dds").string()) ==
            OpacityClassification::OpaqueFabric);
    REQUIRE(classifyOpacityRoughnessFromTextures(fabOpExr.string(), fabRgExr.string()) ==
            OpacityClassification::OpaqueFabric);
    REQUIRE(classifyOpacityRoughnessFromTextures(fabOpPng.string(), fabRgPng.string()) ==
            OpacityClassification::OpaqueFabric);
    // Scalar roughness fallback when roughnessTexturePath is empty
    REQUIRE(classifyOpacityRoughnessFromTextures(fabOpPng.string(), "", 0.80f) == OpacityClassification::OpaqueFabric);

    // 2. SolidGlass: smooth clear glass (opacity = 0.12, roughness = 0.06) with 50% UV black gutter
    const fs::path glsOpDds = tmpDir.path / "gls_op.dds";
    const fs::path glsRgDds = tmpDir.path / "gls_rg.dds";
    writeBc4Dds(glsOpDds, kDim, kDim, [](uint32_t bx, uint32_t, uint8_t b[8]) {
        b[0] = (bx < 12) ? 0 : 32;
        b[1] = (bx < 12) ? 0 : 28;
        std::memset(b + 2, 0, 6);
    });
    writeBc4Dds(glsRgDds, kDim, kDim, [](uint32_t bx, uint32_t, uint8_t b[8]) {
        b[0] = (bx < 12) ? 0 : 16;
        b[1] = (bx < 12) ? 0 : 14;
        std::memset(b + 2, 0, 6);
    });
    const fs::path glsOpPng = tmpDir.path / "gls_op.png";
    const fs::path glsOpExr = tmpDir.path / "gls_op.exr";
    const fs::path glsRgPng = tmpDir.path / "gls_rg.png";
    const fs::path glsRgExr = tmpDir.path / "gls_rg.exr";
    writePngAndExr(glsOpPng, glsOpExr, kDim, kDim, [](int x, int) { return (x < 48) ? 0.0f : 0.12f; });
    writePngAndExr(glsRgPng, glsRgExr, kDim, kDim, [](int x, int) { return (x < 48) ? 0.0f : 0.06f; });

    REQUIRE(classifyOpacityRoughnessFromTextures(glsOpDds.string(), glsRgDds.string()) ==
            OpacityClassification::SolidGlass);
    REQUIRE(classifyOpacityRoughnessFromTextures(glsOpExr.string(), glsRgExr.string()) ==
            OpacityClassification::SolidGlass);
    REQUIRE(classifyOpacityRoughnessFromTextures(glsOpPng.string(), glsRgPng.string()) ==
            OpacityClassification::SolidGlass);

    // 3. BacklitTranslucent: smooth satin translucent skylight (opacity = 0.85, roughness = 0.45)
    const fs::path skyOpDds = tmpDir.path / "sky_op.dds";
    const fs::path skyRgDds = tmpDir.path / "sky_rg.dds";
    writeBc4Dds(skyOpDds, kDim, kDim, [](uint32_t, uint32_t, uint8_t b[8]) {
        b[0] = 220;
        b[1] = 214;
        std::memset(b + 2, 0, 6);
    });
    writeBc4Dds(skyRgDds, kDim, kDim, [](uint32_t, uint32_t, uint8_t b[8]) {
        b[0] = 118;
        b[1] = 112;
        std::memset(b + 2, 0, 6);
    });
    const fs::path skyOpPng = tmpDir.path / "sky_op.png";
    const fs::path skyOpExr = tmpDir.path / "sky_op.exr";
    const fs::path skyRgPng = tmpDir.path / "sky_rg.png";
    const fs::path skyRgExr = tmpDir.path / "sky_rg.exr";
    writePngAndExr(skyOpPng, skyOpExr, kDim, kDim, [](int, int) { return 0.85f; });
    writePngAndExr(skyRgPng, skyRgExr, kDim, kDim, [](int, int) { return 0.45f; });

    REQUIRE(classifyOpacityRoughnessFromTextures(skyOpDds.string(), skyRgDds.string()) ==
            OpacityClassification::BacklitTranslucent);
    REQUIRE(classifyOpacityRoughnessFromTextures(skyOpExr.string(), skyRgExr.string()) ==
            OpacityClassification::BacklitTranslucent);
    REQUIRE(classifyOpacityRoughnessFromTextures(skyOpPng.string(), skyRgPng.string()) ==
            OpacityClassification::BacklitTranslucent);

    // 4. Unknown: missing files / empty paths
    REQUIRE(classifyOpacityRoughnessFromTextures("", "") == OpacityClassification::Unknown);
    REQUIRE(classifyOpacityRoughnessFromTextures((tmpDir.path / "missing_op.dds").string(),
                                                 (tmpDir.path / "missing_rg.dds").string()) ==
            OpacityClassification::Unknown);

    // 5. Issue #5A-2 regression: knit-pore zeroed roughness (opacity=0 <-> roughness=0 inside 4x4 weave blocks)
    //    must still classify as OpaqueFabric and derive a matte yarn roughness floor >= 0.50 across DDS/EXR/PNG,
    //    while SolidGlass / BacklitTranslucent / Unknown MUST keep solidRoughnessFloor == 0.0f!
    const fs::path poreOpDds = tmpDir.path / "pore_op.1001.dds";
    const fs::path poreRgDds = tmpDir.path / "pore_rg.1001.dds";
    writeBc4Dds(poreOpDds, kDim, kDim, [](uint32_t, uint32_t, uint8_t b[8]) {
        b[0] = 255; // solid yarn
        b[1] = 0;   // knit pore gap (opacity == 0)
        uint64_t bits = 0u;
        for (int k = 12; k < 16; ++k) {
            bits |= (1ull << (3u * static_cast<uint32_t>(k)));
        }
        for (int i = 0; i < 6; ++i) {
            b[2 + i] = static_cast<uint8_t>((bits >> (8 * i)) & 0xFFu);
        }
    });
    writeBc4Dds(poreRgDds, kDim, kDim, [](uint32_t, uint32_t, uint8_t b[8]) {
        b[0] = 186; // matte wool yarn (~0.73)
        b[1] = 0;   // baked zero roughness in knit pores (0.00 -> causes glossy mirror pinpricks if unfloored!)
        uint64_t bits = 0u;
        for (int k = 12; k < 16; ++k) {
            bits |= (1ull << (3u * static_cast<uint32_t>(k)));
        }
        for (int i = 0; i < 6; ++i) {
            b[2 + i] = static_cast<uint8_t>((bits >> (8 * i)) & 0xFFu);
        }
    });
    const fs::path poreOpPng = tmpDir.path / "pore_op.png";
    const fs::path poreOpExr = tmpDir.path / "pore_op.exr";
    const fs::path poreRgPng = tmpDir.path / "pore_rg.png";
    const fs::path poreRgExr = tmpDir.path / "pore_rg.exr";
    writePngAndExr(poreOpPng, poreOpExr, kDim, kDim, [](int, int y) { return ((y % 4) == 3) ? 0.0f : 1.0f; });
    writePngAndExr(poreRgPng, poreRgExr, kDim, kDim, [](int, int y) { return ((y % 4) == 3) ? 0.0f : 0.73f; });

    const auto poreDdsRes = classifyOpacityRoughnessDetailed((tmpDir.path / "pore_op.<UDIM>.dds").string(),
                                                             (tmpDir.path / "pore_rg.<UDIM>.dds").string());
    const auto poreExrRes = classifyOpacityRoughnessDetailed(poreOpExr.string(), poreRgExr.string());
    const auto porePngRes = classifyOpacityRoughnessDetailed(poreOpPng.string(), poreRgPng.string());
    REQUIRE(poreDdsRes.classification == OpacityClassification::OpaqueFabric);
    REQUIRE(poreExrRes.classification == OpacityClassification::OpaqueFabric);
    REQUIRE(porePngRes.classification == OpacityClassification::OpaqueFabric);
    CHECK(poreDdsRes.solidRoughnessFloor >= 0.50f);
    CHECK(poreDdsRes.solidRoughnessFloor <= 0.85f);
    CHECK(poreExrRes.solidRoughnessFloor >= 0.50f);
    CHECK(poreExrRes.solidRoughnessFloor <= 0.85f);
    CHECK(porePngRes.solidRoughnessFloor >= 0.50f);
    CHECK(porePngRes.solidRoughnessFloor <= 0.85f);

    const auto glassRes = classifyOpacityRoughnessDetailed(glsOpDds.string(), glsRgDds.string());
    const auto skyRes = classifyOpacityRoughnessDetailed(skyOpDds.string(), skyRgDds.string());
    const auto unkRes = classifyOpacityRoughnessDetailed("", "");
    REQUIRE(glassRes.classification == OpacityClassification::SolidGlass);
    CHECK(glassRes.solidRoughnessFloor == 0.0f);
    REQUIRE(skyRes.classification == OpacityClassification::BacklitTranslucent);
    CHECK(skyRes.solidRoughnessFloor == 0.0f);
    REQUIRE(unkRes.classification == OpacityClassification::Unknown);
    CHECK(unkRes.solidRoughnessFloor == 0.0f);
}

TEST_CASE("Issue #6: TemporalUpscaler adaptive compact-viewport render-resolution floor & boundary invariants",
          "[material][upscaler][taau][issue6]") {
    // 1. >= 720p viewports preserve exact requested renderScale without boosting
    REQUIRE(TemporalUpscaler::computeEffectiveRenderScale(1280u, 720u, 0.67f) == Catch::Approx(0.67f));
    REQUIRE(TemporalUpscaler::computeEffectiveRenderScale(1280u, 720u, 0.50f) == Catch::Approx(0.50f));
    REQUIRE(TemporalUpscaler::computeEffectiveRenderScale(1920u, 1080u, 0.67f) == Catch::Approx(0.67f));
    const vk::Extent2D ext720 = TemporalUpscaler::computeRenderExtent(1280u, 720u, 0.67f);
    REQUIRE(ext720.width == 858u);
    REQUIRE(ext720.height == 482u);
    REQUIRE(ext720.width < 1280u);
    REQUIRE(ext720.height < 720u);
    const vk::Extent2D ext1080 = TemporalUpscaler::computeRenderExtent(1920u, 1080u, 0.67f);
    REQUIRE(ext1080.width == 1286u);
    REQUIRE(ext1080.height == 724u);

    // 2. Compact 798x448 viewport at 0.67x lifts smoothly to 1.0x Native TAA (798x448), while
    //    0.50x lifts partially to 641x360 and 960x540 @ 0.67x lifts partially to 858x482.
    const float eff798_67 = TemporalUpscaler::computeEffectiveRenderScale(798u, 448u, 0.67f);
    REQUIRE(eff798_67 == Catch::Approx(1.0f));
    const vk::Extent2D ext798_67 = TemporalUpscaler::computeRenderExtent(798u, 448u, 0.67f);
    REQUIRE(ext798_67.width == 798u);
    REQUIRE(ext798_67.height == 448u);
    REQUIRE(static_cast<uint64_t>(ext798_67.width) * ext798_67.height > 2u * 535ull * 300ull);

    const vk::Extent2D ext798_50 = TemporalUpscaler::computeRenderExtent(798u, 448u, 0.50f);
    REQUIRE(ext798_50.width == 641u);
    REQUIRE(ext798_50.height == 360u);
    REQUIRE(ext798_50.width < ext798_67.width);
    REQUIRE(ext798_50.height < ext798_67.height);

    const vk::Extent2D ext798_100 = TemporalUpscaler::computeRenderExtent(798u, 448u, 1.00f);
    REQUIRE(ext798_100.width == 798u);
    REQUIRE(ext798_100.height == 448u);

    const float eff540_67 = TemporalUpscaler::computeEffectiveRenderScale(960u, 540u, 0.67f);
    REQUIRE(eff540_67 > 0.67f);
    REQUIRE(eff540_67 < 1.0f);
    const vk::Extent2D ext540_67 = TemporalUpscaler::computeRenderExtent(960u, 540u, 0.67f);
    REQUIRE(ext540_67.width == 858u);
    REQUIRE(ext540_67.height == 482u);

    // 3. Aspect-ratio diversity (4:3, ultrawide, portrait, 540p) all lift above 0.67x and stay in [0.5x, 1.0x]
    for (const auto& [w, h] :
         std::array<std::pair<uint32_t, uint32_t>, 4>{{{800u, 600u}, {1152u, 480u}, {500u, 700u}, {960u, 540u}}}) {
        const vk::Extent2D r = TemporalUpscaler::computeRenderExtent(w, h, 0.67f);
        REQUIRE(r.width <= w);
        REQUIRE(r.height <= h);
        REQUIRE(r.width >= w / 2u);
        REQUIRE(r.height >= h / 2u);
        REQUIRE(TemporalUpscaler::computeEffectiveRenderScale(w, h, 0.67f) > 0.67f);
    }

    // 4. Degenerate, NaN & Infinity boundary values never divide by zero or overflow
    const vk::Extent2D extZero = TemporalUpscaler::computeRenderExtent(0u, 0u, 0.67f);
    REQUIRE(extZero.width == 1u);
    REQUIRE(extZero.height == 1u);
    const vk::Extent2D extOne = TemporalUpscaler::computeRenderExtent(1u, 1u, 0.67f);
    REQUIRE(extOne.width == 1u);
    REQUIRE(extOne.height == 1u);
    const vk::Extent2D extTwo = TemporalUpscaler::computeRenderExtent(2u, 2u, 0.67f);
    REQUIRE(extTwo.width == 2u);
    REQUIRE(extTwo.height == 2u);
    const vk::Extent2D extNan =
        TemporalUpscaler::computeRenderExtent(798u, 448u, std::numeric_limits<float>::quiet_NaN());
    REQUIRE(extNan.width == 798u);
    REQUIRE(extNan.height == 448u);
    const float effNegInf =
        TemporalUpscaler::computeEffectiveRenderScale(1280u, 720u, -std::numeric_limits<float>::infinity());
    REQUIRE(effNegInf == Catch::Approx(0.50f));
    const vk::Extent2D extNegInf =
        TemporalUpscaler::computeRenderExtent(1280u, 720u, -std::numeric_limits<float>::infinity());
    REQUIRE(extNegInf.width == 640u);
    REQUIRE(extNegInf.height == 360u);
    const vk::Extent2D extPosInf =
        TemporalUpscaler::computeRenderExtent(798u, 448u, std::numeric_limits<float>::infinity());
    REQUIRE(extPosInf.width == 798u);
    REQUIRE(extPosInf.height == 448u);
}

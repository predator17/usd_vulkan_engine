#include "glfw_test_fixture.hpp"

#include <catch2/catch_all.hpp>
#include <glm/glm.hpp>
#include <material/openpbr_material.hpp>
#include <render/gi/gi_types.hpp>
#include <render/gi/light_sampling.hpp>
#include <render/shader.hpp>
#include <render/shader_compiler.hpp>
#include <render/vulkan_buffer.hpp>
#include <render/vulkan_context.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace {

using namespace usd_vk;

// Helper to run a single-set SSBO compute shader synchronously on any Vulkan 1.3 device (including Mesa llvmpipe).
bool dispatchComputeOracle(VulkanContext& ctx, const std::string& glslSource, const std::string& sourceName,
                           const std::vector<vk::Buffer>& ssboBuffers, uint32_t groupX, uint32_t groupY = 1u,
                           uint32_t groupZ = 1u, vk::Buffer uboBuffer = vk::Buffer(),
                           uint32_t uboBinding = UINT32_MAX) {
    const auto compileRes = ShaderCompiler::compileGLSL(glslSource, Shader::Stage::Compute, sourceName,
                                                        {std::string(TEST_SHADER_SOURCE_DIR)}, /*optimize=*/false);
    if (!compileRes.success) {
        SPDLOG_ERROR("Compute oracle '{}' compilation failed:\n{}", sourceName, compileRes.errorMessage);
        return false;
    }

    vk::Device dev = ctx.getDevice();
    vk::ShaderModule mod{};
    vk::ShaderModuleCreateInfo smci{};
    smci.setCodeSize(compileRes.spirvCode.size() * sizeof(uint32_t)).setPCode(compileRes.spirvCode.data());
    if (dev.createShaderModule(&smci, nullptr, &mod) != vk::Result::eSuccess) {
        return false;
    }

    std::vector<vk::DescriptorSetLayoutBinding> bindings;
    std::vector<vk::DescriptorPoolSize> poolSizes;
    uint32_t ssboCount = 0u;
    uint32_t uboCount = 0u;

    for (uint32_t i = 0; i < ssboBuffers.size(); ++i) {
        if (!ssboBuffers[i]) {
            continue;
        }
        const bool isUbo = (i == uboBinding && uboBuffer);
        bindings.push_back(vk::DescriptorSetLayoutBinding{
            i, isUbo ? vk::DescriptorType::eUniformBuffer : vk::DescriptorType::eStorageBuffer, 1u,
            vk::ShaderStageFlagBits::eCompute});
        if (isUbo) {
            ++uboCount;
        } else {
            ++ssboCount;
        }
    }
    if (uboCount > 0u) {
        poolSizes.push_back(vk::DescriptorPoolSize{vk::DescriptorType::eUniformBuffer, uboCount});
    }
    if (ssboCount > 0u) {
        poolSizes.push_back(vk::DescriptorPoolSize{vk::DescriptorType::eStorageBuffer, ssboCount});
    }

    vk::DescriptorSetLayout setLayout{};
    vk::DescriptorPool pool{};
    vk::DescriptorSet dset{};
    vk::PipelineLayout pipeLayout{};
    vk::Pipeline pipeline{};

    auto cleanup = [&]() {
        if (pipeline)
            dev.destroyPipeline(pipeline);
        if (pipeLayout)
            dev.destroyPipelineLayout(pipeLayout);
        if (pool)
            dev.destroyDescriptorPool(pool);
        if (setLayout)
            dev.destroyDescriptorSetLayout(setLayout);
        if (mod)
            dev.destroyShaderModule(mod);
    };

    vk::DescriptorSetLayoutCreateInfo dlci{};
    dlci.setBindingCount(static_cast<uint32_t>(bindings.size())).setPBindings(bindings.data());
    if (dev.createDescriptorSetLayout(&dlci, nullptr, &setLayout) != vk::Result::eSuccess) {
        cleanup();
        return false;
    }

    vk::DescriptorPoolCreateInfo dpci{};
    dpci.setPoolSizeCount(static_cast<uint32_t>(poolSizes.size())).setPPoolSizes(poolSizes.data()).setMaxSets(1u);
    if (dev.createDescriptorPool(&dpci, nullptr, &pool) != vk::Result::eSuccess) {
        cleanup();
        return false;
    }

    vk::DescriptorSetAllocateInfo dsai{};
    dsai.setDescriptorPool(pool).setDescriptorSetCount(1u).setPSetLayouts(&setLayout);
    if (dev.allocateDescriptorSets(&dsai, &dset) != vk::Result::eSuccess) {
        cleanup();
        return false;
    }

    std::vector<vk::DescriptorBufferInfo> bufInfos(ssboBuffers.size());
    std::vector<vk::WriteDescriptorSet> writes;
    for (uint32_t i = 0; i < ssboBuffers.size(); ++i) {
        if (!ssboBuffers[i]) {
            continue;
        }
        const bool isUbo = (i == uboBinding && uboBuffer);
        bufInfos[i] = vk::DescriptorBufferInfo{ssboBuffers[i], 0, VK_WHOLE_SIZE};
        writes.push_back(vk::WriteDescriptorSet{
            dset, i, 0u, 1u, isUbo ? vk::DescriptorType::eUniformBuffer : vk::DescriptorType::eStorageBuffer, nullptr,
            &bufInfos[i]});
    }
    dev.updateDescriptorSets(static_cast<uint32_t>(writes.size()), writes.data(), 0u, nullptr);

    vk::PipelineLayoutCreateInfo plci{};
    plci.setSetLayoutCount(1u).setPSetLayouts(&setLayout);
    if (dev.createPipelineLayout(&plci, nullptr, &pipeLayout) != vk::Result::eSuccess) {
        cleanup();
        return false;
    }

    vk::ComputePipelineCreateInfo cpci{};
    cpci.setStage(vk::PipelineShaderStageCreateInfo{{}, vk::ShaderStageFlagBits::eCompute, mod, "main"})
        .setLayout(pipeLayout);
    auto [res, pipe] = dev.createComputePipeline(nullptr, cpci);
    if (res != vk::Result::eSuccess || !pipe) {
        cleanup();
        return false;
    }
    pipeline = pipe;

    auto cmdScope = ctx.acquireSingleTimeCommands();
    if (!cmdScope) {
        cleanup();
        return false;
    }
    vk::CommandBuffer cmd = cmdScope.get();
    cmd.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
    cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, pipeLayout, 0u, 1u, &dset, 0u, nullptr);
    cmd.dispatch(groupX, groupY, groupZ);

    vk::MemoryBarrier memBarrier{};
    memBarrier.setSrcAccessMask(vk::AccessFlagBits::eShaderWrite)
        .setDstAccessMask(vk::AccessFlagBits::eHostRead | vk::AccessFlagBits::eTransferRead);
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader,
                        vk::PipelineStageFlagBits::eHost | vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlags{},
                        memBarrier, {}, {});

    const bool ok = cmdScope.submitAndWait();
    cleanup();
    return ok;
}

bool createAndUploadHostBuffer(VulkanContext& ctx, VulkanBuffer& buf, const void* data, size_t byteSize,
                               vk::BufferUsageFlags usage) {
    if (!buf.createVma(ctx, byteSize, usage, VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                       VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                       vk::MemoryPropertyFlagBits::eHostVisible)) {
        return false;
    }
    if (data && byteSize > 0u) {
        std::memcpy(buf.getMappedData(), data, byteSize);
        vmaFlushAllocation(ctx.getVmaAllocator(), buf.getAllocation(), 0u, byteSize);
    }
    return true;
}

bool readHostBuffer(VulkanContext& ctx, const VulkanBuffer& buf, void* outData, size_t byteSize) {
    if (!buf.getMappedData() || !outData || byteSize == 0u) {
        return false;
    }
    vmaInvalidateAllocation(ctx.getVmaAllocator(), buf.getAllocation(), 0u, byteSize);
    std::memcpy(outData, buf.getMappedData(), byteSize);
    return true;
}

GpuOpenPBRMaterial makeBaseWhiteMaterial() {
    OpenPBRParams p{};
    p.baseColor = glm::vec3(1.0f);
    p.baseWeight = 1.0f;
    p.baseDiffuseRoughness = 0.0f;
    p.baseMetalness = 0.0f;
    p.specularWeight = 1.0f;
    p.specularColor = glm::vec3(1.0f);
    p.specularRoughness = 0.3f;
    p.specularIOR = 1.5f;
    p.transmissionColor = glm::vec3(1.0f);
    p.coatColor = glm::vec3(1.0f);
    p.fuzzColor = glm::vec3(1.0f);
    return packGpuOpenPBRMaterial(p);
}

struct BsdfOracleCaseConfig {
    float cosThetaV;
    float etaI;
    float etaT;
    uint32_t entering;
};

struct BsdfOracleResult {
    float pdfIntegral;
    float rejectedFrac;
    float meanDirAlbedo;
    float meanFluxEnergy;
    float maxPdfRelErr;
    float maxWeightErr;
    float maxReciprocityErr;
    uint32_t nonFiniteCount;
    uint32_t tirCount;
};

struct HairOracleResult {
    float pdfIntegral;
    float meanDirAlbedo;
    float maxPdfRelErr;
    float maxWeightErr;
    uint32_t nonFiniteCount;
    uint32_t pad0;
    uint32_t pad1;
    uint32_t pad2;
};

} // namespace

// ============================================================================
// CI Compute-Only Physics Oracle 1: Production openpbr_bsdf.glsl Verification
// Runs on ANY Vulkan 1.3 GPU including Mesa llvmpipe (zero RT required, zero SKIPs)
// ============================================================================

TEST_CASE("OpenPBR BSDF Oracle: PDF Normalization, White-Furnace, Reciprocity & Grazing Stability",
          "[render][bsdf][oracle][physics]") {
    usd_vk::test::ScopedVulkanTestContext fx(320, 240, /*enableValidation=*/true, "bsdf_oracle");
    REQUIRE(fx.ready());
    VulkanContext& ctx = fx.context;

    struct CaseSpec {
        std::string name;
        GpuOpenPBRMaterial mat;
        BsdfOracleCaseConfig cfg;
        bool checkExactPdfIntegral;
        bool checkExactWhiteFurnace;
        bool checkReflectionReciprocity;
        bool isSolidGlass;
        bool checkAdjointReciprocity = false;
        float expectedExactDirAlbedo = -1.0f;
    };

    std::vector<CaseSpec> cases;

    // 0. Pure Lambertian Diffuse
    {
        auto m = makeBaseWhiteMaterial();
        m.baseRoughMetalSpecWeightIor.z = 0.0f;
        cases.push_back({"LambertianDiffuse", m, {0.72f, 1.0f, 1.5f, 1u}, true, true, true, false});
    }
    // 1. Oren-Nayar Rough Diffuse
    {
        auto m = makeBaseWhiteMaterial();
        m.baseRoughMetalSpecWeightIor.x = 0.85f;
        m.baseRoughMetalSpecWeightIor.z = 0.0f;
        cases.push_back({"EonRoughDiffuse", m, {0.65f, 1.0f, 1.5f, 1u}, true, true, true, false});
    }
    // 2. Smooth Dielectric
    {
        auto m = makeBaseWhiteMaterial();
        m.specularColorRoughness.a = 0.22f;
        cases.push_back({"SmoothDielectric_r022", m, {0.70f, 1.0f, 1.5f, 1u}, true, true, true, false});
    }
    // 3. Rough Dielectric
    {
        auto m = makeBaseWhiteMaterial();
        m.specularColorRoughness.a = 0.65f;
        cases.push_back({"RoughDielectric_r065", m, {0.55f, 1.0f, 1.5f, 1u}, true, true, true, false});
    }
    // 4. Smooth Conductor / Metal (r = 0.05 -> sharp specular peak, tested via importance sampling)
    {
        auto m = makeBaseWhiteMaterial();
        m.baseRoughMetalSpecWeightIor.y = 1.0f;
        m.specularColorRoughness.a = 0.05f;
        cases.push_back({"SmoothMetal_r005", m, {0.75f, 1.0f, 1.5f, 1u}, false, true, true, false});
    }
    // 5. Mid-Rough Conductor / Metal
    {
        auto m = makeBaseWhiteMaterial();
        m.baseRoughMetalSpecWeightIor.y = 1.0f;
        m.specularColorRoughness.a = 0.35f;
        cases.push_back({"MidMetal_r035", m, {0.60f, 1.0f, 1.5f, 1u}, true, true, true, false});
    }
    // 6. Rough Conductor / Metal (grazing view angle)
    {
        auto m = makeBaseWhiteMaterial();
        m.baseRoughMetalSpecWeightIor.y = 1.0f;
        m.specularColorRoughness.a = 0.85f;
        cases.push_back({"RoughMetal_r085_Grazing", m, {0.25f, 1.0f, 1.5f, 1u}, true, true, true, false});
    }
    // 7. Clearcoat over Diffuse
    {
        auto m = makeBaseWhiteMaterial();
        m.specularColorRoughness.a = 0.40f;
        m.coatColorWeight = glm::vec4(1.0f, 1.0f, 1.0f, 1.0f);
        m.coatRoughIorDarkAniso = glm::vec4(0.25f, 1.5f, 0.0f, 0.0f);
        cases.push_back({"ClearcoatOverDiffuse", m, {0.72f, 1.0f, 1.5f, 1u}, true, false, true, false});
    }
    // 8. Zeltner LTC Fuzz / Sheen
    {
        auto m = makeBaseWhiteMaterial();
        m.baseRoughMetalSpecWeightIor.z = 0.0f;
        m.fuzzColorWeight = glm::vec4(1.0f, 1.0f, 1.0f, 1.0f);
        m.fuzzRoughThinFilm.x = 0.45f;
        cases.push_back({"ZeltnerLtcFuzz", m, {0.65f, 1.0f, 1.5f, 1u}, true, false, true, false});
    }
    // 9. Thin-Film Dielectric
    {
        auto m = makeBaseWhiteMaterial();
        m.specularColorRoughness.a = 0.30f;
        m.fuzzRoughThinFilm = glm::vec4(0.5f, 1.0f, 0.45f, 1.38f);
        cases.push_back({"ThinFilmDielectric", m, {0.70f, 1.0f, 1.5f, 1u}, true, false, true, false});
    }
    // 10. Solid Refractive Glass — ENTERING (Air 1.0 -> Glass 1.5)
    {
        auto m = makeBaseWhiteMaterial();
        m.specularColorRoughness.a = 0.25f;
        m.specularAnisoTransWeightDepth.z = 1.0f;
        m.specularAnisoTransWeightDepth.w = 1.0f; // transDepth > 0 -> zero fake surface Beer-Lambert
        m.flags.x |= kOpenPBRFlagTransmissive;
        cases.push_back({"SolidGlass_Entering", m, {0.80f, 1.0f, 1.5f, 1u}, true, false, false, true, true});
    }
    // 11. Solid Refractive Glass — EXITING (Glass 1.5 -> Air 1.0, refracted regime)
    {
        auto m = makeBaseWhiteMaterial();
        m.specularColorRoughness.a = 0.25f;
        m.specularAnisoTransWeightDepth.z = 1.0f;
        m.specularAnisoTransWeightDepth.w = 1.0f;
        m.flags.x |= kOpenPBRFlagTransmissive;
        cases.push_back({"SolidGlass_Exiting", m, {0.92f, 1.5f, 1.0f, 0u}, true, false, false, true, true});
    }
    // 12. Solid Refractive Glass — EXITING at TIR Angle (cosThetaV = 0.30 < sinCrit = 0.745)
    {
        auto m = makeBaseWhiteMaterial();
        m.specularColorRoughness.a = 0.15f;
        m.specularAnisoTransWeightDepth.z = 1.0f;
        m.specularAnisoTransWeightDepth.w = 1.0f;
        m.flags.x |= kOpenPBRFlagTransmissive;
        cases.push_back({"SolidGlass_ExitingTIR", m, {0.30f, 1.5f, 1.0f, 0u}, false, false, false, true, true});
    }
    // 13. Thin-Walled Glass
    {
        auto m = makeBaseWhiteMaterial();
        m.specularColorRoughness.a = 0.28f;
        m.specularAnisoTransWeightDepth.z = 1.0f;
        m.flags.x |= kOpenPBRFlagThinWalled | kOpenPBRFlagTransmissive;
        cases.push_back({"ThinWalledGlass", m, {0.72f, 1.0f, 1.5f, 1u}, true, false, true, false});
    }
    // 14. High-IOR Thin-Film Dielectric (regression: thinFilmIor=2.4 must not gain energy!)
    {
        auto m = makeBaseWhiteMaterial();
        m.specularColorRoughness.a = 0.20f;
        m.fuzzRoughThinFilm = glm::vec4(0.5f, 1.0f, 0.35f, 2.4f);
        cases.push_back({"HighIorThinFilm_ior24", m, {0.55f, 1.0f, 1.5f, 1u}, true, false, true, false});
    }
    // 15. Coated Solid Glass — ENTERING (regression: coatWeight=1 must NOT corrupt bulk etaT=1.5!)
    {
        auto m = makeBaseWhiteMaterial();
        m.specularColorRoughness.a = 0.28f;
        m.specularAnisoTransWeightDepth.z = 1.0f;
        m.specularAnisoTransWeightDepth.w = 1.0f;
        m.coatColorWeight = glm::vec4(1.0f, 1.0f, 1.0f, 1.0f);
        m.coatRoughIorDarkAniso = glm::vec4(0.25f, 1.5f, 0.0f, 0.0f);
        m.flags.x |= kOpenPBRFlagTransmissive;
        cases.push_back({"CoatedSolidGlass_Enter", m, {0.80f, 1.0f, 1.5f, 1u}, true, false, false, true, false});
    }
    // 16. Coated Solid Glass — EXITING
    {
        auto m = makeBaseWhiteMaterial();
        m.specularColorRoughness.a = 0.28f;
        m.specularAnisoTransWeightDepth.z = 1.0f;
        m.specularAnisoTransWeightDepth.w = 1.0f;
        m.coatColorWeight = glm::vec4(1.0f, 1.0f, 1.0f, 1.0f);
        m.coatRoughIorDarkAniso = glm::vec4(0.25f, 1.5f, 0.0f, 0.0f);
        m.flags.x |= kOpenPBRFlagTransmissive;
        cases.push_back({"CoatedSolidGlass_Exit", m, {0.92f, 1.5f, 1.0f, 0u}, true, false, false, true, false});
    }
    // 17. Index-Matched Solid Glass (regression: unbiased delta weight == transWeight * transColor)
    {
        auto m = makeBaseWhiteMaterial();
        m.baseColorWeight = glm::vec4(0.0f, 0.0f, 0.0f, 0.0f);
        m.specularColorRoughness.a = 0.20f;
        m.specularAnisoTransWeightDepth.z = 0.60f;
        m.specularAnisoTransWeightDepth.w = 0.0f;
        m.transmissionColorOpacity = glm::vec4(0.60f, 0.60f, 0.60f, 1.0f);
        m.flags.x |= kOpenPBRFlagTransmissive;
        cases.push_back(
            {"IndexMatchedSolidGlass", m, {0.75f, 1.5f, 1.5f, 1u}, false, false, false, false, false, 0.36f});
    }
    // 18. Anisotropic Rotated Metal (specAniso=0.75, specRotation=0.18)
    {
        auto m = makeBaseWhiteMaterial();
        m.baseRoughMetalSpecWeightIor.y = 1.0f;
        m.specularColorRoughness.a = 0.35f;
        m.specularAnisoTransWeightDepth.x = 0.75f;
        m.specularAnisoTransWeightDepth.y = 0.18f;
        cases.push_back({"AnisoRotatedMetal_r035", m, {0.65f, 1.0f, 1.5f, 1u}, true, false, true, false});
    }
    // 19. Subsurface-Diffuse White-Furnace Blend
    {
        auto m = makeBaseWhiteMaterial();
        m.baseRoughMetalSpecWeightIor.x = 0.50f;
        m.specularColorRoughness.a = 0.35f;
        m.geometryParams.y = 0.75f;
        m.subsurfaceColorPad = glm::vec4(1.0f, 1.0f, 1.0f, 0.5f);
        cases.push_back({"SubsurfaceDiffuseBlend", m, {0.65f, 1.0f, 1.5f, 1u}, true, true, true, false});
    }

    std::vector<GpuOpenPBRMaterial> mats;
    std::vector<BsdfOracleCaseConfig> cfgs;
    mats.reserve(cases.size());
    cfgs.reserve(cases.size());
    for (const auto& c : cases) {
        mats.push_back(c.mat);
        cfgs.push_back(c.cfg);
    }

    VulkanBuffer matBuf, cfgBuf, outBuf;
    const vk::BufferUsageFlags ssboUsage = vk::BufferUsageFlagBits::eStorageBuffer;

    REQUIRE(createAndUploadHostBuffer(ctx, matBuf, mats.data(), mats.size() * sizeof(GpuOpenPBRMaterial), ssboUsage));
    REQUIRE(createAndUploadHostBuffer(ctx, cfgBuf, cfgs.data(), cfgs.size() * sizeof(BsdfOracleCaseConfig), ssboUsage));
    std::vector<BsdfOracleResult> zeroOut(cases.size());
    REQUIRE(
        createAndUploadHostBuffer(ctx, outBuf, zeroOut.data(), zeroOut.size() * sizeof(BsdfOracleResult), ssboUsage));

    const std::string glsl = R"GLSL(
#version 460
#extension GL_GOOGLE_include_directive : require

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

#include "openpbr_bsdf.glsl"

struct CaseConfig {
    float cosThetaV;
    float etaI;
    float etaT;
    uint  entering;
};

struct OracleResult {
    float pdfIntegral;
    float rejectedFrac;
    float meanDirAlbedo;
    float meanFluxEnergy;
    float maxPdfRelErr;
    float maxWeightErr;
    float maxReciprocityErr;
    uint  nonFiniteCount;
    uint  tirCount;
};

layout(set = 0, binding = 0, std430) readonly buffer MatBuf { GpuOpenPBRMaterial mats[]; };
layout(set = 0, binding = 1, std430) readonly buffer CfgBuf { CaseConfig cfgs[]; };
layout(set = 0, binding = 2, std430) writeonly buffer OutBuf { OracleResult results[]; };

shared float shPdfSum[64];
shared float shAlbSum[64];
shared float shFluxSum[64];
shared float shMaxPdfErr[64];
shared float shMaxWErr[64];
shared float shMaxRecip[64];
shared uint  shNonFin[64];
shared uint  shTir[64];
shared uint  shRej[64];

uint wangHash(uint s) {
    s = (s ^ 61u) ^ (s >> 16u);
    s *= 9u;
    s = s ^ (s >> 4u);
    s *= 0x27d4eb2du;
    s = s ^ (s >> 15u);
    return s;
}

float rand01(inout uint state) {
    state = wangHash(state);
    return float(state) * (1.0 / 4294967296.0);
}

bool badVec3(vec3 v) {
    return any(isnan(v)) || any(isinf(v));
}

void main() {
    uint idx = gl_WorkGroupID.x;
    uint tid = gl_LocalInvocationID.x;

    GpuOpenPBRMaterial mat = mats[idx];
    CaseConfig cfg = cfgs[idx];
    bool entering = (cfg.entering != 0u);

    vec3 N = vec3(0.0, 0.0, 1.0);
    vec3 T = vec3(1.0, 0.0, 0.0);
    vec3 B = vec3(0.0, 1.0, 0.0);

    float cv = clamp(cfg.cosThetaV, 0.001, 0.9999);
    float sv = sqrt(max(0.0, 1.0 - cv * cv));
    vec3 V = normalize(vec3(sv, 0.0, cv));

    uint nonFinite = 0u;

    // 1. Parallel stratified uniform-sphere quadrature of evalOpenPBREx().pdf over S^2 (256x128 = 32,768 cells, 64 threads)
    const uint N_COS = 256u;
    const uint N_PHI = 128u;
    const float dOmega = (4.0 * OPENPBR_PI) / float(N_COS * N_PHI);
    float pdfSum = 0.0;
    for (uint ic = tid; ic < N_COS; ic += 64u) {
        float cosT = -1.0 + 2.0 * (float(ic) + 0.5) / float(N_COS);
        float sinT = sqrt(max(0.0, 1.0 - cosT * cosT));
        for (uint ip = 0u; ip < N_PHI; ++ip) {
            float phi = OPENPBR_TWO_PI * (float(ip) + 0.5) / float(N_PHI);
            vec3 L = vec3(sinT * cos(phi), sinT * sin(phi), cosT);
            OpenPBREvalResult er = evalOpenPBREx(mat, N, T, B, V, L, cfg.etaI, cfg.etaT, entering);
            if (isnan(er.pdf) || isinf(er.pdf) || badVec3(er.bsdf)) {
                ++nonFinite;
            } else {
                pdfSum += er.pdf * dOmega;
            }
        }
    }

    // 2. Parallel 3D stratified Monte Carlo sampling (32x32x16 = 16,384 orthogonal cells across 64 threads)
    const uint SX = 32u;
    const uint SY = 32u;
    const uint SZ = 16u;
    const uint M_SAMPLES = SX * SY * SZ;
    uint rng = wangHash((idx * 64u + tid) * 747796405u + 2891336453u);
    vec3 sumAlbedo = vec3(0.0);
    vec3 sumFlux = vec3(0.0);
    float maxPdfRelErr = 0.0;
    float maxWeightErr = 0.0;
    uint tirCount = 0u;
    uint rejectedCount = 0u;
    float invAdjoint = (cfg.etaT * cfg.etaT) / max(cfg.etaI * cfg.etaI, 1e-6);

    for (uint s = tid; s < M_SAMPLES; s += 64u) {
        uint ix = s % SX;
        uint iy = (s / SX) % SY;
        uint iz = s / (SX * SY);
        vec3 xi = vec3((float(ix) + rand01(rng)) / float(SX),
                       (float(iy) + rand01(rng)) / float(SY),
                       (float(iz) + rand01(rng)) / float(SZ));
        OpenPBRSample smp = sampleOpenPBREx(mat, N, T, B, V, xi, cfg.etaI, cfg.etaT, entering);
        if (badVec3(smp.L) || badVec3(smp.weight) || badVec3(smp.bsdf) || isnan(smp.pdf) || isinf(smp.pdf)) {
            ++nonFinite;
            continue;
        }
        if (smp.pdf <= 1e-6) {
            ++rejectedCount;
        } else {
            bool isIndexMatchedDelta = (smp.lobe == OPENPBR_LOBE_TRANSMISSION) &&
                                       ((mat.flags.x & OPENPBR_FLAG_THIN_WALLED) == 0u) &&
                                       (abs(cfg.etaI - cfg.etaT) < 1e-4);
            if (!isIndexMatchedDelta) {
                OpenPBREvalResult check = evalOpenPBREx(mat, N, T, B, V, smp.L, cfg.etaI, cfg.etaT, entering);
                float relErr = abs(smp.pdf - check.pdf) / max(smp.pdf, 1e-4);
                maxPdfRelErr = max(maxPdfRelErr, relErr);
                vec3 expectedW = check.bsdf * abs(dot(N, smp.L)) / smp.pdf;
                float wErr = length(smp.weight - expectedW) / max(1.0, length(expectedW));
                maxWeightErr = max(maxWeightErr, wErr);
            }
        }
        sumAlbedo += smp.weight;
        if (dot(N, smp.L) < 0.0) {
            sumFlux += smp.weight * invAdjoint;
        } else {
            sumFlux += smp.weight;
            if (!entering && cfg.etaI > cfg.etaT && smp.lobe == OPENPBR_LOBE_SPECULAR) {
                ++tirCount;
            }
        }
    }

    // 3. Helmholtz Reciprocity (1 pair per thread = 64 pairs per case)
    float maxRecipErr = 0.0;
    {
        float c1 = 0.15 + 0.80 * rand01(rng);
        float p1 = OPENPBR_TWO_PI * rand01(rng);
        float s1 = sqrt(max(0.0, 1.0 - c1 * c1));
        vec3 Vtest = normalize(vec3(s1 * cos(p1), s1 * sin(p1), c1));

        float c2 = 0.15 + 0.80 * rand01(rng);
        float p2 = OPENPBR_TWO_PI * rand01(rng);
        float s2 = sqrt(max(0.0, 1.0 - c2 * c2));
        vec3 Ltest = normalize(vec3(s2 * cos(p2), s2 * sin(p2), c2));

        if (mat.specularAnisoTransWeightDepth.z > 0.5 && (mat.flags.x & OPENPBR_FLAG_THIN_WALLED) == 0u) {
            vec3 Ldown = vec3(Ltest.xy, -abs(Ltest.z));
            OpenPBREvalResult eIn  = evalOpenPBREx(mat,  N, T, B, Vtest, Ldown, 1.0, 1.5, true);
            OpenPBREvalResult eOut = evalOpenPBREx(mat, -N, T, B, Ldown, Vtest, 1.5, 1.0, false);
            vec3 lhs = eIn.bsdf / (1.0 * 1.0);
            vec3 rhs = eOut.bsdf / (1.5 * 1.5);
            maxRecipErr = length(lhs - rhs) / max(1.0, max(length(lhs), length(rhs)));
        } else {
            OpenPBREvalResult eVL = evalOpenPBREx(mat, N, T, B, Vtest, Ltest, cfg.etaI, cfg.etaT, entering);
            OpenPBREvalResult eLV = evalOpenPBREx(mat, N, T, B, Ltest, Vtest, cfg.etaI, cfg.etaT, entering);
            maxRecipErr = length(eVL.bsdf - eLV.bsdf) / max(1.0, max(length(eVL.bsdf), length(eLV.bsdf)));
        }
    }

    // 4. Grazing-angle stability (thread 0 checks NdotV = 1e-4, 1e-6, 0.0)
    if (tid == 0u) {
        float grazingCos[3] = float[3](1e-4, 1e-6, 0.0);
        for (int g = 0; g < 3; ++g) {
            float gc = grazingCos[g];
            vec3 Vg = normalize(vec3(sqrt(max(0.0, 1.0 - gc * gc)), 0.0, gc));
            vec3 Lg = normalize(vec3(-0.3, 0.2, 0.93));
            OpenPBREvalResult eg = evalOpenPBREx(mat, N, T, B, Vg, Lg, cfg.etaI, cfg.etaT, entering);
            if (badVec3(eg.bsdf) || isnan(eg.pdf) || isinf(eg.pdf)) {
                ++nonFinite;
            }
            OpenPBRSample sg = sampleOpenPBREx(mat, N, T, B, Vg, vec3(0.37, 0.61, 0.29), cfg.etaI, cfg.etaT, entering);
            if (badVec3(sg.L) || badVec3(sg.weight) || badVec3(sg.bsdf) || isnan(sg.pdf) || isinf(sg.pdf)) {
                ++nonFinite;
            }
        }
    }

    shPdfSum[tid]    = pdfSum;
    shAlbSum[tid]    = (sumAlbedo.r + sumAlbedo.g + sumAlbedo.b) / 3.0;
    shFluxSum[tid]   = (sumFlux.r + sumFlux.g + sumFlux.b) / 3.0;
    shMaxPdfErr[tid] = maxPdfRelErr;
    shMaxWErr[tid]   = maxWeightErr;
    shMaxRecip[tid]  = maxRecipErr;
    shNonFin[tid]    = nonFinite;
    shTir[tid]       = tirCount;
    shRej[tid]       = rejectedCount;
    barrier();

    if (tid == 0u) {
        float totPdf = 0.0, totAlb = 0.0, totFlux = 0.0;
        float mPdfErr = 0.0, mWErr = 0.0, mRecip = 0.0;
        uint totNonFin = 0u, totTir = 0u, totRej = 0u;
        for (uint k = 0u; k < 64u; ++k) {
            totPdf    += shPdfSum[k];
            totAlb    += shAlbSum[k];
            totFlux   += shFluxSum[k];
            mPdfErr    = max(mPdfErr, shMaxPdfErr[k]);
            mWErr      = max(mWErr, shMaxWErr[k]);
            mRecip     = max(mRecip, shMaxRecip[k]);
            totNonFin += shNonFin[k];
            totTir    += shTir[k];
            totRej    += shRej[k];
        }
        results[idx].pdfIntegral      = totPdf;
        results[idx].rejectedFrac     = float(totRej) / float(M_SAMPLES);
        results[idx].meanDirAlbedo    = totAlb / float(M_SAMPLES);
        results[idx].meanFluxEnergy   = totFlux / float(M_SAMPLES);
        results[idx].maxPdfRelErr     = mPdfErr;
        results[idx].maxWeightErr     = mWErr;
        results[idx].maxReciprocityErr = mRecip;
        results[idx].nonFiniteCount   = totNonFin;
        results[idx].tirCount         = totTir;
    }
}
)GLSL";

    REQUIRE(dispatchComputeOracle(ctx, glsl, "openpbr_bsdf_oracle.comp",
                                  {matBuf.getBuffer(), cfgBuf.getBuffer(), outBuf.getBuffer()},
                                  static_cast<uint32_t>(cases.size())));

    std::vector<BsdfOracleResult> out(cases.size());
    REQUIRE(readHostBuffer(ctx, outBuf, out.data(), out.size() * sizeof(BsdfOracleResult)));

    for (size_t i = 0; i < cases.size(); ++i) {
        const auto& c = cases[i];
        const auto& r = out[i];
        SPDLOG_INFO("BSDF Oracle [{:24s}]: pdfInt={:.5f} (+rej={:.5f}) dirAlb={:.4f} fluxE={:.4f} pdfErr={:.2e} "
                    "wErr={:.2e} recipErr={:.2e} nan={} tir={}",
                    c.name, r.pdfIntegral, r.pdfIntegral + r.rejectedFrac, r.meanDirAlbedo, r.meanFluxEnergy,
                    r.maxPdfRelErr, r.maxWeightErr, r.maxReciprocityErr, r.nonFiniteCount, r.tirCount);
    }

    for (size_t i = 0; i < cases.size(); ++i) {
        const auto& c = cases[i];
        const auto& r = out[i];

        INFO("Case: " << c.name);
        REQUIRE(r.nonFiniteCount == 0u);
        REQUIRE(r.maxPdfRelErr < 1e-3f);
        REQUIRE(r.maxWeightErr < 1e-3f);

        if (c.checkExactPdfIntegral) {
            // Exact total probability conservation: integral_{S^2} p(L) dOmega + P(below-horizon rejection) == 1.000 +- 0.005!
            REQUIRE((r.pdfIntegral + r.rejectedFrac) == Catch::Approx(1.0f).margin(0.005f));
            REQUIRE(r.pdfIntegral <= 1.005f);
        }

        if (c.expectedExactDirAlbedo >= 0.0f) {
            // Exact analytical expectation check (e.g. unbiased index-matched dielectric transmission)
            REQUIRE(r.meanDirAlbedo == Catch::Approx(c.expectedExactDirAlbedo).margin(0.015f));
        } else if (c.checkExactWhiteFurnace) {
            // Strict <= 1% white-furnace error and zero energy gain
            REQUIRE(r.meanDirAlbedo == Catch::Approx(1.0f).margin(0.01f));
            REQUIRE(r.meanDirAlbedo <= 1.01f);
        } else if (c.isSolidGlass) {
            // Flux conservation (R + (etaT/etaI)^2 * T_rad <= 1.01) across entering, exiting & TIR
            REQUIRE(r.meanFluxEnergy <= 1.01f);
            REQUIRE(r.meanFluxEnergy >= 0.85f);
            if (c.name == "SolidGlass_ExitingTIR") {
                REQUIRE(r.tirCount > 10000u);
            }
        } else {
            // Composite / layered white furnace: strict energy conservation (zero energy gain!)
            REQUIRE(r.meanDirAlbedo <= 1.01f);
            REQUIRE(r.meanDirAlbedo >= 0.70f);
        }

        // Reciprocity: reflection lobes symmetric f(V,L)==f(L,V); solid glass adjoint f(V->L)/n_V^2 == f(L->V)/n_L^2
        if (c.checkReflectionReciprocity || c.checkAdjointReciprocity) {
            REQUIRE(r.maxReciprocityErr < 2e-3f);
        }
    }

    matBuf.cleanup(ctx);
    cfgBuf.cleanup(ctx);
    outBuf.cleanup(ctx);
    REQUIRE(ctx.getValidationErrorCount() == 0u);
}

// ============================================================================
// CI Compute-Only Physics Oracle 2: Production rt/hair_bcsdf.glsl Verification
// ============================================================================

TEST_CASE("Chiang Hair BCSDF Oracle: PDF Normalization, Sampling Parity, Energy Conservation & Stability",
          "[render][hair][oracle][physics]") {
    usd_vk::test::ScopedVulkanTestContext fx(320, 240, /*enableValidation=*/true, "hair_oracle");
    REQUIRE(fx.ready());
    VulkanContext& ctx = fx.context;

    // 4 hair roughness/albedo cases: white furnace (r=0.20, 0.40, 0.65) + brown hair (r=0.35)
    std::vector<GpuOpenPBRMaterial> mats;
    for (float r : {0.20f, 0.40f, 0.65f}) {
        auto m = makeBaseWhiteMaterial();
        m.baseColorWeight = glm::vec4(0.98f, 0.98f, 0.98f, 1.0f);
        m.specularColorRoughness.a = r;
        m.baseRoughMetalSpecWeightIor.w = 1.55f;
        mats.push_back(m);
    }
    {
        auto m = makeBaseWhiteMaterial();
        m.baseColorWeight = glm::vec4(0.45f, 0.25f, 0.12f, 1.0f);
        m.specularColorRoughness.a = 0.35f;
        m.baseRoughMetalSpecWeightIor.w = 1.55f;
        mats.push_back(m);
    }

    VulkanBuffer matBuf, outBuf;
    const vk::BufferUsageFlags ssboUsage = vk::BufferUsageFlagBits::eStorageBuffer;

    REQUIRE(createAndUploadHostBuffer(ctx, matBuf, mats.data(), mats.size() * sizeof(GpuOpenPBRMaterial), ssboUsage));
    std::vector<HairOracleResult> zeroHairOut(mats.size());
    REQUIRE(createAndUploadHostBuffer(ctx, outBuf, zeroHairOut.data(), zeroHairOut.size() * sizeof(HairOracleResult),
                                      ssboUsage));

    const std::string glsl = R"GLSL(
#version 460
#extension GL_GOOGLE_include_directive : require

layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;

#include "openpbr_bsdf.glsl"
#include "rt/hair_bcsdf.glsl"

struct HairResult {
    float pdfIntegral;
    float meanDirAlbedo;
    float maxPdfRelErr;
    float maxWeightErr;
    uint  nonFiniteCount;
    uint  pad0;
    uint  pad1;
    uint  pad2;
};

layout(set = 0, binding = 0, std430) readonly buffer MatBuf { GpuOpenPBRMaterial mats[]; };
layout(set = 0, binding = 1, std430) writeonly buffer OutBuf { HairResult results[]; };

uint wangHash(uint s) {
    s = (s ^ 61u) ^ (s >> 16u);
    s *= 9u;
    s = s ^ (s >> 4u);
    s *= 0x27d4eb2du;
    s = s ^ (s >> 15u);
    return s;
}

float rand01(inout uint state) {
    state = wangHash(state);
    return float(state) * (1.0 / 4294967296.0);
}

void main() {
    uint idx = gl_GlobalInvocationID.x;
    GpuOpenPBRMaterial mat = mats[idx];
    vec3 baseColor = clamp(mat.baseColorWeight.rgb, vec3(0.02), vec3(0.99));
    float roughM = clamp(mat.specularColorRoughness.a, 0.08, 1.0);
    float roughN = clamp(mix(roughM, 0.35, 0.35), 0.10, 1.0);
    float ior = max(mat.baseRoughMetalSpecWeightIor.w, 1.05);
    float hOffset = 0.25;

    vec3 tangent = vec3(0.0, 1.0, 0.0);
    vec3 V = normalize(vec3(0.75, 0.45, 0.48));
    uint nonFinite = 0u;

    // 1. Stratified uniform-sphere quadrature of evalHairBCSDF().pdf over S^2
    const uint N_COS = 128u;
    const uint N_PHI = 128u;
    const float dOmega = (4.0 * OPENPBR_PI) / float(N_COS * N_PHI);
    float pdfSum = 0.0;
    for (uint ic = 0u; ic < N_COS; ++ic) {
        float cosT = -1.0 + 2.0 * (float(ic) + 0.5) / float(N_COS);
        float sinT = sqrt(max(0.0, 1.0 - cosT * cosT));
        for (uint ip = 0u; ip < N_PHI; ++ip) {
            float phi = OPENPBR_TWO_PI * (float(ip) + 0.5) / float(N_PHI);
            vec3 L = vec3(sinT * cos(phi), cosT, sinT * sin(phi));
            float pdf = 0.0;
            vec3 bcsdf = evalHairBCSDF(tangent, V, L, baseColor, roughM, roughN, ior, hOffset, pdf);
            if (isnan(pdf) || isinf(pdf) || any(isnan(bcsdf)) || any(isinf(bcsdf))) {
                ++nonFinite;
            } else {
                pdfSum += pdf * dOmega;
            }
        }
    }

    // 2. Monte Carlo sampling parity & energy conservation
    const uint M = 16384u;
    uint rng = wangHash(idx * 1664525u + 1013904223u);
    vec3 sumW = vec3(0.0);
    float maxPdfRelErr = 0.0;
    float maxWeightErr = 0.0;
    for (uint s = 0u; s < M; ++s) {
        vec4 xi = vec4((float(s) + rand01(rng)) / float(M), rand01(rng), rand01(rng), rand01(rng));
        vec3 wi;
        float pdf = 0.0;
        vec3 bcsdf = sampleHairBCSDF(tangent, V, baseColor, roughM, roughN, ior, hOffset, xi, wi, pdf);
        if (any(isnan(wi)) || any(isinf(wi)) || any(isnan(bcsdf)) || any(isinf(bcsdf)) ||
            isnan(pdf) || isinf(pdf)) {
            ++nonFinite;
            continue;
        }
        vec3 w = (pdf > 1e-6) ? (bcsdf / pdf) : vec3(0.0);
        if (pdf > 1e-6) {
            float chkPdf = 0.0;
            vec3 chkS = evalHairBCSDF(tangent, V, wi, baseColor, roughM, roughN, ior, hOffset, chkPdf);
            maxPdfRelErr = max(maxPdfRelErr, abs(pdf - chkPdf) / max(pdf, 1e-4));
            vec3 expW = chkS / pdf;
            maxWeightErr = max(maxWeightErr, length(w - expW) / max(1.0, length(expW)));
        }
        sumW += w;
    }

    // 3. Grazing parallel-to-strand stability check
    vec3 Vgrazing = normalize(vec3(1e-4, 0.9999999, 0.0));
    vec3 gWi;
    float gPdf = 0.0;
    vec3 gS = sampleHairBCSDF(tangent, Vgrazing, baseColor, roughM, roughN, ior, hOffset,
                              vec4(0.41, 0.73, 0.52, 0.29), gWi, gPdf);
    if (any(isnan(gWi)) || any(isinf(gWi)) || any(isnan(gS)) || any(isinf(gS)) ||
        isnan(gPdf) || isinf(gPdf)) {
        ++nonFinite;
    }

    vec3 meanW = sumW / float(M);
    results[idx].pdfIntegral = pdfSum;
    results[idx].meanDirAlbedo = (meanW.r + meanW.g + meanW.b) / 3.0;
    results[idx].maxPdfRelErr = maxPdfRelErr;
    results[idx].maxWeightErr = maxWeightErr;
    results[idx].nonFiniteCount = nonFinite;
}
)GLSL";

    REQUIRE(dispatchComputeOracle(ctx, glsl, "hair_bcsdf_oracle.comp", {matBuf.getBuffer(), outBuf.getBuffer()},
                                  static_cast<uint32_t>(mats.size())));

    std::vector<HairOracleResult> out(mats.size());
    REQUIRE(readHostBuffer(ctx, outBuf, out.data(), out.size() * sizeof(HairOracleResult)));

    for (size_t i = 0; i < mats.size(); ++i) {
        const auto& r = out[i];
        SPDLOG_INFO("Hair BCSDF Oracle [case {}]: pdfInt={:.5f} dirAlb={:.4f} pdfErr={:.2e} wErr={:.2e} nan={}", i,
                    r.pdfIntegral, r.meanDirAlbedo, r.maxPdfRelErr, r.maxWeightErr, r.nonFiniteCount);
        REQUIRE(r.nonFiniteCount == 0u);
        REQUIRE(r.pdfIntegral == Catch::Approx(1.0f).margin(0.005f));
        REQUIRE(r.maxPdfRelErr < 1e-3f);
        REQUIRE(r.maxWeightErr < 1e-3f);
        REQUIRE(r.meanDirAlbedo <= 1.01f);
        REQUIRE(r.meanDirAlbedo > 0.05f);
    }

    matBuf.cleanup(ctx);
    outBuf.cleanup(ctx);
    REQUIRE(ctx.getValidationErrorCount() == 0u);
}

// ============================================================================
// CI Compute-Only Physics Oracle 3: 2D HDRI CDF & Vose Emissive Alias Table
// CPU Builders + Production GPU Lookup Parity (L1 Distribution Error < 1%)
// ============================================================================

TEST_CASE("Light Sampling Oracle: 2D HDRI CDF & Emissive Alias Table L1 Distribution Error < 1%",
          "[render][cdf][alias][oracle][physics]") {
    usd_vk::test::ScopedVulkanTestContext fx(320, 240, /*enableValidation=*/true, "cdf_alias_oracle");
    REQUIRE(fx.ready());
    VulkanContext& ctx = fx.context;

    // ------------------------------------------------------------------------
    // Part A: Build high-contrast synthetic 32x16 HDRI (sun disc + warm horizon + dark sky)
    // ------------------------------------------------------------------------
    constexpr uint32_t kEnvW = 32u;
    constexpr uint32_t kEnvH = 16u;
    std::vector<float> hdri(kEnvW * kEnvH * 4u, 0.0f);
    std::vector<double> expectedEnvProbs(kEnvW * kEnvH, 0.0);
    double envWeightSum = 0.0;
    constexpr double kPi = 3.14159265358979323846;

    for (uint32_t y = 0; y < kEnvH; ++y) {
        const double theta = (static_cast<double>(y) + 0.5) * kPi / static_cast<double>(kEnvH);
        const double sinT = std::max(std::sin(theta), 1e-6);
        for (uint32_t x = 0; x < kEnvW; ++x) {
            const double dx = static_cast<double>(x) - 21.0;
            const double dy = static_cast<double>(y) - 5.0;
            const double dist2 = dx * dx + dy * dy;
            float r = 0.08f, g = 0.12f, b = 0.25f; // dark zenith/sky
            if (y >= 7u && y <= 10u) {
                r += 1.4f;
                g += 0.9f;
                b += 0.4f; // warm horizon band
            }
            if (dist2 < 3.5) {
                r += 45.0f;
                g += 38.0f;
                b += 28.0f; // intense sun disc
            }
            const size_t base = (y * kEnvW + x) * 4u;
            hdri[base + 0] = r;
            hdri[base + 1] = g;
            hdri[base + 2] = b;
            hdri[base + 3] = 1.0f;

            const double lum = std::max(0.2126 * r + 0.7152 * g + 0.0722 * b, 1e-6);
            const double w = lum * sinT;
            expectedEnvProbs[y * kEnvW + x] = w;
            envWeightSum += w;
        }
    }
    for (double& p : expectedEnvProbs) {
        p /= envWeightSum;
    }

    EnvCdfBuildResult envCdf =
        buildEnvCdfFromRgba32f(hdri.data(), kEnvW, kEnvH, kEnvW, kEnvH, /*domeLightIndex=*/0, glm::vec3(1.0f), 1.0f);
    REQUIRE(envCdf.valid);
    REQUIRE(envCdf.header.width == kEnvW);
    REQUIRE(envCdf.header.height == kEnvH);
    REQUIRE(envCdf.marginalCdf.size() == kEnvH);
    REQUIRE(envCdf.condCdf.size() == kEnvW * kEnvH);
    REQUIRE(envCdf.pdfTable.size() == kEnvW * kEnvH);
    REQUIRE(envCdf.marginalCdf.back() == Catch::Approx(1.0f).margin(1e-5f));

    // Check CPU UV PDF integral == 1.000
    double cpuPdfIntegral = 0.0;
    const double dU = 1.0 / static_cast<double>(kEnvW);
    const double dV = 1.0 / static_cast<double>(kEnvH);
    for (size_t i = 0; i < envCdf.pdfTable.size(); ++i) {
        cpuPdfIntegral += static_cast<double>(envCdf.pdfTable[i]) * dU * dV;
    }
    REQUIRE(cpuPdfIntegral == Catch::Approx(1.0).margin(1e-4));

    // ------------------------------------------------------------------------
    // Part B: Build 64-triangle multi-order-of-magnitude Emissive Alias Table
    // ------------------------------------------------------------------------
    constexpr uint32_t kTriCount = 64u;
    std::vector<GpuEmissiveTri> tris;
    tris.reserve(kTriCount);
    std::vector<double> expectedTriProbs(kTriCount, 0.0);
    double totalPower = 0.0;
    for (uint32_t t = 0; t < kTriCount; ++t) {
        const uint32_t colIdx = t / 8u;
        const float yOff = 2.0f + 0.1f * static_cast<float>(t % 8u);
        const float xOff = -4.0f + 0.25f * static_cast<float>(colIdx);
        const float scale = (t == 0u) ? 0.15f : (0.20f + 0.04f * static_cast<float>(t % 5u));
        const glm::vec3 v0(xOff, yOff, -2.0f);
        const glm::vec3 v1(xOff + scale, yOff, -2.0f);
        const glm::vec3 v2(xOff, yOff, -2.0f + scale);
        const float area = 0.5f * scale * scale;
        // Triangle 0 is a tiny 2,000-nit emitter; triangles 1..63 span 0.5..40 nits
        const float lumVal = (t == 0u) ? 2000.0f : (0.5f + 0.6f * static_cast<float>((t * 17u) % 63u));
        const glm::vec3 rad(lumVal, lumVal * 0.9f, lumVal * 0.7f);

        GpuEmissiveTri tri{};
        tri.v0Area = glm::vec4(v0, area);
        tri.v1Inst = glm::vec4(v1, 0.0f);
        tri.v2Sub = glm::vec4(v2, 0.0f);
        tri.radiancePrim = glm::vec4(rad, 0.0f);
        tris.push_back(tri);

        const double lum = 0.2126 * rad.r + 0.7152 * rad.g + 0.0722 * rad.b;
        const double power = static_cast<double>(area) * kPi * lum;
        expectedTriProbs[t] = power;
        totalPower += power;
    }
    for (double& p : expectedTriProbs) {
        p /= totalPower;
    }

    std::vector<GpuAliasEntry> aliasEntries;
    float aliasTotalPower = 0.0f;
    REQUIRE(buildEmissiveAliasTable(tris, aliasEntries, aliasTotalPower));
    REQUIRE(aliasEntries.size() == kTriCount);
    REQUIRE(aliasTotalPower == Catch::Approx(static_cast<float>(totalPower)).epsilon(1e-3f));

    // Verify exact Vose Alias Table selection probability invariant on CPU (sum of weights == N)
    std::vector<double> aliasExactProbs(kTriCount, 0.0);
    for (uint32_t i = 0; i < kTriCount; ++i) {
        const float p = aliasEntries[i].prob;
        const uint32_t a = aliasEntries[i].alias;
        REQUIRE(a < kTriCount);
        aliasExactProbs[i] += static_cast<double>(p) / static_cast<double>(kTriCount);
        aliasExactProbs[a] += static_cast<double>(1.0f - p) / static_cast<double>(kTriCount);
    }
    double cpuAliasL1 = 0.0;
    for (uint32_t i = 0; i < kTriCount; ++i) {
        cpuAliasL1 += std::abs(aliasExactProbs[i] - expectedTriProbs[i]);
    }
    REQUIRE(cpuAliasL1 < 1e-4);

    // ------------------------------------------------------------------------
    // Part C: Dispatch GPU Compute Shader Using Production rt_light_sampling.glsl
    //         Lookup Logic (262,144 samples each -> empirical GPU L1 error < 1%)
    // ------------------------------------------------------------------------
    GpuEnvCdfHeader hdr = envCdf.header;

    GpuFrameUniforms frameUbo{};
    frameUbo.counts = glm::uvec4(1u, 0u, 0u, kTriCount); // x=1 DomeLight, w=triCount for oracle
    frameUbo.giParams0 = glm::vec4(aliasTotalPower, 0.0f, 0.0f, 0.0f);

    GpuLight domeLight{};
    domeLight.positionType = glm::vec4(0.0f, 0.0f, 0.0f, 5.0f); // LIGHT_TYPE_DOME = 5
    domeLight.directionIntensity = glm::vec4(0.0f, 1.0f, 0.0f, 1.0f);
    domeLight.colorParam = glm::vec4(1.0f, 1.0f, 1.0f, 0.0f);
    domeLight.domeRotRow0 = glm::vec4(1.0f, 0.0f, 0.0f, 0.0f);
    domeLight.domeRotRow1 = glm::vec4(0.0f, 1.0f, 0.0f, 0.0f);
    domeLight.domeRotRow2 = glm::vec4(0.0f, 0.0f, 1.0f, 0.0f);
    domeLight.extra = glm::vec4(0.0f, -1.0f, 0.0f, 0.0f); // studio/envSlot=-1 (no bindless texture needed)

    const vk::BufferUsageFlags ssboUsage = vk::BufferUsageFlagBits::eStorageBuffer;
    const vk::BufferUsageFlags uboUsage = vk::BufferUsageFlagBits::eUniformBuffer;

    std::vector<uint32_t> zeroEnv(kEnvW * kEnvH, 0u);
    std::vector<uint32_t> zeroTri(kTriCount, 0u);
    std::array<uint32_t, 4> zeroErr = {0u, 0u, 0u, 0u};

    VulkanBuffer uboBuf, lightBuf, hdrBuf, margBuf, condBuf, pdfBuf, triBuf, aliasBuf, envHistBuf, triHistBuf, errBuf;
    REQUIRE(createAndUploadHostBuffer(ctx, uboBuf, &frameUbo, sizeof(frameUbo), uboUsage));
    REQUIRE(createAndUploadHostBuffer(ctx, lightBuf, &domeLight, sizeof(domeLight), ssboUsage));
    REQUIRE(createAndUploadHostBuffer(ctx, hdrBuf, &hdr, sizeof(hdr), ssboUsage));
    REQUIRE(createAndUploadHostBuffer(ctx, margBuf, envCdf.marginalCdf.data(),
                                      envCdf.marginalCdf.size() * sizeof(float), ssboUsage));
    REQUIRE(createAndUploadHostBuffer(ctx, condBuf, envCdf.condCdf.data(), envCdf.condCdf.size() * sizeof(float),
                                      ssboUsage));
    REQUIRE(createAndUploadHostBuffer(ctx, pdfBuf, envCdf.pdfTable.data(), envCdf.pdfTable.size() * sizeof(float),
                                      ssboUsage));
    REQUIRE(createAndUploadHostBuffer(ctx, triBuf, tris.data(), tris.size() * sizeof(GpuEmissiveTri), ssboUsage));
    REQUIRE(createAndUploadHostBuffer(ctx, aliasBuf, aliasEntries.data(), aliasEntries.size() * sizeof(GpuAliasEntry),
                                      ssboUsage));
    REQUIRE(createAndUploadHostBuffer(ctx, envHistBuf, zeroEnv.data(), zeroEnv.size() * sizeof(uint32_t), ssboUsage));
    REQUIRE(createAndUploadHostBuffer(ctx, triHistBuf, zeroTri.data(), zeroTri.size() * sizeof(uint32_t), ssboUsage));
    REQUIRE(createAndUploadHostBuffer(ctx, errBuf, zeroErr.data(), sizeof(zeroErr), ssboUsage));

    // Directly #include production rt/rt_light_sampling.glsl (with RT_ENABLE_LIGHT_SHADOWS=0 so zero rayQueryEXT!)
    const std::string glsl = R"GLSL(
#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

#include "openpbr_bsdf.glsl"
#include "gi/gi_common.glsl"

layout(set = 0, binding = 0, std140) uniform FrameUBO { GpuFrameUniforms ubo; };
layout(set = 0, binding = 1, std430) readonly buffer LightBuffer { GpuLight lights[]; };
layout(set = 0, binding = 2, std430) readonly buffer EnvCdfHeaderBuffer { GpuEnvCdfHeader envCdfHeader; };
layout(set = 0, binding = 3, std430) readonly buffer EnvMarginalCdfBuffer { float envMarginalCdf[]; };
layout(set = 0, binding = 4, std430) readonly buffer EnvCondCdfBuffer { float envCondCdf[]; };
layout(set = 0, binding = 5, std430) readonly buffer EnvPdfTableBuffer { float envPdfTable[]; };
layout(set = 0, binding = 6, std430) readonly buffer EmissiveTriBuffer { GpuEmissiveTri emissiveTris[]; };
layout(set = 0, binding = 7, std430) readonly buffer EmissiveAliasBuffer { GpuAliasEntry emissiveAlias[]; };
layout(set = 0, binding = 8, std430) buffer EnvHistBuf { uint envHist[]; };
layout(set = 0, binding = 9, std430) buffer TriHistBuf { uint triHist[]; };
layout(set = 0, binding = 10, std430) buffer ErrBuf { uint errs[4]; };

// Stub never dereferenced (envSlot == -1 in domeLight), required only to satisfy rtEvalDomeRadiance symbol
#define bindlessTextures dummySamplerStub
vec4 textureLodStub(int s, vec2 uv, float lod) { return vec4(0.0); }
#undef bindlessTextures

// Include production rt_light_sampling helpers without RT shadows or bindless textures
#define RT_ENABLE_LIGHT_SHADOWS 0
#define RT_ORACLE_NO_BINDLESS 1
#include "rt/rt_light_sampling.glsl"

uint wangHash(uint s) {
    s = (s ^ 61u) ^ (s >> 16u);
    s *= 9u;
    s = s ^ (s >> 4u);
    s *= 0x27d4eb2du;
    s = s ^ (s >> 15u);
    return s;
}

float rand01(inout uint state) {
    state = wangHash(state);
    return float(state) * (1.0 / 4294967296.0);
}

void main() {
    uint gid = gl_GlobalInvocationID.x;
    uint rng = wangHash(gid * 747796405u + 2891336453u);
    uint w = envCdfHeader.width;
    uint h = envCdfHeader.height;
    uint triCount = ubo.counts.w;
    float totalEmissivePower = ubo.giParams0.x;

    // 4 stratified samples per thread x 65,536 threads = 262,144 (512 x 512 stratified 2D grid!)
    for (uint s = 0u; s < 4u; ++s) {
        uint sampleIdx = gid * 4u + s;
        uint sx = sampleIdx & 511u;
        uint sy = sampleIdx >> 9u;

        // 1. Sample 2D HDRI CDF (512x512 stratified [0,1]^2)
        vec2 xiEnv = vec2((float(sx) + rand01(rng)) / 512.0,
                          (float(sy) + rand01(rng)) / 512.0);
        vec3 envDir, envRad;
        float envPdf = 0.0;
        uint exMask = 0u;
        if (rtSampleEnvCdf(xiEnv, envDir, envRad, envPdf, exMask)) {
            vec2 uv = dirToEquirectUV(envDir);
            uint x = min(uint(floor(clamp(uv.x, 0.0, 0.999999) * float(w))), w - 1u);
            uint y = min(uint(floor(clamp(uv.y, 0.0, 0.999999) * float(h))), h - 1u);
            atomicAdd(envHist[y * w + x], 1u);

            float evalPdf = rtEvalEnvCdfPdfOmega(envDir);
            if (abs(envPdf - evalPdf) > 1e-3 * max(1.0, envPdf) || isnan(envPdf) || isinf(envPdf)) {
                atomicAdd(errs[0], 1u);
            }
        } else {
            atomicAdd(errs[1], 1u);
        }

        // 2. Sample Emissive Alias Table (1D stratified in [0,1] across 262,144 strata)
        vec3 xiTri = vec3((float(sampleIdx) + rand01(rng)) / 262144.0, rand01(rng), rand01(rng));
        // Replicate exact O(1) Vose alias index selection to bin histogram + validate rtSampleEmissiveTri PDF!
        float scaled = clamp(xiTri.x, 0.0, 0.999999) * float(triCount);
        uint idx = min(uint(floor(scaled)), triCount - 1u);
        float uRem = fract(scaled);
        if (uRem >= emissiveAlias[idx].prob) {
            idx = min(emissiveAlias[idx].alias, triCount - 1u);
        }
        atomicAdd(triHist[idx], 1u);

        vec3 shadePos = vec3(0.0, 0.0, 0.0);
        vec3 triDir, triRad;
        float triDist = 0.0, triPdf = 0.0;
        if (rtSampleEmissiveTri(shadePos, xiTri, triCount, triDir, triDist, triRad, triPdf)) {
            GpuEmissiveTri tri = emissiveTris[idx];
            vec3 triN = safeNormalize(cross(tri.v1Inst.xyz - tri.v0Area.xyz, tri.v2Sub.xyz - tri.v0Area.xyz), -triDir);
            float evalPdf = rtEvalEmissiveTriPdfOmega(triDist, triN, triDir, triRad, triCount,
                                                      totalEmissivePower);
            if (abs(triPdf - evalPdf) > 1e-3 * max(1.0, triPdf) || isnan(triPdf) || isinf(triPdf)) {
                atomicAdd(errs[2], 1u);
            }
        } else {
            atomicAdd(errs[3], 1u);
        }
    }
}
)GLSL";

    // Wait: we guard the single `bindlessTextures` line inside rt_light_sampling.glsl with `#if !defined(RT_ORACLE_NO_BINDLESS)`
    constexpr uint32_t kTotalThreads = 65536u;
    constexpr uint32_t kTotalSamples = kTotalThreads * 4u; // 262,144
    REQUIRE(dispatchComputeOracle(ctx, glsl, "cdf_alias_oracle.comp",
                                  {uboBuf.getBuffer(), lightBuf.getBuffer(), hdrBuf.getBuffer(), margBuf.getBuffer(),
                                   condBuf.getBuffer(), pdfBuf.getBuffer(), triBuf.getBuffer(), aliasBuf.getBuffer(),
                                   envHistBuf.getBuffer(), triHistBuf.getBuffer(), errBuf.getBuffer()},
                                  kTotalThreads / 64u, 1u, 1u, uboBuf.getBuffer(), 0u));

    std::vector<uint32_t> envHist(kEnvW * kEnvH, 0u);
    std::vector<uint32_t> triHist(kTriCount, 0u);
    std::array<uint32_t, 4> errs{};
    REQUIRE(readHostBuffer(ctx, envHistBuf, envHist.data(), envHist.size() * sizeof(uint32_t)));
    REQUIRE(readHostBuffer(ctx, triHistBuf, triHist.data(), triHist.size() * sizeof(uint32_t)));
    REQUIRE(readHostBuffer(ctx, errBuf, errs.data(), sizeof(errs)));

    REQUIRE(errs[0] == 0u);
    REQUIRE(errs[1] == 0u);
    REQUIRE(errs[2] == 0u);
    REQUIRE(errs[3] == 0u);

    double gpuEnvL1 = 0.0;
    uint64_t envSum = 0u;
    for (size_t i = 0; i < envHist.size(); ++i) {
        envSum += envHist[i];
        const double emp = static_cast<double>(envHist[i]) / static_cast<double>(kTotalSamples);
        gpuEnvL1 += std::abs(emp - expectedEnvProbs[i]);
    }
    REQUIRE(envSum == kTotalSamples);

    double gpuTriL1 = 0.0;
    uint64_t triSum = 0u;
    for (size_t i = 0; i < triHist.size(); ++i) {
        triSum += triHist[i];
        const double emp = static_cast<double>(triHist[i]) / static_cast<double>(kTotalSamples);
        gpuTriL1 += std::abs(emp - expectedTriProbs[i]);
    }
    REQUIRE(triSum == kTotalSamples);

    SPDLOG_INFO(
        "GPU Light Sampling Oracle (262,144 samples): EnvCDF L1={:.5f} (<0.01), EmissiveAlias L1={:.5f} (<0.01)",
        gpuEnvL1, gpuTriL1);
    REQUIRE(gpuEnvL1 < 0.01);
    REQUIRE(gpuTriL1 < 0.01);

    uboBuf.cleanup(ctx);
    lightBuf.cleanup(ctx);
    hdrBuf.cleanup(ctx);
    margBuf.cleanup(ctx);
    condBuf.cleanup(ctx);
    pdfBuf.cleanup(ctx);
    triBuf.cleanup(ctx);
    aliasBuf.cleanup(ctx);
    envHistBuf.cleanup(ctx);
    triHistBuf.cleanup(ctx);
    errBuf.cleanup(ctx);
    REQUIRE(ctx.getValidationErrorCount() == 0u);
}

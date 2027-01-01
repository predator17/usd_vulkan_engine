#include "render/gi/path_tracer_integrator.hpp"
#include "render/gi/path_denoiser.hpp"
#include "render/gi/render_backbone.hpp"
#include "render/shader.hpp"
#include "render/shader_compiler.hpp"
#include "render/vulkan_context.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cstring>

namespace usd_vk {

namespace {

uint32_t alignUpU32(uint32_t val, uint32_t align) noexcept {
    if (align == 0u) {
        return val;
    }
    return (val + align - 1u) & ~(align - 1u);
}

} // namespace

bool PathTracerIntegrator::initialize(VulkanContext& context, RenderBackbone& backbone) {
    if (m_initialized) {
        return true;
    }
    m_device = context.getDevice();
    m_rtSupported = context.supportsRayTracing();
    m_rtPipelineSupported = context.supportsRayTracingPipeline();
    m_hwSerSupported = context.hasHardwareSER();

    if (m_rtSupported) {
        if (!createDescriptorsAndPipelines(context, backbone)) {
            cleanup(context);
            return false;
        }
        if (m_hwSerSupported && m_rtPipelineSupported) {
            if (!createHardwareSerPipelineAndSbt(context, backbone)) {
                SPDLOG_WARN("PathTracerIntegrator: Hardware SER .rgen pipeline creation failed; using compute path");
                destroyHardwareSerResources(context);
            }
        }
        updateScreenDescriptors(m_device, backbone);
    }

    resetAccumulation();
    m_initialized = true;
    SPDLOG_INFO("PathTracerIntegrator: Initialized (RT={}, RTPipe={}, HwSER={}, SerPipeline={})",
                m_rtSupported ? "ON" : "OFF", m_rtPipelineSupported ? "ON" : "OFF", m_hwSerSupported ? "ON" : "OFF",
                m_serPipelineReady ? "ACTIVE" : "FALLBACK_COMP");
    return true;
}

bool PathTracerIntegrator::createDescriptorsAndPipelines(VulkanContext& context, const RenderBackbone& backbone) {
    vk::Device dev = context.getDevice();

    // Set 1 for path_tracer.{comp,rgen}: topLevelAS (0), 6 G-Buffer MRTs (1..6), gClipDepth (7), FP32 m_accum*[curr] (8..10)
    vk::ShaderStageFlags ptStages = vk::ShaderStageFlagBits::eCompute;
    if (m_rtPipelineSupported) {
        ptStages |= vk::ShaderStageFlagBits::eRaygenKHR;
    }
    {
        std::vector<vk::DescriptorSetLayoutBinding> b = {
            {0, vk::DescriptorType::eAccelerationStructureKHR, 1, ptStages},
            {1, vk::DescriptorType::eStorageImage, 1, ptStages},
            {2, vk::DescriptorType::eStorageImage, 1, ptStages},
            {3, vk::DescriptorType::eStorageImage, 1, ptStages},
            {4, vk::DescriptorType::eStorageImage, 1, ptStages},
            {5, vk::DescriptorType::eStorageImage, 1, ptStages},
            {6, vk::DescriptorType::eStorageImage, 1, ptStages},
            {7, vk::DescriptorType::eStorageImage, 1, ptStages},
            {8, vk::DescriptorType::eStorageImage, 1, ptStages},
            {9, vk::DescriptorType::eStorageImage, 1, ptStages},
            {10, vk::DescriptorType::eStorageImage, 1, ptStages},
        };
        vk::DescriptorSetLayoutCreateInfo lci{};
        lci.setBindingCount(static_cast<uint32_t>(b.size())).setPBindings(b.data());
        if (dev.createDescriptorSetLayout(&lci, nullptr, &m_ptSetLayout) != vk::Result::eSuccess) {
            return false;
        }
    }

    // Set 1 for pt_accumulate.comp: prevAccum (0..2), ioAccum (3..5), GBuffer (6..10), outHdr (11), outRaw (12..14)
    {
        std::vector<vk::DescriptorSetLayoutBinding> b = {
            {0, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            {1, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            {2, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            {3, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            {4, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            {5, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            {6, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {7, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {8, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {9, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {10, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {11, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            {12, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            {13, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            {14, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
        };
        vk::DescriptorSetLayoutCreateInfo lci{};
        lci.setBindingCount(static_cast<uint32_t>(b.size())).setPBindings(b.data());
        if (dev.createDescriptorSetLayout(&lci, nullptr, &m_accumSetLayout) != vk::Result::eSuccess) {
            return false;
        }
    }

    std::array<vk::DescriptorPoolSize, 3> poolSizes = {
        vk::DescriptorPoolSize{vk::DescriptorType::eAccelerationStructureKHR, 4u},
        vk::DescriptorPoolSize{vk::DescriptorType::eStorageImage, 48u},
        vk::DescriptorPoolSize{vk::DescriptorType::eCombinedImageSampler, 16u},
    };
    vk::DescriptorPoolCreateInfo pci{};
    pci.setPoolSizeCount(static_cast<uint32_t>(poolSizes.size())).setPPoolSizes(poolSizes.data()).setMaxSets(8u);
    if (dev.createDescriptorPool(&pci, nullptr, &m_descriptorPool) != vk::Result::eSuccess) {
        return false;
    }

    auto allocSet = [&](vk::DescriptorSetLayout layout, vk::DescriptorSet& outSet) -> bool {
        vk::DescriptorSetAllocateInfo ai{};
        ai.setDescriptorPool(m_descriptorPool).setDescriptorSetCount(1u).setPSetLayouts(&layout);
        return dev.allocateDescriptorSets(&ai, &outSet) == vk::Result::eSuccess;
    };
    for (uint32_t p = 0; p < 2; ++p) {
        if (!allocSet(m_ptSetLayout, m_ptSets[p]) || !allocSet(m_accumSetLayout, m_accumSets[p])) {
            return false;
        }
    }

    // 1. Compute Path Tracer pipeline (`rt/path_tracer.comp`)
    {
        std::array<vk::DescriptorSetLayout, 2> setLayouts = {backbone.getSceneSetLayout(), m_ptSetLayout};
        vk::PushConstantRange pcRange{vk::ShaderStageFlagBits::eCompute, 0, sizeof(PathTracerPushConstants)};
        vk::PipelineLayoutCreateInfo pli{};
        pli.setSetLayoutCount(static_cast<uint32_t>(setLayouts.size()))
            .setPSetLayouts(setLayouts.data())
            .setPushConstantRangeCount(1u)
            .setPPushConstantRanges(&pcRange);
        if (dev.createPipelineLayout(&pli, nullptr, &m_ptCompPipelineLayout) != vk::Result::eSuccess) {
            return false;
        }

        vk::ShaderModule mod = backbone.loadComputeOrGraphicsShader(context, "src/shaders/rt/path_tracer.comp",
                                                                    "shaders/rt/path_tracer.comp.spv", true, false);
        if (!mod) {
            return false;
        }
        vk::ComputePipelineCreateInfo cpci{};
        cpci.setStage(vk::PipelineShaderStageCreateInfo{{}, vk::ShaderStageFlagBits::eCompute, mod, "main"})
            .setLayout(m_ptCompPipelineLayout);
        auto [res, pipe] = dev.createComputePipeline(nullptr, cpci);
        dev.destroyShaderModule(mod);
        if (res != vk::Result::eSuccess || !pipe) {
            return false;
        }
        m_ptCompPipeline = pipe;
    }

    // 2. Unbiased FP32 Progressive Accumulator pipeline (`rt/pt_accumulate.comp`)
    {
        std::array<vk::DescriptorSetLayout, 2> setLayouts = {backbone.getSceneSetLayout(), m_accumSetLayout};
        vk::PushConstantRange pcRange{vk::ShaderStageFlagBits::eCompute, 0, sizeof(PtAccumPushConstants)};
        vk::PipelineLayoutCreateInfo pli{};
        pli.setSetLayoutCount(static_cast<uint32_t>(setLayouts.size()))
            .setPSetLayouts(setLayouts.data())
            .setPushConstantRangeCount(1u)
            .setPPushConstantRanges(&pcRange);
        if (dev.createPipelineLayout(&pli, nullptr, &m_ptAccumPipelineLayout) != vk::Result::eSuccess) {
            return false;
        }

        vk::ShaderModule mod = backbone.loadComputeOrGraphicsShader(context, "src/shaders/rt/pt_accumulate.comp",
                                                                    "shaders/rt/pt_accumulate.comp.spv", true, false);
        if (!mod) {
            return false;
        }
        vk::ComputePipelineCreateInfo cpci{};
        cpci.setStage(vk::PipelineShaderStageCreateInfo{{}, vk::ShaderStageFlagBits::eCompute, mod, "main"})
            .setLayout(m_ptAccumPipelineLayout);
        auto [res, pipe] = dev.createComputePipeline(nullptr, cpci);
        dev.destroyShaderModule(mod);
        if (res != vk::Result::eSuccess || !pipe) {
            return false;
        }
        m_ptAccumPipeline = pipe;
    }

    return true;
}

bool PathTracerIntegrator::createHardwareSerPipelineAndSbt(VulkanContext& context, const RenderBackbone& backbone,
                                                           const std::vector<uint32_t>* overrideSpirv) {
    vk::Device dev = context.getDevice();
    VkDevice rawDev = static_cast<VkDevice>(dev);

    m_pfnCreateRayTracingPipelinesKHR = reinterpret_cast<PFN_vkCreateRayTracingPipelinesKHR>(
        vkGetDeviceProcAddr(rawDev, "vkCreateRayTracingPipelinesKHR"));
    m_pfnGetRayTracingShaderGroupHandlesKHR = reinterpret_cast<PFN_vkGetRayTracingShaderGroupHandlesKHR>(
        vkGetDeviceProcAddr(rawDev, "vkGetRayTracingShaderGroupHandlesKHR"));
    m_pfnCmdTraceRaysKHR = reinterpret_cast<PFN_vkCmdTraceRaysKHR>(vkGetDeviceProcAddr(rawDev, "vkCmdTraceRaysKHR"));

    if (!m_pfnCreateRayTracingPipelinesKHR || !m_pfnGetRayTracingShaderGroupHandlesKHR || !m_pfnCmdTraceRaysKHR) {
        return false;
    }

    std::array<vk::DescriptorSetLayout, 2> setLayouts = {backbone.getSceneSetLayout(), m_ptSetLayout};
    vk::PushConstantRange pcRange{vk::ShaderStageFlagBits::eRaygenKHR, 0, sizeof(PathTracerPushConstants)};
    vk::PipelineLayoutCreateInfo pli{{}, static_cast<uint32_t>(setLayouts.size()), setLayouts.data(), 1u, &pcRange};
    if (dev.createPipelineLayout(&pli, nullptr, &m_ptSerPipelineLayout) != vk::Result::eSuccess) {
        return false;
    }

    vk::ShaderModule rgenMod = overrideSpirv ? backbone.createShaderModuleFromSpirv(dev, *overrideSpirv)
                                             : backbone.loadRayTracingShader(context, "src/shaders/rt/path_tracer.rgen",
                                                                             "shaders/rt/path_tracer.rgen.spv");
    if (!rgenMod) {
        return false;
    }

    VkPipelineShaderStageCreateInfo stageInfo{};
    stageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stageInfo.stage = VK_SHADER_STAGE_RAYGEN_BIT_KHR;
    stageInfo.module = static_cast<VkShaderModule>(rgenMod);
    stageInfo.pName = "main";

    VkRayTracingShaderGroupCreateInfoKHR groupInfo{};
    groupInfo.sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR;
    groupInfo.type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;
    groupInfo.generalShader = 0u;
    groupInfo.closestHitShader = VK_SHADER_UNUSED_KHR;
    groupInfo.anyHitShader = VK_SHADER_UNUSED_KHR;
    groupInfo.intersectionShader = VK_SHADER_UNUSED_KHR;

    VkRayTracingPipelineCreateInfoKHR rtPci{};
    rtPci.sType = VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR;
    rtPci.stageCount = 1u;
    rtPci.pStages = &stageInfo;
    rtPci.groupCount = 1u;
    rtPci.pGroups = &groupInfo;
    rtPci.maxPipelineRayRecursionDepth = 1u; // RayGen uses inline rayQueryEXT + reorderThreadEXT (zero recursion!)
    rtPci.layout = static_cast<VkPipelineLayout>(m_ptSerPipelineLayout);

    VkPipeline rawPipe = VK_NULL_HANDLE;
    const VkResult res =
        m_pfnCreateRayTracingPipelinesKHR(rawDev, VK_NULL_HANDLE, VK_NULL_HANDLE, 1u, &rtPci, nullptr, &rawPipe);
    dev.destroyShaderModule(rgenMod);
    if (res != VK_SUCCESS || rawPipe == VK_NULL_HANDLE) {
        return false;
    }
    m_ptSerPipeline = vk::Pipeline(rawPipe);

    // Build 1-record RayGen-only Shader Binding Table with guaranteed shaderGroupBaseAlignment
    // (satisfies VUID-vkCmdTraceRaysKHR-pRaygenShaderBindingTable-03682 across NVIDIA/AMD/Intel!)
    const uint32_t handleSize = context.getShaderGroupHandleSize();
    const uint32_t handleAlign = std::max(context.getShaderGroupHandleAlignment(), 1u);
    const uint32_t baseAlign = std::max(context.getShaderGroupBaseAlignment(), handleAlign);
    const uint32_t recordStride = alignUpU32(handleSize, handleAlign);
    const uint32_t sbtRecordBytes = alignUpU32(recordStride, baseAlign);
    const uint32_t sbtAllocBytes = sbtRecordBytes + baseAlign;

    std::vector<uint8_t> handleData(handleSize, 0u);
    if (m_pfnGetRayTracingShaderGroupHandlesKHR(rawDev, rawPipe, 0u, 1u, handleSize, handleData.data()) != VK_SUCCESS) {
        return false;
    }

    if (!m_ptSerSbtBuffer.createVma(
            context, sbtAllocBytes,
            vk::BufferUsageFlagBits::eShaderBindingTableKHR | vk::BufferUsageFlagBits::eShaderDeviceAddress,
            VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
            VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
            vk::MemoryPropertyFlagBits::eHostVisible) ||
        m_ptSerSbtBuffer.getMappedData() == nullptr) {
        return false;
    }

    const uint64_t rawAddr = static_cast<uint64_t>(m_ptSerSbtBuffer.getDeviceAddress(context));
    const uint64_t baseAlign64 = static_cast<uint64_t>(baseAlign);
    const uint64_t alignedAddr = (rawAddr + baseAlign64 - 1ull) & ~(baseAlign64 - 1ull);
    const size_t byteOffset = static_cast<size_t>(alignedAddr - rawAddr);

    auto* dstBytes = static_cast<uint8_t*>(m_ptSerSbtBuffer.getMappedData());
    std::memset(dstBytes, 0, sbtAllocBytes);
    std::memcpy(dstBytes + byteOffset, handleData.data(), handleSize);
    (void)vmaFlushAllocation(context.getVmaAllocator(), m_ptSerSbtBuffer.getAllocation(), 0u, sbtAllocBytes);

    m_serRaygenRegion.deviceAddress = static_cast<VkDeviceAddress>(alignedAddr);
    m_serRaygenRegion.stride = recordStride;
    m_serRaygenRegion.size = recordStride;
    m_serPipelineReady = true;
    SPDLOG_INFO(
        "PathTracerIntegrator: Enabled 1-record Hardware SER RayGen pipeline (SBT={} B, stride={} B, align={} B)",
        sbtRecordBytes, recordStride, baseAlign);
    return true;
}

bool PathTracerIntegrator::enableSerPipelineForTest(VulkanContext& context, const RenderBackbone& backbone) {
    if (!m_initialized || !m_rtSupported || !m_rtPipelineSupported || !context.supportsInvocationReorderExtension()) {
        return false;
    }
    if (m_serPipelineReady) {
        return true;
    }
    context.waitIdle();
    if (!createHardwareSerPipelineAndSbt(context, backbone)) {
        destroyHardwareSerResources(context);
        return false;
    }
    resetAccumulation();
    return true;
}

void PathTracerIntegrator::destroyHardwareSerResources(VulkanContext& context) {
    vk::Device dev = m_device ? m_device : context.getDevice();
    if (dev) {
        if (m_ptSerPipeline)
            dev.destroyPipeline(m_ptSerPipeline);
        if (m_ptSerPipelineLayout)
            dev.destroyPipelineLayout(m_ptSerPipelineLayout);
    }
    m_ptSerPipeline = vk::Pipeline();
    m_ptSerPipelineLayout = vk::PipelineLayout();
    m_ptSerSbtBuffer.cleanup(context);
    m_serRaygenRegion = VkStridedDeviceAddressRegionKHR{};
    m_serPipelineReady = false;
}

void PathTracerIntegrator::updateScreenDescriptors(vk::Device device, const RenderBackbone& backbone) {
    if (!device || !m_rtSupported || !backbone.getGWorldPosDepth().valid()) {
        return;
    }
    auto storageInfo = [](vk::ImageView v) {
        return vk::DescriptorImageInfo{vk::Sampler(), v, vk::ImageLayout::eGeneral};
    };
    auto sampledInfo = [&](vk::ImageView v) {
        return vk::DescriptorImageInfo{backbone.getNearestSampler(), v, vk::ImageLayout::eShaderReadOnlyOptimal};
    };

    for (uint32_t p = 0; p < 2; ++p) {
        const uint32_t prev = 1u - p;

        // Path Tracer Set 1: bindings 1..7 G-Buffer + gClipDepth, bindings 8..10 FP32 m_accum*[p]
        std::array<vk::DescriptorImageInfo, 10> ptInfos = {
            storageInfo(backbone.getGWorldPosDepth().view), storageInfo(backbone.getGNormalRough().view),
            storageInfo(backbone.getGAlbedoMetal().view),   storageInfo(backbone.getGEmissiveMatId().view),
            storageInfo(backbone.getGMotionGeoNorm().view), storageInfo(backbone.getGObjectId().view),
            storageInfo(backbone.getGClipDepth().view),     storageInfo(backbone.getAccumDirect(p).view),
            storageInfo(backbone.getAccumDiff(p).view),     storageInfo(backbone.getAccumSpec(p).view),
        };
        std::array<vk::WriteDescriptorSet, 10> ptWrites{};
        for (uint32_t i = 0; i < 10u; ++i) {
            ptWrites[i] =
                vk::WriteDescriptorSet{m_ptSets[p], i + 1u, 0, 1, vk::DescriptorType::eStorageImage, &ptInfos[i]};
        }
        device.updateDescriptorSets(static_cast<uint32_t>(ptWrites.size()), ptWrites.data(), 0, nullptr);

        // PT Accumulate Set 1: bindings 0..14
        std::array<vk::DescriptorImageInfo, 15> accInfos = {
            storageInfo(backbone.getAccumDirect(prev).view), storageInfo(backbone.getAccumDiff(prev).view),
            storageInfo(backbone.getAccumSpec(prev).view),   storageInfo(backbone.getAccumDirect(p).view),
            storageInfo(backbone.getAccumDiff(p).view),      storageInfo(backbone.getAccumSpec(p).view),
            sampledInfo(backbone.getGWorldPosDepth().view),  sampledInfo(backbone.getGNormalRough().view),
            sampledInfo(backbone.getGAlbedoMetal().view),    sampledInfo(backbone.getGEmissiveMatId().view),
            sampledInfo(backbone.getGMotionGeoNorm().view),  storageInfo(backbone.getHdrDisplay(p).view),
            storageInfo(backbone.getDirectEmissive().view),  storageInfo(backbone.getRawIndirectDiff().view),
            storageInfo(backbone.getRawIndirectSpec().view),
        };
        std::array<vk::WriteDescriptorSet, 15> accWrites{};
        for (uint32_t i = 0; i < 15u; ++i) {
            const vk::DescriptorType dtype =
                (i >= 6u && i <= 10u) ? vk::DescriptorType::eCombinedImageSampler : vk::DescriptorType::eStorageImage;
            accWrites[i] = vk::WriteDescriptorSet{m_accumSets[p], i, 0, 1, dtype, &accInfos[i]};
        }
        device.updateDescriptorSets(static_cast<uint32_t>(accWrites.size()), accWrites.data(), 0, nullptr);
    }
}

void PathTracerIntegrator::updateTlasDescriptors(vk::Device device, const SceneGpuBridge& bridge) {
    if (!device || !m_rtSupported || !bridge.getAccelStructures().hasValidTLAS()) {
        return;
    }
    vk::AccelerationStructureKHR tlas = bridge.getAccelStructures().getTLAS();
    m_lastBoundTlas = tlas;
    vk::WriteDescriptorSetAccelerationStructureKHR asWrite{};
    asWrite.setAccelerationStructureCount(1u).setPAccelerationStructures(&tlas);
    for (uint32_t p = 0; p < 2; ++p) {
        vk::WriteDescriptorSet w{};
        w.setDstSet(m_ptSets[p])
            .setDstBinding(0u)
            .setDescriptorCount(1u)
            .setDescriptorType(vk::DescriptorType::eAccelerationStructureKHR)
            .setPNext(&asWrite);
        device.updateDescriptorSets(1u, &w, 0, nullptr);
    }
}

uint64_t PathTracerIntegrator::computePtSettingsHash(const LumenGISettings& s) const noexcept {
    uint64_t h = 14695981039346656037ull;
    auto mix = [&](uint64_t v) {
        h ^= v;
        h *= 1099511628211ull;
    };
    mix(s.ptMaxBounces);
    mix(s.ptEnableRussianRoulette ? 1ull : 0ull);
    mix(static_cast<uint64_t>(s.ptDenoiserMode));
    mix(m_misTestMode);
    uint32_t clampBits = 0u;
    std::memcpy(&clampBits, &s.ptFireflyClamp, sizeof(uint32_t));
    mix(clampBits);
    return h;
}

void PathTracerIntegrator::resetAccumulation() noexcept {
    m_accumulatedSamples = 0u;
    m_convergedIdle = false;
    m_hasConvergedFrame = false;
    m_lastFrameSkippedForThermalIdle = false;
}

void PathTracerIntegrator::setMisTestMode(uint32_t misMode) noexcept {
    const uint32_t clamped = misMode & 3u;
    if (m_misTestMode != clamped) {
        m_misTestMode = clamped;
        resetAccumulation();
    }
}

bool PathTracerIntegrator::ensureModeResources(VulkanContext& /*context*/, RenderBackbone& backbone) {
    if (!m_initialized) {
        return false;
    }
    if (m_rtSupported && m_device) {
        updateScreenDescriptors(m_device, backbone);
    }
    resetAccumulation();
    return true;
}

void PathTracerIntegrator::releaseModeResources(VulkanContext& /*context*/, RenderBackbone& /*backbone*/) {
    resetAccumulation();
}

uint64_t PathTracerIntegrator::getModeExclusiveVramBytes() const noexcept {
    return m_ptSerSbtBuffer.isInitialized() ? static_cast<uint64_t>(m_ptSerSbtBuffer.getSize()) : 0ull;
}

void PathTracerIntegrator::onResize(VulkanContext& /*context*/, RenderBackbone& backbone) {
    if (m_initialized && m_rtSupported && m_device) {
        updateScreenDescriptors(m_device, backbone);
    }
    resetAccumulation();
}

void PathTracerIntegrator::onSceneDescriptorsUpdated(VulkanContext& context, const RenderBackbone& /*backbone*/,
                                                     const SceneGpuBridge& bridge) {
    if (m_initialized && m_rtSupported) {
        updateTlasDescriptors(context.getDevice(), bridge);
    }
}

bool PathTracerIntegrator::reloadShaders(VulkanContext& context, RenderBackbone& backbone,
                                         const std::filesystem::path& shaderDir, std::string& outError) {
    if (!m_initialized || !m_rtSupported || !m_device) {
        return true;
    }
    const std::vector<std::string> includeDirs = {shaderDir.string()};
    auto ptRes = ShaderCompiler::compileGLSLFile((shaderDir / "rt/path_tracer.comp").string(), Shader::Stage::Compute,
                                                 includeDirs, false);
    if (!ptRes.success) {
        outError = "rt/path_tracer.comp: " + ptRes.errorMessage;
        return false;
    }
    auto accRes = ShaderCompiler::compileGLSLFile((shaderDir / "rt/pt_accumulate.comp").string(),
                                                  Shader::Stage::Compute, includeDirs, false);
    if (!accRes.success) {
        outError = "rt/pt_accumulate.comp: " + accRes.errorMessage;
        return false;
    }

    ShaderCompiler::CompileResult rgenRes{};
    const bool reloadSer = m_serPipelineReady;
    if (reloadSer) {
        rgenRes = ShaderCompiler::compileGLSLFile((shaderDir / "rt/path_tracer.rgen").string(), Shader::Stage::Raygen,
                                                  includeDirs, false);
        if (!rgenRes.success) {
            outError = "rt/path_tracer.rgen: " + rgenRes.errorMessage;
            return false;
        }
    }

    auto buildCompute = [&](vk::PipelineLayout layout, const std::vector<uint32_t>& spv) -> vk::Pipeline {
        vk::ShaderModule mod = backbone.createShaderModuleFromSpirv(m_device, spv);
        if (!mod)
            return vk::Pipeline();
        vk::ComputePipelineCreateInfo ci{};
        ci.setStage(vk::PipelineShaderStageCreateInfo{{}, vk::ShaderStageFlagBits::eCompute, mod, "main"})
            .setLayout(layout);
        auto [r, p] = m_device.createComputePipeline(nullptr, ci);
        m_device.destroyShaderModule(mod);
        return (r == vk::Result::eSuccess) ? p : vk::Pipeline();
    };

    vk::Pipeline newPt = buildCompute(m_ptCompPipelineLayout, ptRes.spirvCode);
    vk::Pipeline newAcc = buildCompute(m_ptAccumPipelineLayout, accRes.spirvCode);
    if (!newPt || !newAcc) {
        if (newPt)
            m_device.destroyPipeline(newPt);
        if (newAcc)
            m_device.destroyPipeline(newAcc);
        outError = "Failed to rebuild PathTracer compute pipelines";
        return false;
    }

    context.waitIdle();
    if (m_ptCompPipeline)
        m_device.destroyPipeline(m_ptCompPipeline);
    if (m_ptAccumPipeline)
        m_device.destroyPipeline(m_ptAccumPipeline);
    m_ptCompPipeline = newPt;
    m_ptAccumPipeline = newAcc;

    if (reloadSer) {
        destroyHardwareSerResources(context);
        if (!createHardwareSerPipelineAndSbt(context, backbone, &rgenRes.spirvCode)) {
            destroyHardwareSerResources(context);
            outError = "Failed to rebuild Hardware SER path_tracer.rgen pipeline";
            return false;
        }
    }

    resetAccumulation();
    return true;
}

void PathTracerIntegrator::recordPass(vk::CommandBuffer cmd, VulkanContext& context, RenderBackbone& backbone,
                                      const IntegratorFrameContext& frameCtx) {
    m_lastFrameSkippedForThermalIdle = false;
    if (!m_initialized || !m_ptCompPipeline || !m_ptAccumPipeline || !frameCtx.bridge || !frameCtx.settings) {
        return;
    }

    const uint32_t slot = frameCtx.frameSlot;
    const vk::Extent2D ext = backbone.getRenderExtent();
    const LumenGISettings& settings = *frameCtx.settings;
    GpuProfiler* profiler = frameCtx.profiler;

    const uint64_t settingsHash = computePtSettingsHash(settings);
    const bool ptSettingsChanged = (m_lastPtSettingsHash != 0ull && settingsHash != m_lastPtSettingsHash);
    m_lastPtSettingsHash = settingsHash;

    const bool isLiveMotion = frameCtx.cameraOrGiChanged || frameCtx.lightsChanged || frameCtx.animationPlaying;
    const bool needReset = frameCtx.resetHistory || ptSettingsChanged || isLiveMotion;
    if (needReset) {
        m_accumulatedSamples = 0u;
        m_convergedIdle = false;
    }

    // Mandatory Laptop Thermal Idle-Sleep Guard:
    // Once stationary progressive samples reach maxAccumulatedSamples (> 0), HALT ALL GPU PT/denoiser
    // dispatches and present the cached converged FP32 output at ~0% GPU!
    if (!needReset && settings.maxAccumulatedSamples > 0u && m_accumulatedSamples >= settings.maxAccumulatedSamples &&
        m_hasConvergedFrame) {
        m_convergedIdle = true;
        if (settings.debugView == m_lastDebugView) {
            m_lastFrameSkippedForThermalIdle = true;
            return;
        }
        // Converged idle DebugView switch: re-compose display directly from cached FP32 m_accum* + locked
        // Sample-0 G-Buffer (ZERO ray traces, m_accumulatedSamples & m_totalDispatchCount stay strictly frozen!)
        const uint32_t prevParity = m_lastActiveParity;
        const uint32_t parity = 1u - prevParity;
        if (profiler)
            profiler->beginScope(cmd, slot, "PtAccumulate");
        backbone.transitionAccumImages(cmd, prevParity, vk::ImageLayout::eGeneral, /*preserveContents=*/true,
                                       vk::PipelineStageFlagBits::eComputeShader,
                                       vk::PipelineStageFlagBits::eComputeShader);
        backbone.transitionAccumImages(cmd, parity, vk::ImageLayout::eGeneral, /*preserveContents=*/false,
                                       vk::PipelineStageFlagBits::eComputeShader,
                                       vk::PipelineStageFlagBits::eComputeShader);
        backbone.transitionHdrDisplay(cmd, parity, vk::ImageLayout::eGeneral, /*preserveContents=*/false,
                                      vk::PipelineStageFlagBits::eFragmentShader |
                                          vk::PipelineStageFlagBits::eComputeShader,
                                      vk::PipelineStageFlagBits::eComputeShader);
        for (const auto* img :
             {&backbone.getDirectEmissive(), &backbone.getRawIndirectDiff(), &backbone.getRawIndirectSpec()}) {
            RenderBackbone::cmdImageBarrier(cmd, img->image, vk::ImageLayout::eShaderReadOnlyOptimal,
                                            vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits::eComputeShader,
                                            vk::PipelineStageFlagBits::eComputeShader, vk::AccessFlagBits::eShaderRead,
                                            vk::AccessFlagBits::eShaderWrite);
        }

        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, m_ptAccumPipeline);
        std::array<vk::DescriptorSet, 2> accSets = {backbone.getSceneSet(slot), m_accumSets[parity]};
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, m_ptAccumPipelineLayout, 0, 2, accSets.data(), 0,
                               nullptr);
        PtAccumPushConstants accPc{};
        accPc.width = ext.width;
        accPc.height = ext.height;
        accPc.prevSamples = m_accumulatedSamples;
        accPc.batchSamples = 0u;
        accPc.flags = kPtAccumFlagWriteHdrDisp;
        cmd.pushConstants(m_ptAccumPipelineLayout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(accPc), &accPc);
        cmd.dispatch(RenderBackbone::divUp(ext.width, 8u), RenderBackbone::divUp(ext.height, 8u), 1u);
        for (const auto* img :
             {&backbone.getDirectEmissive(), &backbone.getRawIndirectDiff(), &backbone.getRawIndirectSpec()}) {
            RenderBackbone::cmdImageBarrier(
                cmd, img->image, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eComputeShader,
                vk::AccessFlagBits::eShaderWrite, vk::AccessFlagBits::eShaderRead);
        }
        if (profiler)
            profiler->endScope(cmd, slot, "PtAccumulate");

        m_lastActiveParity = parity;
        m_lastDebugView = settings.debugView;
        m_lastFrameUsedFp32Progressive = true;
        return;
    }

    m_convergedIdle = false;
    uint32_t curPrevSamples = needReset ? 0u : m_accumulatedSamples;
    uint32_t totalSpp = std::clamp(settings.ptSamplesPerFrame, 1u, 64u);
    if (!needReset && settings.maxAccumulatedSamples > 0u && curPrevSamples < settings.maxAccumulatedSamples) {
        totalSpp = std::min(totalSpp, settings.maxAccumulatedSamples - curPrevSamples);
    } else if (needReset && !isLiveMotion && settings.maxAccumulatedSamples > 0u) {
        totalSpp = std::min(totalSpp, settings.maxAccumulatedSamples);
    }

    const bool useLiveSvgf = isLiveMotion && (settings.ptDenoiserMode == PathDenoiserMode::SvgfAtrous);
    // Keep live-motion SVGF preview to a single <= 16 SPP batch so m_accum*[m_lastActiveParity]
    // retains the previous frame's intact SVGF temporal history during multi-batch --spp > 16.
    if (useLiveSvgf) {
        totalSpp = std::min(totalSpp, 16u);
    }
    const bool useHwSer = m_serPipelineReady && settings.ptUseHardwareSER && m_pfnCmdTraceRaysKHR != nullptr;
    m_lastFrameUsedSER = useHwSer;

    const vk::PipelineStageFlags ptStage =
        useHwSer ? vk::PipelineStageFlagBits::eRayTracingShaderKHR : vk::PipelineStageFlagBits::eComputeShader;

    const uint32_t maxBounces = std::clamp(settings.ptMaxBounces, 1u, 32u);
    const uint32_t emCount = std::min<uint32_t>(frameCtx.bridge->getEmissiveTriCount(), 65535u);
    const bool useProjJitter = isLiveMotion && backbone.isUpscalerActive();

    // Multi-batch dispatch loop supports --spp up to 64 without exceeding 16 SPP per GPU dispatch (TDR-safe!)
    uint32_t remainingSpp = totalSpp;
    uint32_t curParity = m_hasConvergedFrame ? (1u - m_lastActiveParity) : (frameCtx.parity & 1u);
    bool isFirstBatch = true;

    while (remainingSpp > 0u) {
        const uint32_t batchSpp = std::min(remainingSpp, 16u);
        remainingSpp -= batchSpp;
        const bool isLastBatch = (remainingSpp == 0u);
        const uint32_t curPrevParity = 1u - curParity;
        const bool writeGBuffer = isFirstBatch && ((curPrevSamples == 0u) || needReset);

        if (isFirstBatch && profiler)
            profiler->beginScope(cmd, slot, useHwSer ? "PathTracerSER" : "PathTracer");

        // 1. Transition G-Buffer MRTs + gClipDepth (PRESERVING sample-0 contents when writeGBuffer == false!)
        //    and current-parity FP32 m_accum*[curParity] to eGeneral so bound storage descriptors always match layout
        backbone.transitionGBufferForStorageWrite(cmd, /*preserveContents=*/!writeGBuffer, ptStage);
        backbone.transitionClipDepth(
            cmd, vk::ImageLayout::eGeneral, /*preserveContents=*/!writeGBuffer,
            vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eFragmentShader, ptStage);
        backbone.transitionAccumImages(cmd, curParity, vk::ImageLayout::eGeneral, /*preserveContents=*/false,
                                       vk::PipelineStageFlagBits::eComputeShader | ptStage, ptStage);

        PathTracerPushConstants ptPc{};
        ptPc.width = ext.width;
        ptPc.height = ext.height;
        ptPc.sampleBaseIndex = curPrevSamples;
        ptPc.ptParamsPacked = ((maxBounces - 1u) & 0x1Fu) | (((batchSpp - 1u) & 0xFu) << 5u) |
                              ((settings.ptEnableRussianRoulette ? 1u : 0u) << 9u) | ((writeGBuffer ? 1u : 0u) << 10u) |
                              ((m_misTestMode & 3u) << 11u) | ((useProjJitter ? 1u : 0u) << 13u) |
                              ((emCount & 0xFFFFu) << 16u);
        ptPc.emissiveTotalPower = frameCtx.bridge->getEmissiveTotalPower();
        ptPc.maxTraceDist = std::max(settings.maxTraceDistance, 1.0f);
        ptPc.normalBias = std::max(settings.normalBias, 1e-4f);
        ptPc.fireflyClamp = std::max(settings.ptFireflyClamp, 0.0f);

        std::array<vk::DescriptorSet, 2> ptSets = {backbone.getSceneSet(slot), m_ptSets[curParity]};
        if (useHwSer) {
            cmd.bindPipeline(vk::PipelineBindPoint::eRayTracingKHR, m_ptSerPipeline);
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eRayTracingKHR, m_ptSerPipelineLayout, 0, 2, ptSets.data(), 0,
                                   nullptr);
            cmd.pushConstants(m_ptSerPipelineLayout, vk::ShaderStageFlagBits::eRaygenKHR, 0, sizeof(ptPc), &ptPc);
            const VkStridedDeviceAddressRegionKHR emptyRegion{};
            m_pfnCmdTraceRaysKHR(static_cast<VkCommandBuffer>(cmd), &m_serRaygenRegion, &emptyRegion, &emptyRegion,
                                 &emptyRegion, ext.width, ext.height, 1u);
        } else {
            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, m_ptCompPipeline);
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, m_ptCompPipelineLayout, 0, 2, ptSets.data(), 0,
                                   nullptr);
            cmd.pushConstants(m_ptCompPipelineLayout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(ptPc), &ptPc);
            cmd.dispatch(RenderBackbone::divUp(ext.width, 8u), RenderBackbone::divUp(ext.height, 8u), 1u);
        }
        ++m_totalDispatchCount;

        // 2. Transition G-Buffer MRTs & gClipDepth back to eShaderReadOnlyOptimal for pt_accumulate & post-passes
        backbone.transitionGBufferForShaderRead(cmd, ptStage);
        backbone.transitionClipDepth(cmd, vk::ImageLayout::eShaderReadOnlyOptimal, /*preserveContents=*/true, ptStage,
                                     vk::PipelineStageFlagBits::eComputeShader |
                                         vk::PipelineStageFlagBits::eFragmentShader);
        if (isLastBatch && profiler)
            profiler->endScope(cmd, slot, useHwSer ? "PathTracerSER" : "PathTracer");

        // 3. Unbiased FP32 1/N Progressive Accumulation (+ Live-SVGF Bridge on final batch if moving)
        if (isLastBatch && profiler)
            profiler->beginScope(cmd, slot, "PtAccumulate");

        backbone.transitionAccumImages(cmd, curPrevParity, vk::ImageLayout::eGeneral, /*preserveContents=*/true,
                                       vk::PipelineStageFlagBits::eComputeShader,
                                       vk::PipelineStageFlagBits::eComputeShader);
        RenderBackbone::cmdComputeMemoryBarrier(cmd, ptStage, vk::PipelineStageFlagBits::eComputeShader,
                                                vk::AccessFlagBits::eShaderWrite,
                                                vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite);

        backbone.transitionHdrDisplay(cmd, curParity, vk::ImageLayout::eGeneral, /*preserveContents=*/false,
                                      vk::PipelineStageFlagBits::eFragmentShader |
                                          vk::PipelineStageFlagBits::eComputeShader,
                                      vk::PipelineStageFlagBits::eComputeShader);
        for (const auto* img :
             {&backbone.getDirectEmissive(), &backbone.getRawIndirectDiff(), &backbone.getRawIndirectSpec()}) {
            RenderBackbone::cmdImageBarrier(cmd, img->image, vk::ImageLayout::eShaderReadOnlyOptimal,
                                            vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits::eComputeShader,
                                            vk::PipelineStageFlagBits::eComputeShader, vk::AccessFlagBits::eShaderRead,
                                            vk::AccessFlagBits::eShaderWrite);
        }

        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, m_ptAccumPipeline);
        std::array<vk::DescriptorSet, 2> accSets = {backbone.getSceneSet(slot), m_accumSets[curParity]};
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, m_ptAccumPipelineLayout, 0, 2, accSets.data(), 0,
                               nullptr);

        PtAccumPushConstants accPc{};
        accPc.width = ext.width;
        accPc.height = ext.height;
        accPc.prevSamples = (useLiveSvgf && isFirstBatch) ? 0u : curPrevSamples;
        accPc.batchSamples = batchSpp;
        accPc.flags = isLastBatch ? (useLiveSvgf ? kPtAccumFlagWriteSvgfRaw : kPtAccumFlagWriteHdrDisp) : 0u;
        cmd.pushConstants(m_ptAccumPipelineLayout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(accPc), &accPc);
        cmd.dispatch(RenderBackbone::divUp(ext.width, 8u), RenderBackbone::divUp(ext.height, 8u), 1u);

        for (const auto* img :
             {&backbone.getDirectEmissive(), &backbone.getRawIndirectDiff(), &backbone.getRawIndirectSpec()}) {
            RenderBackbone::cmdImageBarrier(
                cmd, img->image, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eComputeShader,
                vk::AccessFlagBits::eShaderWrite, vk::AccessFlagBits::eShaderRead);
        }

        if (isLastBatch) {
            if (profiler)
                profiler->endScope(cmd, slot, "PtAccumulate");
        } else {
            // Make written m_accum*[curParity] visible to next sub-batch's pt_accumulate read and
            // make prior m_accum*[curPrevParity] reads complete before next sub-batch overwrites it.
            RenderBackbone::cmdComputeMemoryBarrier(cmd, vk::PipelineStageFlagBits::eComputeShader,
                                                    ptStage | vk::PipelineStageFlagBits::eComputeShader,
                                                    vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite,
                                                    vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite);
            curPrevSamples += batchSpp;
            curParity = 1u - curParity;
            isFirstBatch = false;
            continue;
        }

        curPrevSamples += batchSpp;
        isFirstBatch = false;
    }

    // 4. If moving with MIT SVGF live denoiser enabled, run SvgfPathDenoiser for smooth real-time preview!
    if (useLiveSvgf) {
        if (frameCtx.denoiser) {
            frameCtx.denoiser->recordDenoise(cmd, context, backbone, slot, curParity, settings, profiler);
        } else {
            backbone.recordDenoiseAndAtrousPasses(cmd, slot, curParity, settings, profiler);
        }
        m_accumulatedSamples = 0u;
        m_lastFrameUsedFp32Progressive = false;
    } else {
        m_accumulatedSamples = curPrevSamples;
        m_lastFrameUsedFp32Progressive = true;
        if (settings.maxAccumulatedSamples > 0u && m_accumulatedSamples >= settings.maxAccumulatedSamples) {
            m_convergedIdle = true;
        }
    }

    m_lastActiveParity = curParity;
    m_hasConvergedFrame = true;
    m_lastDebugView = settings.debugView;
}

void PathTracerIntegrator::cleanup(VulkanContext& context) {
    if (!m_initialized && !m_device) {
        return;
    }
    destroyHardwareSerResources(context);
    vk::Device dev = m_device ? m_device : context.getDevice();
    if (dev) {
        if (m_ptCompPipeline)
            dev.destroyPipeline(m_ptCompPipeline);
        if (m_ptCompPipelineLayout)
            dev.destroyPipelineLayout(m_ptCompPipelineLayout);
        if (m_ptAccumPipeline)
            dev.destroyPipeline(m_ptAccumPipeline);
        if (m_ptAccumPipelineLayout)
            dev.destroyPipelineLayout(m_ptAccumPipelineLayout);
        if (m_descriptorPool)
            dev.destroyDescriptorPool(m_descriptorPool);
        if (m_ptSetLayout)
            dev.destroyDescriptorSetLayout(m_ptSetLayout);
        if (m_accumSetLayout)
            dev.destroyDescriptorSetLayout(m_accumSetLayout);
    }
    m_ptCompPipeline = vk::Pipeline();
    m_ptCompPipelineLayout = vk::PipelineLayout();
    m_ptAccumPipeline = vk::Pipeline();
    m_ptAccumPipelineLayout = vk::PipelineLayout();
    m_descriptorPool = vk::DescriptorPool();
    m_ptSetLayout = vk::DescriptorSetLayout();
    m_accumSetLayout = vk::DescriptorSetLayout();
    m_lastBoundTlas = vk::AccelerationStructureKHR();
    m_device = vk::Device();
    m_rtSupported = false;
    m_rtPipelineSupported = false;
    m_hwSerSupported = false;
    m_initialized = false;
    resetAccumulation();
}

} // namespace usd_vk

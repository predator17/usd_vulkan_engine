#include "render/gi/ray_tracer_integrator.hpp"
#include "render/gi/path_denoiser.hpp"
#include "render/gi/render_backbone.hpp"
#include "render/shader.hpp"
#include "render/shader_compiler.hpp"
#include "render/vulkan_context.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>

namespace usd_vk {

bool RayTracerIntegrator::initialize(VulkanContext& context, RenderBackbone& backbone) {
    if (m_initialized) {
        return true;
    }
    m_device = context.getDevice();
    m_rtSupported = context.supportsRayTracing();

    if (m_rtSupported) {
        if (!createDescriptorsAndPipeline(context, backbone)) {
            cleanup(context);
            return false;
        }
        updateScreenDescriptors(m_device, backbone);
    }
    m_initialized = true;
    return true;
}

bool RayTracerIntegrator::createDescriptorsAndPipeline(VulkanContext& context, const RenderBackbone& backbone) {
    vk::Device dev = context.getDevice();

    // Set 1: topLevelAS (0), 6 G-Buffer MRTs (1..6), gClipDepth (7), Tier-A raw lighting (8..10)
    std::vector<vk::DescriptorSetLayoutBinding> b = {
        {0, vk::DescriptorType::eAccelerationStructureKHR, 1, vk::ShaderStageFlagBits::eCompute},
        {1, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
        {2, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
        {3, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
        {4, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
        {5, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
        {6, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
        {7, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
        {8, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
        {9, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
        {10, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
    };
    vk::DescriptorSetLayoutCreateInfo lci{};
    lci.setBindingCount(static_cast<uint32_t>(b.size())).setPBindings(b.data());
    if (dev.createDescriptorSetLayout(&lci, nullptr, &m_rtSetLayout) != vk::Result::eSuccess) {
        return false;
    }

    std::array<vk::DescriptorPoolSize, 2> poolSizes = {
        vk::DescriptorPoolSize{vk::DescriptorType::eAccelerationStructureKHR, 2u},
        vk::DescriptorPoolSize{vk::DescriptorType::eStorageImage, 16u},
    };
    vk::DescriptorPoolCreateInfo pci{};
    pci.setPoolSizeCount(static_cast<uint32_t>(poolSizes.size())).setPPoolSizes(poolSizes.data()).setMaxSets(2u);
    if (dev.createDescriptorPool(&pci, nullptr, &m_descriptorPool) != vk::Result::eSuccess) {
        return false;
    }

    vk::DescriptorSetAllocateInfo ai{};
    ai.setDescriptorPool(m_descriptorPool).setDescriptorSetCount(1u).setPSetLayouts(&m_rtSetLayout);
    if (dev.allocateDescriptorSets(&ai, &m_rtSet) != vk::Result::eSuccess) {
        return false;
    }

    std::array<vk::DescriptorSetLayout, 2> setLayouts = {backbone.getSceneSetLayout(), m_rtSetLayout};
    vk::PushConstantRange pcRange{vk::ShaderStageFlagBits::eCompute, 0, sizeof(RayTracerPushConstants)};
    vk::PipelineLayoutCreateInfo pli{};
    pli.setSetLayoutCount(static_cast<uint32_t>(setLayouts.size()))
        .setPSetLayouts(setLayouts.data())
        .setPushConstantRangeCount(1u)
        .setPPushConstantRanges(&pcRange);
    if (dev.createPipelineLayout(&pli, nullptr, &m_rtPipelineLayout) != vk::Result::eSuccess) {
        return false;
    }

    vk::ShaderModule mod = backbone.loadComputeOrGraphicsShader(context, "src/shaders/rt/ray_tracer.comp",
                                                                "shaders/rt/ray_tracer.comp.spv",
                                                                /*isCompute=*/true, /*isVertex=*/false);
    if (!mod) {
        return false;
    }
    vk::ComputePipelineCreateInfo cpci{};
    cpci.setStage(vk::PipelineShaderStageCreateInfo{{}, vk::ShaderStageFlagBits::eCompute, mod, "main"})
        .setLayout(m_rtPipelineLayout);
    auto [res, pipe] = dev.createComputePipeline(nullptr, cpci);
    dev.destroyShaderModule(mod);
    if (res != vk::Result::eSuccess || !pipe) {
        return false;
    }
    m_rtPipeline = pipe;
    return true;
}

void RayTracerIntegrator::updateScreenDescriptors(vk::Device device, const RenderBackbone& backbone) {
    if (!device || !m_rtSet || !backbone.getGWorldPosDepth().valid()) {
        return;
    }
    auto imgInfo = [](vk::ImageView v) { return vk::DescriptorImageInfo{vk::Sampler(), v, vk::ImageLayout::eGeneral}; };
    std::array<vk::DescriptorImageInfo, 10> infos = {
        imgInfo(backbone.getGWorldPosDepth().view),  imgInfo(backbone.getGNormalRough().view),
        imgInfo(backbone.getGAlbedoMetal().view),    imgInfo(backbone.getGEmissiveMatId().view),
        imgInfo(backbone.getGMotionGeoNorm().view),  imgInfo(backbone.getGObjectId().view),
        imgInfo(backbone.getGClipDepth().view),      imgInfo(backbone.getDirectEmissive().view),
        imgInfo(backbone.getRawIndirectDiff().view), imgInfo(backbone.getRawIndirectSpec().view),
    };
    std::array<vk::WriteDescriptorSet, 10> writes{};
    for (uint32_t i = 0; i < 10u; ++i) {
        writes[i] = vk::WriteDescriptorSet{m_rtSet, i + 1u, 0, 1, vk::DescriptorType::eStorageImage, &infos[i]};
    }
    device.updateDescriptorSets(static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
}

void RayTracerIntegrator::updateTlasDescriptor(vk::Device device, const SceneGpuBridge& bridge) {
    if (!device || !m_rtSet || !bridge.getAccelStructures().hasValidTLAS()) {
        return;
    }
    vk::AccelerationStructureKHR tlas = bridge.getAccelStructures().getTLAS();
    m_lastBoundTlas = tlas;
    vk::WriteDescriptorSetAccelerationStructureKHR asWrite{};
    asWrite.setAccelerationStructureCount(1u).setPAccelerationStructures(&tlas);
    vk::WriteDescriptorSet w{};
    w.setDstSet(m_rtSet)
        .setDstBinding(0u)
        .setDescriptorCount(1u)
        .setDescriptorType(vk::DescriptorType::eAccelerationStructureKHR)
        .setPNext(&asWrite);
    device.updateDescriptorSets(1u, &w, 0, nullptr);
}

bool RayTracerIntegrator::ensureModeResources(VulkanContext& /*context*/, RenderBackbone& backbone) {
    if (!m_initialized) {
        return false;
    }
    if (m_rtSupported && m_device) {
        updateScreenDescriptors(m_device, backbone);
    }
    return true;
}

void RayTracerIntegrator::releaseModeResources(VulkanContext& /*context*/, RenderBackbone& /*backbone*/) {
    // RayTracerIntegrator allocates 0 extra mode-exclusive VRAM pools (reuses RenderBackbone directly).
}

void RayTracerIntegrator::onResize(VulkanContext& /*context*/, RenderBackbone& backbone) {
    if (m_initialized && m_rtSupported && m_device) {
        updateScreenDescriptors(m_device, backbone);
    }
}

void RayTracerIntegrator::onSceneDescriptorsUpdated(VulkanContext& context, const RenderBackbone& /*backbone*/,
                                                    const SceneGpuBridge& bridge) {
    if (m_initialized && m_rtSupported) {
        updateTlasDescriptor(context.getDevice(), bridge);
    }
}

bool RayTracerIntegrator::reloadShaders(VulkanContext& context, RenderBackbone& backbone,
                                        const std::filesystem::path& shaderDir, std::string& outError) {
    if (!m_initialized || !m_rtSupported || !m_device) {
        return true;
    }
    const std::vector<std::string> includeDirs = {shaderDir.string()};
    auto res = ShaderCompiler::compileGLSLFile((shaderDir / "rt/ray_tracer.comp").string(), Shader::Stage::Compute,
                                               includeDirs, false);
    if (!res.success) {
        outError = "rt/ray_tracer.comp: " + res.errorMessage;
        return false;
    }
    vk::ShaderModule mod = backbone.createShaderModuleFromSpirv(m_device, res.spirvCode);
    if (!mod) {
        outError = "Failed to create rt/ray_tracer.comp shader module";
        return false;
    }
    vk::ComputePipelineCreateInfo ci{};
    ci.setStage(vk::PipelineShaderStageCreateInfo{{}, vk::ShaderStageFlagBits::eCompute, mod, "main"})
        .setLayout(m_rtPipelineLayout);
    auto [pRes, newPipe] = m_device.createComputePipeline(nullptr, ci);
    m_device.destroyShaderModule(mod);
    if (pRes != vk::Result::eSuccess || !newPipe) {
        outError = "Failed to rebuild rt/ray_tracer.comp pipeline";
        return false;
    }
    context.waitIdle();
    if (m_rtPipeline)
        m_device.destroyPipeline(m_rtPipeline);
    m_rtPipeline = newPipe;
    return true;
}

void RayTracerIntegrator::recordPass(vk::CommandBuffer cmd, VulkanContext& context, RenderBackbone& backbone,
                                     const IntegratorFrameContext& frameCtx) {
    if (!m_initialized || !m_rtPipeline || !frameCtx.bridge || !frameCtx.settings) {
        return;
    }

    const uint32_t slot = frameCtx.frameSlot;
    const uint32_t parity = frameCtx.parity & 1u;
    const vk::Extent2D ext = backbone.getRenderExtent();
    const LumenGISettings& settings = *frameCtx.settings;
    GpuProfiler* profiler = frameCtx.profiler;

    if (profiler)
        profiler->beginScope(cmd, slot, "RayTracer");

    // Transition 6 G-Buffer MRTs + R32F gClipDepth + 3 Tier-A raw buffers to eGeneral
    backbone.transitionGBufferForStorageWrite(cmd, /*preserveContents=*/false,
                                              vk::PipelineStageFlagBits::eComputeShader);
    backbone.transitionClipDepth(cmd, vk::ImageLayout::eGeneral, /*preserveContents=*/false,
                                 vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eFragmentShader,
                                 vk::PipelineStageFlagBits::eComputeShader);
    for (const auto* img :
         {&backbone.getDirectEmissive(), &backbone.getRawIndirectDiff(), &backbone.getRawIndirectSpec()}) {
        RenderBackbone::cmdImageBarrier(cmd, img->image, vk::ImageLayout::eShaderReadOnlyOptimal,
                                        vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits::eComputeShader,
                                        vk::PipelineStageFlagBits::eComputeShader, vk::AccessFlagBits::eShaderRead,
                                        vk::AccessFlagBits::eShaderWrite);
    }

    cmd.bindPipeline(vk::PipelineBindPoint::eCompute, m_rtPipeline);
    std::array<vk::DescriptorSet, 2> sets = {backbone.getSceneSet(slot), m_rtSet};
    cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, m_rtPipelineLayout, 0, 2, sets.data(), 0, nullptr);

    const uint32_t maxBounces = std::clamp(settings.rtMaxBounces, 1u, 16u);
    const uint32_t aoSamples = std::clamp(settings.rtAoSamples, 0u, 16u);
    const uint32_t emCount = std::min<uint32_t>(frameCtx.bridge->getEmissiveTriCount(), 65535u);

    RayTracerPushConstants pc{};
    pc.width = ext.width;
    pc.height = ext.height;
    pc.frameIndex = backbone.getFrameCounter();
    pc.rtParamsPacked = ((maxBounces - 1u) & 0xFu) | ((aoSamples & 0x1Fu) << 4u) | ((emCount & 0xFFFFu) << 16u);
    pc.aoRadius = std::clamp(frameCtx.bridge->getSceneExtent() * 0.25f, 0.5f, 12.0f);
    pc.emissiveTotalPower = frameCtx.bridge->getEmissiveTotalPower();
    pc.maxTraceDist = std::max(settings.maxTraceDistance, 1.0f);
    pc.normalBias = std::max(settings.normalBias, 1e-4f);

    cmd.pushConstants(m_rtPipelineLayout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pc), &pc);
    cmd.dispatch(RenderBackbone::divUp(ext.width, 8u), RenderBackbone::divUp(ext.height, 8u), 1u);

    // Transition G-Buffer MRTs, R32F gClipDepth, and Tier-A raw buffers to eShaderReadOnlyOptimal
    backbone.transitionGBufferForShaderRead(cmd, vk::PipelineStageFlagBits::eComputeShader);
    backbone.transitionClipDepth(cmd, vk::ImageLayout::eShaderReadOnlyOptimal, /*preserveContents=*/true,
                                 vk::PipelineStageFlagBits::eComputeShader,
                                 vk::PipelineStageFlagBits::eComputeShader |
                                     vk::PipelineStageFlagBits::eFragmentShader);
    for (const auto* img :
         {&backbone.getDirectEmissive(), &backbone.getRawIndirectDiff(), &backbone.getRawIndirectSpec()}) {
        RenderBackbone::cmdImageBarrier(
            cmd, img->image, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
            vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eComputeShader,
            vk::AccessFlagBits::eShaderWrite, vk::AccessFlagBits::eShaderRead);
    }

    if (profiler)
        profiler->endScope(cmd, slot, "RayTracer");

    // Pass 5: MIT SVGF / À-Trous Denoise + Compose into m_hdrDisplay[parity]
    if (frameCtx.denoiser) {
        frameCtx.denoiser->recordDenoise(cmd, context, backbone, slot, parity, settings, profiler);
    } else {
        backbone.recordDenoiseAndAtrousPasses(cmd, slot, parity, settings, profiler);
    }
}

void RayTracerIntegrator::cleanup(VulkanContext& context) {
    if (!m_initialized && !m_device) {
        return;
    }
    vk::Device dev = m_device ? m_device : context.getDevice();
    if (dev) {
        if (m_rtPipeline)
            dev.destroyPipeline(m_rtPipeline);
        if (m_rtPipelineLayout)
            dev.destroyPipelineLayout(m_rtPipelineLayout);
        if (m_descriptorPool)
            dev.destroyDescriptorPool(m_descriptorPool);
        if (m_rtSetLayout)
            dev.destroyDescriptorSetLayout(m_rtSetLayout);
    }
    m_rtPipeline = vk::Pipeline();
    m_rtPipelineLayout = vk::PipelineLayout();
    m_descriptorPool = vk::DescriptorPool();
    m_rtSetLayout = vk::DescriptorSetLayout();
    m_rtSet = vk::DescriptorSet();
    m_lastBoundTlas = vk::AccelerationStructureKHR();
    m_device = vk::Device();
    m_rtSupported = false;
    m_initialized = false;
}

} // namespace usd_vk

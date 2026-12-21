#include "render/gi/volumetric_pass.hpp"
#include "render/shader.hpp"
#include "render/shader_compiler.hpp"
#include "render/vulkan_context.hpp"

#include <glm/gtc/packing.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#elif defined(__APPLE__)
#  include <mach-o/dyld.h>
#endif

namespace usd_vk {

namespace {

struct alignas(16) VolumetricUniformData {
    glm::mat4  invViewProj{1.0f};
    glm::vec4  cameraPosFrame{0.0f, 0.0f, 5.0f, 1.0f};
    glm::vec4  lightDirAnisotropy{0.0f, 1.0f, 0.0f, 0.55f};
    glm::vec4  lightColorDensity{1.0f, 1.0f, 1.0f, 1.0f};
    glm::vec4  volumeMinSteps{-1.0f, -1.0f, -1.0f, 32.0f};
    glm::vec4  volumeMaxEmission{1.0f, 1.0f, 1.0f, 1.0f};
    glm::vec4  scatterAlbedoAbsorb{0.85f, 0.88f, 0.92f, 0.1f};
    glm::vec4  emissionTintExtinct{1.0f, 0.65f, 0.25f, 1.0f};
    glm::uvec4 dimsFrameFlags{0u, 0u, 0u, 0u};
};

static_assert(sizeof(VolumetricUniformData) == 192);

std::filesystem::path getExePath() {
    std::error_code ec;
#if defined(_WIN32)
    std::vector<char> buf(MAX_PATH, '\0');
    DWORD len = GetModuleFileNameA(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    while (len > 0 && len == buf.size() && buf.size() < 32768) {
        buf.resize(buf.size() * 2, '\0');
        len = GetModuleFileNameA(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    }
    if (len > 0 && len < buf.size()) {
        return std::filesystem::path(std::string(buf.data(), len));
    }
#elif defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    if (size > 0) {
        std::string buf(size, '\0');
        if (_NSGetExecutablePath(buf.data(), &size) == 0) {
            return std::filesystem::path(buf.c_str());
        }
    }
#elif defined(__linux__)
    const auto selfExe = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec && !selfExe.empty()) {
        return selfExe;
    }
#endif
    return {};
}

std::filesystem::path resolveVolShaderPath(const std::string& relPath) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path p(relPath);
    if (fs::exists(p, ec) && !ec) {
        return p;
    }

    std::vector<fs::path> roots;
    fs::path cwd = fs::current_path(ec);
    if (!ec) {
        roots.push_back(cwd);
        roots.push_back(cwd / "build");
        roots.push_back(cwd / "build" / "gcc15-release");
        roots.push_back(cwd.parent_path());
        roots.push_back(cwd.parent_path().parent_path());
    }
    fs::path exe = getExePath();
    if (!exe.empty()) {
        fs::path d = exe.parent_path();
        for (int i = 0; i < 6 && !d.empty(); ++i) {
            roots.push_back(d);
            if (d == d.parent_path()) break;
            d = d.parent_path();
        }
    }

    for (const auto& root : roots) {
        fs::path cand = root / relPath;
        if (fs::exists(cand, ec) && !ec) {
            return fs::weakly_canonical(cand, ec);
        }
    }
    return {};
}

bool readSpirvBinary(const std::filesystem::path& path, std::vector<uint32_t>& outCode) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in.is_open()) {
        return false;
    }
    const std::streampos size = in.tellg();
    if (size <= 0 || (static_cast<size_t>(size) % 4u) != 0u) {
        return false;
    }
    in.seekg(0);
    outCode.resize(static_cast<size_t>(size) / 4u);
    in.read(reinterpret_cast<char*>(outCode.data()), size);
    return in.good() && !outCode.empty() && outCode[0] == 0x07230203u;
}

vk::ShaderModule loadVolShaderModule(VulkanContext& context,
                                     const std::string& relGlslPath,
                                     const std::string& relSpvPath) {
    std::vector<uint32_t> spirv;
    if (auto spvPath = resolveVolShaderPath(relSpvPath); !spvPath.empty()) {
        readSpirvBinary(spvPath, spirv);
    }

    if (spirv.empty()) {
        auto glslPath = resolveVolShaderPath(relGlslPath);
        if (glslPath.empty()) {
            SPDLOG_ERROR("VolumetricPass: Cannot find shader '{}' or '{}'", relSpvPath, relGlslPath);
            return vk::ShaderModule();
        }
        std::vector<std::string> includeDirs{glslPath.parent_path().string()};
        auto compiled = ShaderCompiler::compileGLSLFile(glslPath.string(), Shader::Stage::Compute, includeDirs, false);
        if (!compiled.success) {
            SPDLOG_ERROR("VolumetricPass: GLSL compile failed for '{}': {}",
                         glslPath.string(), compiled.errorMessage);
            return vk::ShaderModule();
        }
        spirv = std::move(compiled.spirvCode);
    }

    vk::ShaderModuleCreateInfo ci{};
    ci.setCodeSize(spirv.size() * sizeof(uint32_t));
    ci.setPCode(spirv.data());
    vk::ShaderModule mod;
    if (context.getDevice().createShaderModule(&ci, nullptr, &mod) != vk::Result::eSuccess) {
        return vk::ShaderModule();
    }
    return mod;
}

std::vector<uint16_t> packHalfGrid(const std::vector<float>& src, size_t voxelCount) {
    std::vector<uint16_t> dst(voxelCount, glm::packHalf1x16(0.0f));
    const size_t copyCount = std::min(src.size(), voxelCount);
    for (size_t i = 0; i < copyCount; ++i) {
        const float v = std::isfinite(src[i]) ? std::clamp(src[i], 0.0f, 65504.0f) : 0.0f;
        dst[i] = glm::packHalf1x16(v);
    }
    return dst;
}

} // namespace

VolumetricPass::~VolumetricPass() {
    if (m_device) {
        destroyTexture3D(m_densityTex);
        destroyTexture3D(m_emissionTex);
        if (m_pipeline)            m_device.destroyPipeline(m_pipeline);
        if (m_pipelineLayout)      m_device.destroyPipelineLayout(m_pipelineLayout);
        if (m_descriptorPool)      m_device.destroyDescriptorPool(m_descriptorPool);
        if (m_descriptorSetLayout) m_device.destroyDescriptorSetLayout(m_descriptorSetLayout);
        if (m_linearBorderSampler) m_device.destroySampler(m_linearBorderSampler);
        if (m_depthSampler)        m_device.destroySampler(m_depthSampler);
    }
}

void VolumetricPass::destroyTexture3D(VolumeTexture3D& tex) {
    if (m_device && tex.view) {
        m_device.destroyImageView(tex.view);
    }
    if (m_allocator != VK_NULL_HANDLE && tex.image && tex.allocation != VK_NULL_HANDLE) {
        vmaDestroyImage(m_allocator, static_cast<VkImage>(tex.image), tex.allocation);
    }
    tex = VolumeTexture3D{};
}

bool VolumetricPass::initialize(VulkanContext& context) {
    if (m_initialized) {
        cleanup(context);
    }

    if (!context.isInitialized() || !context.getDevice() || context.getVmaAllocator() == VK_NULL_HANDLE) {
        SPDLOG_ERROR("VolumetricPass::initialize: VulkanContext is not initialized");
        return false;
    }

    m_device        = context.getDevice();
    m_allocator     = context.getVmaAllocator();
    m_ringCursor    = 0u;
    m_hasVolumeData = false;

    if (!createSamplers(context) || !createPipelineAndDescriptors(context)) {
        m_initialized = true;
        cleanup(context);
        return false;
    }

    // Create 1x1x1 empty fallback 3D textures so views are always valid
    const std::vector<uint16_t> zeroVoxel(1u, glm::packHalf1x16(0.0f));
    if (!createAndUploadTexture3D(context, 1u, 1u, 1u, zeroVoxel, m_densityTex) ||
        !createAndUploadTexture3D(context, 1u, 1u, 1u, zeroVoxel, m_emissionTex)) {
        m_initialized = true;
        cleanup(context);
        return false;
    }

    m_dimensions  = glm::uvec3(1u, 1u, 1u);
    m_initialized = true;
    SPDLOG_INFO("VolumetricPass: Initialized (3D R16_SFLOAT raymarch compute pass)");
    return true;
}

void VolumetricPass::cleanup(VulkanContext& context) {
    if (!m_initialized && !m_device) {
        return;
    }

    if (context.isInitialized() && context.getDevice()) {
        context.waitIdle();
    }

    destroyTexture3D(m_densityTex);
    destroyTexture3D(m_emissionTex);

    for (auto& ub : m_uniformBuffers) {
        ub.cleanup(context);
    }
    m_uniformMapped.fill(nullptr);

    vk::Device dev = context.getDevice() ? context.getDevice() : m_device;
    if (dev) {
        if (m_pipeline)            dev.destroyPipeline(m_pipeline);
        if (m_pipelineLayout)      dev.destroyPipelineLayout(m_pipelineLayout);
        if (m_descriptorPool)      dev.destroyDescriptorPool(m_descriptorPool);
        if (m_descriptorSetLayout) dev.destroyDescriptorSetLayout(m_descriptorSetLayout);
        if (m_linearBorderSampler) dev.destroySampler(m_linearBorderSampler);
        if (m_depthSampler)        dev.destroySampler(m_depthSampler);
    }

    m_pipeline            = vk::Pipeline();
    m_pipelineLayout      = vk::PipelineLayout();
    m_descriptorPool      = vk::DescriptorPool();
    m_descriptorSets      = {};
    m_descriptorSetLayout = vk::DescriptorSetLayout();
    m_linearBorderSampler = vk::Sampler();
    m_depthSampler        = vk::Sampler();
    m_device              = vk::Device();
    m_allocator           = VK_NULL_HANDLE;
    m_dimensions          = glm::uvec3(0u);
    m_ringCursor          = 0u;
    m_hasVolumeData       = false;
    m_initialized         = false;
}

bool VolumetricPass::createSamplers(VulkanContext& /*context*/) {
    vk::SamplerCreateInfo volSampler{};
    volSampler.setMagFilter(vk::Filter::eLinear);
    volSampler.setMinFilter(vk::Filter::eLinear);
    volSampler.setMipmapMode(vk::SamplerMipmapMode::eLinear);
    volSampler.setAddressModeU(vk::SamplerAddressMode::eClampToBorder);
    volSampler.setAddressModeV(vk::SamplerAddressMode::eClampToBorder);
    volSampler.setAddressModeW(vk::SamplerAddressMode::eClampToBorder);
    volSampler.setBorderColor(vk::BorderColor::eFloatTransparentBlack);
    volSampler.setAnisotropyEnable(VK_FALSE);
    volSampler.setMaxAnisotropy(1.0f);
    volSampler.setMinLod(0.0f);
    volSampler.setMaxLod(0.0f);
    if (m_device.createSampler(&volSampler, nullptr, &m_linearBorderSampler) != vk::Result::eSuccess) {
        SPDLOG_ERROR("VolumetricPass: Failed to create 3D linear clamp-to-border sampler");
        return false;
    }

    vk::SamplerCreateInfo depthSampler{};
    depthSampler.setMagFilter(vk::Filter::eNearest);
    depthSampler.setMinFilter(vk::Filter::eNearest);
    depthSampler.setMipmapMode(vk::SamplerMipmapMode::eNearest);
    depthSampler.setAddressModeU(vk::SamplerAddressMode::eClampToEdge);
    depthSampler.setAddressModeV(vk::SamplerAddressMode::eClampToEdge);
    depthSampler.setAddressModeW(vk::SamplerAddressMode::eClampToEdge);
    depthSampler.setMinLod(0.0f);
    depthSampler.setMaxLod(0.0f);
    if (m_device.createSampler(&depthSampler, nullptr, &m_depthSampler) != vk::Result::eSuccess) {
        SPDLOG_ERROR("VolumetricPass: Failed to create depth sampler");
        return false;
    }
    return true;
}

bool VolumetricPass::createPipelineAndDescriptors(VulkanContext& context) {
    std::array<vk::DescriptorSetLayoutBinding, 5> bindings{};
    bindings[0] = {0u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute};
    bindings[1] = {1u, vk::DescriptorType::eCombinedImageSampler, 1u, vk::ShaderStageFlagBits::eCompute};
    bindings[2] = {2u, vk::DescriptorType::eCombinedImageSampler, 1u, vk::ShaderStageFlagBits::eCompute};
    bindings[3] = {3u, vk::DescriptorType::eCombinedImageSampler, 1u, vk::ShaderStageFlagBits::eCompute};
    bindings[4] = {4u, vk::DescriptorType::eUniformBuffer, 1u, vk::ShaderStageFlagBits::eCompute};

    vk::DescriptorSetLayoutCreateInfo dslInfo{};
    dslInfo.setBindingCount(static_cast<uint32_t>(bindings.size()));
    dslInfo.setPBindings(bindings.data());
    if (m_device.createDescriptorSetLayout(&dslInfo, nullptr, &m_descriptorSetLayout) != vk::Result::eSuccess) {
        SPDLOG_ERROR("VolumetricPass: Failed to create descriptor set layout");
        return false;
    }

    std::array<vk::DescriptorPoolSize, 3> poolSizes = {
        vk::DescriptorPoolSize{vk::DescriptorType::eStorageImage, kDescriptorRingSize},
        vk::DescriptorPoolSize{vk::DescriptorType::eCombinedImageSampler, kDescriptorRingSize * 3u},
        vk::DescriptorPoolSize{vk::DescriptorType::eUniformBuffer, kDescriptorRingSize}
    };

    vk::DescriptorPoolCreateInfo poolInfo{};
    poolInfo.setMaxSets(kDescriptorRingSize);
    poolInfo.setPoolSizeCount(static_cast<uint32_t>(poolSizes.size()));
    poolInfo.setPPoolSizes(poolSizes.data());
    if (m_device.createDescriptorPool(&poolInfo, nullptr, &m_descriptorPool) != vk::Result::eSuccess) {
        SPDLOG_ERROR("VolumetricPass: Failed to create descriptor pool");
        return false;
    }

    std::array<vk::DescriptorSetLayout, kDescriptorRingSize> layouts{};
    layouts.fill(m_descriptorSetLayout);

    vk::DescriptorSetAllocateInfo allocInfo{};
    allocInfo.setDescriptorPool(m_descriptorPool);
    allocInfo.setDescriptorSetCount(kDescriptorRingSize);
    allocInfo.setPSetLayouts(layouts.data());
    if (m_device.allocateDescriptorSets(&allocInfo, m_descriptorSets.data()) != vk::Result::eSuccess) {
        SPDLOG_ERROR("VolumetricPass: Failed to allocate descriptor set ring");
        return false;
    }

    for (uint32_t i = 0; i < kDescriptorRingSize; ++i) {
        if (!m_uniformBuffers[i].create(context, sizeof(VolumetricUniformData))) {
            SPDLOG_ERROR("VolumetricPass: Failed to create uniform buffer slot {}", i);
            return false;
        }
        VmaAllocationInfo uboAllocInfo{};
        vmaGetAllocationInfo(m_allocator, m_uniformBuffers[i].getAllocation(), &uboAllocInfo);
        m_uniformMapped[i] = uboAllocInfo.pMappedData;
    }

    vk::PipelineLayoutCreateInfo plInfo{};
    plInfo.setSetLayoutCount(1u);
    plInfo.setPSetLayouts(&m_descriptorSetLayout);
    if (m_device.createPipelineLayout(&plInfo, nullptr, &m_pipelineLayout) != vk::Result::eSuccess) {
        SPDLOG_ERROR("VolumetricPass: Failed to create pipeline layout");
        return false;
    }

    vk::ShaderModule shaderMod = loadVolShaderModule(
        context, "src/shaders/gi/volumetric_raymarch.comp", "shaders/gi/volumetric_raymarch.comp.spv");
    if (!shaderMod) {
        return false;
    }

    vk::PipelineShaderStageCreateInfo stageInfo{};
    stageInfo.setStage(vk::ShaderStageFlagBits::eCompute);
    stageInfo.setModule(shaderMod);
    stageInfo.setPName("main");

    vk::ComputePipelineCreateInfo pipeInfo{};
    pipeInfo.setStage(stageInfo);
    pipeInfo.setLayout(m_pipelineLayout);

    vk::Result res = m_device.createComputePipelines(vk::PipelineCache(), 1u, &pipeInfo, nullptr, &m_pipeline);
    m_device.destroyShaderModule(shaderMod);
    if (res != vk::Result::eSuccess) {
        SPDLOG_ERROR("VolumetricPass: Failed to create compute pipeline: {}", vk::to_string(res));
        return false;
    }
    return true;
}

bool VolumetricPass::createAndUploadTexture3D(VulkanContext& context,
                                              uint32_t dimX,
                                              uint32_t dimY,
                                              uint32_t dimZ,
                                              const std::vector<uint16_t>& halfData,
                                              VolumeTexture3D& outTex) {
    destroyTexture3D(outTex);

    const vk::DeviceSize byteSize =
        static_cast<vk::DeviceSize>(dimX) * dimY * dimZ * sizeof(uint16_t);

    VkImageCreateInfo imgInfo{};
    imgInfo.sType         = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imgInfo.imageType     = VK_IMAGE_TYPE_3D;
    imgInfo.format        = VK_FORMAT_R16_SFLOAT;
    imgInfo.extent        = {dimX, dimY, dimZ};
    imgInfo.mipLevels     = 1u;
    imgInfo.arrayLayers   = 1u;
    imgInfo.samples       = VK_SAMPLE_COUNT_1_BIT;
    imgInfo.tiling        = VK_IMAGE_TILING_OPTIMAL;
    imgInfo.usage         = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    imgInfo.sharingMode   = VK_SHARING_MODE_EXCLUSIVE;
    imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VmaAllocationCreateInfo allocInfo{};
    allocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;

    VkImage rawImg = VK_NULL_HANDLE;
    VkResult vmaRes = vmaCreateImage(m_allocator, &imgInfo, &allocInfo, &rawImg, &outTex.allocation, nullptr);
    if (vmaRes != VK_SUCCESS) {
        SPDLOG_ERROR("VolumetricPass: vmaCreateImage(3D {}x{}x{}) failed: {}",
                     dimX, dimY, dimZ, static_cast<int>(vmaRes));
        return false;
    }
    outTex.image  = vk::Image(rawImg);
    outTex.extent = vk::Extent3D{dimX, dimY, dimZ};

    vk::ImageViewCreateInfo viewInfo{};
    viewInfo.setImage(outTex.image);
    viewInfo.setViewType(vk::ImageViewType::e3D);
    viewInfo.setFormat(vk::Format::eR16Sfloat);
    viewInfo.setSubresourceRange(vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u});
    if (m_device.createImageView(&viewInfo, nullptr, &outTex.view) != vk::Result::eSuccess) {
        SPDLOG_ERROR("VolumetricPass: Failed to create 3D image view");
        destroyTexture3D(outTex);
        return false;
    }

    VulkanBuffer staging;
    if (!staging.createVma(
            context,
            byteSize,
            vk::BufferUsageFlagBits::eTransferSrc,
            VMA_MEMORY_USAGE_AUTO,
            VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
            vk::MemoryPropertyFlagBits::eHostVisible)) {
        SPDLOG_ERROR("VolumetricPass: Failed to allocate 3D texture staging buffer");
        destroyTexture3D(outTex);
        return false;
    }

    VmaAllocationInfo stageInfo{};
    vmaGetAllocationInfo(m_allocator, staging.getAllocation(), &stageInfo);
    std::memcpy(stageInfo.pMappedData, halfData.data(), static_cast<size_t>(byteSize));
    (void)vmaFlushAllocation(m_allocator, staging.getAllocation(), 0, byteSize);

    vk::CommandBuffer cmd = context.beginSingleTimeCommands();
    if (!cmd) {
        staging.cleanup(context);
        destroyTexture3D(outTex);
        return false;
    }

    vk::ImageMemoryBarrier toTransfer{};
    toTransfer.setOldLayout(vk::ImageLayout::eUndefined);
    toTransfer.setNewLayout(vk::ImageLayout::eTransferDstOptimal);
    toTransfer.setSrcQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED);
    toTransfer.setDstQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED);
    toTransfer.setImage(outTex.image);
    toTransfer.setSubresourceRange(vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u});
    toTransfer.setSrcAccessMask({});
    toTransfer.setDstAccessMask(vk::AccessFlagBits::eTransferWrite);
    cmd.pipelineBarrier(
        vk::PipelineStageFlagBits::eTopOfPipe,
        vk::PipelineStageFlagBits::eTransfer,
        {}, 0u, nullptr, 0u, nullptr, 1u, &toTransfer);

    vk::BufferImageCopy region{};
    region.setBufferOffset(0u);
    region.setBufferRowLength(0u);
    region.setBufferImageHeight(0u);
    region.setImageSubresource(vk::ImageSubresourceLayers{vk::ImageAspectFlagBits::eColor, 0u, 0u, 1u});
    region.setImageOffset(vk::Offset3D{0, 0, 0});
    region.setImageExtent(vk::Extent3D{dimX, dimY, dimZ});
    cmd.copyBufferToImage(staging.getBuffer(), outTex.image, vk::ImageLayout::eTransferDstOptimal, 1u, &region);

    vk::ImageMemoryBarrier toSampled{};
    toSampled.setOldLayout(vk::ImageLayout::eTransferDstOptimal);
    toSampled.setNewLayout(vk::ImageLayout::eShaderReadOnlyOptimal);
    toSampled.setSrcQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED);
    toSampled.setDstQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED);
    toSampled.setImage(outTex.image);
    toSampled.setSubresourceRange(vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u});
    toSampled.setSrcAccessMask(vk::AccessFlagBits::eTransferWrite);
    toSampled.setDstAccessMask(vk::AccessFlagBits::eShaderRead);
    cmd.pipelineBarrier(
        vk::PipelineStageFlagBits::eTransfer,
        vk::PipelineStageFlagBits::eComputeShader,
        {}, 0u, nullptr, 0u, nullptr, 1u, &toSampled);

    const bool ok = context.endSingleTimeCommands(cmd);
    staging.cleanup(context);
    if (!ok) {
        destroyTexture3D(outTex);
        return false;
    }
    return true;
}

bool VolumetricPass::uploadVolumeData(VulkanContext& context,
                                      uint32_t dimX,
                                      uint32_t dimY,
                                      uint32_t dimZ,
                                      const std::vector<float>& density,
                                      const std::vector<float>& emission,
                                      const glm::vec3& worldMin,
                                      const glm::vec3& worldMax) {
    if (!m_initialized) {
        SPDLOG_ERROR("VolumetricPass::uploadVolumeData: Not initialized");
        return false;
    }

    if (dimX == 0u || dimY == 0u || dimZ == 0u) {
        SPDLOG_ERROR("VolumetricPass::uploadVolumeData: Zero dimension ({}x{}x{})", dimX, dimY, dimZ);
        return false;
    }

    context.waitIdle();

    const size_t voxelCount = static_cast<size_t>(dimX) * dimY * dimZ;
    const std::vector<uint16_t> halfDensity  = packHalfGrid(density, voxelCount);
    const std::vector<uint16_t> halfEmission = packHalfGrid(emission, voxelCount);

    if (!createAndUploadTexture3D(context, dimX, dimY, dimZ, halfDensity, m_densityTex) ||
        !createAndUploadTexture3D(context, dimX, dimY, dimZ, halfEmission, m_emissionTex)) {
        m_hasVolumeData = false;
        return false;
    }

    m_worldMin      = glm::min(worldMin, worldMax);
    m_worldMax      = glm::max(worldMin, worldMax);
    m_dimensions    = glm::uvec3(dimX, dimY, dimZ);
    m_hasVolumeData = true;
    return true;
}

void VolumetricPass::recordRaymarch(vk::CommandBuffer cmd,
                                    vk::ImageView hdrColorStorageView,
                                    vk::ImageView depthView,
                                    const glm::mat4& invViewProj,
                                    const glm::vec3& cameraPos,
                                    const glm::vec3& lightDir,
                                    const glm::vec3& lightColor,
                                    uint32_t width,
                                    uint32_t height,
                                    uint32_t frameIndex) {
    if (!m_initialized || !m_hasVolumeData || !cmd || !hdrColorStorageView || !depthView ||
        width == 0u || height == 0u) {
        return;
    }

    const uint32_t slot = m_ringCursor;
    m_ringCursor = (m_ringCursor + 1u) % kDescriptorRingSize;

    const float lightLen = glm::length(lightDir);
    const glm::vec3 normLightDir = (lightLen > 1e-6f) ? (lightDir / lightLen) : glm::vec3(0.0f, 1.0f, 0.0f);

    VolumetricUniformData ubo{};
    ubo.invViewProj         = invViewProj;
    ubo.cameraPosFrame      = glm::vec4(cameraPos, m_settings.jitterStrength);
    ubo.lightDirAnisotropy  = glm::vec4(normLightDir, m_settings.anisotropyG);
    ubo.lightColorDensity   = glm::vec4(lightColor, m_settings.densityScale);
    ubo.volumeMinSteps      = glm::vec4(m_worldMin, static_cast<float>(std::clamp(m_settings.stepCount, 1u, 128u)));
    ubo.volumeMaxEmission   = glm::vec4(m_worldMax, m_settings.emissionScale);
    ubo.scatterAlbedoAbsorb = glm::vec4(m_settings.scatteringAlbedo, m_settings.absorptionScale);
    ubo.emissionTintExtinct = glm::vec4(m_settings.emissionTint, m_settings.extinctionScale);
    ubo.dimsFrameFlags      = glm::uvec4(width, height, frameIndex, 0u);

    if (m_uniformMapped[slot]) {
        std::memcpy(m_uniformMapped[slot], &ubo, sizeof(ubo));
        (void)vmaFlushAllocation(m_allocator, m_uniformBuffers[slot].getAllocation(), 0, sizeof(ubo));
    }

    vk::DescriptorSet ds = m_descriptorSets[slot];

    vk::DescriptorImageInfo hdrInfo{vk::Sampler(), hdrColorStorageView, vk::ImageLayout::eGeneral};
    vk::DescriptorImageInfo depthInfo{m_depthSampler, depthView, vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::DescriptorImageInfo densInfo{m_linearBorderSampler, m_densityTex.view, vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::DescriptorImageInfo emissInfo{m_linearBorderSampler, m_emissionTex.view, vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::DescriptorBufferInfo uboInfo{m_uniformBuffers[slot].getBuffer(), 0u, sizeof(VolumetricUniformData)};

    std::array<vk::WriteDescriptorSet, 5> writes{};
    writes[0].setDstSet(ds);
    writes[0].setDstBinding(0u);
    writes[0].setDescriptorCount(1u);
    writes[0].setDescriptorType(vk::DescriptorType::eStorageImage);
    writes[0].setPImageInfo(&hdrInfo);

    writes[1].setDstSet(ds);
    writes[1].setDstBinding(1u);
    writes[1].setDescriptorCount(1u);
    writes[1].setDescriptorType(vk::DescriptorType::eCombinedImageSampler);
    writes[1].setPImageInfo(&depthInfo);

    writes[2].setDstSet(ds);
    writes[2].setDstBinding(2u);
    writes[2].setDescriptorCount(1u);
    writes[2].setDescriptorType(vk::DescriptorType::eCombinedImageSampler);
    writes[2].setPImageInfo(&densInfo);

    writes[3].setDstSet(ds);
    writes[3].setDstBinding(3u);
    writes[3].setDescriptorCount(1u);
    writes[3].setDescriptorType(vk::DescriptorType::eCombinedImageSampler);
    writes[3].setPImageInfo(&emissInfo);

    writes[4].setDstSet(ds);
    writes[4].setDstBinding(4u);
    writes[4].setDescriptorCount(1u);
    writes[4].setDescriptorType(vk::DescriptorType::eUniformBuffer);
    writes[4].setPBufferInfo(&uboInfo);

    m_device.updateDescriptorSets(static_cast<uint32_t>(writes.size()), writes.data(), 0u, nullptr);

    cmd.bindPipeline(vk::PipelineBindPoint::eCompute, m_pipeline);
    cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, m_pipelineLayout, 0u, 1u, &ds, 0u, nullptr);
    cmd.dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1u);

    vk::MemoryBarrier postBarrier{};
    postBarrier.setSrcAccessMask(vk::AccessFlagBits::eShaderWrite);
    postBarrier.setDstAccessMask(
        vk::AccessFlagBits::eShaderRead |
        vk::AccessFlagBits::eShaderWrite |
        vk::AccessFlagBits::eTransferRead);
    cmd.pipelineBarrier(
        vk::PipelineStageFlagBits::eComputeShader,
        vk::PipelineStageFlagBits::eComputeShader |
            vk::PipelineStageFlagBits::eFragmentShader |
            vk::PipelineStageFlagBits::eTransfer,
        {}, 1u, &postBarrier, 0u, nullptr, 0u, nullptr);
}

} // namespace usd_vk

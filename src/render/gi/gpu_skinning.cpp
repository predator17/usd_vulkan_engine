#include "render/gi/gpu_skinning.hpp"
#include "render/shader.hpp"
#include "render/shader_compiler.hpp"
#include "render/vulkan_context.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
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

struct SkinningPushConstants {
    uint32_t vertexCount = 0u;
    uint32_t jointCount  = 0u;
    uint32_t pad0        = 0u;
    uint32_t pad1        = 0u;
};

static_assert(sizeof(SkinningPushConstants) == 16);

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

std::filesystem::path resolveSkinShaderPath(const std::string& relPath) {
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

vk::ShaderModule loadSkinShaderModule(VulkanContext& context,
                                      const std::string& relGlslPath,
                                      const std::string& relSpvPath) {
    std::vector<uint32_t> spirv;
    if (auto spvPath = resolveSkinShaderPath(relSpvPath); !spvPath.empty()) {
        readSpirvBinary(spvPath, spirv);
    }

    if (spirv.empty()) {
        auto glslPath = resolveSkinShaderPath(relGlslPath);
        if (glslPath.empty()) {
            SPDLOG_ERROR("GpuSkinner: Cannot find shader '{}' or '{}'", relSpvPath, relGlslPath);
            return vk::ShaderModule();
        }
        std::vector<std::string> includeDirs{glslPath.parent_path().string()};
        auto compiled = ShaderCompiler::compileGLSLFile(glslPath.string(), Shader::Stage::Compute, includeDirs, false);
        if (!compiled.success) {
            SPDLOG_ERROR("GpuSkinner: GLSL compile failed for '{}': {}",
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

} // namespace

GpuSkinner::~GpuSkinner() {
    if (m_device) {
        m_meshes.clear();
        if (m_pipeline)            m_device.destroyPipeline(m_pipeline);
        if (m_pipelineLayout)      m_device.destroyPipelineLayout(m_pipelineLayout);
        if (m_descriptorPool)      m_device.destroyDescriptorPool(m_descriptorPool);
        if (m_descriptorSetLayout) m_device.destroyDescriptorSetLayout(m_descriptorSetLayout);
    }
}

bool GpuSkinner::initialize(VulkanContext& context, uint32_t maxSkinnedMeshes, uint32_t framesInFlight) {
    if (m_initialized) {
        cleanup(context);
    }

    if (!context.isInitialized() || !context.getDevice()) {
        SPDLOG_ERROR("GpuSkinner::initialize: VulkanContext is not initialized");
        return false;
    }

    m_device           = context.getDevice();
    m_maxSkinnedMeshes = std::max(maxSkinnedMeshes, 1u);
    m_framesInFlight   = std::max(framesInFlight, 1u);
    m_rtSupported      = context.supportsRayTracing();

    if (!createPipeline(context)) {
        m_initialized = true;
        cleanup(context);
        return false;
    }

    m_initialized = true;
    SPDLOG_INFO("GpuSkinner: Initialized (maxSkinnedMeshes={}, framesInFlight={}, rtBarrier={})",
                m_maxSkinnedMeshes, m_framesInFlight, m_rtSupported ? "ON" : "OFF");
    return true;
}

void GpuSkinner::cleanup(VulkanContext& context) {
    if (!m_initialized && !m_device) {
        return;
    }

    if (context.isInitialized() && context.getDevice()) {
        context.waitIdle();
    }

    clearMeshes(context);

    vk::Device dev = context.getDevice() ? context.getDevice() : m_device;
    if (dev) {
        if (m_pipeline)            dev.destroyPipeline(m_pipeline);
        if (m_pipelineLayout)      dev.destroyPipelineLayout(m_pipelineLayout);
        if (m_descriptorPool)      dev.destroyDescriptorPool(m_descriptorPool);
        if (m_descriptorSetLayout) dev.destroyDescriptorSetLayout(m_descriptorSetLayout);
    }

    m_pipeline            = vk::Pipeline();
    m_pipelineLayout      = vk::PipelineLayout();
    m_descriptorPool      = vk::DescriptorPool();
    m_descriptorSetLayout = vk::DescriptorSetLayout();
    m_device              = vk::Device();
    m_maxSkinnedMeshes    = 0u;
    m_framesInFlight      = 1u;
    m_rtSupported         = false;
    m_initialized         = false;
}

bool GpuSkinner::createPipeline(VulkanContext& context) {
    std::array<vk::DescriptorSetLayoutBinding, 4> bindings{};
    for (uint32_t i = 0; i < 4u; ++i) {
        bindings[i].setBinding(i);
        bindings[i].setDescriptorType(vk::DescriptorType::eStorageBuffer);
        bindings[i].setDescriptorCount(1u);
        bindings[i].setStageFlags(vk::ShaderStageFlagBits::eCompute);
    }

    vk::DescriptorSetLayoutCreateInfo dslInfo{};
    dslInfo.setBindingCount(static_cast<uint32_t>(bindings.size()));
    dslInfo.setPBindings(bindings.data());
    if (m_device.createDescriptorSetLayout(&dslInfo, nullptr, &m_descriptorSetLayout) != vk::Result::eSuccess) {
        SPDLOG_ERROR("GpuSkinner: Failed to create descriptor set layout");
        return false;
    }

    const uint32_t totalSets = m_maxSkinnedMeshes * m_framesInFlight;
    vk::DescriptorPoolSize poolSize{vk::DescriptorType::eStorageBuffer, totalSets * 4u};
    vk::DescriptorPoolCreateInfo poolInfo{};
    poolInfo.setFlags(vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet);
    poolInfo.setMaxSets(totalSets);
    poolInfo.setPoolSizeCount(1u);
    poolInfo.setPPoolSizes(&poolSize);
    if (m_device.createDescriptorPool(&poolInfo, nullptr, &m_descriptorPool) != vk::Result::eSuccess) {
        SPDLOG_ERROR("GpuSkinner: Failed to create descriptor pool");
        return false;
    }

    vk::PushConstantRange pcRange{};
    pcRange.setStageFlags(vk::ShaderStageFlagBits::eCompute);
    pcRange.setOffset(0u);
    pcRange.setSize(sizeof(SkinningPushConstants));

    vk::PipelineLayoutCreateInfo plInfo{};
    plInfo.setSetLayoutCount(1u);
    plInfo.setPSetLayouts(&m_descriptorSetLayout);
    plInfo.setPushConstantRangeCount(1u);
    plInfo.setPPushConstantRanges(&pcRange);
    if (m_device.createPipelineLayout(&plInfo, nullptr, &m_pipelineLayout) != vk::Result::eSuccess) {
        SPDLOG_ERROR("GpuSkinner: Failed to create pipeline layout");
        return false;
    }

    vk::ShaderModule shaderMod = loadSkinShaderModule(
        context, "src/shaders/gi/skel_skin.comp", "shaders/gi/skel_skin.comp.spv");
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
        SPDLOG_ERROR("GpuSkinner: Failed to create compute pipeline: {}", vk::to_string(res));
        return false;
    }
    return true;
}

bool GpuSkinner::writeMeshSlotDescriptors(SkinnedMeshEntry& entry, uint32_t slotIdx) {
    if (!m_device || slotIdx >= entry.slots.size() || !entry.targetVertexBuffer) {
        return false;
    }
    JointSlot& slot = entry.slots[slotIdx];
    if (!slot.descriptorSet || !slot.jointMatrixBuffer.isInitialized()) {
        return false;
    }

    vk::DescriptorBufferInfo restInfo{entry.restVertexBuffer.getBuffer(), 0, VK_WHOLE_SIZE};
    vk::DescriptorBufferInfo infInfo{entry.influenceBuffer.getBuffer(), 0, VK_WHOLE_SIZE};
    vk::DescriptorBufferInfo jointInfo{slot.jointMatrixBuffer.getBuffer(), 0, VK_WHOLE_SIZE};
    vk::DescriptorBufferInfo outInfo{entry.targetVertexBuffer, 0, VK_WHOLE_SIZE};

    std::array<vk::WriteDescriptorSet, 4> writes{};
    writes[0].setDstSet(slot.descriptorSet);
    writes[0].setDstBinding(0u);
    writes[0].setDescriptorCount(1u);
    writes[0].setDescriptorType(vk::DescriptorType::eStorageBuffer);
    writes[0].setPBufferInfo(&restInfo);

    writes[1].setDstSet(slot.descriptorSet);
    writes[1].setDstBinding(1u);
    writes[1].setDescriptorCount(1u);
    writes[1].setDescriptorType(vk::DescriptorType::eStorageBuffer);
    writes[1].setPBufferInfo(&infInfo);

    writes[2].setDstSet(slot.descriptorSet);
    writes[2].setDstBinding(2u);
    writes[2].setDescriptorCount(1u);
    writes[2].setDescriptorType(vk::DescriptorType::eStorageBuffer);
    writes[2].setPBufferInfo(&jointInfo);

    writes[3].setDstSet(slot.descriptorSet);
    writes[3].setDstBinding(3u);
    writes[3].setDescriptorCount(1u);
    writes[3].setDescriptorType(vk::DescriptorType::eStorageBuffer);
    writes[3].setPBufferInfo(&outInfo);

    m_device.updateDescriptorSets(static_cast<uint32_t>(writes.size()), writes.data(), 0u, nullptr);
    return true;
}

bool GpuSkinner::registerSkinnedMesh(VulkanContext& context,
                                     uint32_t prototypeId,
                                     const std::vector<GpuVertex>& restVertices,
                                     const std::vector<glm::uvec4>& jointIndices,
                                     const std::vector<glm::vec4>& jointWeights,
                                     vk::Buffer targetVertexBuffer,
                                     uint32_t maxJoints) {
    if (!m_initialized) {
        SPDLOG_ERROR("GpuSkinner::registerSkinnedMesh: Not initialized");
        return false;
    }

    if (restVertices.empty() ||
        jointIndices.size() != restVertices.size() ||
        jointWeights.size() != restVertices.size() ||
        !targetVertexBuffer) {
        SPDLOG_ERROR("GpuSkinner::registerSkinnedMesh: Invalid inputs for prototype {} "
                     "(verts={}, idx={}, wts={}, targetValid={})",
                     prototypeId, restVertices.size(), jointIndices.size(),
                     jointWeights.size(), static_cast<bool>(targetVertexBuffer));
        return false;
    }

    if (m_meshes.contains(prototypeId)) {
        context.waitIdle();
        unregisterSkinnedMesh(context, prototypeId);
    }

    if (m_meshes.size() >= m_maxSkinnedMeshes) {
        SPDLOG_ERROR("GpuSkinner::registerSkinnedMesh: Exceeded maxSkinnedMeshes ({})",
                     m_maxSkinnedMeshes);
        return false;
    }

    const uint32_t vertexCount = static_cast<uint32_t>(restVertices.size());
    std::vector<GpuSkinInfluence> influences(vertexCount);
    for (uint32_t i = 0; i < vertexCount; ++i) {
        influences[i].jointIndices = jointIndices[i];
        influences[i].jointWeights = jointWeights[i];
    }

    SkinnedMeshEntry entry{};
    entry.targetVertexBuffer = targetVertexBuffer;
    entry.vertexCount        = vertexCount;
    entry.slots.resize(m_framesInFlight);

    const uint32_t initCap         = std::max(maxJoints, 1u);
    const vk::DeviceSize restBytes = static_cast<vk::DeviceSize>(vertexCount) * sizeof(GpuVertex);
    const vk::DeviceSize infBytes  = static_cast<vk::DeviceSize>(vertexCount) * sizeof(GpuSkinInfluence);
    const vk::DeviceSize jntBytes  = static_cast<vk::DeviceSize>(initCap) * sizeof(glm::mat4);

    if (!entry.restVertexBuffer.createVma(
            context, restBytes,
            vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst,
            VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE) ||
        !entry.restVertexBuffer.uploadViaStaging(context, restVertices.data(), restBytes, 0)) {
        SPDLOG_ERROR("GpuSkinner: Failed to upload rest vertices for prototype {}", prototypeId);
        return false;
    }

    if (!entry.influenceBuffer.createVma(
            context, infBytes,
            vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst,
            VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE) ||
        !entry.influenceBuffer.uploadViaStaging(context, influences.data(), infBytes, 0)) {
        SPDLOG_ERROR("GpuSkinner: Failed to upload skin influences for prototype {}", prototypeId);
        return false;
    }

    const glm::mat4 identity(1.0f);
    for (uint32_t s = 0u; s < m_framesInFlight; ++s) {
        JointSlot& slot = entry.slots[s];
        slot.jointCapacity = initCap;
        slot.jointCount    = 1u;

        if (!slot.jointMatrixBuffer.createVma(
                context, jntBytes,
                vk::BufferUsageFlagBits::eStorageBuffer,
                VMA_MEMORY_USAGE_AUTO,
                VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent)) {
            SPDLOG_ERROR("GpuSkinner: Failed to create joint matrix SSBO slot {} for prototype {}", s, prototypeId);
            for (uint32_t k = 0u; k < s; ++k) {
                if (entry.slots[k].descriptorSet) {
                    (void)m_device.freeDescriptorSets(m_descriptorPool, 1u, &entry.slots[k].descriptorSet);
                }
            }
            return false;
        }

        VmaAllocationInfo allocInfo{};
        vmaGetAllocationInfo(context.getVmaAllocator(), slot.jointMatrixBuffer.getAllocation(), &allocInfo);
        slot.mappedJoints = allocInfo.pMappedData;
        if (!slot.mappedJoints) {
            SPDLOG_ERROR("GpuSkinner: Joint matrix SSBO slot {} is not persistently mapped for prototype {}", s, prototypeId);
            for (uint32_t k = 0u; k < s; ++k) {
                if (entry.slots[k].descriptorSet) {
                    (void)m_device.freeDescriptorSets(m_descriptorPool, 1u, &entry.slots[k].descriptorSet);
                }
            }
            return false;
        }

        std::memcpy(slot.mappedJoints, &identity, sizeof(glm::mat4));
        (void)vmaFlushAllocation(context.getVmaAllocator(), slot.jointMatrixBuffer.getAllocation(), 0, sizeof(glm::mat4));

        vk::DescriptorSetAllocateInfo dsAlloc{};
        dsAlloc.setDescriptorPool(m_descriptorPool);
        dsAlloc.setDescriptorSetCount(1u);
        dsAlloc.setPSetLayouts(&m_descriptorSetLayout);
        if (m_device.allocateDescriptorSets(&dsAlloc, &slot.descriptorSet) != vk::Result::eSuccess) {
            SPDLOG_ERROR("GpuSkinner: Failed to allocate descriptor set slot {} for prototype {}", s, prototypeId);
            for (uint32_t k = 0u; k < s; ++k) {
                if (entry.slots[k].descriptorSet) {
                    (void)m_device.freeDescriptorSets(m_descriptorPool, 1u, &entry.slots[k].descriptorSet);
                }
            }
            return false;
        }

        writeMeshSlotDescriptors(entry, s);
    }

    m_meshes.emplace(prototypeId, std::move(entry));
    return true;
}

void GpuSkinner::unregisterSkinnedMesh(VulkanContext& context, uint32_t prototypeId) {
    auto it = m_meshes.find(prototypeId);
    if (it == m_meshes.end()) {
        return;
    }

    for (auto& slot : it->second.slots) {
        if (m_device && m_descriptorPool && slot.descriptorSet) {
            (void)m_device.freeDescriptorSets(m_descriptorPool, 1u, &slot.descriptorSet);
        }
        slot.jointMatrixBuffer.cleanup(context);
    }
    it->second.restVertexBuffer.cleanup(context);
    it->second.influenceBuffer.cleanup(context);
    m_meshes.erase(it);
}

void GpuSkinner::clearMeshes(VulkanContext& context) {
    for (auto& [id, entry] : m_meshes) {
        for (auto& slot : entry.slots) {
            if (m_device && m_descriptorPool && slot.descriptorSet) {
                (void)m_device.freeDescriptorSets(m_descriptorPool, 1u, &slot.descriptorSet);
                slot.descriptorSet = vk::DescriptorSet();
            }
            slot.jointMatrixBuffer.cleanup(context);
        }
        entry.restVertexBuffer.cleanup(context);
        entry.influenceBuffer.cleanup(context);
    }
    m_meshes.clear();
}

bool GpuSkinner::uploadJointMatrices(VulkanContext& context,
                                     uint32_t prototypeId,
                                     const std::vector<glm::mat4>& matrices,
                                     uint32_t frameSlot) {
    auto it = m_meshes.find(prototypeId);
    if (it == m_meshes.end()) {
        SPDLOG_WARN("GpuSkinner::uploadJointMatrices: Prototype {} is not registered", prototypeId);
        return false;
    }

    SkinnedMeshEntry& entry = it->second;
    if (entry.slots.empty()) {
        return false;
    }
    const uint32_t slotIdx = frameSlot % static_cast<uint32_t>(entry.slots.size());
    JointSlot& slot = entry.slots[slotIdx];

    if (matrices.empty()) {
        slot.jointCount = 0u;
        return true;
    }

    const uint32_t count = static_cast<uint32_t>(matrices.size());
    if (count > slot.jointCapacity || !slot.mappedJoints || !slot.jointMatrixBuffer.isInitialized()) {
        context.waitIdle();
        const uint32_t newCap = std::max(count, std::max(slot.jointCapacity * 2u, 1u));
        slot.jointMatrixBuffer.cleanup(context);
        slot.mappedJoints  = nullptr;
        slot.jointCapacity = 0u;
        slot.jointCount    = 0u;

        const vk::DeviceSize newBytes = static_cast<vk::DeviceSize>(newCap) * sizeof(glm::mat4);
        if (!slot.jointMatrixBuffer.createVma(
                context, newBytes,
                vk::BufferUsageFlagBits::eStorageBuffer,
                VMA_MEMORY_USAGE_AUTO,
                VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent)) {
            SPDLOG_ERROR("GpuSkinner: Failed to grow joint matrix SSBO to {} bones", newCap);
            return false;
        }
        VmaAllocationInfo allocInfo{};
        vmaGetAllocationInfo(context.getVmaAllocator(), slot.jointMatrixBuffer.getAllocation(), &allocInfo);
        slot.mappedJoints = allocInfo.pMappedData;
        if (!slot.mappedJoints) {
            slot.jointMatrixBuffer.cleanup(context);
            return false;
        }
        slot.jointCapacity = newCap;
        writeMeshSlotDescriptors(entry, slotIdx);
    }

    const vk::DeviceSize bytes = static_cast<vk::DeviceSize>(count) * sizeof(glm::mat4);
    std::memcpy(slot.mappedJoints, matrices.data(), static_cast<size_t>(bytes));
    VkResult flushRes = vmaFlushAllocation(
        context.getVmaAllocator(), slot.jointMatrixBuffer.getAllocation(), 0, bytes);
    if (flushRes != VK_SUCCESS) {
        SPDLOG_ERROR("GpuSkinner: vmaFlushAllocation failed ({})", static_cast<int>(flushRes));
        return false;
    }

    slot.jointCount = count;
    return true;
}

void GpuSkinner::emitPreSkinningBarrier(vk::CommandBuffer cmd) const {
    vk::PipelineStageFlags srcStage =
        vk::PipelineStageFlagBits::eVertexInput |
        vk::PipelineStageFlagBits::eComputeShader |
        vk::PipelineStageFlagBits::eFragmentShader |
        vk::PipelineStageFlagBits::eTransfer;
    vk::AccessFlags srcAccess =
        vk::AccessFlagBits::eVertexAttributeRead |
        vk::AccessFlagBits::eShaderRead |
        vk::AccessFlagBits::eTransferRead;
    if (m_rtSupported) {
        srcStage |= vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR;
        srcAccess |= vk::AccessFlagBits::eAccelerationStructureReadKHR;
    }

    vk::MemoryBarrier barrier{};
    barrier.setSrcAccessMask(srcAccess);
    barrier.setDstAccessMask(vk::AccessFlagBits::eShaderWrite);

    cmd.pipelineBarrier(
        srcStage,
        vk::PipelineStageFlagBits::eComputeShader,
        {}, 1u, &barrier, 0u, nullptr, 0u, nullptr);
}

void GpuSkinner::emitPostSkinningBarrier(vk::CommandBuffer cmd) const {
    vk::PipelineStageFlags dstStage =
        vk::PipelineStageFlagBits::eVertexInput |
        vk::PipelineStageFlagBits::eComputeShader |
        vk::PipelineStageFlagBits::eFragmentShader |
        vk::PipelineStageFlagBits::eTransfer;
    vk::AccessFlags dstAccess =
        vk::AccessFlagBits::eVertexAttributeRead |
        vk::AccessFlagBits::eShaderRead |
        vk::AccessFlagBits::eTransferRead;

    if (m_rtSupported) {
        dstStage |= vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR;
        dstAccess |= vk::AccessFlagBits::eAccelerationStructureReadKHR;
    }

    vk::MemoryBarrier barrier{};
    barrier.setSrcAccessMask(vk::AccessFlagBits::eShaderWrite);
    barrier.setDstAccessMask(dstAccess);

    cmd.pipelineBarrier(
        vk::PipelineStageFlagBits::eComputeShader,
        dstStage,
        {}, 1u, &barrier, 0u, nullptr, 0u, nullptr);
}

void GpuSkinner::recordSkinning(vk::CommandBuffer cmd, uint32_t frameSlot) {
    if (!m_initialized || !cmd || m_meshes.empty()) {
        return;
    }

    std::vector<uint32_t> ids;
    ids.reserve(m_meshes.size());
    for (const auto& [id, entry] : m_meshes) {
        if (entry.vertexCount > 0u && !entry.slots.empty()) {
            ids.push_back(id);
        }
    }
    if (ids.empty()) {
        return;
    }
    std::sort(ids.begin(), ids.end());

    emitPreSkinningBarrier(cmd);
    cmd.bindPipeline(vk::PipelineBindPoint::eCompute, m_pipeline);
    for (uint32_t id : ids) {
        const SkinnedMeshEntry& entry = m_meshes.at(id);
        const JointSlot& slot = entry.slots[frameSlot % static_cast<uint32_t>(entry.slots.size())];
        if (!slot.descriptorSet) {
            continue;
        }
        SkinningPushConstants pc{entry.vertexCount, slot.jointCount, 0u, 0u};
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, m_pipelineLayout, 0u, 1u, &slot.descriptorSet, 0u, nullptr);
        cmd.pushConstants(m_pipelineLayout, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(pc), &pc);
        cmd.dispatch((entry.vertexCount + 63u) / 64u, 1u, 1u);
    }

    emitPostSkinningBarrier(cmd);
}

void GpuSkinner::recordSkinningForPrototype(vk::CommandBuffer cmd, uint32_t prototypeId, uint32_t frameSlot) {
    if (!m_initialized || !cmd) {
        return;
    }
    auto it = m_meshes.find(prototypeId);
    if (it == m_meshes.end() || it->second.vertexCount == 0u || it->second.slots.empty()) {
        return;
    }

    const SkinnedMeshEntry& entry = it->second;
    const JointSlot& slot = entry.slots[frameSlot % static_cast<uint32_t>(entry.slots.size())];
    if (!slot.descriptorSet) {
        return;
    }

    emitPreSkinningBarrier(cmd);
    SkinningPushConstants pc{entry.vertexCount, slot.jointCount, 0u, 0u};
    cmd.bindPipeline(vk::PipelineBindPoint::eCompute, m_pipeline);
    cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, m_pipelineLayout, 0u, 1u, &slot.descriptorSet, 0u, nullptr);
    cmd.pushConstants(m_pipelineLayout, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(pc), &pc);
    cmd.dispatch((entry.vertexCount + 63u) / 64u, 1u, 1u);

    emitPostSkinningBarrier(cmd);
}

bool GpuSkinner::hasSkinnedMesh(uint32_t prototypeId) const {
    return m_meshes.contains(prototypeId);
}

std::vector<uint32_t> GpuSkinner::getRegisteredPrototypeIds() const {
    std::vector<uint32_t> ids;
    ids.reserve(m_meshes.size());
    for (const auto& [id, _] : m_meshes) {
        ids.push_back(id);
    }
    std::sort(ids.begin(), ids.end());
    return ids;
}

} // namespace usd_vk

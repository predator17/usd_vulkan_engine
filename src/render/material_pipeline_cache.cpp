#include "render/material_pipeline_cache.hpp"
#include "render/gi/gi_types.hpp"
#include "render/shader_compiler.hpp"
#include "render/vulkan_context.hpp"

#include <spdlog/spdlog.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <fstream>
#include <sstream>
#include <utility>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace usd_vk {

namespace {

constexpr uint32_t kSpirvMagic = 0x07230203u;
constexpr uint32_t kMetaFileMagic = 0x4D544C4Du; // "MTLM"
constexpr uint32_t kMetaFileVer = 1u;

struct ScopedShaderModule {
    vk::Device device;
    vk::ShaderModule module;

    ScopedShaderModule() = default;
    explicit ScopedShaderModule(vk::Device dev) : device(dev) {}
    ~ScopedShaderModule() { reset(); }

    ScopedShaderModule(const ScopedShaderModule&) = delete;
    ScopedShaderModule& operator=(const ScopedShaderModule&) = delete;

    void reset() {
        if (device && module) {
            device.destroyShaderModule(module);
        }
        module = vk::ShaderModule();
    }

    vk::ShaderModule release() { return std::exchange(module, vk::ShaderModule()); }
};

template <typename T> void writePod(std::ofstream& out, const T& v) {
    out.write(reinterpret_cast<const char*>(&v), sizeof(T));
}

template <typename T> bool readPod(std::ifstream& in, T& v) {
    in.read(reinterpret_cast<char*>(&v), sizeof(T));
    return static_cast<bool>(in);
}

void writeStr(std::ofstream& out, const std::string& s) {
    const uint32_t len = static_cast<uint32_t>(s.size());
    writePod(out, len);
    if (len > 0u) {
        out.write(s.data(), len);
    }
}

bool readStr(std::ifstream& in, std::string& s) {
    uint32_t len = 0u;
    if (!readPod(in, len) || len > 1024u * 1024u) {
        return false;
    }
    s.resize(len);
    if (len > 0u) {
        in.read(s.data(), len);
    }
    return static_cast<bool>(in);
}

std::filesystem::path makeUniqueTempPath(const std::filesystem::path& targetPath) {
    static std::atomic<uint64_t> s_tmpCounter{0u};
    const uint64_t seq = s_tmpCounter.fetch_add(1u, std::memory_order_relaxed);
#if defined(_WIN32)
    const uint64_t pid = static_cast<uint64_t>(_getpid());
#else
    const uint64_t pid = static_cast<uint64_t>(::getpid());
#endif
    std::filesystem::path tmp = targetPath;
    tmp += ".tmp." + std::to_string(pid) + "." + std::to_string(seq);
    return tmp;
}

bool writeMetadataAtomic(const std::filesystem::path& path, const CachedMaterialShaders& entry) {
    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
        if (ec) {
            return false;
        }
    }
    const std::filesystem::path tmpPath = makeUniqueTempPath(path);
    {
        std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            return false;
        }
        writePod(out, kMetaFileMagic);
        writePod(out, kMetaFileVer);
        const uint8_t trans = entry.isTransparent ? 1u : 0u;
        writePod(out, trans);
        writeStr(out, entry.materialName);

        const uint32_t viCount = static_cast<uint32_t>(entry.vertexInputs.size());
        writePod(out, viCount);
        for (const auto& vi : entry.vertexInputs) {
            writePod(out, vi.location);
            writeStr(out, vi.name);
            writeStr(out, vi.type);
        }

        const uint32_t ubCount = static_cast<uint32_t>(entry.uniformBlocks.size());
        writePod(out, ubCount);
        for (const auto& ub : entry.uniformBlocks) {
            writePod(out, ub.binding);
            writeStr(out, ub.name);
            writeStr(out, ub.stage);
            const uint32_t mCount = static_cast<uint32_t>(ub.members.size());
            writePod(out, mCount);
            for (const auto& m : ub.members) {
                writeStr(out, m.name);
                writeStr(out, m.type);
                writeStr(out, m.defaultValue);
                writeStr(out, m.path);
            }
        }

        const uint32_t sbCount = static_cast<uint32_t>(entry.samplerBindings.size());
        writePod(out, sbCount);
        for (const auto& sb : entry.samplerBindings) {
            writePod(out, sb.binding);
            writeStr(out, sb.name);
            writeStr(out, sb.stage);
            writeStr(out, sb.filePath);
            writeStr(out, sb.colorspace);
        }

        const uint32_t texCount = static_cast<uint32_t>(entry.referencedTextures.size());
        writePod(out, texCount);
        for (const auto& tex : entry.referencedTextures) {
            writeStr(out, tex);
        }

        if (!out) {
            std::filesystem::remove(tmpPath, ec);
            return false;
        }
    }
    std::filesystem::rename(tmpPath, path, ec);
    if (ec) {
        std::filesystem::remove(tmpPath, ec);
        return false;
    }
    return true;
}

bool readMetadataFile(const std::filesystem::path& path, CachedMaterialShaders& outEntry) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec) {
        return false;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        return false;
    }
    uint32_t magic = 0u, ver = 0u;
    uint8_t trans = 0u;
    if (!readPod(in, magic) || !readPod(in, ver) || magic != kMetaFileMagic || ver != kMetaFileVer) {
        return false;
    }
    if (!readPod(in, trans)) {
        return false;
    }
    std::string matName;
    if (!readStr(in, matName)) {
        return false;
    }

    uint32_t viCount = 0u;
    if (!readPod(in, viCount) || viCount > 4096u)
        return false;
    std::vector<ShaderVertexInputInfo> vis(viCount);
    for (uint32_t i = 0u; i < viCount; ++i) {
        if (!readPod(in, vis[i].location) || !readStr(in, vis[i].name) || !readStr(in, vis[i].type)) {
            return false;
        }
    }

    uint32_t ubCount = 0u;
    if (!readPod(in, ubCount) || ubCount > 4096u)
        return false;
    std::vector<ShaderUniformBlockInfo> ubs(ubCount);
    for (uint32_t i = 0u; i < ubCount; ++i) {
        if (!readPod(in, ubs[i].binding) || !readStr(in, ubs[i].name) || !readStr(in, ubs[i].stage)) {
            return false;
        }
        uint32_t mCount = 0u;
        if (!readPod(in, mCount) || mCount > 4096u)
            return false;
        ubs[i].members.resize(mCount);
        for (uint32_t m = 0u; m < mCount; ++m) {
            if (!readStr(in, ubs[i].members[m].name) || !readStr(in, ubs[i].members[m].type) ||
                !readStr(in, ubs[i].members[m].defaultValue) || !readStr(in, ubs[i].members[m].path)) {
                return false;
            }
        }
    }

    uint32_t sbCount = 0u;
    if (!readPod(in, sbCount) || sbCount > 4096u)
        return false;
    std::vector<ShaderSamplerBindingInfo> sbs(sbCount);
    for (uint32_t i = 0u; i < sbCount; ++i) {
        if (!readPod(in, sbs[i].binding) || !readStr(in, sbs[i].name) || !readStr(in, sbs[i].stage) ||
            !readStr(in, sbs[i].filePath) || !readStr(in, sbs[i].colorspace)) {
            return false;
        }
    }

    uint32_t texCount = 0u;
    if (!readPod(in, texCount) || texCount > 4096u)
        return false;
    std::vector<std::string> texs(texCount);
    for (uint32_t i = 0u; i < texCount; ++i) {
        if (!readStr(in, texs[i]))
            return false;
    }

    outEntry.isTransparent = (trans != 0u);
    if (!matName.empty()) {
        outEntry.materialName = std::move(matName);
    }
    outEntry.vertexInputs = std::move(vis);
    outEntry.uniformBlocks = std::move(ubs);
    outEntry.samplerBindings = std::move(sbs);
    outEntry.referencedTextures = std::move(texs);
    return true;
}

bool readSpirvBinaryFile(const std::filesystem::path& path, std::vector<uint32_t>& outSpirv) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec) {
        return false;
    }

    const uintmax_t fileSize = std::filesystem::file_size(path, ec);
    if (ec || fileSize == 0 || (fileSize % sizeof(uint32_t)) != 0) {
        return false;
    }

    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        return false;
    }

    std::vector<uint32_t> code(static_cast<size_t>(fileSize / sizeof(uint32_t)));
    in.read(reinterpret_cast<char*>(code.data()), static_cast<std::streamsize>(fileSize));
    if (!in || code.empty() || code[0] != kSpirvMagic) {
        return false;
    }

    outSpirv = std::move(code);
    return true;
}

bool writeSpirvBinaryFileAtomic(const std::filesystem::path& path, const std::vector<uint32_t>& spirv) {
    if (spirv.empty() || spirv[0] != kSpirvMagic) {
        return false;
    }

    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
        if (ec) {
            return false;
        }
    }

    const std::filesystem::path tmpPath = makeUniqueTempPath(path);

    {
        std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            return false;
        }
        out.write(reinterpret_cast<const char*>(spirv.data()),
                  static_cast<std::streamsize>(spirv.size() * sizeof(uint32_t)));
        if (!out) {
            std::filesystem::remove(tmpPath, ec);
            return false;
        }
    }

    std::filesystem::rename(tmpPath, path, ec);
    if (ec) {
        std::filesystem::remove(tmpPath, ec);
        return false;
    }
    return true;
}

uint64_t computeFileMaterialRequestHash(const std::filesystem::path& mtlxPath, const std::string& materialName,
                                        const MaterialXCompiler::CompileOptions& opts) {
    std::ifstream in(mtlxPath, std::ios::binary);
    if (!in.is_open()) {
        return 0;
    }
    std::ostringstream ss;
    ss << in.rdbuf();

    uint64_t h = MaterialXCompiler::hashString64(ss.str());
    h = MaterialXCompiler::hashString64("|mat=" + materialName, h);
    h = MaterialXCompiler::hashString64(opts.optimizeSpirv ? "|opt1" : "|opt0", h);
    h = MaterialXCompiler::hashString64(opts.bindDefaultLights ? "|lights1" : "|lights0", h);
    h = MaterialXCompiler::hashString64("|cs=" + opts.targetColorSpace, h);
    return h;
}

uint64_t computeOpenPBRRequestHash(const OpenPBRParams& params, const std::string& materialName,
                                   const MaterialXCompiler::CompileOptions& opts) {
    uint64_t h = params.computeContentHash();
    h = MaterialXCompiler::hashString64("|openpbr_mat=" + materialName, h);
    h = MaterialXCompiler::hashString64(opts.optimizeSpirv ? "|opt1" : "|opt0", h);
    h = MaterialXCompiler::hashString64(opts.bindDefaultLights ? "|lights1" : "|lights0", h);
    h = MaterialXCompiler::hashString64("|cs=" + opts.targetColorSpace, h);
    return h;
}

} // namespace

// ============================================================================
// MaterialPipelineCache Implementation
// ============================================================================

MaterialPipelineCache::~MaterialPipelineCache() {
    if (m_initialized) {
        destroyAllModules();
    }
}

MaterialPipelineCache::MaterialPipelineCache(MaterialPipelineCache&& other) noexcept
    : m_device(std::exchange(other.m_device, vk::Device())), m_initialized(std::exchange(other.m_initialized, false)),
      m_diskCacheDir(std::move(other.m_diskCacheDir)), m_entries(std::move(other.m_entries)),
      m_gbufferPipelines(std::move(other.m_gbufferPipelines)),
      m_stats(std::exchange(other.m_stats, MaterialCacheStats{})) {}

MaterialPipelineCache& MaterialPipelineCache::operator=(MaterialPipelineCache&& other) noexcept {
    if (this != &other) {
        destroyAllModules();
        m_device = std::exchange(other.m_device, vk::Device());
        m_initialized = std::exchange(other.m_initialized, false);
        m_diskCacheDir = std::move(other.m_diskCacheDir);
        m_entries = std::move(other.m_entries);
        m_gbufferPipelines = std::move(other.m_gbufferPipelines);
        m_stats = std::exchange(other.m_stats, MaterialCacheStats{});
    }
    return *this;
}

bool MaterialPipelineCache::initialize(VulkanContext& context, const std::filesystem::path& diskCacheDir) {
    if (m_initialized) {
        if (!diskCacheDir.empty()) {
            setDiskCacheDirectory(diskCacheDir);
        }
        return true;
    }

    if (!context.isInitialized() || !context.getDevice()) {
        SPDLOG_ERROR("MaterialPipelineCache::initialize: VulkanContext is not initialized");
        return false;
    }

    m_device = context.getDevice();
    m_initialized = true;
    if (!diskCacheDir.empty()) {
        setDiskCacheDirectory(diskCacheDir);
    }
    return true;
}

void MaterialPipelineCache::setDiskCacheDirectory(const std::filesystem::path& diskCacheDir) {
    m_diskCacheDir = diskCacheDir;
    if (!m_diskCacheDir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(m_diskCacheDir, ec);
        if (ec) {
            SPDLOG_WARN("MaterialPipelineCache: Could not create disk cache dir '{}': {}", m_diskCacheDir.string(),
                        ec.message());
        }
    }
}

void MaterialPipelineCache::destroyAllPipelines() {
    if (m_device) {
        for (auto& [key, pipe] : m_gbufferPipelines) {
            if (pipe) {
                m_device.destroyPipeline(pipe);
            }
        }
    }
    m_gbufferPipelines.clear();
    m_stats.cachedPipelines = 0;
}

void MaterialPipelineCache::destroyAllModules() {
    destroyAllPipelines();
    if (m_device) {
        for (auto& [key, entry] : m_entries) {
            if (!entry) {
                continue;
            }
            if (entry->vertexModule) {
                m_device.destroyShaderModule(entry->vertexModule);
                entry->vertexModule = vk::ShaderModule();
            }
            if (entry->fragmentModule) {
                m_device.destroyShaderModule(entry->fragmentModule);
                entry->fragmentModule = vk::ShaderModule();
            }
        }
    }
    m_entries.clear();
    m_stats.cachedEntries = 0;
}

void MaterialPipelineCache::clearPipelines(VulkanContext& context) {
    if (context.isInitialized() && context.getDevice()) {
        context.waitIdle();
    }
    destroyAllPipelines();
}

void MaterialPipelineCache::clearMemoryCache(VulkanContext& context) {
    if (context.isInitialized() && context.getDevice()) {
        context.waitIdle();
    }
    destroyAllModules();
}

void MaterialPipelineCache::cleanup(VulkanContext& context) {
    clearMemoryCache(context);
    m_device = vk::Device();
    m_initialized = false;
    m_stats = MaterialCacheStats{};
}

bool MaterialPipelineCache::createShaderModule(const std::vector<uint32_t>& spirv, vk::ShaderModule& outModule) const {
    if (!m_device || spirv.empty() || spirv[0] != kSpirvMagic) {
        return false;
    }

    vk::ShaderModuleCreateInfo createInfo{};
    createInfo.setCodeSize(spirv.size() * sizeof(uint32_t));
    createInfo.setPCode(spirv.data());

    vk::Result res = m_device.createShaderModule(&createInfo, nullptr, &outModule);
    if (res != vk::Result::eSuccess) {
        SPDLOG_ERROR("MaterialPipelineCache: vkCreateShaderModule failed: {}", vk::to_string(res));
        outModule = vk::ShaderModule();
        return false;
    }
    return true;
}

uint64_t MaterialPipelineCache::computeFileContentHash(const std::filesystem::path& mtlxPath,
                                                       const std::string& materialName,
                                                       const MaterialXCompiler::CompileOptions& opts) {
    return computeFileMaterialRequestHash(mtlxPath, materialName, opts);
}

bool MaterialPipelineCache::tryLoadFromDisk(uint64_t /*contentHash*/, const std::string& hashHex,
                                            CachedMaterialShaders& outEntry) const {
    if (m_diskCacheDir.empty() || hashHex.empty()) {
        return false;
    }

    const std::filesystem::path vertPath = m_diskCacheDir / (hashHex + ".vert.spv");
    const std::filesystem::path fragPath = m_diskCacheDir / (hashHex + ".frag.spv");
    const std::filesystem::path metaPath = m_diskCacheDir / (hashHex + ".meta");

    std::vector<uint32_t> vertSpv;
    std::vector<uint32_t> fragSpv;
    if (!readSpirvBinaryFile(vertPath, vertSpv) || !readSpirvBinaryFile(fragPath, fragSpv)) {
        return false;
    }

    outEntry.vertexSpirv = std::move(vertSpv);
    outEntry.fragmentSpirv = std::move(fragSpv);
    (void)readMetadataFile(metaPath, outEntry);
    return true;
}

void MaterialPipelineCache::saveToDisk(const CachedMaterialShaders& entry) const {
    if (m_diskCacheDir.empty() || entry.contentHashHex.empty()) {
        return;
    }

    const std::filesystem::path vertPath = m_diskCacheDir / (entry.contentHashHex + ".vert.spv");
    const std::filesystem::path fragPath = m_diskCacheDir / (entry.contentHashHex + ".frag.spv");
    const std::filesystem::path metaPath = m_diskCacheDir / (entry.contentHashHex + ".meta");

    if (!writeSpirvBinaryFileAtomic(vertPath, entry.vertexSpirv) ||
        !writeSpirvBinaryFileAtomic(fragPath, entry.fragmentSpirv)) {
        SPDLOG_WARN("MaterialPipelineCache: Failed to persist SPIR-V cache for hash {}", entry.contentHashHex);
        return;
    }
    (void)writeMetadataAtomic(metaPath, entry);
}

const CachedMaterialShaders* MaterialPipelineCache::find(uint64_t contentHash) const {
    auto it = m_entries.find(contentHash);
    return (it != m_entries.end()) ? it->second.get() : nullptr;
}

MaterialCacheStats MaterialPipelineCache::getStats() const {
    MaterialCacheStats stats = m_stats;
    stats.cachedEntries = m_entries.size();
    stats.cachedPipelines = m_gbufferPipelines.size();
    return stats;
}

vk::Pipeline MaterialPipelineCache::getOrCreateGBufferPipeline(VulkanContext& context, vk::RenderPass renderPass,
                                                               vk::PipelineLayout pipelineLayout, uint64_t keyHash,
                                                               const std::vector<uint32_t>& vertSpirv,
                                                               const std::vector<uint32_t>& fragSpirv) {
    if (!m_initialized && !initialize(context)) {
        return vk::Pipeline();
    }
    if (!renderPass || !pipelineLayout || vertSpirv.empty() || fragSpirv.empty()) {
        SPDLOG_ERROR(
            "MaterialPipelineCache::getOrCreateGBufferPipeline: Invalid renderPass, pipelineLayout, or SPIR-V");
        return vk::Pipeline();
    }

    if (keyHash == 0) {
        constexpr uint64_t kFnvPrime = 1099511628211ull;
        uint64_t h = 14695981039346656037ull;
        for (uint32_t w : vertSpirv) {
            h ^= static_cast<uint64_t>(w);
            h *= kFnvPrime;
        }
        h ^= 0xA5A5A5A55A5A5A5Aull;
        for (uint32_t w : fragSpirv) {
            h ^= static_cast<uint64_t>(w);
            h *= kFnvPrime;
        }
        keyHash = h;
    }

    const GBufferPipelineKey key{keyHash, static_cast<VkRenderPass>(renderPass),
                                 static_cast<VkPipelineLayout>(pipelineLayout)};

    if (auto it = m_gbufferPipelines.find(key); it != m_gbufferPipelines.end()) {
        ++m_stats.pipelineHits;
        return it->second;
    }

    ++m_stats.pipelineMisses;

    ScopedShaderModule vertMod(m_device);
    ScopedShaderModule fragMod(m_device);
    if (!createShaderModule(vertSpirv, vertMod.module) || !createShaderModule(fragSpirv, fragMod.module)) {
        return vk::Pipeline();
    }

    // Exact vertex input layout matching GpuVertex & src/shaders/gbuffer.vert
    vk::VertexInputBindingDescription binding{0, sizeof(GpuVertex), vk::VertexInputRate::eVertex};
    std::array<vk::VertexInputAttributeDescription, 4> attribs = {
        vk::VertexInputAttributeDescription{0, 0, vk::Format::eR32G32B32A32Sfloat, offsetof(GpuVertex, posU)},
        vk::VertexInputAttributeDescription{1, 0, vk::Format::eR32G32B32A32Sfloat, offsetof(GpuVertex, normalV)},
        vk::VertexInputAttributeDescription{2, 0, vk::Format::eR32G32B32A32Sfloat, offsetof(GpuVertex, tangent)},
        vk::VertexInputAttributeDescription{3, 0, vk::Format::eR32G32B32A32Sfloat, offsetof(GpuVertex, colorPad)},
    };

    std::array<vk::PipelineShaderStageCreateInfo, 2> stages = {
        vk::PipelineShaderStageCreateInfo{{}, vk::ShaderStageFlagBits::eVertex, vertMod.module, "main"},
        vk::PipelineShaderStageCreateInfo{{}, vk::ShaderStageFlagBits::eFragment, fragMod.module, "main"},
    };

    vk::PipelineVertexInputStateCreateInfo vi{{}, 1, &binding, static_cast<uint32_t>(attribs.size()), attribs.data()};
    vk::PipelineInputAssemblyStateCreateInfo ia{{}, vk::PrimitiveTopology::eTriangleList, VK_FALSE};
    vk::PipelineViewportStateCreateInfo vp{{}, 1, nullptr, 1, nullptr};
    std::array<vk::DynamicState, 2> dynStates = {vk::DynamicState::eViewport, vk::DynamicState::eScissor};
    vk::PipelineDynamicStateCreateInfo dyn{{}, static_cast<uint32_t>(dynStates.size()), dynStates.data()};

    vk::PipelineRasterizationStateCreateInfo rast{};
    rast.setPolygonMode(vk::PolygonMode::eFill);
    rast.setCullMode(vk::CullModeFlagBits::eNone);
    rast.setFrontFace(vk::FrontFace::eCounterClockwise);
    rast.setLineWidth(1.0f);

    vk::PipelineMultisampleStateCreateInfo ms{{}, vk::SampleCountFlagBits::e1};

    vk::PipelineDepthStencilStateCreateInfo ds{};
    ds.setDepthTestEnable(VK_TRUE);
    ds.setDepthWriteEnable(VK_TRUE);
    ds.setDepthCompareOp(vk::CompareOp::eLessOrEqual);

    // 6 MRT color attachments matching LumenGIPipeline's G-Buffer render pass (incl. R32G32_UINT Object/Prim ID)
    std::array<vk::PipelineColorBlendAttachmentState, 6> cbAtts{};
    for (auto& a : cbAtts) {
        a.setBlendEnable(VK_FALSE);
        a.setColorWriteMask(vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                            vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA);
    }
    vk::PipelineColorBlendStateCreateInfo cb{
        {}, VK_FALSE, vk::LogicOp::eCopy, static_cast<uint32_t>(cbAtts.size()), cbAtts.data()};

    vk::GraphicsPipelineCreateInfo pci{};
    pci.setStageCount(static_cast<uint32_t>(stages.size()));
    pci.setPStages(stages.data());
    pci.setPVertexInputState(&vi);
    pci.setPInputAssemblyState(&ia);
    pci.setPViewportState(&vp);
    pci.setPRasterizationState(&rast);
    pci.setPMultisampleState(&ms);
    pci.setPDepthStencilState(&ds);
    pci.setPColorBlendState(&cb);
    pci.setPDynamicState(&dyn);
    pci.setLayout(pipelineLayout);
    pci.setRenderPass(renderPass);
    pci.setSubpass(0);

    vk::Result res = vk::Result::eErrorUnknown;
    vk::Pipeline pipe;
    try {
        auto created = m_device.createGraphicsPipeline(nullptr, pci);
        res = created.result;
        pipe = created.value;
    } catch (const vk::SystemError& e) {
        SPDLOG_ERROR("MaterialPipelineCache::getOrCreateGBufferPipeline: createGraphicsPipeline threw: {}", e.what());
        return vk::Pipeline();
    }

    if (res != vk::Result::eSuccess || !pipe) {
        SPDLOG_ERROR("MaterialPipelineCache::getOrCreateGBufferPipeline: createGraphicsPipeline failed: {}",
                     vk::to_string(res));
        return vk::Pipeline();
    }

    m_gbufferPipelines[key] = pipe;
    m_stats.cachedPipelines = m_gbufferPipelines.size();
    return pipe;
}

const CachedMaterialShaders* MaterialPipelineCache::getOrCreateFromArtifact(VulkanContext& context,
                                                                            const MaterialCompiledArtifact& artifact) {
    if (!m_initialized && !initialize(context)) {
        return nullptr;
    }
    if (!artifact.hasValidSpirv() || artifact.contentHash == 0) {
        SPDLOG_ERROR("MaterialPipelineCache::getOrCreateFromArtifact: Invalid SPIR-V artifact '{}'",
                     artifact.materialName);
        return nullptr;
    }

    if (auto it = m_entries.find(artifact.contentHash); it != m_entries.end()) {
        ++m_stats.memoryHits;
        return it->second.get();
    }

    ++m_stats.misses;

    auto entry = std::make_unique<CachedMaterialShaders>();
    entry->contentHash = artifact.contentHash;
    entry->contentHashHex = artifact.contentHashHex.empty() ? MaterialXCompiler::formatHashHex(artifact.contentHash)
                                                            : artifact.contentHashHex;
    entry->materialName = artifact.materialName;
    entry->vertexSpirv = artifact.vertexSpirv;
    entry->fragmentSpirv = artifact.fragmentSpirv;
    entry->vertexInputs = artifact.vertexInputs;
    entry->uniformBlocks = artifact.uniformBlocks;
    entry->samplerBindings = artifact.samplerBindings;
    entry->referencedTextures = artifact.referencedTextures;
    entry->isTransparent = artifact.isTransparent;

    if (!createShaderModule(entry->vertexSpirv, entry->vertexModule) ||
        !createShaderModule(entry->fragmentSpirv, entry->fragmentModule)) {
        if (entry->vertexModule) {
            m_device.destroyShaderModule(entry->vertexModule);
        }
        if (entry->fragmentModule) {
            m_device.destroyShaderModule(entry->fragmentModule);
        }
        return nullptr;
    }

    saveToDisk(*entry);

    const CachedMaterialShaders* ptr = entry.get();
    m_entries[entry->contentHash] = std::move(entry);
    m_stats.cachedEntries = m_entries.size();
    return ptr;
}

const CachedMaterialShaders*
MaterialPipelineCache::getOrCompileFromFile(VulkanContext& context, const MaterialXCompiler& compiler,
                                            const std::filesystem::path& mtlxPath, const std::string& materialName,
                                            const MaterialXCompiler::CompileOptions& opts) {
    if (!m_initialized && !initialize(context)) {
        return nullptr;
    }

    const uint64_t requestHash = computeFileMaterialRequestHash(mtlxPath, materialName, opts);
    if (requestHash == 0) {
        SPDLOG_ERROR("MaterialPipelineCache: Could not read MaterialX file '{}'", mtlxPath.string());
        return nullptr;
    }

    // 1. In-memory cache lookup
    if (auto it = m_entries.find(requestHash); it != m_entries.end()) {
        ++m_stats.memoryHits;
        return it->second.get();
    }

    const std::string hashHex = MaterialXCompiler::formatHashHex(requestHash);

    // 2. On-disk SPIR-V + reflection metadata cache lookup
    {
        auto entry = std::make_unique<CachedMaterialShaders>();
        entry->contentHash = requestHash;
        entry->contentHashHex = hashHex;
        entry->materialName = materialName.empty() ? mtlxPath.stem().string() : materialName;
        if (tryLoadFromDisk(requestHash, hashHex, *entry)) {
            if (createShaderModule(entry->vertexSpirv, entry->vertexModule) &&
                createShaderModule(entry->fragmentSpirv, entry->fragmentModule)) {
                ++m_stats.diskHits;
                const CachedMaterialShaders* ptr = entry.get();
                m_entries[requestHash] = std::move(entry);
                m_stats.cachedEntries = m_entries.size();
                return ptr;
            }
            if (entry->vertexModule) {
                m_device.destroyShaderModule(entry->vertexModule);
            }
            if (entry->fragmentModule) {
                m_device.destroyShaderModule(entry->fragmentModule);
            }
        }
    }

    // 3. Cache miss -> compile via MaterialX VkShaderGenerator + shaderc
    ++m_stats.misses;
    ++m_stats.compilations;

    MaterialCompiledArtifact artifact = compiler.compileFromFile(mtlxPath, materialName, opts);
    if (!artifact.hasValidSpirv()) {
        return nullptr;
    }

    auto entry = std::make_unique<CachedMaterialShaders>();
    entry->contentHash = requestHash;
    entry->contentHashHex = hashHex;
    entry->materialName = artifact.materialName;
    entry->vertexSpirv = std::move(artifact.vertexSpirv);
    entry->fragmentSpirv = std::move(artifact.fragmentSpirv);
    entry->vertexInputs = std::move(artifact.vertexInputs);
    entry->uniformBlocks = std::move(artifact.uniformBlocks);
    entry->samplerBindings = std::move(artifact.samplerBindings);
    entry->referencedTextures = std::move(artifact.referencedTextures);
    entry->isTransparent = artifact.isTransparent;

    if (!createShaderModule(entry->vertexSpirv, entry->vertexModule) ||
        !createShaderModule(entry->fragmentSpirv, entry->fragmentModule)) {
        if (entry->vertexModule) {
            m_device.destroyShaderModule(entry->vertexModule);
        }
        if (entry->fragmentModule) {
            m_device.destroyShaderModule(entry->fragmentModule);
        }
        return nullptr;
    }

    saveToDisk(*entry);

    const CachedMaterialShaders* ptr = entry.get();
    m_entries[requestHash] = std::move(entry);
    m_stats.cachedEntries = m_entries.size();
    return ptr;
}

const CachedMaterialShaders*
MaterialPipelineCache::getOrCompileFromOpenPBR(VulkanContext& context, const MaterialXCompiler& compiler,
                                               const OpenPBRParams& params, const std::string& materialName,
                                               const MaterialXCompiler::CompileOptions& opts) {
    if (!m_initialized && !initialize(context)) {
        return nullptr;
    }

    const uint64_t requestHash = computeOpenPBRRequestHash(params, materialName, opts);

    if (auto it = m_entries.find(requestHash); it != m_entries.end()) {
        ++m_stats.memoryHits;
        return it->second.get();
    }

    const std::string hashHex = MaterialXCompiler::formatHashHex(requestHash);

    {
        auto entry = std::make_unique<CachedMaterialShaders>();
        entry->contentHash = requestHash;
        entry->contentHashHex = hashHex;
        entry->materialName = materialName;
        if (tryLoadFromDisk(requestHash, hashHex, *entry)) {
            if (createShaderModule(entry->vertexSpirv, entry->vertexModule) &&
                createShaderModule(entry->fragmentSpirv, entry->fragmentModule)) {
                ++m_stats.diskHits;
                const CachedMaterialShaders* ptr = entry.get();
                m_entries[requestHash] = std::move(entry);
                m_stats.cachedEntries = m_entries.size();
                return ptr;
            }
            if (entry->vertexModule) {
                m_device.destroyShaderModule(entry->vertexModule);
            }
            if (entry->fragmentModule) {
                m_device.destroyShaderModule(entry->fragmentModule);
            }
        }
    }

    ++m_stats.misses;
    ++m_stats.compilations;

    MaterialCompiledArtifact artifact = compiler.compileFromOpenPBR(params, materialName, opts);
    if (!artifact.hasValidSpirv()) {
        return nullptr;
    }

    auto entry = std::make_unique<CachedMaterialShaders>();
    entry->contentHash = requestHash;
    entry->contentHashHex = hashHex;
    entry->materialName = artifact.materialName;
    entry->vertexSpirv = std::move(artifact.vertexSpirv);
    entry->fragmentSpirv = std::move(artifact.fragmentSpirv);
    entry->vertexInputs = std::move(artifact.vertexInputs);
    entry->uniformBlocks = std::move(artifact.uniformBlocks);
    entry->samplerBindings = std::move(artifact.samplerBindings);
    entry->referencedTextures = std::move(artifact.referencedTextures);
    entry->isTransparent = artifact.isTransparent;

    if (!createShaderModule(entry->vertexSpirv, entry->vertexModule) ||
        !createShaderModule(entry->fragmentSpirv, entry->fragmentModule)) {
        if (entry->vertexModule) {
            m_device.destroyShaderModule(entry->vertexModule);
        }
        if (entry->fragmentModule) {
            m_device.destroyShaderModule(entry->fragmentModule);
        }
        return nullptr;
    }

    saveToDisk(*entry);

    const CachedMaterialShaders* ptr = entry.get();
    m_entries[requestHash] = std::move(entry);
    m_stats.cachedEntries = m_entries.size();
    return ptr;
}

const CachedMaterialShaders* MaterialPipelineCache::getOrCompileFromGLSL(
    VulkanContext& context, uint64_t contentHash, const std::string& materialName, const std::string& vertexGlsl,
    const std::string& fragmentGlsl, const std::vector<std::string>& includeDirs, bool optimize) {
    if (!m_initialized && !initialize(context)) {
        return nullptr;
    }

    if (contentHash == 0) {
        contentHash = MaterialXCompiler::hashString64(vertexGlsl);
        contentHash = MaterialXCompiler::hashString64(fragmentGlsl, contentHash);
    }

    if (auto it = m_entries.find(contentHash); it != m_entries.end()) {
        ++m_stats.memoryHits;
        return it->second.get();
    }

    const std::string hashHex = MaterialXCompiler::formatHashHex(contentHash);

    {
        auto entry = std::make_unique<CachedMaterialShaders>();
        entry->contentHash = contentHash;
        entry->contentHashHex = hashHex;
        entry->materialName = materialName;
        if (tryLoadFromDisk(contentHash, hashHex, *entry)) {
            if (createShaderModule(entry->vertexSpirv, entry->vertexModule) &&
                createShaderModule(entry->fragmentSpirv, entry->fragmentModule)) {
                ++m_stats.diskHits;
                const CachedMaterialShaders* ptr = entry.get();
                m_entries[contentHash] = std::move(entry);
                m_stats.cachedEntries = m_entries.size();
                return ptr;
            }
            if (entry->vertexModule) {
                m_device.destroyShaderModule(entry->vertexModule);
            }
            if (entry->fragmentModule) {
                m_device.destroyShaderModule(entry->fragmentModule);
            }
        }
    }

    ++m_stats.misses;
    ++m_stats.compilations;

    ShaderCompiler::CompileResult vertRes =
        ShaderCompiler::compileGLSL(vertexGlsl, Shader::Stage::Vertex, materialName + ".vert", includeDirs, optimize);
    if (!vertRes.success) {
        SPDLOG_ERROR("MaterialPipelineCache: Vertex compile failed for '{}': {}", materialName, vertRes.errorMessage);
        return nullptr;
    }

    ShaderCompiler::CompileResult fragRes = ShaderCompiler::compileGLSL(fragmentGlsl, Shader::Stage::Fragment,
                                                                        materialName + ".frag", includeDirs, optimize);
    if (!fragRes.success) {
        SPDLOG_ERROR("MaterialPipelineCache: Fragment compile failed for '{}': {}", materialName, fragRes.errorMessage);
        return nullptr;
    }

    auto entry = std::make_unique<CachedMaterialShaders>();
    entry->contentHash = contentHash;
    entry->contentHashHex = hashHex;
    entry->materialName = materialName;
    entry->vertexSpirv = std::move(vertRes.spirvCode);
    entry->fragmentSpirv = std::move(fragRes.spirvCode);

    if (!createShaderModule(entry->vertexSpirv, entry->vertexModule) ||
        !createShaderModule(entry->fragmentSpirv, entry->fragmentModule)) {
        if (entry->vertexModule) {
            m_device.destroyShaderModule(entry->vertexModule);
        }
        if (entry->fragmentModule) {
            m_device.destroyShaderModule(entry->fragmentModule);
        }
        return nullptr;
    }

    saveToDisk(*entry);

    const CachedMaterialShaders* ptr = entry.get();
    m_entries[contentHash] = std::move(entry);
    m_stats.cachedEntries = m_entries.size();
    return ptr;
}

} // namespace usd_vk

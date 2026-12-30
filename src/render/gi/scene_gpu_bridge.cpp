#include "render/gi/scene_gpu_bridge.hpp"
#include "material/material.hpp"
#include "render/vulkan_context.hpp"
#include "scene/selection.hpp"

#include <glm/gtc/constants.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <unordered_map>

namespace usd_vk {

namespace {

OpenPBRParams convertUsdMaterialToOpenPBR(const UsdMaterialData& src) {
    OpenPBRParams p{};
    p.baseWeight = src.baseWeight;
    p.baseColor = src.baseColor;
    p.baseDiffuseRoughness = src.baseDiffuseRoughness;
    p.baseMetalness = src.baseMetalness;

    p.specularWeight = src.specularWeight;
    p.specularColor = src.specularColor;
    p.specularRoughness = src.specularRoughness;
    p.specularIOR = src.specularIOR;
    p.specularAnisotropy = src.specularAnisotropy;

    p.transmissionWeight = src.transmissionWeight;
    p.transmissionColor = src.transmissionColor;
    p.transmissionDepth = src.transmissionDepth;
    p.transmissionScatter = src.transmissionScatter;
    p.transmissionScatterAnisotropy = src.transmissionScatterAnisotropy;
    p.transmissionDispersionScale = src.transmissionDispersionScale;
    p.transmissionDispersionAbbe = src.transmissionDispersionAbbeNumber;

    p.subsurfaceWeight = src.subsurfaceWeight;
    p.subsurfaceColor = src.subsurfaceColor;
    p.subsurfaceRadius = src.subsurfaceRadius;
    p.subsurfaceRadiusScale = src.subsurfaceRadiusScale;
    p.subsurfaceScatterAnisotropy = src.subsurfaceScatterAnisotropy;

    p.coatWeight = src.coatWeight;
    p.coatColor = src.coatColor;
    p.coatRoughness = src.coatRoughness;
    p.coatAnisotropy = src.coatRoughnessAnisotropy;
    p.coatIOR = src.coatIOR;
    p.coatDarkening = src.coatDarkening;

    p.fuzzWeight = src.fuzzWeight;
    p.fuzzColor = src.fuzzColor;
    p.fuzzRoughness = src.fuzzRoughness;

    p.thinFilmWeight = src.thinFilmWeight;
    p.thinFilmThickness = src.thinFilmThickness;
    p.thinFilmIOR = src.thinFilmIOR;

    // OpenUSD UsdMaterialData::emissionLuminance is unified in physical OpenPBR nits (100 nits = 1.0 scene radiance)
    p.emissionColor = src.emissionColor;
    p.emissionLuminance = src.emissionLuminance;

    p.opacity = src.geometryOpacity;
    p.opacityThreshold = src.opacityThreshold;
    p.thinWalled = src.geometryThinWalled;
    p.isAlphaCutout = src.isAlphaCutout;
    p.isBacklitTranslucent = src.isBacklitTranslucent;

    p.baseColorTex = src.baseColorTexture;
    p.metallicTex = src.metallicTexture;
    p.roughnessTex = src.roughnessTexture;
    p.normalTex = src.normalTexture;
    p.emissionTex = src.emissionTexture;
    p.coatRoughnessTex = src.coatRoughnessTexture;
    p.transmissionTex = src.transmissionTexture;
    p.transmissionColorTex = src.transmissionColorTexture;
    p.specularColorTex = src.specularColorTexture;
    p.iorTex = src.iorTexture;
    p.opacityTex = src.opacityTexture;

    p.mtlxFilePath = src.mtlxFilePath;
    p.mtlxMaterialName = src.mtlxMaterialName;
    p.hasProceduralGraph = src.hasProceduralGraph;

    switch (src.sourceType) {
    case UsdMaterialSourceType::MaterialXFile: p.sourceKind = MaterialSourceKind::MaterialXGraph; break;
    case UsdMaterialSourceType::UsdPreviewSurface: p.sourceKind = MaterialSourceKind::UsdPreviewSurface; break;
    default:
        p.sourceKind = src.hasProceduralGraph ? MaterialSourceKind::MaterialXGraph : MaterialSourceKind::OpenPBR;
        break;
    }

    return p;
}

template <typename T> bool uploadStorageBuffer(VulkanContext& context, VulkanBuffer& buf, const std::vector<T>& items) {
    const vk::DeviceSize bytes = std::max<vk::DeviceSize>(sizeof(T) * std::max<size_t>(items.size(), 1u), 64u);

    if (!buf.isInitialized() || buf.getSize() < bytes) {
        buf.cleanup(context);
        if (!buf.createVma(context, bytes,
                           vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst,
                           VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE)) {
            return false;
        }
    }

    if (items.empty()) {
        T zero{};
        return buf.uploadViaStaging(context, &zero, sizeof(T), 0);
    }
    return buf.uploadViaStaging(context, items.data(), sizeof(T) * items.size(), 0);
}

VolumetricSettings makeVolumetricSettings(const SceneVolume& vol) {
    VolumetricSettings vs{};
    vs.scatteringAlbedo = glm::max(vol.scatteringAlbedo, glm::vec3(0.0f));
    vs.emissionTint = glm::max(vol.emissionColor, glm::vec3(0.0f));
    vs.densityScale = std::max(vol.densityScale, 0.0f);
    vs.emissionScale = std::max(vol.emissionIntensity, 0.0f);
    vs.absorptionScale = std::max(vol.absorptionScale, 0.0f);
    vs.extinctionScale = 1.0f;
    vs.anisotropyG = std::clamp(vol.anisotropy, -0.95f, 0.95f);
    vs.jitterStrength = 1.0f;
    vs.stepCount = 48u;
    return vs;
}

void recordActiveTexSlot(int32_t slotOrUdim, const std::vector<GpuUdimTableEntry>& udimEntries,
                         std::unordered_set<uint32_t>& outSlots) {
    if (slotOrUdim < 0) {
        return;
    }
    if (isUdimSlot(slotOrUdim)) {
        const uint32_t idx = decodeUdimSetIndex(slotOrUdim);
        if (idx < udimEntries.size()) {
            const auto& entry = udimEntries[idx];
            if (entry.fallbackSlot >= 0) {
                outSlots.insert(static_cast<uint32_t>(entry.fallbackSlot));
            }
            for (uint32_t t = 0u; t < kUdimMaxTilesPerSet; ++t) {
                if (entry.tileSlots[t] >= 0) {
                    outSlots.insert(static_cast<uint32_t>(entry.tileSlots[t]));
                }
            }
        }
    } else {
        outSlots.insert(static_cast<uint32_t>(slotOrUdim));
    }
}

uint32_t encodeUsdTexChannel(UsdTextureChannel ch) {
    switch (ch) {
    case UsdTextureChannel::G: return 1u;
    case UsdTextureChannel::B: return 2u;
    case UsdTextureChannel::A: return 3u;
    case UsdTextureChannel::R:
    case UsdTextureChannel::RGB:
    case UsdTextureChannel::RGBA:
    default: return 0u;
    }
}

float extractUsdScalarChannel(const glm::vec4& v, UsdTextureChannel ch) {
    switch (ch) {
    case UsdTextureChannel::G: return v.g;
    case UsdTextureChannel::B: return v.b;
    case UsdTextureChannel::A: return v.a;
    case UsdTextureChannel::R:
    case UsdTextureChannel::RGB:
    case UsdTextureChannel::RGBA:
    default: return v.r;
    }
}

bool hasNonZeroTexBias(const UsdTextureInfo& info) {
    return std::abs(info.bias.x) > 1e-5f || std::abs(info.bias.y) > 1e-5f || std::abs(info.bias.z) > 1e-5f ||
           std::abs(info.bias.w) > 1e-5f;
}

bool gpuMatricesDiffer(const glm::mat4& a, const glm::mat4& b, float eps = 1e-6f) {
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            if (std::abs(a[col][row] - b[col][row]) > eps) {
                return true;
            }
        }
    }
    return false;
}

bool matchesFurOrKnitHint(const std::string& str) {
    if (str.empty())
        return false;
    std::string lower = str;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return lower.find("fur") != std::string::npos || lower.find("hair") != std::string::npos ||
           lower.find("fuzz") != std::string::npos || lower.find("sweater") != std::string::npos ||
           lower.find("weave") != std::string::npos || lower.find("knit") != std::string::npos;
}

uint32_t evaluateInstanceSelectionState(const SceneInstance& inst, const SelectionSet& selection) {
    if (selection.empty()) {
        return 0u;
    }

    const std::string canonPath = Scene::canonicalPrimPath(inst);
    if (canonPath.empty()) {
        return 0u;
    }

    uint32_t state = 0u;

    // Exact prim / PointInstancer element match
    const PrimSelectionSummary exactSummary = selection.getPrimSummary(canonPath);
    if (exactSummary.isAnySelected()) {
        if (inst.isPointInstance) {
            if (exactSummary.pointInstanceCount > 0u && selection.contains(canonPath, inst.instanceIndex)) {
                const bool isPrimaryPoint =
                    exactSummary.containsPrimary && exactSummary.primaryPointInstanceIndex == inst.instanceIndex;
                state = std::max(state, isPrimaryPoint ? 2u : 1u);
            }
            if (exactSummary.wholePrimSelected) {
                const bool isPrimaryWhole = exactSummary.containsPrimary && exactSummary.primaryPointInstanceIndex < 0;
                state = std::max(state, isPrimaryWhole ? 2u : 1u);
            }
        } else if (exactSummary.wholePrimSelected) {
            const bool isPrimaryWhole = exactSummary.containsPrimary && exactSummary.primaryPointInstanceIndex < 0;
            state = std::max(state, isPrimaryWhole ? 2u : 1u);
        }
    }

    if (state == 2u) {
        return 2u;
    }

    // Ancestor prim selection (selecting a parent Xform highlights all descendant meshes & instancers)
    std::string_view prefix(canonPath);
    while (true) {
        const size_t slash = prefix.find_last_of('/');
        if (slash == std::string_view::npos) {
            break;
        }
        if (slash == 0u) {
            if (prefix.size() > 1u) {
                const PrimSelectionSummary rootSummary = selection.getPrimSummary("/");
                if (rootSummary.wholePrimSelected) {
                    const bool isPrimaryRoot = rootSummary.containsPrimary && rootSummary.primaryPointInstanceIndex < 0;
                    state = std::max(state, isPrimaryRoot ? 2u : 1u);
                }
            }
            break;
        }
        prefix = prefix.substr(0u, slash);
        const PrimSelectionSummary ancSummary = selection.getPrimSummary(prefix);
        if (ancSummary.wholePrimSelected) {
            const bool isPrimaryAnc = ancSummary.containsPrimary && ancSummary.primaryPointInstanceIndex < 0;
            state = std::max(state, isPrimaryAnc ? 2u : 1u);
            if (state == 2u) {
                return 2u;
            }
        }
    }

    return state;
}

} // namespace

SceneGpuBridge::~SceneGpuBridge() = default;

bool SceneGpuBridge::initialize(VulkanContext& context, bool enableRT) {
    if (m_initialized) {
        return true;
    }

    m_maxBindlessTextures = std::min(context.getMaxBindlessTextures(), kMaxBindlessTextures);
    m_textureManager.setMaxBindlessSlots(m_maxBindlessTextures);

    if (!m_textureManager.initialize(context)) {
        SPDLOG_ERROR("SceneGpuBridge: Failed to initialize TextureManager");
        return false;
    }

    if (!m_mtlxCompiler.initialize()) {
        SPDLOG_WARN("SceneGpuBridge: MaterialXCompiler stdlib not found; procedural .mtlx compilation disabled");
    }

    if (!m_materialCache.initialize(context)) {
        SPDLOG_ERROR("SceneGpuBridge: Failed to initialize MaterialPipelineCache");
        cleanup(context);
        return false;
    }

    if (!m_accelStructures.initialize(context, enableRT)) {
        SPDLOG_ERROR("SceneGpuBridge: Failed to initialize AccelStructureManager");
        cleanup(context);
        return false;
    }

    if (!m_gpuSkinner.initialize(context, 128u, 2u)) {
        SPDLOG_WARN("SceneGpuBridge: Failed to initialize GpuSkinner; GPU skinning unavailable");
    }

    if (!uploadDummyBuffers(context)) {
        SPDLOG_ERROR("SceneGpuBridge: Failed to create initial GPU scene buffers");
        cleanup(context);
        return false;
    }

    m_forceFullRebuild = true;
    m_initialized = true;
    return true;
}

void SceneGpuBridge::cleanup(VulkanContext& context) {
    if (!m_initialized) {
        return;
    }
    if (context.isInitialized() && context.getDevice()) {
        context.waitIdle();
    }

    destroyVolumes(context);
    m_gpuSkinner.cleanup(context);
    m_accelStructures.cleanup(context);
    destroyPrototypes(context);

    m_materialBuffer.cleanup(context);
    m_lightBuffer.cleanup(context);
    m_instanceBuffer.cleanup(context);
    m_subMeshRefBuffer.cleanup(context);
    m_udimTableBuffer.cleanup(context);

    m_materialCache.cleanup(context);
    m_textureManager.cleanup(context);

    m_drawCommands.clear();
    m_gpuToSceneInstanceIdx.clear();
    m_sceneToGpuInstanceIdx.clear();
    m_gpuInstancesCpu.clear();
    m_lastUploadedLights.clear();
    m_lightsChangedThisSync = false;
    m_hasDynamicMotion = false;
    m_hasTransformMotion = false;
    m_tlasBuildCount = 0;
    m_motionFlushCount = 0;
    ++m_instanceMappingRevision;
    m_materialGBufferShaders.clear();
    m_materialNonOpaque.clear();
    m_activeMaterialTexSlots.clear();
    m_activeLightTexSlots.clear();
    m_lastScenePtr = nullptr;
    m_lastGeometryRevision = UINT64_MAX;
    m_lastDynamicVertexRevision = UINT64_MAX;
    m_lastTransformRevision = UINT64_MAX;
    m_materialCount = 0;
    m_lightCount = 0;
    m_instanceCount = 0;
    m_udimSetCount = 0;
    m_udimTileCount = 0;
    m_totalTriangleCount = 0;
    m_prototypeTriangleCount = 0;
    m_pendingGpuSkinning = false;
    m_lastEffectiveGpuSkinning = false;
    m_initialized = false;
}

bool SceneGpuBridge::setRayTracingEnabled(VulkanContext& context, bool enableRT) {
    if (!m_initialized) {
        return false;
    }
    const bool wantRT = enableRT && context.supportsRayTracing() && context.supportsBufferDeviceAddress();
    if (wantRT == m_accelStructures.isRayTracingActive()) {
        return true;
    }

    context.waitIdle();
    if (!m_accelStructures.initialize(context, wantRT)) {
        return false;
    }
    m_forceFullRebuild = true;
    return true;
}

void SceneGpuBridge::setGpuSkinningEnabled(bool enabled) {
    if (m_gpuSkinningEnabled != enabled) {
        m_gpuSkinningEnabled = enabled;
        m_forceFullRebuild = true;
    }
}

void SceneGpuBridge::setMaterialXLiveShadersEnabled(bool enabled) {
    if (m_materialXLiveShadersEnabled != enabled) {
        m_materialXLiveShadersEnabled = enabled;
        m_materialXLiveShadersDirty = true;
    }
}

bool SceneGpuBridge::hasLiveMaterialXShader(uint32_t materialIndex) const {
    if (!m_materialXLiveShadersEnabled || materialIndex >= m_materialGBufferShaders.size()) {
        return false;
    }
    return m_materialGBufferShaders[materialIndex].hasValidSpirv();
}

vk::Pipeline SceneGpuBridge::getMaterialGBufferPipeline(VulkanContext& context, uint32_t materialIndex,
                                                        vk::RenderPass renderPass, vk::PipelineLayout pipelineLayout) {
    if (!m_materialXLiveShadersEnabled || materialIndex >= m_materialGBufferShaders.size()) {
        return vk::Pipeline();
    }
    const auto& entry = m_materialGBufferShaders[materialIndex];
    if (!entry.hasValidSpirv()) {
        return vk::Pipeline();
    }
    return m_materialCache.getOrCreateGBufferPipeline(context, renderPass, pipelineLayout, entry.contentHash,
                                                      entry.vertSpirv, entry.fragSpirv);
}

void SceneGpuBridge::clearMaterialGBufferPipelines(VulkanContext& context) {
    m_materialCache.clearPipelines(context);
}

bool SceneGpuBridge::hasActiveVolumes() const {
    for (const auto& v : m_volumes) {
        if (v.visible && v.pass && v.pass->hasVolumeData()) {
            return true;
        }
    }
    return false;
}

void SceneGpuBridge::recordGpuSkinningAndRefit(vk::CommandBuffer cmd, uint32_t frameSlot) {
    if (!m_initialized || !cmd || !m_gpuSkinner.isInitialized() || m_gpuSkinner.getRegisteredMeshCount() == 0u) {
        return;
    }

    m_gpuSkinner.recordSkinning(cmd, frameSlot);

    const std::vector<uint32_t> skinnedIds = m_gpuSkinner.getRegisteredPrototypeIds();

    if (m_accelStructures.isRayTracingActive()) {
        bool refittedAny = false;
        for (uint32_t protoId : skinnedIds) {
            if (m_accelStructures.isPrototypeDynamic(protoId)) {
                if (m_accelStructures.refitPrototypeBLAS(cmd, protoId, frameSlot)) {
                    refittedAny = true;
                }
            }
        }
        // Keep TLAS bounding boxes synchronized with freshly refitted BLASes on the same frame
        if (refittedAny) {
            (void)m_accelStructures.recordTLASUpdate(cmd, frameSlot);
        }
    }

    // Mirror freshly skinned prototype vertices into the unified vertex buffer for GPU indirect & direct draws
    if (hasMergedGeometry()) {
        bool copiedAny = false;
        for (uint32_t protoId : skinnedIds) {
            if (protoId >= m_prototypes.size() || !m_prototypes[protoId].valid) {
                continue;
            }
            const auto& proto = m_prototypes[protoId];
            if (proto.vertexCount == 0u || !proto.vertexBuffer.isInitialized()) {
                continue;
            }
            vk::BufferCopy region{};
            region.setSrcOffset(0u);
            region.setDstOffset(static_cast<vk::DeviceSize>(proto.mergedVertexOffset) * sizeof(GpuVertex));
            region.setSize(static_cast<vk::DeviceSize>(proto.vertexCount) * sizeof(GpuVertex));
            cmd.copyBuffer(proto.vertexBuffer.getBuffer(), m_mergedVertexBuffer.getBuffer(), 1u, &region);
            copiedAny = true;
        }
        if (copiedAny) {
            vk::MemoryBarrier barrier{};
            barrier.setSrcAccessMask(vk::AccessFlagBits::eTransferWrite);
            barrier.setDstAccessMask(vk::AccessFlagBits::eVertexAttributeRead | vk::AccessFlagBits::eShaderRead);
            cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                                vk::PipelineStageFlagBits::eVertexInput | vk::PipelineStageFlagBits::eComputeShader |
                                    vk::PipelineStageFlagBits::eFragmentShader,
                                {}, 1u, &barrier, 0u, nullptr, 0u, nullptr);
        }
    }

    m_pendingGpuSkinning = false;
}

void SceneGpuBridge::recordVolumetrics(vk::CommandBuffer cmd, vk::ImageView hdrStorageView, vk::ImageView depthView,
                                       const glm::mat4& invViewProj, const glm::vec3& cameraPos, uint32_t width,
                                       uint32_t height, uint32_t frameIndex) {
    if (!m_initialized || !cmd || m_volumes.empty()) {
        return;
    }

    for (auto& entry : m_volumes) {
        if (!entry.visible || !entry.pass || !entry.pass->hasVolumeData()) {
            continue;
        }
        entry.pass->recordRaymarch(cmd, hdrStorageView, depthView, invViewProj, cameraPos, m_primaryLightToDir,
                                   m_primaryLightColor, width, height, frameIndex);
    }
}

std::vector<GpuCullInstance> SceneGpuBridge::buildStandardCullInstances(bool excludeLiveMaterialX) const {
    std::vector<GpuCullInstance> out;
    out.reserve(m_drawCommands.size());

    for (const auto& dc : m_drawCommands) {
        if (dc.prototypeId >= m_prototypes.size() || !m_prototypes[dc.prototypeId].valid) {
            continue;
        }
        if (excludeLiveMaterialX && hasLiveMaterialXShader(dc.materialIndex)) {
            continue;
        }
        const auto& proto = m_prototypes[dc.prototypeId];

        GpuCullInstance ci{};
        ci.aabbMin = dc.worldBoundsMin;
        ci.aabbMax = dc.worldBoundsMax;
        ci.indexCount = dc.indexCount;
        ci.firstIndex = proto.mergedIndexOffset + dc.indexOffset;
        ci.vertexOffset = static_cast<int32_t>(proto.mergedVertexOffset);
        ci.instanceIndex = dc.subMeshRefIndex;
        ci.instanceCount = 1u;
        ci.flags = (!dc.hasValidBounds || dc.isSkinned) ? kCullFlagAlwaysVisible : 0u;
        out.push_back(ci);
    }
    return out;
}

uint64_t SceneGpuBridge::getGeometryVramBytes() const {
    uint64_t total = 0ull;
    if (m_mergedVertexBuffer.isInitialized())
        total += static_cast<uint64_t>(m_mergedVertexBuffer.getSize());
    if (m_mergedIndexBuffer.isInitialized())
        total += static_cast<uint64_t>(m_mergedIndexBuffer.getSize());
    if (m_prevDynamicPosBuffer.isInitialized())
        total += static_cast<uint64_t>(m_prevDynamicPosBuffer.getSize());
    for (const auto& p : m_prototypes) {
        if (p.vertexBuffer.isInitialized())
            total += static_cast<uint64_t>(p.vertexBuffer.getSize());
    }
    if (m_materialBuffer.isInitialized())
        total += static_cast<uint64_t>(m_materialBuffer.getSize());
    if (m_lightBuffer.isInitialized())
        total += static_cast<uint64_t>(m_lightBuffer.getSize());
    if (m_instanceBuffer.isInitialized())
        total += static_cast<uint64_t>(m_instanceBuffer.getSize());
    if (m_subMeshRefBuffer.isInitialized())
        total += static_cast<uint64_t>(m_subMeshRefBuffer.getSize());
    if (m_udimTableBuffer.isInitialized())
        total += static_cast<uint64_t>(m_udimTableBuffer.getSize());
    return total;
}

bool SceneGpuBridge::uploadDummyBuffers(VulkanContext& context) {
    OpenPBRParams defMat{};
    std::vector<GpuOpenPBRMaterial> mats = {packGpuOpenPBRMaterial(defMat)};
    std::vector<GpuLight> lights(1);
    std::vector<GpuInstanceData> insts(1);
    std::vector<GpuSubMeshRef> refs(1);
    std::vector<GpuUdimTableEntry> udims(1);

    return uploadStorageBuffer(context, m_materialBuffer, mats) &&
           uploadStorageBuffer(context, m_lightBuffer, lights) &&
           uploadStorageBuffer(context, m_instanceBuffer, insts) &&
           uploadStorageBuffer(context, m_subMeshRefBuffer, refs) &&
           uploadStorageBuffer(context, m_udimTableBuffer, udims);
}

void SceneGpuBridge::destroyPrototypes(VulkanContext& context) {
    for (auto& proto : m_prototypes) {
        proto.vertexBuffer.cleanup(context);
        proto.vertexBDA = 0;
        proto.indexBDA = 0;
        proto.prevPosBDA = 0;
        proto.mergedVertexOffset = 0;
        proto.mergedIndexOffset = 0;
        proto.prevPosSliceOffset = 0;
        proto.isDynamic = false;
        proto.isDynamicGeocache = false;
        proto.hasDynamicMotion = false;
        proto.valid = false;
    }
    m_prototypes.clear();

    m_mergedVertexBuffer.cleanup(context);
    m_mergedIndexBuffer.cleanup(context);
    m_prevDynamicPosBuffer.cleanup(context);
    m_dynamicVertexStagingBuffer.cleanup(context);
    m_prevDynamicPosCpu.clear();
    m_prevDynamicPosCpu.shrink_to_fit();
    m_mergedVertexCount = 0;
    m_mergedIndexCount = 0;
    m_prevDynamicPosCount = 0;
    m_hasDynamicMotion = false;
    m_prototypeTriangleCount = 0;
}

void SceneGpuBridge::destroyVolumes(VulkanContext& context) {
    for (auto& entry : m_volumes) {
        if (entry.pass) {
            entry.pass->cleanup(context);
        }
    }
    m_volumes.clear();
}

void SceneGpuBridge::updateSceneBoundsMetrics(const Scene& scene) {
    const glm::vec3 rawMin = scene.getMinBounds();
    const glm::vec3 rawMax = scene.getMaxBounds();
    const glm::vec3 rawExt = glm::max(rawMax - rawMin, glm::vec3(1e-4f));
    const float rawSpan = std::max({rawExt.x, rawExt.y, rawExt.z});

    // Exclude giant exterior skydome / backdrop shells (e.g. 10km dmp_skydome_alab01) from
    // Surface Cache origin & cell-size computation so interior rooms keep crisp <= 7.5 cm cards
    // instead of collapsing the entire room into 6 giant multi-meter voxels!
    glm::vec3 coreMin(std::numeric_limits<float>::max());
    glm::vec3 coreMax(std::numeric_limits<float>::lowest());
    uint32_t coreCount = 0u;

    auto isSkyBackdropName = [](const std::string& p) -> bool {
        if (p.empty())
            return false;
        std::string lower = p;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return lower.find("skydome") != std::string::npos || lower.find("sky_dome") != std::string::npos ||
               lower.find("skybox") != std::string::npos || lower.find("dmp_sky") != std::string::npos;
    };

    const auto& instances = scene.getInstances();
    if (rawSpan > 50.0f && instances.size() >= 4u) {
        for (const auto& inst : instances) {
            if (!inst.visible || !inst.worldBounds.isValid()) {
                continue;
            }
            if (isSkyBackdropName(inst.primPath) || isSkyBackdropName(inst.prototypePath)) {
                continue;
            }
            const glm::vec3 iExt = inst.worldBounds.getMax() - inst.worldBounds.getMin();
            const float iSpan = std::max({iExt.x, iExt.y, iExt.z});
            // Skip extreme backdrop outlier shells (> 100m AND > 45% of bloated rawSpan)
            if (iSpan > 100.0f && iSpan > 0.45f * rawSpan) {
                continue;
            }
            coreMin = glm::min(coreMin, inst.worldBounds.getMin());
            coreMax = glm::max(coreMax, inst.worldBounds.getMax());
            ++coreCount;
        }
    }

    const glm::vec3 effMin = (coreCount > 0u) ? coreMin : rawMin;
    const glm::vec3 effMax = (coreCount > 0u) ? coreMax : rawMax;
    const glm::vec3 effExt = glm::max(effMax - effMin, glm::vec3(1e-4f));
    const float coreSpan = std::max({effExt.x, effExt.y, effExt.z});

    m_sceneCenter = 0.5f * (effMin + effMax);
    m_sceneExtent = coreSpan;

    // Keep cellSize <= 0.075m for standard rooms up to ~36m (512 * 0.075m = 38.4m 9-bit coverage),
    // while scaling cleanly for miniature (<0.5m) and huge (>36m) scenes.
    if (coreSpan < 0.5f) {
        m_surfaceCacheCellSize = std::max(coreSpan / 64.0f, 1e-4f);
    } else if (coreSpan <= 36.0f) {
        m_surfaceCacheCellSize = std::clamp(coreSpan / 220.0f, 0.05f, 0.075f);
    } else {
        m_surfaceCacheCellSize = coreSpan / 440.0f;
    }

    if (coreCount > 0u && rawSpan > coreSpan * 1.5f) {
        SPDLOG_INFO("SceneGpuBridge: Core scene bounds center=({:.2f},{:.2f},{:.2f}) coreSpan={:.2f}m (rawSpan={:.2f}m "
                    "excl. sky/backdrop) cellSize={:.4f}m",
                    m_sceneCenter.x, m_sceneCenter.y, m_sceneCenter.z, coreSpan, rawSpan, m_surfaceCacheCellSize);
    }
}

void SceneGpuBridge::ensureMaterialXLiveShadersCompiled() {
    if (!m_materialXLiveShadersEnabled || !m_mtlxCompiler.isInitialized()) {
        return;
    }

    for (auto& entry : m_materialGBufferShaders) {
        if (!entry.hasProceduralGraph || entry.attemptedCompile || entry.mtlxPath.empty()) {
            continue;
        }
        entry.attemptedCompile = true;
        MaterialCompiledArtifact artifact = m_mtlxCompiler.compileGBufferShader(entry.mtlxPath, entry.mtlxMatName);
        if (artifact.hasValidSpirv()) {
            entry.contentHash = artifact.contentHash;
            entry.vertSpirv = std::move(artifact.vertexSpirv);
            entry.fragSpirv = std::move(artifact.fragmentSpirv);
            SPDLOG_INFO("SceneGpuBridge: Compiled live MaterialX G-Buffer shader '{}' (hash={})", entry.mtlxMatName,
                        artifact.contentHashHex);
        } else {
            SPDLOG_WARN(
                "SceneGpuBridge: Live MaterialX G-Buffer compile failed for '{}': {} (falling back to baked maps)",
                entry.mtlxMatName, artifact.errorMessage);
        }
    }
}

SceneSyncFlags SceneGpuBridge::syncScene(VulkanContext& context, const Scene* scene) {
    SceneSyncFlags flags{};
    if (!m_initialized) {
        return flags;
    }

    if (!scene || !scene->isLoaded()) {
        if (m_lastScenePtr != nullptr || !m_prototypes.empty() || !m_volumes.empty()) {
            context.waitIdle();
            m_materialCache.clearPipelines(context);
            destroyVolumes(context);
            m_gpuSkinner.clearMeshes(context);
            m_accelStructures.destroyTLAS(context);
            m_accelStructures.destroyAllBLAS(context);
            destroyPrototypes(context);
            m_textureManager.resetToDefaults(context);
            m_activeMaterialTexSlots.clear();
            m_activeLightTexSlots.clear();

            m_materialBuffer.cleanup(context);
            m_lightBuffer.cleanup(context);
            m_instanceBuffer.cleanup(context);
            m_subMeshRefBuffer.cleanup(context);
            m_udimTableBuffer.cleanup(context);
            (void)uploadDummyBuffers(context);

            m_drawCommands.clear();
            m_gpuToSceneInstanceIdx.clear();
            m_sceneToGpuInstanceIdx.clear();
            m_gpuInstancesCpu.clear();
            m_lastUploadedLights.clear();
            m_lightsChangedThisSync = false;
            m_hasDynamicMotion = false;
            m_hasTransformMotion = false;
            ++m_instanceMappingRevision;
            m_materialGBufferShaders.clear();
            m_materialNonOpaque.clear();
            m_materialCount = 0;
            m_proceduralMaterialCount = 0;
            m_instanceCount = 0;
            m_lightCount = 0;
            m_udimSetCount = 0;
            m_udimTileCount = 0;
            m_totalTriangleCount = 0;
            m_prototypeTriangleCount = 0;
            m_domeEnvTexSlot = -1;
            m_pendingGpuSkinning = false;
            m_lastScenePtr = nullptr;
            m_lastGeometryRevision = UINT64_MAX;
            m_lastDynamicVertexRevision = UINT64_MAX;
            m_lastTransformRevision = UINT64_MAX;
            flags.geometryRebuilt = true;
            flags.descriptorsDirty = true;
            flags.bindlessTexturesDirty = true;
            flags.cullInstancesDirty = true;
            flags.clearSurfaceCache = true;
            flags.resetHistory = true;
        }
        return flags;
    }

    const bool effectiveGpuSkinning = m_gpuSkinningEnabled || scene->isGpuSkinningEnabled();
    if (effectiveGpuSkinning != m_lastEffectiveGpuSkinning) {
        m_forceFullRebuild = true;
    }

    const uint64_t geomRev = scene->getGeometryRevision();
    const uint64_t dynVtxRev = scene->getDynamicVertexRevision();
    const uint64_t xfRev = scene->getTransformRevision();
    const bool sceneChanged = (scene != m_lastScenePtr) || m_forceFullRebuild;
    const bool geomDirty = sceneChanged || (geomRev != m_lastGeometryRevision);
    const bool dynVtxDirty = !geomDirty && (dynVtxRev != m_lastDynamicVertexRevision);
    const bool xfRevChanged = (xfRev != m_lastTransformRevision);
    const bool mtlxModeDirty = m_materialXLiveShadersDirty;
    const bool fullTransformUpdate = geomDirty || dynVtxDirty || xfRevChanged;
    const bool flushRestingMotion = !fullTransformUpdate && (m_hasDynamicMotion || m_hasTransformMotion);

    if (!fullTransformUpdate && !flushRestingMotion && !mtlxModeDirty) {
        return flags;
    }

    context.waitIdle();

    // Zero-TLAS resting motion-vector flush fast path:
    // When animation pauses or stops with no scene revision bumps, zero ONLY m_instanceBuffer
    // (`prevModel = model` and `prevVertMeta.xy = 0`) with zero lights/TLAS/volume/cull churn.
    if (flushRestingMotion) {
        bool instanceBufRecreated = false;
        if (!flushRestingMotionVectors(context, instanceBufRecreated)) {
            SPDLOG_ERROR("SceneGpuBridge: Failed to flush resting motion vectors");
        }
        if (instanceBufRecreated) {
            flags.descriptorsDirty = true;
        }
        if (mtlxModeDirty) {
            if (m_materialXLiveShadersEnabled) {
                ensureMaterialXLiveShadersCompiled();
            }
            m_materialXLiveShadersDirty = false;
            flags.cullInstancesDirty = true;
            flags.resetHistory = true;
        }
        return flags;
    }

    if (geomDirty) {
        // Lock Surface Cache world-space origin & cell size at scene load / full geometry rebuild
        // so animated prims touching outer bounds never drift the voxel grid mid-playback (RC-NEW-4).
        updateSceneBoundsMetrics(*scene);
        if (!rebuildMaterials(context, *scene)) {
            SPDLOG_ERROR("SceneGpuBridge: Failed to rebuild GPU materials");
        }
        if (!rebuildPrototypesAndBLAS(context, *scene)) {
            SPDLOG_ERROR("SceneGpuBridge: Failed to rebuild GPU prototypes/BLAS");
        }
        if (!rebuildVolumes(context, *scene)) {
            SPDLOG_ERROR("SceneGpuBridge: Failed to rebuild GPU volumes");
        }
        flags.geometryRebuilt = true;
        flags.descriptorsDirty = true;
        flags.bindlessTexturesDirty = true;
        flags.cullInstancesDirty = true;
        flags.clearSurfaceCache = true;
        flags.resetHistory = true;
    } else if (dynVtxDirty) {
        // P1-3 Fast path: update ONLY dirty dynamic geocache vertices in-place inside m_mergedVertexBuffer
        // + refit their BLASes without touching materials, static VBs/IBs, static BLASes, or SurfaceCache!
        const std::vector<uint32_t> dirtyProtos = scene->getDirtyDynamicPrototypeIdsSince(m_lastDynamicVertexRevision);
        if (!updateDynamicGeocacheVerticesAndBLAS(context, *scene, dirtyProtos)) {
            // Safe fallback to full prototype rebuild only if topology unexpectedly diverged
            SPDLOG_WARN("SceneGpuBridge: Dynamic geocache refit fell back to full prototype rebuild");
            if (!rebuildPrototypesAndBLAS(context, *scene)) {
                SPDLOG_ERROR("SceneGpuBridge: Fallback prototype rebuild failed");
            }
            flags.geometryRebuilt = true;
            flags.clearSurfaceCache = true;
        }
        if (scene->isDynamicVertexMotionSuppressed()) {
            for (auto& proto : m_prototypes) {
                proto.hasDynamicMotion = false;
            }
            m_hasDynamicMotion = false;
        }
        flags.descriptorsDirty = true;
        flags.cullInstancesDirty = true;
    } else if (m_hasDynamicMotion) {
        // Rigid-only transform update after a dynamic geocache frame: clear stale per-vertex motion
        for (auto& proto : m_prototypes) {
            proto.hasDynamicMotion = false;
        }
        m_hasDynamicMotion = false;
    }

    if (m_materialXLiveShadersEnabled && (geomDirty || mtlxModeDirty)) {
        ensureMaterialXLiveShadersCompiled();
    }
    if (mtlxModeDirty) {
        m_materialXLiveShadersDirty = false;
        flags.cullInstancesDirty = true;
        flags.resetHistory = true;
    }

    if (fullTransformUpdate) {
        m_lightsChangedThisSync = false;
        if (!rebuildLights(context, *scene)) {
            SPDLOG_ERROR("SceneGpuBridge: Failed to rebuild GPU lights");
        }
        flags.lightsChanged = !geomDirty && m_lightsChangedThisSync;
        if (!rebuildInstancesAndTLAS(context, *scene)) {
            SPDLOG_ERROR("SceneGpuBridge: Failed to rebuild GPU instances/TLAS");
        }
        if (!geomDirty) {
            updateVolumeTransforms(*scene);
        }

        // Upload animated skinning palettes into all ring slots (syncScene already waited idle)
        if (effectiveGpuSkinning && m_gpuSkinner.isInitialized() && m_gpuSkinner.getRegisteredMeshCount() > 0u) {
            bool anyUploaded = false;
            for (const auto& sm : scene->getGpuSkinnedMeshes()) {
                if (sm.prototypeId < 0) {
                    continue;
                }
                const uint32_t pid = static_cast<uint32_t>(sm.prototypeId);
                if (m_gpuSkinner.hasSkinnedMesh(pid) && !sm.skinningMatrices.empty()) {
                    bool okAll = true;
                    for (uint32_t f = 0u; f < 2u; ++f) {
                        okAll = m_gpuSkinner.uploadJointMatrices(context, pid, sm.skinningMatrices, f) && okAll;
                    }
                    if (okAll) {
                        anyUploaded = true;
                    }
                }
            }
            if (anyUploaded) {
                m_pendingGpuSkinning = true;
            }
        }

        flags.transformsUpdated = true;
        flags.descriptorsDirty = true;
        flags.cullInstancesDirty = true;
    }

    // Evict any GPU textures no longer referenced by active materials or lights (eliminates rebuild/variant VRAM leaks!)
    if (geomDirty || fullTransformUpdate) {
        std::unordered_set<uint32_t> usedSlots = m_activeMaterialTexSlots;
        usedSlots.insert(m_activeLightTexSlots.begin(), m_activeLightTexSlots.end());
        if (m_textureManager.evictUnreferenced(context, usedSlots) > 0u) {
            flags.descriptorsDirty = true;
            flags.bindlessTexturesDirty = true;
        }
    }

    m_lastScenePtr = scene;
    m_lastGeometryRevision = geomRev;
    m_lastDynamicVertexRevision = dynVtxRev;
    m_lastTransformRevision = xfRev;
    m_lastEffectiveGpuSkinning = effectiveGpuSkinning;
    m_forceFullRebuild = false;
    return flags;
}

bool SceneGpuBridge::bakeProceduralMaterialX(VulkanContext& context, const std::string& mtlxPath,
                                             const std::string& mtlxMatName, OpenPBRParams& inOutParams,
                                             OpenPBRTextureSlots& inOutSlots) {
    if (mtlxPath.empty() || !m_mtlxCompiler.isInitialized()) {
        return false;
    }

    constexpr uint32_t kBakeRes = 256u;
    const BakedProceduralMaps baked = m_mtlxCompiler.bakeProceduralMaps(mtlxPath, mtlxMatName, kBakeRes);
    if (!baked.valid || baked.resolution == 0u) {
        if (!baked.errorMessage.empty()) {
            SPDLOG_WARN("SceneGpuBridge: Failed to bake MaterialX graph '{}' from '{}': {}", mtlxMatName, mtlxPath,
                        baked.errorMessage);
        }
        return false;
    }

    const std::string keyBase = "mtlx_bake:" + mtlxPath + "|" + mtlxMatName;

    if (baked.hasBaseColor && !baked.baseColorRgbaFloat.empty()) {
        TextureCreateParams tp{};
        tp.colorSpace = TextureColorSpace::Linear;
        tp.generateMipmaps = true;
        tp.debugName = "mtlx_bake_albedo_" + mtlxMatName;
        const uint32_t slot = m_textureManager.createTextureRGBAFloat(
            context, baked.resolution, baked.resolution, baked.baseColorRgbaFloat.data(), tp, keyBase + "|albedo");
        if (slot != TextureManager::kInvalidSlot && slot < m_maxBindlessTextures) {
            inOutSlots.baseColorTex = static_cast<int32_t>(slot);
            inOutParams.baseColor = glm::vec3(1.0f);
        }
    }
    if (baked.hasMetalness && !baked.metalnessRgba8.empty()) {
        TextureCreateParams tp{};
        tp.colorSpace = TextureColorSpace::Linear;
        tp.generateMipmaps = true;
        tp.debugName = "mtlx_bake_metal_" + mtlxMatName;
        const uint32_t slot = m_textureManager.createTextureRGBA8(context, baked.resolution, baked.resolution,
                                                                  baked.metalnessRgba8.data(), tp, keyBase + "|metal");
        if (slot != TextureManager::kInvalidSlot && slot < m_maxBindlessTextures) {
            inOutSlots.metallicTex = static_cast<int32_t>(slot);
            inOutParams.baseMetalness = 1.0f;
        }
    }
    if (baked.hasRoughness && !baked.roughnessRgba8.empty()) {
        TextureCreateParams tp{};
        tp.colorSpace = TextureColorSpace::Linear;
        tp.generateMipmaps = true;
        tp.debugName = "mtlx_bake_rough_" + mtlxMatName;
        const uint32_t slot = m_textureManager.createTextureRGBA8(context, baked.resolution, baked.resolution,
                                                                  baked.roughnessRgba8.data(), tp, keyBase + "|rough");
        if (slot != TextureManager::kInvalidSlot && slot < m_maxBindlessTextures) {
            inOutSlots.roughnessTex = static_cast<int32_t>(slot);
            inOutParams.specularRoughness = 1.0f;
        }
    }
    if (baked.hasNormal && !baked.normalRgba8.empty()) {
        TextureCreateParams tp{};
        tp.colorSpace = TextureColorSpace::Linear;
        tp.generateMipmaps = true;
        tp.isNormalMap = true;
        tp.debugName = "mtlx_bake_normal_" + mtlxMatName;
        const uint32_t slot = m_textureManager.createTextureRGBA8(context, baked.resolution, baked.resolution,
                                                                  baked.normalRgba8.data(), tp, keyBase + "|normal");
        if (slot != TextureManager::kInvalidSlot && slot < m_maxBindlessTextures) {
            inOutSlots.normalTex = static_cast<int32_t>(slot);
        }
    }
    if (baked.hasFuzzWeight) {
        inOutParams.fuzzWeight = baked.averageFuzzWeight;
    }

    SPDLOG_INFO(
        "SceneGpuBridge: Baked MaterialX procedural graph '{}' ({}x{}, albedo={}, metal={}, rough={}, normal={})",
        mtlxMatName, baked.resolution, baked.resolution, inOutSlots.baseColorTex, inOutSlots.metallicTex,
        inOutSlots.roughnessTex, inOutSlots.normalTex);
    return true;
}

bool SceneGpuBridge::rebuildMaterials(VulkanContext& context, const Scene& scene) {
    const auto& usdMaterials = scene.getMaterials();
    std::vector<GpuOpenPBRMaterial> gpuMaterials;
    gpuMaterials.reserve(usdMaterials.size() + 1u);

    m_materialGBufferShaders.clear();
    m_materialGBufferShaders.resize(usdMaterials.size() + 1u);
    m_materialNonOpaque.clear();
    m_materialNonOpaque.reserve(usdMaterials.size() + 1u);
    m_activeMaterialTexSlots.clear();
    m_proceduralMaterialCount = 0;

    std::vector<GpuUdimTableEntry> udimEntries;
    std::unordered_map<std::string, int32_t> udimCache;
    uint32_t totalUdimTiles = 0u;
    const bool globalAcesCgExr = m_textureManager.getConvertExrAcesCgToLinearSrgb();

    // Derive OpenUSD UsdGeomBasisCurves material provenance from prototypes & instances
    std::vector<uint8_t> matIsBasisCurves(usdMaterials.size(), 0u);
    auto markBasisCurvesMat = [&](int32_t matIdx) {
        if (matIdx >= 0 && static_cast<size_t>(matIdx) < matIsBasisCurves.size()) {
            matIsBasisCurves[static_cast<size_t>(matIdx)] = 1u;
        }
    };
    for (const auto& proto : scene.getPrototypes()) {
        if (!proto.isBasisCurves()) {
            continue;
        }
        markBasisCurvesMat(proto.getMaterialIndex());
        for (const auto& sm : proto.getSubMeshes()) {
            markBasisCurvesMat(sm.materialIndex);
        }
    }
    const auto& sceneMeshesForMat = scene.getMeshes();
    for (const auto& inst : scene.getInstances()) {
        if (!inst.isBasisCurves) {
            continue;
        }
        markBasisCurvesMat(inst.materialIndex);
        if (inst.meshIndex < sceneMeshesForMat.size()) {
            for (const auto& sm : sceneMeshesForMat[inst.meshIndex].subMeshes) {
                markBasisCurvesMat(sm.materialIndex);
            }
        }
    }

    // Generic fur/hair/knit material hints (used only as subtle default fuzz fallback alongside BasisCurves provenance)
    std::vector<uint8_t> matHasFurOrKnitHint(usdMaterials.size(), 0u);
    for (size_t i = 0; i < usdMaterials.size(); ++i) {
        if (matchesFurOrKnitHint(usdMaterials[i].name) || matchesFurOrKnitHint(usdMaterials[i].primPath) ||
            matchesFurOrKnitHint(usdMaterials[i].shaderPrimPath)) {
            matHasFurOrKnitHint[i] = 1u;
        }
    }
    for (const auto& inst : scene.getInstances()) {
        if (inst.materialIndex >= 0 && static_cast<size_t>(inst.materialIndex) < matHasFurOrKnitHint.size() &&
            matchesFurOrKnitHint(inst.primPath)) {
            matHasFurOrKnitHint[static_cast<size_t>(inst.materialIndex)] = 1u;
        }
    }

    auto makeTexParams = [&](const UsdTextureInfo& texInfo, TextureColorSpace defaultCs, bool isColorSemantic,
                             bool isNormalMap = false) -> TextureCreateParams {
        TextureCreateParams tp{};
        if (!isColorSemantic || texInfo.colorSpace == UsdTextureColorSpace::Raw) {
            tp.colorSpace = TextureColorSpace::Linear;
        } else {
            tp.colorSpace = defaultCs;
        }
        tp.generateMipmaps = true;
        tp.flipVertically = true; // OpenUSD UsdUVTexture uses bottom-left (0,0) UV origin
        // ACEScg -> Linear Rec.709 ONLY on color textures (baseColor/emission), NEVER on data maps
        tp.convertExrAcesCgToLinearSrgb =
            isColorSemantic && ((texInfo.colorSpace == UsdTextureColorSpace::ACEScg) ||
                                (globalAcesCgExr && texInfo.colorSpace != UsdTextureColorSpace::SRGB));
        // Clamp EXR negative mip-ringing cleanly: albedo/emission >= 0, scalar data in [0, 1]
        tp.clampNonNegative = isColorSemantic;
        tp.clampUnitRange = !isColorSemantic;
        tp.isNormalMap = isNormalMap;
        // Apply non-zero UsdUVTexture bias on non-normal textures (pure scale with bias==0 is folded into OpenPBRParams
        // so both compressed DDS and uncompressed maps share a single GPU texture slot!)
        if (!isNormalMap && hasNonZeroTexBias(texInfo)) {
            tp.valueScale = {texInfo.scale.x, texInfo.scale.y, texInfo.scale.z, texInfo.scale.w};
            tp.valueBias = {texInfo.bias.x, texInfo.bias.y, texInfo.bias.z, texInfo.bias.w};
        }
        return tp;
    };

    // ========================================================================
    // Phase 1: Resolve MaterialX overrides, procedural bakes, IOR maps,
    //          translucent classification & UsdUVTexture scale BEFORE batch load
    // ========================================================================
    struct StagedMaterial {
        OpenPBRParams params;
        OpenPBRTextureSlots slots;
        uint32_t shaderPipelineId = 0u;
        bool isDielectricGlass = false;
        bool isBacklit = false;
        bool fuzzTintFromAlbedo = false;
        float opaqueFabricRoughnessFloor = 0.0f;
    };
    std::vector<StagedMaterial> staged(usdMaterials.size());

    for (size_t i = 0; i < usdMaterials.size(); ++i) {
        const UsdMaterialData& usdMat = usdMaterials[i];
        auto& st = staged[i];
        st.params = convertUsdMaterialToOpenPBR(usdMat);

        if (!usdMat.mtlxFilePath.empty() && m_mtlxCompiler.isInitialized()) {
            const std::string matName = !usdMat.mtlxMaterialName.empty() ? usdMat.mtlxMaterialName : usdMat.name;
            OpenPBRParams mtlxParams{};
            if (m_mtlxCompiler.extractOpenPBRParams(usdMat.mtlxFilePath, matName, mtlxParams)) {
                st.params = mtlxParams;
                st.params.mtlxFilePath = usdMat.mtlxFilePath;
                st.params.mtlxMaterialName = matName;
                if (usdMat.hasProceduralGraph) {
                    st.params.hasProceduralGraph = true;
                }
            }

            // Compute deterministic shaderPipelineId WITHOUT compiling 2 unused VkShaderModules per .mtlx (P1-3)
            st.shaderPipelineId = static_cast<uint32_t>(
                MaterialPipelineCache::computeFileContentHash(usdMat.mtlxFilePath, matName) & 0xFFFFFFFFu);

            if (st.params.hasProceduralGraph || usdMat.hasProceduralGraph) {
                auto& gbufEntry = m_materialGBufferShaders[i];
                gbufEntry.mtlxPath = usdMat.mtlxFilePath;
                gbufEntry.mtlxMatName = matName;
                gbufEntry.hasProceduralGraph = true;

                if (bakeProceduralMaterialX(context, usdMat.mtlxFilePath, matName, st.params, st.slots)) {
                    ++m_proceduralMaterialCount;
                    st.params.hasProceduralGraph = true;
                    st.params.sourceKind = MaterialSourceKind::MaterialXGraph;
                }
            }
        }

        // Sample representative dielectric IOR from textured IOR maps (eliminates 1.5 Fresnel on matte 1.35 surfaces)
        const std::string& iorTexPath = !st.params.iorTex.empty() ? st.params.iorTex : usdMat.iorTexture;
        if (!iorTexPath.empty()) {
            st.params.specularIOR = sampleRepresentativeDielectricIor(iorTexPath, st.params.specularIOR);
        }

        // Refine UsdPreviewSurface opacity-derived glass candidates ONLY via the unified 3-way
        // classifier (NEVER overwrite explicit OpenPBR / MaterialX materials with transmission_weight == 0!)
        st.isBacklit = usdMat.isBacklitTranslucent || st.params.isBacklitTranslucent;
        st.isDielectricGlass = usdMat.isDielectricGlass;
        st.opaqueFabricRoughnessFloor = usdMat.opaqueFabricRoughnessFloor;
        const bool isUsdPreviewOpacityGlassCandidate =
            (st.params.sourceKind == MaterialSourceKind::UsdPreviewSurface) && !st.params.opacityTex.empty() &&
            !st.params.isAlphaCutout && st.params.opacityThreshold <= 0.0f && (st.isDielectricGlass || st.isBacklit);
        if (isUsdPreviewOpacityGlassCandidate) {
            const OpacityClassificationResult opRes =
                classifyOpacityRoughnessDetailed(st.params.opacityTex, st.params.roughnessTex,
                                                 st.params.roughnessTex.empty() ? st.params.specularRoughness : -1.0f);
            if (opRes.classification == OpacityClassification::OpaqueFabric) {
                st.isDielectricGlass = false;
                st.isBacklit = false;
                st.params.isBacklitTranslucent = false;
                st.params.isAlphaCutout = false;
                st.params.thinWalled = false;
                st.params.transmissionWeight = 0.0f;
                st.params.opacity = 1.0f;
                st.opaqueFabricRoughnessFloor = opRes.solidRoughnessFloor;
                st.params.opacityTex.clear();
            } else if (opRes.classification == OpacityClassification::BacklitTranslucent) {
                st.isBacklit = true;
                st.params.thinWalled = true;
            } else if (opRes.classification == OpacityClassification::SolidGlass) {
                st.isBacklit = false;
                st.params.thinWalled = false;
            }
        }
        st.params.isBacklitTranslucent = st.isBacklit;

        // Fold pure UsdUVTexture inputs:scale (when bias == 0) into OpenPBRParams (works on BOTH DDS & EXR/PNG!)
        // Normal maps are NEVER folded (USD authors scale=(2,2,2), bias=(-1,-1,-1) for [0,1]->[-1,1] decode).
        if (st.slots.baseColorTex == kUnboundTextureSlot && !st.params.baseColorTex.empty() &&
            usdMat.baseColorTextureInfo.hasScaleOrBias() && !hasNonZeroTexBias(usdMat.baseColorTextureInfo)) {
            st.params.baseColor *= glm::max(glm::vec3(usdMat.baseColorTextureInfo.scale), glm::vec3(0.0f));
        }
        if (st.slots.emissionTex == kUnboundTextureSlot && !st.params.emissionTex.empty() &&
            usdMat.emissionTextureInfo.hasScaleOrBias() && !hasNonZeroTexBias(usdMat.emissionTextureInfo)) {
            st.params.emissionColor *= glm::max(glm::vec3(usdMat.emissionTextureInfo.scale), glm::vec3(0.0f));
        }
        if (st.slots.metallicTex == kUnboundTextureSlot && !st.params.metallicTex.empty() &&
            usdMat.metallicTextureInfo.hasScaleOrBias() && !hasNonZeroTexBias(usdMat.metallicTextureInfo)) {
            const float s = std::max(
                extractUsdScalarChannel(usdMat.metallicTextureInfo.scale, usdMat.metallicTextureInfo.channel), 0.0f);
            st.params.baseMetalness = std::clamp(st.params.baseMetalness * s, 0.0f, 1.0f);
        }
        if (st.slots.roughnessTex == kUnboundTextureSlot && !st.params.roughnessTex.empty() &&
            usdMat.roughnessTextureInfo.hasScaleOrBias() && !hasNonZeroTexBias(usdMat.roughnessTextureInfo)) {
            const float s = std::max(
                extractUsdScalarChannel(usdMat.roughnessTextureInfo.scale, usdMat.roughnessTextureInfo.channel), 0.0f);
            st.params.specularRoughness = std::clamp(st.params.specularRoughness * s, 0.02f, 1.0f);
        }
        if (st.slots.opacityTex == kUnboundTextureSlot && !st.params.opacityTex.empty() &&
            usdMat.opacityTextureInfo.hasScaleOrBias() && !hasNonZeroTexBias(usdMat.opacityTextureInfo)) {
            const float s = std::max(
                extractUsdScalarChannel(usdMat.opacityTextureInfo.scale, usdMat.opacityTextureInfo.channel), 0.0f);
            st.params.opacity = std::clamp(st.params.opacity * s, 0.0f, 1.0f);
        }
        if (st.slots.coatRoughnessTex == kUnboundTextureSlot && !st.params.coatRoughnessTex.empty() &&
            usdMat.coatRoughnessTextureInfo.hasScaleOrBias() && !hasNonZeroTexBias(usdMat.coatRoughnessTextureInfo)) {
            const float s = std::max(
                extractUsdScalarChannel(usdMat.coatRoughnessTextureInfo.scale, usdMat.coatRoughnessTextureInfo.channel),
                0.0f);
            st.params.coatRoughness = std::clamp(st.params.coatRoughness * s, 0.0f, 1.0f);
        }
        if (st.slots.transmissionTex == kUnboundTextureSlot && !st.params.transmissionTex.empty() &&
            usdMat.transmissionTextureInfo.hasScaleOrBias() && !hasNonZeroTexBias(usdMat.transmissionTextureInfo)) {
            const float s = std::max(
                extractUsdScalarChannel(usdMat.transmissionTextureInfo.scale, usdMat.transmissionTextureInfo.channel),
                0.0f);
            const float baseT = (st.params.transmissionWeight > 1e-4f) ? st.params.transmissionWeight : 1.0f;
            st.params.transmissionWeight = std::clamp(baseT * s, 0.0f, 1.0f);
        }

        // Physical OpenPBR velvet/fuzz sheen for BasisCurves micro-fibers & fur/knit materials when unauthored.
        // Tint from sampled G-Buffer albedo in shader (GI_MAT_FLAG_FUZZ_TINT_ALBEDO) so textured
        // knitwear (scalar baseColor=(1,1,1)) keeps rich color instead of washing out.
        if ((matIsBasisCurves[i] != 0u || matHasFurOrKnitHint[i] != 0u) && st.params.fuzzWeight <= 1e-4f &&
            st.params.baseMetalness < 0.1f && !st.isDielectricGlass && !st.isBacklit) {
            st.params.fuzzWeight = 0.15f;
            st.params.fuzzRoughness = 0.70f;
            st.params.fuzzColor = glm::vec3(1.0f);
            st.fuzzTintFromAlbedo = true;
        }
    }

    // ========================================================================
    // Phase 2: Parallel CPU pre-decode pass ONLY for final unbound disk textures
    //          (deferred until AFTER .mtlx overrides & procedural bakes -> 0 orphan VRAM!)
    // ========================================================================
    {
        std::vector<TextureManager::TextureBatchLoadItem> batchItems;
        batchItems.reserve(usdMaterials.size() * 3u);
        std::unordered_map<std::string, std::map<uint32_t, std::filesystem::path>> resolvedUdimDirCache;

        auto enqueuePath = [&](int32_t alreadyBoundSlot, const std::string& path, const UsdTextureInfo& texInfo,
                               TextureColorSpace defaultCs, bool isColorSemantic, bool isNormalMap = false) {
            if (alreadyBoundSlot != kUnboundTextureSlot || path.empty() || scene.findEmbeddedAsset(path) != nullptr) {
                return;
            }
            const TextureCreateParams tp = makeTexParams(texInfo, defaultCs, isColorSemantic, isNormalMap);
            const bool isUdim = texInfo.isUdim || TextureManager::isUdimPattern(path);
            if (isUdim) {
                auto it = resolvedUdimDirCache.find(path);
                if (it == resolvedUdimDirCache.end()) {
                    it = resolvedUdimDirCache.emplace(path, TextureManager::resolveUdimTiles(path)).first;
                }
                for (const auto& [tileId, tilePath] : it->second) {
                    (void)tileId;
                    TextureCreateParams tileParams = tp;
                    tileParams.addressModeU = vk::SamplerAddressMode::eClampToEdge;
                    tileParams.addressModeV = vk::SamplerAddressMode::eClampToEdge;
                    tileParams.clampToEdgeV = true;
                    batchItems.push_back(TextureManager::TextureBatchLoadItem{tilePath, tileParams});
                }
            } else {
                batchItems.push_back(TextureManager::TextureBatchLoadItem{std::filesystem::path(path), tp});
            }
        };

        for (size_t i = 0; i < usdMaterials.size(); ++i) {
            const UsdMaterialData& usdMat = usdMaterials[i];
            const auto& st = staged[i];
            enqueuePath(st.slots.baseColorTex, st.params.baseColorTex, usdMat.baseColorTextureInfo,
                        TextureColorSpace::SRGB, true);
            enqueuePath(st.slots.metallicTex, st.params.metallicTex, usdMat.metallicTextureInfo,
                        TextureColorSpace::Linear, false);
            enqueuePath(st.slots.roughnessTex, st.params.roughnessTex, usdMat.roughnessTextureInfo,
                        TextureColorSpace::Linear, false);
            enqueuePath(st.slots.normalTex, st.params.normalTex, usdMat.normalTextureInfo, TextureColorSpace::Linear,
                        false, true);
            enqueuePath(st.slots.emissionTex, st.params.emissionTex, usdMat.emissionTextureInfo,
                        TextureColorSpace::SRGB, true);
            enqueuePath(st.slots.coatRoughnessTex, st.params.coatRoughnessTex, usdMat.coatRoughnessTextureInfo,
                        TextureColorSpace::Linear, false);
            enqueuePath(st.slots.transmissionTex, st.params.transmissionTex, usdMat.transmissionTextureInfo,
                        TextureColorSpace::Linear, false);
            enqueuePath(st.slots.opacityTex, st.params.opacityTex, usdMat.opacityTextureInfo, TextureColorSpace::Linear,
                        false);
        }

        if (!batchItems.empty()) {
            m_textureManager.loadTexturesBatch(context, batchItems);
        }
    }

    auto loadTexSlot = [&](const std::string& path, const UsdTextureInfo& texInfo, TextureColorSpace defaultCs,
                           bool isColorSemantic, bool isNormalMap = false) -> int32_t {
        if (path.empty()) {
            return kUnboundTextureSlot;
        }

        const TextureCreateParams tp = makeTexParams(texInfo, defaultCs, isColorSemantic, isNormalMap);

        const bool isUdim = texInfo.isUdim || TextureManager::isUdimPattern(path);
        if (isUdim) {
            std::string udimKey = path + "|cs=" + std::to_string(static_cast<uint32_t>(tp.colorSpace)) +
                                  "|aces=" + (tp.convertExrAcesCgToLinearSrgb ? "1" : "0") +
                                  "|cnn=" + (tp.clampNonNegative ? "1" : "0") +
                                  "|c01=" + (tp.clampUnitRange ? "1" : "0") + "|nrm=" + (tp.isNormalMap ? "1" : "0");
            if (!tp.isNormalMap && tp.hasValueTransform()) {
                udimKey += "|vs=" + std::to_string(tp.valueScale[0]) + "," + std::to_string(tp.valueScale[1]) + "," +
                           std::to_string(tp.valueScale[2]) + "," + std::to_string(tp.valueScale[3]) +
                           "|vb=" + std::to_string(tp.valueBias[0]) + "," + std::to_string(tp.valueBias[1]) + "," +
                           std::to_string(tp.valueBias[2]) + "," + std::to_string(tp.valueBias[3]);
            }
            if (auto it = udimCache.find(udimKey); it != udimCache.end()) {
                return it->second;
            }

            const UdimTextureSet set = m_textureManager.loadUdimTextureSet(context, path, tp);
            if (!set.valid()) {
                return kUnboundTextureSlot;
            }

            GpuUdimTableEntry entry{};
            uint32_t boundCount = 0u;
            for (const auto& [tileId, slot] : set.tileSlots) {
                if (tileId < 1001u || tileId >= 1001u + kUdimMaxTilesPerSet || slot >= m_maxBindlessTextures) {
                    continue;
                }
                const uint32_t tileIdx = tileId - 1001u;
                entry.tileSlots[tileIdx] = static_cast<int32_t>(slot);
                if (entry.fallbackSlot < 0) {
                    entry.fallbackSlot = static_cast<int32_t>(slot);
                }
                ++boundCount;
            }
            if (entry.fallbackSlot < 0) {
                return kUnboundTextureSlot;
            }

            const uint32_t udimSetIdx = static_cast<uint32_t>(udimEntries.size());
            udimEntries.push_back(entry);
            totalUdimTiles += boundCount;

            const int32_t encoded = encodeUdimSlot(udimSetIdx);
            udimCache.emplace(udimKey, encoded);
            return encoded;
        }

        uint32_t slot = TextureManager::kInvalidSlot;
        if (const auto* mem = scene.findEmbeddedAsset(path)) {
            slot = m_textureManager.loadTextureFromMemory(context, path, mem->data(), mem->size(), tp);
        } else {
            slot = m_textureManager.loadTexture(context, path, tp);
        }
        if (slot == TextureManager::kInvalidSlot || slot >= m_maxBindlessTextures) {
            return kUnboundTextureSlot;
        }
        return static_cast<int32_t>(slot);
    };

    // ========================================================================
    // Phase 3: Bind texture slots, record active slots for VRAM eviction, pack GPU materials
    // ========================================================================
    for (size_t i = 0; i < usdMaterials.size(); ++i) {
        const UsdMaterialData& usdMat = usdMaterials[i];
        auto& st = staged[i];

        if (st.slots.baseColorTex == kUnboundTextureSlot && !st.params.baseColorTex.empty()) {
            st.slots.baseColorTex =
                loadTexSlot(st.params.baseColorTex, usdMat.baseColorTextureInfo, TextureColorSpace::SRGB, true);
        }
        if (st.slots.metallicTex == kUnboundTextureSlot && !st.params.metallicTex.empty()) {
            st.slots.metallicTex =
                loadTexSlot(st.params.metallicTex, usdMat.metallicTextureInfo, TextureColorSpace::Linear, false);
        }
        if (st.slots.roughnessTex == kUnboundTextureSlot && !st.params.roughnessTex.empty()) {
            st.slots.roughnessTex =
                loadTexSlot(st.params.roughnessTex, usdMat.roughnessTextureInfo, TextureColorSpace::Linear, false);
        }
        if (st.slots.normalTex == kUnboundTextureSlot && !st.params.normalTex.empty()) {
            st.slots.normalTex =
                loadTexSlot(st.params.normalTex, usdMat.normalTextureInfo, TextureColorSpace::Linear, false, true);
        }
        if (st.slots.emissionTex == kUnboundTextureSlot && !st.params.emissionTex.empty()) {
            st.slots.emissionTex =
                loadTexSlot(st.params.emissionTex, usdMat.emissionTextureInfo, TextureColorSpace::SRGB, true);
        }
        if (st.slots.coatRoughnessTex == kUnboundTextureSlot && !st.params.coatRoughnessTex.empty()) {
            st.slots.coatRoughnessTex = loadTexSlot(st.params.coatRoughnessTex, usdMat.coatRoughnessTextureInfo,
                                                    TextureColorSpace::Linear, false);
        }
        if (st.slots.transmissionTex == kUnboundTextureSlot && !st.params.transmissionTex.empty()) {
            st.slots.transmissionTex = loadTexSlot(st.params.transmissionTex, usdMat.transmissionTextureInfo,
                                                   TextureColorSpace::Linear, false);
        }
        if (st.slots.opacityTex == kUnboundTextureSlot && !st.params.opacityTex.empty()) {
            st.slots.opacityTex =
                loadTexSlot(st.params.opacityTex, usdMat.opacityTextureInfo, TextureColorSpace::Linear, false);
        }

        recordActiveTexSlot(st.slots.baseColorTex, udimEntries, m_activeMaterialTexSlots);
        recordActiveTexSlot(st.slots.metallicTex, udimEntries, m_activeMaterialTexSlots);
        recordActiveTexSlot(st.slots.roughnessTex, udimEntries, m_activeMaterialTexSlots);
        recordActiveTexSlot(st.slots.normalTex, udimEntries, m_activeMaterialTexSlots);
        recordActiveTexSlot(st.slots.emissionTex, udimEntries, m_activeMaterialTexSlots);
        recordActiveTexSlot(st.slots.coatRoughnessTex, udimEntries, m_activeMaterialTexSlots);
        recordActiveTexSlot(st.slots.transmissionTex, udimEntries, m_activeMaterialTexSlots);
        recordActiveTexSlot(st.slots.opacityTex, udimEntries, m_activeMaterialTexSlots);

        GpuOpenPBRMaterial gpuMat =
            packGpuOpenPBRMaterial(st.params, st.slots, st.shaderPipelineId, static_cast<uint32_t>(i));

        // Propagate backlit translucent skylight vs dielectric glass vs binary alpha-cutout flags cleanly
        if (st.isBacklit) {
            gpuMat.flags.x |= kOpenPBRFlagBacklitTranslucent | kOpenPBRFlagThinWalled;
            gpuMat.flags.x &= ~(kOpenPBRFlagTransmissive | kOpenPBRFlagAlphaCutout);
        } else if (st.isDielectricGlass || st.params.transmissionWeight > 0.05f ||
                   st.slots.transmissionTex != kUnboundTextureSlot) {
            gpuMat.flags.x |= kOpenPBRFlagTransmissive;
            gpuMat.flags.x &= ~(kOpenPBRFlagAlphaCutout | kOpenPBRFlagBacklitTranslucent);
            if (st.params.thinWalled) {
                gpuMat.flags.x |= kOpenPBRFlagThinWalled;
            } else {
                gpuMat.flags.x &= ~kOpenPBRFlagThinWalled;
            }
        } else if (usdMat.isAlphaCutout || st.params.isAlphaCutout) {
            gpuMat.flags.x |= kOpenPBRFlagAlphaCutout;
            gpuMat.flags.x &= ~(kOpenPBRFlagTransmissive | kOpenPBRFlagBacklitTranslucent);
            const float thresh =
                (usdMat.opacityThreshold > 0.0f) ? usdMat.opacityThreshold : st.params.opacityThreshold;
            gpuMat.subsurfaceColorPad.a = std::clamp(thresh, 0.0f, 1.0f);
        }

        if (usdMat.useVertexColor) {
            gpuMat.flags.x |= kGiMatFlagUseVertexColor;
        }
        if (st.fuzzTintFromAlbedo) {
            gpuMat.flags.x |= kGiMatFlagFuzzTintAlbedo;
        }
        if (matIsBasisCurves[i] != 0u) {
            gpuMat.flags.x |= kGiMatFlagBasisCurves;
        }
        if (st.opaqueFabricRoughnessFloor > 0.0f && (gpuMat.flags.x & kOpenPBRFlagAlphaCutout) == 0u) {
            gpuMat.flags.x |= kGiMatFlagOpaqueFabric;
            gpuMat.subsurfaceColorPad.a = std::clamp(st.opaqueFabricRoughnessFloor, 0.45f, 1.0f);
        }

        // Pack per-slot UsdUVTexture channel swizzles (R=0, G=1, B=2, A=3) into flags.x bits 8..17
        gpuMat.flags.x |= (encodeUsdTexChannel(usdMat.metallicTextureInfo.channel) << kGiMatChanShiftMetallic);
        gpuMat.flags.x |= (encodeUsdTexChannel(usdMat.roughnessTextureInfo.channel) << kGiMatChanShiftRoughness);
        gpuMat.flags.x |= (encodeUsdTexChannel(usdMat.opacityTextureInfo.channel) << kGiMatChanShiftOpacity);
        gpuMat.flags.x |=
            (encodeUsdTexChannel(usdMat.coatRoughnessTextureInfo.channel) << kGiMatChanShiftCoatRoughness);
        gpuMat.flags.x |= (encodeUsdTexChannel(usdMat.transmissionTextureInfo.channel) << kGiMatChanShiftTransmission);

        const bool nonOpaque =
            st.isBacklit || st.isDielectricGlass || usdMat.isAlphaCutout || st.params.isAlphaCutout ||
            (gpuMat.specularAnisoTransWeightDepth.z > 0.05f) || (gpuMat.transmissionColorOpacity.a < 0.99f) ||
            (st.slots.opacityTex != kUnboundTextureSlot) || (st.slots.transmissionTex != kUnboundTextureSlot);
        m_materialNonOpaque.push_back(nonOpaque ? 1u : 0u);

        gpuMaterials.push_back(gpuMat);
    }

    m_defaultMaterialIndex = static_cast<uint32_t>(gpuMaterials.size());
    OpenPBRParams fallbackMat{};
    fallbackMat.baseColor = glm::vec3(0.72f, 0.72f, 0.74f);
    fallbackMat.specularRoughness = 0.45f;
    GpuOpenPBRMaterial fallbackGpu = packGpuOpenPBRMaterial(fallbackMat, {}, 0u, m_defaultMaterialIndex);
    fallbackGpu.flags.x |= kGiMatFlagUseVertexColor;
    gpuMaterials.push_back(fallbackGpu);
    m_materialNonOpaque.push_back(0u);

    m_materialCount = static_cast<uint32_t>(gpuMaterials.size());
    m_udimSetCount = static_cast<uint32_t>(udimEntries.size());
    m_udimTileCount = totalUdimTiles;
    if (m_udimSetCount > 0u) {
        SPDLOG_INFO("SceneGpuBridge: Uploaded {} UDIM texture sets ({} tiles, total resident textures={})",
                    m_udimSetCount, m_udimTileCount, m_textureManager.getTextureCount());
    }

    return uploadStorageBuffer(context, m_materialBuffer, gpuMaterials) &&
           uploadStorageBuffer(context, m_udimTableBuffer, udimEntries);
}

bool SceneGpuBridge::rebuildLights(VulkanContext& context, const Scene& scene) {
    const auto& sceneLights = scene.getLights();
    std::vector<GpuLight> gpuLights;
    gpuLights.reserve(sceneLights.size() + 2u);
    m_domeEnvTexSlot = -1;
    m_activeLightTexSlots.clear();

    bool foundDistantLight = false;
    float bestAreaLum = -1.0f;
    m_primaryLightToDir = glm::normalize(glm::vec3(0.55f, 0.78f, 0.42f));
    m_primaryLightColor = glm::vec3(3.0f, 2.88f, 2.64f);

    for (const auto& light : sceneLights) {
        GpuLight gl{};
        const uint32_t typeIdx = light.isCylinder ? 5u : static_cast<uint32_t>(light.type);
        const glm::vec3 emitDir =
            (glm::length(light.direction) > 1e-6f) ? glm::normalize(light.direction) : glm::vec3(0.0f, -1.0f, 0.0f);
        const float effIntensity = light.getPhysicalEffectiveIntensity();

        gl.positionType = glm::vec4(light.position, static_cast<float>(typeIdx));
        gl.directionIntensity = glm::vec4(emitDir, effIntensity);

        if (light.type == LightType::Distant && !foundDistantLight) {
            m_primaryLightToDir = glm::normalize(-emitDir);
            m_primaryLightColor = glm::max(light.color, glm::vec3(0.0f)) * effIntensity;
            foundDistantLight = true;
        } else if (!foundDistantLight && light.type != LightType::Dome) {
            const float lum =
                effIntensity * (0.2126f * light.color.r + 0.7152f * light.color.g + 0.0722f * light.color.b);
            if (lum > bestAreaLum) {
                bestAreaLum = lum;
                glm::vec3 toLight = light.position - m_sceneCenter;
                m_primaryLightToDir =
                    (glm::length(toLight) > 1e-4f) ? glm::normalize(toLight) : glm::normalize(-emitDir);
                m_primaryLightColor = glm::max(light.color, glm::vec3(0.0f)) * std::min(effIntensity, 8.0f);
            }
        }

        float param = 0.0f;
        const float area = light.getSurfaceArea();
        if (light.type == LightType::Distant) {
            param = glm::radians(std::max(light.angle, 0.05f));
        } else if (light.isCylinder || light.type == LightType::Sphere || light.type == LightType::Disk) {
            param = std::max(light.radius, 1e-3f);
        }

        int32_t envSlot = -1;
        if (!light.texturePath.empty()) {
            uint32_t loadedSlot = TextureManager::kInvalidSlot;
            if (const auto* mem = scene.findEmbeddedAsset(light.texturePath)) {
                TextureCreateParams tp{};
                tp.colorSpace = (light.type == LightType::Dome) ? TextureColorSpace::Linear : TextureColorSpace::SRGB;
                tp.generateMipmaps = true;
                tp.clampToEdgeV = (light.type == LightType::Dome);
                tp.flipVertically = (light.type != LightType::Dome);
                tp.addressModeU = vk::SamplerAddressMode::eRepeat;
                tp.addressModeV = (light.type == LightType::Dome) ? vk::SamplerAddressMode::eClampToEdge
                                                                  : vk::SamplerAddressMode::eRepeat;
                loadedSlot =
                    m_textureManager.loadTextureFromMemory(context, light.texturePath, mem->data(), mem->size(), tp);
            } else {
                loadedSlot = (light.type == LightType::Dome)
                                 ? m_textureManager.loadEnvironmentHDR(context, light.texturePath)
                                 : m_textureManager.loadTexture(context, light.texturePath);
            }
            if (loadedSlot != TextureManager::kInvalidSlot && loadedSlot < m_maxBindlessTextures) {
                envSlot = static_cast<int32_t>(loadedSlot);
                m_activeLightTexSlots.insert(loadedSlot);
                if (light.type == LightType::Dome) {
                    m_domeEnvTexSlot = envSlot;
                }
            }
        }

        uint32_t lightFlags = 0u;
        if (light.twoSided)
            lightFlags |= kGpuLightFlagTwoSided;
        if (light.treatAsPoint)
            lightFlags |= kGpuLightFlagTreatAsPoint;
        if (light.treatAsLine)
            lightFlags |= kGpuLightFlagTreatAsLine;
        const float shapingConeCos = (light.shapingConeAngle < 179.9f)
                                         ? std::cos(glm::radians(std::clamp(light.shapingConeAngle, 0.5f, 179.9f)))
                                         : -1.0f;

        gl.colorParam = glm::vec4(glm::max(light.color, glm::vec3(0.0f)), param);
        gl.tangentUWidth = glm::vec4(light.tangentU, std::max(light.width, 1e-3f));
        gl.tangentVHeight = glm::vec4(light.tangentV, std::max(light.height, 1e-3f));
        gl.extra =
            glm::vec4(light.normalize ? 1.0f : 0.0f, static_cast<float>(envSlot), area, light.twoSided ? 1.0f : 0.0f);
        // Pack rows of domeWorldToLocal (GLM column-major: M[col][row]) + shadowExcludeMask/flags/coneCos in .w
        const glm::mat3& M = light.domeWorldToLocal;
        gl.domeRotRow0 = glm::vec4(M[0][0], M[1][0], M[2][0], glm::uintBitsToFloat(light.shadowExcludeMask & 0xFFu));
        gl.domeRotRow1 = glm::vec4(M[0][1], M[1][1], M[2][1], glm::uintBitsToFloat(lightFlags));
        gl.domeRotRow2 = glm::vec4(M[0][2], M[1][2], M[2][2], shapingConeCos);
        gpuLights.push_back(gl);
    }

    if (gpuLights.empty()) {
        bool hasEmissive = false;
        for (const auto& m : scene.getMaterials()) {
            if (m.isEmissive()) {
                hasEmissive = true;
                break;
            }
        }
        if (!hasEmissive) {
            GpuLight key{};
            key.positionType = glm::vec4(0.0f, 0.0f, 0.0f, 0.0f); // Distant
            key.directionIntensity = glm::vec4(glm::normalize(glm::vec3(-0.6f, -0.8f, -0.5f)), 3.0f);
            key.colorParam = glm::vec4(1.0f, 0.97f, 0.92f, glm::radians(1.0f));
            key.extra = glm::vec4(1.0f, -1.0f, 1.0f, 0.0f); // normalize=true (spec-compliant UsdLux irradiance)
            key.domeRotRow0 = glm::vec4(1.0f, 0.0f, 0.0f, 0.0f);
            key.domeRotRow1 = glm::vec4(0.0f, 1.0f, 0.0f, 0.0f);
            key.domeRotRow2 = glm::vec4(0.0f, 0.0f, 1.0f, -1.0f);
            gpuLights.push_back(key);

            GpuLight dome{};
            dome.positionType = glm::vec4(0.0f, 0.0f, 0.0f, 4.0f); // Dome
            dome.directionIntensity = glm::vec4(0.0f, -1.0f, 0.0f, 0.45f);
            dome.colorParam = glm::vec4(0.45f, 0.52f, 0.62f, 0.0f);
            dome.extra = glm::vec4(0.0f, -1.0f, 1.0f, 0.0f);
            dome.domeRotRow0 = glm::vec4(1.0f, 0.0f, 0.0f, 0.0f);
            dome.domeRotRow1 = glm::vec4(0.0f, 1.0f, 0.0f, 0.0f);
            dome.domeRotRow2 = glm::vec4(0.0f, 0.0f, 1.0f, -1.0f);
            gpuLights.push_back(dome);
        }
    }

    const bool lightsDiffer = (gpuLights.size() != m_lastUploadedLights.size()) ||
                              (!gpuLights.empty() && std::memcmp(gpuLights.data(), m_lastUploadedLights.data(),
                                                                 gpuLights.size() * sizeof(GpuLight)) != 0);
    m_lightsChangedThisSync = lightsDiffer;
    m_lastUploadedLights = gpuLights;
    m_lightCount = static_cast<uint32_t>(gpuLights.size());
    return uploadStorageBuffer(context, m_lightBuffer, gpuLights);
}

bool SceneGpuBridge::rebuildPrototypesAndBLAS(VulkanContext& context, const Scene& scene) {
    // Destroy old TLAS & BLAS FIRST before destroying/re-allocating VBs/IBs (prevents 2x peak VRAM & dangling BDAs, P1-1)
    m_accelStructures.destroyTLAS(context);
    m_accelStructures.destroyAllBLAS(context);
    destroyPrototypes(context);
    if (m_gpuSkinner.isInitialized()) {
        m_gpuSkinner.clearMeshes(context);
    }
    m_pendingGpuSkinning = false;

    const auto& sceneProtos = scene.getPrototypes();
    if (sceneProtos.empty()) {
        return true;
    }

    const bool useRT = m_accelStructures.isRayTracingActive();
    const bool useBDA = context.supportsBufferDeviceAddress();
    const bool useGpuSkinning = (m_gpuSkinningEnabled || scene.isGpuSkinningEnabled()) && m_gpuSkinner.isInitialized();

    // Index GPU skinned & constant-topology dynamic geocache prototypes
    std::vector<bool> dynamicPrototypes(sceneProtos.size(), false);
    std::unordered_map<uint32_t, const GpuSkinnedMeshData*> skinnedProtoMap;
    for (size_t p = 0; p < sceneProtos.size(); ++p) {
        if (sceneProtos[p].isDynamicGeometry()) {
            dynamicPrototypes[p] = true;
        }
    }
    if (useGpuSkinning) {
        for (const auto& sm : scene.getGpuSkinnedMeshes()) {
            if (sm.prototypeId >= 0 && static_cast<size_t>(sm.prototypeId) < sceneProtos.size()) {
                const uint32_t pid = static_cast<uint32_t>(sm.prototypeId);
                if (!sm.restPositions.empty() && sm.jointIndices.size() == sm.restPositions.size() &&
                    sm.jointWeights.size() == sm.restPositions.size()) {
                    dynamicPrototypes[pid] = true;
                    skinnedProtoMap.emplace(pid, &sm);
                }
            }
        }
    }

    // Track whether any instance overrides a prototype with a non-opaque material (glass/cutout/backlit)
    // OR uses a multi-group / bit-7 shadowExcludeGroupMask requiring candidate-shader filtering.
    auto isMaterialNonOpaque = [&](int32_t matIdx) -> bool {
        if (matIdx < 0)
            return false;
        const size_t idx = static_cast<size_t>(matIdx);
        return idx < m_materialNonOpaque.size() && m_materialNonOpaque[idx] != 0u;
    };
    const auto& sceneMeshes = scene.getMeshes();
    std::vector<uint8_t> protoHasNonOpaqueInstanceOverride(sceneProtos.size(), 0u);
    for (const auto& inst : scene.getInstances()) {
        if (inst.prototypeId >= 0 && static_cast<size_t>(inst.prototypeId) < sceneProtos.size()) {
            const size_t pid = static_cast<size_t>(inst.prototypeId);
            const uint8_t exMask = inst.shadowExcludeGroupMask;
            const bool multiOrHighShadowMask =
                (exMask != 0u) && (((exMask & 0x80u) != 0u) || ((exMask & (exMask - 1u)) != 0u));
            if (isMaterialNonOpaque(inst.materialIndex) || multiOrHighShadowMask) {
                protoHasNonOpaqueInstanceOverride[pid] = 1u;
            } else if (inst.meshIndex < sceneMeshes.size()) {
                for (const auto& sm : sceneMeshes[inst.meshIndex].subMeshes) {
                    if (isMaterialNonOpaque(sm.materialIndex)) {
                        protoHasNonOpaqueInstanceOverride[pid] = 1u;
                        break;
                    }
                }
            }
        }
    }

    vk::BufferUsageFlags mergedVtxUsage = vk::BufferUsageFlagBits::eVertexBuffer |
                                          vk::BufferUsageFlagBits::eStorageBuffer |
                                          vk::BufferUsageFlagBits::eTransferDst;
    vk::BufferUsageFlags mergedIdxUsage = vk::BufferUsageFlagBits::eIndexBuffer |
                                          vk::BufferUsageFlagBits::eStorageBuffer |
                                          vk::BufferUsageFlagBits::eTransferDst;
    vk::BufferUsageFlags dynamicVtxUsage =
        vk::BufferUsageFlagBits::eVertexBuffer | vk::BufferUsageFlagBits::eStorageBuffer |
        vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eTransferSrc;
    if (useBDA) {
        mergedVtxUsage |= vk::BufferUsageFlagBits::eShaderDeviceAddress;
        mergedIdxUsage |= vk::BufferUsageFlagBits::eShaderDeviceAddress;
        dynamicVtxUsage |= vk::BufferUsageFlagBits::eShaderDeviceAddress;
    }
    if (useRT) {
        mergedVtxUsage |= vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR;
        mergedIdxUsage |= vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR;
        dynamicVtxUsage |= vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR;
    }

    // Pre-size unified CPU staging vectors to avoid reallocation fragmentation on production scenes
    size_t totalVertsReserve = 0u;
    size_t totalIndicesReserve = 0u;
    size_t totalPrevDynamicPosReserve = 0u;
    for (size_t p = 0; p < sceneProtos.size(); ++p) {
        const auto& mesh = sceneProtos[p];
        if (!mesh.getVertices().empty() && mesh.getIndices().size() >= 3u) {
            totalVertsReserve += mesh.getVertices().size();
            totalIndicesReserve += mesh.getIndices().size();
            if (mesh.isDynamicGeometry() && skinnedProtoMap.find(static_cast<uint32_t>(p)) == skinnedProtoMap.end()) {
                totalPrevDynamicPosReserve += mesh.getVertices().size();
            }
        }
    }

    m_prototypes.resize(sceneProtos.size());
    std::vector<std::vector<BlasSubMeshBuildInput>> blasInputs(sceneProtos.size());
    std::vector<GpuVertex> mergedVerts;
    std::vector<uint32_t> mergedIndices;
    mergedVerts.reserve(totalVertsReserve);
    mergedIndices.reserve(totalIndicesReserve);
    m_prevDynamicPosCpu.reserve(totalPrevDynamicPosReserve);
    m_prototypeTriangleCount = 0u;

    for (size_t p = 0; p < sceneProtos.size(); ++p) {
        const Mesh& mesh = sceneProtos[p];
        const auto& verts = mesh.getVertices();
        const auto& indices = mesh.getIndices();
        if (verts.empty() || indices.size() < 3u) {
            continue;
        }

        const auto& normals = mesh.getNormals();
        const auto& tangents = mesh.getTangents();
        const auto& uvs = mesh.getUVs();
        const auto& colors = mesh.getColors();
        const auto& halfWidths = mesh.getCurveHalfWidths();

        const GpuSkinnedMeshData* skelData = nullptr;
        if (auto it = skinnedProtoMap.find(static_cast<uint32_t>(p)); it != skinnedProtoMap.end()) {
            if (it->second->restPositions.size() == verts.size()) {
                skelData = it->second;
            }
        }

        auto& gp = m_prototypes[p];
        gp.vertexCount = static_cast<uint32_t>(verts.size());
        gp.indexCount = static_cast<uint32_t>(indices.size());
        gp.mergedVertexOffset = static_cast<uint32_t>(mergedVerts.size());
        gp.mergedIndexOffset = static_cast<uint32_t>(mergedIndices.size());
        gp.isDynamic = (skelData != nullptr);
        gp.isDynamicGeocache = mesh.isDynamicGeometry() && (skelData == nullptr);

        const size_t baseMergedVtx = mergedVerts.size();
        mergedVerts.resize(baseMergedVtx + verts.size());
        for (size_t v = 0; v < verts.size(); ++v) {
            const glm::vec3 pos = skelData ? skelData->restPositions[v] : verts[v];
            const glm::vec3 nrm = (skelData && v < skelData->restNormals.size())
                                      ? skelData->restNormals[v]
                                      : ((v < normals.size()) ? normals[v] : glm::vec3(0.0f, 1.0f, 0.0f));
            const glm::vec4 tan = (skelData && v < skelData->restTangents.size())
                                      ? skelData->restTangents[v]
                                      : ((v < tangents.size()) ? tangents[v] : glm::vec4(1.0f, 0.0f, 0.0f, 1.0f));
            const glm::vec2 uv = (v < uvs.size()) ? uvs[v] : glm::vec2(0.0f, 0.0f);
            const glm::vec3 col = (v < colors.size()) ? colors[v] : glm::vec3(1.0f, 1.0f, 1.0f);
            const float halfW = (v < halfWidths.size()) ? halfWidths[v] : 0.0f;

            GpuVertex& dst = mergedVerts[baseMergedVtx + v];
            dst.posU = glm::vec4(pos, uv.x);
            dst.normalV = glm::vec4(nrm, uv.y);
            dst.tangent = tan;
            dst.colorPad = glm::vec4(col, halfW);
        }
        mergedIndices.insert(mergedIndices.end(), indices.begin(), indices.end());

        // Filter out degenerate submeshes (< 3 indices) so gp.subMeshes, gpuSubMeshRefs, and BLAS geomId stay 1:1!
        gp.subMeshes.clear();
        const auto& rawSubs = mesh.getSubMeshes();
        if (rawSubs.empty()) {
            SubMesh whole{};
            whole.indexOffset = 0;
            whole.indexCount = gp.indexCount;
            whole.materialIndex = mesh.getMaterialIndex();
            whole.name = "default";
            gp.subMeshes.push_back(whole);
        } else {
            gp.subMeshes.reserve(rawSubs.size());
            for (const auto& sm : rawSubs) {
                if (sm.indexCount >= 3u) {
                    gp.subMeshes.push_back(sm);
                }
            }
        }
        if (gp.subMeshes.empty()) {
            continue;
        }
        gp.valid = true;
        m_prototypeTriangleCount += static_cast<uint64_t>(gp.indexCount / 3u);

        // Snapshot initial vec4(localPos, signedHalfWidth) slice for dynamic geocache/curve motion vectors
        if (gp.isDynamicGeocache && useBDA) {
            gp.prevPosSliceOffset = static_cast<uint32_t>(m_prevDynamicPosCpu.size());
            gp.hasDynamicMotion = false;
            const size_t basePrev = m_prevDynamicPosCpu.size();
            m_prevDynamicPosCpu.resize(basePrev + verts.size());
            for (size_t v = 0; v < verts.size(); ++v) {
                const float halfW = (v < halfWidths.size()) ? halfWidths[v] : 0.0f;
                m_prevDynamicPosCpu[basePrev + v] = glm::vec4(verts[v], halfW);
            }
        }

        // Allocate a dedicated vertex buffer ONLY for dynamic GPU-skinned prototypes (zero static duplication!)
        if (skelData) {
            const vk::DeviceSize vBytes = sizeof(GpuVertex) * verts.size();
            if (!gp.vertexBuffer.createVma(context, vBytes, dynamicVtxUsage, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE) ||
                !gp.vertexBuffer.uploadViaStaging(context, &mergedVerts[baseMergedVtx], vBytes, 0)) {
                SPDLOG_ERROR("SceneGpuBridge: Failed to upload dynamic skinned vertex buffer for prototype {}", p);
                return false;
            }
            const std::vector<GpuVertex> restVerts(mergedVerts.begin() + static_cast<std::ptrdiff_t>(baseMergedVtx),
                                                   mergedVerts.end());
            const uint32_t maxJoints =
                std::max<uint32_t>(256u, static_cast<uint32_t>(skelData->skinningMatrices.size()));
            if (m_gpuSkinner.registerSkinnedMesh(context, static_cast<uint32_t>(p), restVerts, skelData->jointIndices,
                                                 skelData->jointWeights, gp.vertexBuffer.getBuffer(), maxJoints)) {
                if (!skelData->skinningMatrices.empty()) {
                    for (uint32_t f = 0u; f < 2u; ++f) {
                        m_gpuSkinner.uploadJointMatrices(context, static_cast<uint32_t>(p), skelData->skinningMatrices,
                                                         f);
                    }
                }
                m_pendingGpuSkinning = true;
            }
        }
    }

    if (mergedVerts.empty() || mergedIndices.empty()) {
        m_accelStructures.destroyAllBLAS(context);
        return true;
    }

    // Upload ONE unified scene vertex buffer & index buffer (50% static geometry VRAM reduction!)
    const vk::DeviceSize mvBytes = sizeof(GpuVertex) * mergedVerts.size();
    const vk::DeviceSize miBytes = sizeof(uint32_t) * mergedIndices.size();
    if (!m_mergedVertexBuffer.createVma(context, mvBytes, mergedVtxUsage, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE) ||
        !m_mergedVertexBuffer.uploadViaStaging(context, mergedVerts.data(), mvBytes, 0)) {
        SPDLOG_ERROR("SceneGpuBridge: Failed to upload unified scene vertex buffer ({} bytes)",
                     static_cast<uint64_t>(mvBytes));
        return false;
    }
    if (!m_mergedIndexBuffer.createVma(context, miBytes, mergedIdxUsage, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE) ||
        !m_mergedIndexBuffer.uploadViaStaging(context, mergedIndices.data(), miBytes, 0)) {
        SPDLOG_ERROR("SceneGpuBridge: Failed to upload unified scene index buffer ({} bytes)",
                     static_cast<uint64_t>(miBytes));
        return false;
    }
    m_mergedVertexCount = static_cast<uint32_t>(mergedVerts.size());
    m_mergedIndexCount = static_cast<uint32_t>(mergedIndices.size());

    // Allocate compact device-local previous-frame position BDA buffer ONLY for dynamic geocaches/curves (0 B on static scenes!)
    if (useBDA && !m_prevDynamicPosCpu.empty()) {
        const vk::DeviceSize prevBytes = sizeof(glm::vec4) * m_prevDynamicPosCpu.size();
        const vk::BufferUsageFlags prevPosUsage = vk::BufferUsageFlagBits::eStorageBuffer |
                                                  vk::BufferUsageFlagBits::eTransferDst |
                                                  vk::BufferUsageFlagBits::eShaderDeviceAddress;
        if (!m_prevDynamicPosBuffer.createVma(context, prevBytes, prevPosUsage, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE) ||
            !m_prevDynamicPosBuffer.uploadViaStaging(context, m_prevDynamicPosCpu.data(), prevBytes, 0)) {
            SPDLOG_ERROR("SceneGpuBridge: Failed to upload previous dynamic position buffer ({} bytes)",
                         static_cast<uint64_t>(prevBytes));
            m_prevDynamicPosBuffer.cleanup(context);
            m_prevDynamicPosCpu.clear();
            m_prevDynamicPosCpu.shrink_to_fit();
            m_prevDynamicPosCount = 0;
        } else {
            m_prevDynamicPosCount = static_cast<uint32_t>(m_prevDynamicPosCpu.size());
        }
    } else {
        m_prevDynamicPosCpu.clear();
        m_prevDynamicPosCpu.shrink_to_fit();
        m_prevDynamicPosCount = 0;
    }

    // Release temporary CPU staging copies immediately before BLAS construction
    mergedVerts.clear();
    mergedVerts.shrink_to_fit();
    mergedIndices.clear();
    mergedIndices.shrink_to_fit();

    const vk::DeviceAddress mergedVertexBDA = useBDA ? m_mergedVertexBuffer.getDeviceAddress(context) : 0;
    const vk::DeviceAddress mergedIndexBDA = useBDA ? m_mergedIndexBuffer.getDeviceAddress(context) : 0;
    const vk::DeviceAddress prevDynamicPosBDA =
        (useBDA && m_prevDynamicPosBuffer.isInitialized()) ? m_prevDynamicPosBuffer.getDeviceAddress(context) : 0;

    // Assign slice BDAs & assemble BLAS build inputs directly referencing the unified buffers
    for (size_t p = 0; p < m_prototypes.size(); ++p) {
        auto& gp = m_prototypes[p];
        if (!gp.valid) {
            continue;
        }
        if (gp.isDynamic && gp.vertexBuffer.isInitialized()) {
            gp.vertexBDA = useBDA ? gp.vertexBuffer.getDeviceAddress(context) : 0;
        } else {
            gp.vertexBDA =
                useBDA ? (mergedVertexBDA + static_cast<vk::DeviceAddress>(gp.mergedVertexOffset) * sizeof(GpuVertex))
                       : 0;
        }
        gp.indexBDA =
            useBDA ? (mergedIndexBDA + static_cast<vk::DeviceAddress>(gp.mergedIndexOffset) * sizeof(uint32_t)) : 0;
        if (gp.isDynamicGeocache && prevDynamicPosBDA != 0u &&
            static_cast<size_t>(gp.prevPosSliceOffset) + gp.vertexCount <= m_prevDynamicPosCount) {
            gp.prevPosBDA =
                prevDynamicPosBDA + static_cast<vk::DeviceAddress>(gp.prevPosSliceOffset) * sizeof(glm::vec4);
        } else {
            gp.prevPosBDA = 0;
        }
        gp.hasDynamicMotion = false;

        if (useRT) {
            blasInputs[p].reserve(gp.subMeshes.size());
            const bool protoInstNonOpaque = (protoHasNonOpaqueInstanceOverride[p] != 0u);
            // Mark BasisCurves BLAS geometries non-opaque so rayQueryProceedEXT visits curve candidates
            // via the zero-texture fast path (< 1.5 cm curve-on-mesh acne skip, Issue #5B-1).
            const bool isBasisCurvesProto = sceneProtos[p].isBasisCurves();
            for (const auto& sm : gp.subMeshes) {
                const bool subNonOpaque = protoInstNonOpaque || isMaterialNonOpaque(sm.materialIndex);
                BlasSubMeshBuildInput bi{};
                bi.vertexBufferAddress = gp.vertexBDA;
                bi.indexBufferAddress = gp.indexBDA;
                bi.vertexCount = gp.vertexCount;
                bi.vertexStride = sizeof(GpuVertex);
                bi.indexOffset = sm.indexOffset;
                bi.indexCount = sm.indexCount;
                bi.opaque = !subNonOpaque && !isBasisCurvesProto;
                bi.allowUpdate = dynamicPrototypes[p];
                blasInputs[p].push_back(bi);
            }
        }
    }

    if (useRT) {
        return m_accelStructures.buildAllBLAS(context, blasInputs, dynamicPrototypes);
    }
    return true;
}

bool SceneGpuBridge::updateDynamicGeocacheVerticesAndBLAS(VulkanContext& context, const Scene& scene,
                                                          const std::vector<uint32_t>& dirtyProtoIds) {
    for (auto& proto : m_prototypes) {
        proto.hasDynamicMotion = false;
    }
    m_hasDynamicMotion = false;

    if (dirtyProtoIds.empty()) {
        return true;
    }
    if (!m_mergedVertexBuffer.isInitialized()) {
        return false;
    }

    const auto& sceneProtos = scene.getPrototypes();
    if (sceneProtos.size() != m_prototypes.size()) {
        return false;
    }

    const bool canCopyPrev = m_prevDynamicPosBuffer.isInitialized() && !m_prevDynamicPosCpu.empty();

    struct DirtySlice {
        uint32_t protoId = 0u;
        vk::DeviceSize vertSrcOffset = 0u;
        vk::DeviceSize vertDstOffset = 0u;
        vk::DeviceSize vertByteSize = 0u;
        vk::DeviceSize prevSrcOffset = 0u;
        vk::DeviceSize prevDstOffset = 0u;
        vk::DeviceSize prevByteSize = 0u;
        uint32_t prevSliceOff = 0u;
        uint32_t vertexCount = 0u;
        bool hasPrevCopy = false;
    };

    std::vector<DirtySlice> slices;
    slices.reserve(dirtyProtoIds.size());
    std::unordered_set<uint32_t> seenPids;
    seenPids.reserve(dirtyProtoIds.size());
    vk::DeviceSize totalStagingBytes = 0u;

    for (uint32_t pid : dirtyProtoIds) {
        if (!seenPids.insert(pid).second) {
            continue;
        }
        if (pid >= m_prototypes.size() || pid >= sceneProtos.size()) {
            return false;
        }
        const auto& gp = m_prototypes[pid];
        const auto& mesh = sceneProtos[pid];
        if (!gp.valid || gp.isDynamic) {
            continue;
        }
        if (!gp.isDynamicGeocache || mesh.getVertices().size() != gp.vertexCount ||
            mesh.getIndices().size() != gp.indexCount) {
            return false; // Topology changed -> trigger safe full rebuild
        }

        DirtySlice ds{};
        ds.protoId = pid;
        ds.vertexCount = gp.vertexCount;
        ds.vertSrcOffset = totalStagingBytes;
        ds.vertDstOffset = static_cast<vk::DeviceSize>(gp.mergedVertexOffset) * sizeof(GpuVertex);
        ds.vertByteSize = static_cast<vk::DeviceSize>(gp.vertexCount) * sizeof(GpuVertex);
        totalStagingBytes += ds.vertByteSize;

        if (canCopyPrev && gp.prevPosBDA != 0u &&
            static_cast<size_t>(gp.prevPosSliceOffset) + gp.vertexCount <= m_prevDynamicPosCpu.size()) {
            ds.hasPrevCopy = true;
            ds.prevSliceOff = gp.prevPosSliceOffset;
            ds.prevSrcOffset = totalStagingBytes;
            ds.prevDstOffset = static_cast<vk::DeviceSize>(gp.prevPosSliceOffset) * sizeof(glm::vec4);
            ds.prevByteSize = static_cast<vk::DeviceSize>(gp.vertexCount) * sizeof(glm::vec4);
            totalStagingBytes += ds.prevByteSize;
        }

        slices.push_back(ds);
    }

    if (slices.empty() || totalStagingBytes == 0u) {
        return true;
    }

    if (!m_dynamicVertexStagingBuffer.isInitialized() || m_dynamicVertexStagingBuffer.getSize() < totalStagingBytes) {
        m_dynamicVertexStagingBuffer.cleanup(context);
        const vk::DeviceSize allocBytes = std::max<vk::DeviceSize>(totalStagingBytes, 64u * 1024u);
        if (!m_dynamicVertexStagingBuffer.createVma(
                context, allocBytes, vk::BufferUsageFlagBits::eTransferSrc, VMA_MEMORY_USAGE_AUTO,
                VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                vk::MemoryPropertyFlagBits::eHostVisible)) {
            SPDLOG_ERROR("SceneGpuBridge: Failed to create dynamic geocache staging buffer ({} bytes)",
                         static_cast<uint64_t>(allocBytes));
            return false;
        }
    }

    VmaAllocationInfo sInfo{};
    vmaGetAllocationInfo(context.getVmaAllocator(), m_dynamicVertexStagingBuffer.getAllocation(), &sInfo);
    auto* mappedBytes = static_cast<uint8_t*>(sInfo.pMappedData);
    if (!mappedBytes) {
        return false;
    }

    std::vector<vk::BufferCopy> vertCopyRegions;
    std::vector<vk::BufferCopy> prevCopyRegions;
    vertCopyRegions.reserve(slices.size());
    prevCopyRegions.reserve(slices.size());

    for (const auto& slice : slices) {
        const Mesh& mesh = sceneProtos[slice.protoId];
        const auto& verts = mesh.getVertices();
        const auto& normals = mesh.getNormals();
        const auto& tangents = mesh.getTangents();
        const auto& uvs = mesh.getUVs();
        const auto& colors = mesh.getColors();
        const auto& halfWidths = mesh.getCurveHalfWidths();

        // Stage previous-frame vec4(pos, halfWidth) BEFORE overwriting CPU mirror with current frame
        if (slice.hasPrevCopy) {
            std::memcpy(mappedBytes + slice.prevSrcOffset, m_prevDynamicPosCpu.data() + slice.prevSliceOff,
                        static_cast<size_t>(slice.prevByteSize));
            prevCopyRegions.emplace_back(slice.prevSrcOffset, slice.prevDstOffset, slice.prevByteSize);
        }

        auto* dstVerts = reinterpret_cast<GpuVertex*>(mappedBytes + slice.vertSrcOffset);
        glm::vec4* cpuMirror = slice.hasPrevCopy ? (m_prevDynamicPosCpu.data() + slice.prevSliceOff) : nullptr;
        for (uint32_t v = 0; v < slice.vertexCount; ++v) {
            const glm::vec3 pos = verts[v];
            const glm::vec3 nrm = (v < normals.size()) ? normals[v] : glm::vec3(0.0f, 1.0f, 0.0f);
            const glm::vec4 tan = (v < tangents.size()) ? tangents[v] : glm::vec4(1.0f, 0.0f, 0.0f, 1.0f);
            const glm::vec2 uv = (v < uvs.size()) ? uvs[v] : glm::vec2(0.0f, 0.0f);
            const glm::vec3 col = (v < colors.size()) ? colors[v] : glm::vec3(1.0f, 1.0f, 1.0f);
            const float halfW = (v < halfWidths.size()) ? halfWidths[v] : 0.0f;

            dstVerts[v].posU = glm::vec4(pos, uv.x);
            dstVerts[v].normalV = glm::vec4(nrm, uv.y);
            dstVerts[v].tangent = tan;
            dstVerts[v].colorPad = glm::vec4(col, halfW);
            if (cpuMirror) {
                cpuMirror[v] = glm::vec4(pos, halfW);
            }
        }

        vertCopyRegions.emplace_back(slice.vertSrcOffset, slice.vertDstOffset, slice.vertByteSize);
    }

    (void)vmaFlushAllocation(context.getVmaAllocator(), m_dynamicVertexStagingBuffer.getAllocation(), 0,
                             totalStagingBytes);

    auto cmdScope = context.acquireSingleTimeCommands();
    if (!cmdScope) {
        return false;
    }
    vk::CommandBuffer cmd = cmdScope.get();

    cmd.copyBuffer(m_dynamicVertexStagingBuffer.getBuffer(), m_mergedVertexBuffer.getBuffer(),
                   static_cast<uint32_t>(vertCopyRegions.size()), vertCopyRegions.data());
    if (!prevCopyRegions.empty()) {
        cmd.copyBuffer(m_dynamicVertexStagingBuffer.getBuffer(), m_prevDynamicPosBuffer.getBuffer(),
                       static_cast<uint32_t>(prevCopyRegions.size()), prevCopyRegions.data());
    }

    const bool useRT = m_accelStructures.isRayTracingActive();
    vk::MemoryBarrier copyBarrier{};
    copyBarrier.setSrcAccessMask(vk::AccessFlagBits::eTransferWrite);
    vk::AccessFlags dstAccess = vk::AccessFlagBits::eVertexAttributeRead | vk::AccessFlagBits::eShaderRead;
    vk::PipelineStageFlags dstStage =
        vk::PipelineStageFlagBits::eVertexInput | vk::PipelineStageFlagBits::eVertexShader |
        vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eFragmentShader;
    if (useRT) {
        dstAccess |= vk::AccessFlagBits::eAccelerationStructureReadKHR;
        dstStage |= vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR;
    }
    copyBarrier.setDstAccessMask(dstAccess);
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, dstStage, {}, 1, &copyBarrier, 0, nullptr, 0, nullptr);

    if (useRT) {
        for (const auto& slice : slices) {
            if (m_accelStructures.isPrototypeDynamic(slice.protoId)) {
                (void)m_accelStructures.refitPrototypeBLAS(cmd, slice.protoId);
            }
        }
    }

    if (!cmdScope.submitAndWait()) {
        return false;
    }

    for (const auto& slice : slices) {
        if (slice.hasPrevCopy) {
            m_prototypes[slice.protoId].hasDynamicMotion = true;
            m_hasDynamicMotion = true;
        }
    }
    return true;
}

bool SceneGpuBridge::rebuildInstancesAndTLAS(VulkanContext& context, const Scene& scene) {
    const auto& instances = scene.getInstances();
    const auto& meshes = scene.getMeshes();

    std::vector<GpuInstanceData> gpuInstances;
    std::vector<GpuSubMeshRef> gpuSubMeshRefs;
    std::vector<TlasInstanceInput> tlasInputs;
    m_drawCommands.clear();
    m_gpuToSceneInstanceIdx.clear();
    m_sceneToGpuInstanceIdx.assign(instances.size(), UINT32_MAX);

    gpuInstances.reserve(instances.size());
    tlasInputs.reserve(instances.size());
    m_gpuToSceneInstanceIdx.reserve(instances.size());

    auto resolveMatIndex = [&](int32_t idx) -> uint32_t {
        if (idx >= 0 && static_cast<uint32_t>(idx) < m_defaultMaterialIndex) {
            return static_cast<uint32_t>(idx);
        }
        return m_defaultMaterialIndex;
    };

    bool anyTransformMotion = false;

    for (size_t i = 0; i < instances.size(); ++i) {
        const SceneInstance& inst = instances[i];
        if (!inst.visible) {
            continue;
        }
        if (inst.prototypeId < 0 || static_cast<size_t>(inst.prototypeId) >= m_prototypes.size()) {
            continue;
        }
        const GpuPrototypeMesh& proto = m_prototypes[static_cast<size_t>(inst.prototypeId)];
        if (!proto.valid || proto.subMeshes.empty()) {
            continue;
        }

        const uint32_t gpuInstId = static_cast<uint32_t>(gpuInstances.size());
        const uint32_t submeshOffset = static_cast<uint32_t>(gpuSubMeshRefs.size());

        std::vector<const SubMesh*> filteredInstSubMeshes;
        if (inst.meshIndex < meshes.size() && !meshes[inst.meshIndex].subMeshes.empty()) {
            filteredInstSubMeshes.reserve(meshes[inst.meshIndex].subMeshes.size());
            for (const auto& sm : meshes[inst.meshIndex].subMeshes) {
                if (sm.indexCount >= 3u) {
                    filteredInstSubMeshes.push_back(&sm);
                }
            }
        }
        const bool hasMatchingInstSubs = (filteredInstSubMeshes.size() == proto.subMeshes.size());

        const bool validBounds = inst.worldBounds.isValid();
        const glm::vec3 bMin = validBounds ? inst.worldBounds.getMin() : glm::vec3(0.0f);
        const glm::vec3 bMax = validBounds ? inst.worldBounds.getMax() : glm::vec3(0.0f);

        uint32_t emittedSubMeshes = 0;
        bool hasNonOpaqueSubMaterial = false;
        for (size_t s = 0; s < proto.subMeshes.size(); ++s) {
            const SubMesh& pSm = proto.subMeshes[s];
            int32_t rawMat = pSm.materialIndex;
            if (hasMatchingInstSubs && filteredInstSubMeshes[s]->materialIndex >= 0) {
                rawMat = filteredInstSubMeshes[s]->materialIndex;
            } else if (rawMat < 0 && inst.materialIndex >= 0) {
                rawMat = inst.materialIndex;
            }
            const uint32_t matIdx = resolveMatIndex(rawMat);
            if (matIdx < m_materialNonOpaque.size() && m_materialNonOpaque[matIdx] != 0u) {
                hasNonOpaqueSubMaterial = true;
            }
            const uint32_t subRefIndex = static_cast<uint32_t>(gpuSubMeshRefs.size());

            GpuSubMeshRef ref{};
            ref.vertexBDA = proto.vertexBDA;
            ref.indexBDA = proto.indexBDA;
            ref.indexOffset = pSm.indexOffset;
            ref.indexCount = pSm.indexCount;
            ref.materialIndex = matIdx;
            // Bit 0: isEmissive; Bits 1..31: gpuInstId for indirect multi-draw lookup in gbuffer.vert
            ref.flags = (gpuInstId << 1u) | (inst.isEmissive ? 1u : 0u);
            gpuSubMeshRefs.push_back(ref);

            DrawSubMeshCommand cmd{};
            cmd.prototypeId = static_cast<uint32_t>(inst.prototypeId);
            cmd.instanceId = gpuInstId;
            cmd.subMeshRefIndex = subRefIndex;
            cmd.indexOffset = pSm.indexOffset;
            cmd.indexCount = pSm.indexCount;
            cmd.materialIndex = matIdx;
            cmd.worldBoundsMin = bMin;
            cmd.worldBoundsMax = bMax;
            cmd.hasValidBounds = validBounds;
            cmd.isSkinned = inst.isSkinned;
            m_drawCommands.push_back(cmd);

            ++emittedSubMeshes;
        }

        if (emittedSubMeshes == 0) {
            continue;
        }

        const uint32_t instFlags = (static_cast<uint32_t>(inst.shadowExcludeGroupMask) << 8u) |
                                   (hasNonOpaqueSubMaterial ? kGpuInstFlagNonOpaqueMaterial : 0u) |
                                   (inst.isBasisCurves ? kGpuInstFlagBasisCurves : 0u) |
                                   (inst.isEmissive ? kGpuInstFlagEmissive : 0u);
        glm::uvec4 prevVertMeta(0u, 0u, proto.mergedVertexOffset, proto.vertexCount);
        if (proto.hasDynamicMotion && proto.prevPosBDA != 0u) {
            const uint64_t prevBda = static_cast<uint64_t>(proto.prevPosBDA);
            prevVertMeta.x = static_cast<uint32_t>(prevBda & 0xFFFFFFFFull);
            prevVertMeta.y = static_cast<uint32_t>(prevBda >> 32u);
        }
        GpuInstanceData gi{};
        gi.model = inst.transform;
        gi.prevModel = inst.prevTransform;
        gi.meta = glm::uvec4(static_cast<uint32_t>(inst.prototypeId), submeshOffset, emittedSubMeshes, instFlags);
        gi.prevVertMeta = prevVertMeta;
        if (!anyTransformMotion && gpuMatricesDiffer(gi.prevModel, gi.model)) {
            anyTransformMotion = true;
        }
        gpuInstances.push_back(gi);
        m_gpuToSceneInstanceIdx.push_back(static_cast<uint32_t>(i));
        m_sceneToGpuInstanceIdx[i] = gpuInstId;

        // Hardware TLAS 8-bit cull mask matching gi_rt_helpers.glsl:
        //  - Normal instances (exMask == 0): mask = 0x80u (always hit by shadow cullMask 0x80 | (~lightEx & 0x7F))
        //  - Single-group bits 0..6: mask = exMask (hardware-skipped at full opaque speed for excluded lights!)
        //  - Multi-group or bit 7: mask = 0x80u (BLAS marked non-opaque so candidate shader evaluates exact 8-bit mask)
        const uint8_t exMask = inst.shadowExcludeGroupMask;
        const bool singleHardwareGroup = (exMask != 0u) && ((exMask & 0x80u) == 0u) && ((exMask & (exMask - 1u)) == 0u);
        TlasInstanceInput ti{};
        ti.transform = inst.transform;
        ti.instanceCustomIndex = gpuInstId;
        ti.blasIndex = static_cast<uint32_t>(inst.prototypeId);
        ti.mask = singleHardwareGroup ? exMask : 0x80u;
        tlasInputs.push_back(ti);
    }

    m_instanceCount = static_cast<uint32_t>(gpuInstances.size());
    m_hasTransformMotion = anyTransformMotion;
    m_gpuInstancesCpu = gpuInstances;
    ++m_instanceMappingRevision;
    m_totalTriangleCount = 0u;
    for (const auto& dc : m_drawCommands) {
        m_totalTriangleCount += static_cast<uint64_t>(dc.indexCount / 3u);
    }

    if (!uploadStorageBuffer(context, m_instanceBuffer, gpuInstances) ||
        !uploadStorageBuffer(context, m_subMeshRefBuffer, gpuSubMeshRefs)) {
        return false;
    }

    if (m_accelStructures.isRayTracingActive()) {
        ++m_tlasBuildCount;
        return m_accelStructures.buildTLAS(context, tlasInputs);
    }
    return true;
}

bool SceneGpuBridge::flushRestingMotionVectors(VulkanContext& context, bool& outBufferRecreated) {
    outBufferRecreated = false;
    for (auto& proto : m_prototypes) {
        proto.hasDynamicMotion = false;
    }
    for (auto& gi : m_gpuInstancesCpu) {
        gi.prevModel = gi.model;
        gi.prevVertMeta.x = 0u;
        gi.prevVertMeta.y = 0u;
    }

    const vk::Buffer prevBuf = m_instanceBuffer.getBuffer();
    bool ok = true;
    if (!m_gpuInstancesCpu.empty()) {
        ok = uploadStorageBuffer(context, m_instanceBuffer, m_gpuInstancesCpu);
        outBufferRecreated = (m_instanceBuffer.getBuffer() != prevBuf);
    }

    m_hasDynamicMotion = false;
    m_hasTransformMotion = false;
    ++m_motionFlushCount;
    return ok;
}

bool SceneGpuBridge::rebuildVolumes(VulkanContext& context, const Scene& scene) {
    destroyVolumes(context);

    const auto& sceneVolumes = scene.getVolumes();
    if (sceneVolumes.empty()) {
        return true;
    }

    m_volumes.reserve(sceneVolumes.size());
    for (const auto& vol : sceneVolumes) {
        if (!vol.isValid()) {
            continue;
        }
        auto pass = std::make_unique<VolumetricPass>();
        if (!pass->initialize(context)) {
            SPDLOG_ERROR("SceneGpuBridge: Failed to initialize VolumetricPass for '{}'", vol.primPath);
            return false;
        }
        if (!pass->uploadVolumeData(context, vol.dimX, vol.dimY, vol.dimZ, vol.densityGrid, vol.emissionGrid,
                                    vol.worldBounds.getMin(), vol.worldBounds.getMax())) {
            SPDLOG_ERROR("SceneGpuBridge: Failed to upload 3D volume '{}'", vol.primPath);
            pass->cleanup(context);
            return false;
        }
        pass->setSettings(makeVolumetricSettings(vol));

        GpuVolumeEntry entry{};
        entry.pass = std::move(pass);
        entry.primPath = vol.primPath;
        entry.visible = vol.visible;
        m_volumes.push_back(std::move(entry));

        SPDLOG_INFO("SceneGpuBridge: Uploaded 3D volume '{}' ({}x{}x{}, visible={})", vol.primPath, vol.dimX, vol.dimY,
                    vol.dimZ, vol.visible ? "true" : "false");
    }
    return true;
}

void SceneGpuBridge::updateVolumeTransforms(const Scene& scene) {
    const auto& sceneVolumes = scene.getVolumes();
    for (auto& entry : m_volumes) {
        if (!entry.pass) {
            continue;
        }
        for (const auto& vol : sceneVolumes) {
            if (vol.primPath == entry.primPath) {
                entry.visible = vol.visible;
                if (vol.worldBounds.isValid()) {
                    entry.pass->setWorldBounds(vol.worldBounds.getMin(), vol.worldBounds.getMax());
                }
                entry.pass->setSettings(makeVolumetricSettings(vol));
                break;
            }
        }
    }
}

std::optional<uint32_t> SceneGpuBridge::mapGpuInstanceToSceneIndex(uint32_t gpuInstId) const {
    if (gpuInstId < m_gpuToSceneInstanceIdx.size()) {
        return m_gpuToSceneInstanceIdx[gpuInstId];
    }
    return std::nullopt;
}

std::optional<uint32_t> SceneGpuBridge::mapSceneIndexToGpuInstance(uint32_t sceneInstanceIndex) const {
    if (sceneInstanceIndex < m_sceneToGpuInstanceIdx.size()) {
        const uint32_t gpuId = m_sceneToGpuInstanceIdx[sceneInstanceIndex];
        if (gpuId != UINT32_MAX) {
            return gpuId;
        }
    }
    return std::nullopt;
}

void SceneGpuBridge::buildSelectionMaskWords(const Scene& scene, const SelectionSet& selection,
                                             std::vector<uint32_t>& outWords, bool& outHasAnySelected) const {
    outHasAnySelected = false;
    const uint32_t gpuCount = static_cast<uint32_t>(m_gpuToSceneInstanceIdx.size());
    const uint32_t wordCount = std::max<uint32_t>((gpuCount + 15u) / 16u, 1u);
    outWords.assign(wordCount, 0u);

    if (selection.empty() || gpuCount == 0u) {
        return;
    }

    const auto& sceneInstances = scene.getInstances();
    for (uint32_t gpuInstId = 0u; gpuInstId < gpuCount; ++gpuInstId) {
        const uint32_t sceneIdx = m_gpuToSceneInstanceIdx[gpuInstId];
        if (sceneIdx >= sceneInstances.size()) {
            continue;
        }
        const uint32_t state = evaluateInstanceSelectionState(sceneInstances[sceneIdx], selection);
        if (state != 0u) {
            outWords[gpuInstId >> 4u] |= (state & 3u) << ((gpuInstId & 15u) * 2u);
            outHasAnySelected = true;
        }
    }
}

} // namespace usd_vk

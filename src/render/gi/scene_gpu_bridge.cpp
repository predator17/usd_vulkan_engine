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
    cleanupStagingRings(context);

    m_materialBuffer.cleanup(context);
    m_lightBuffer.cleanup(context);
    m_instanceBuffer.cleanup(context);
    m_subMeshRefBuffer.cleanup(context);
    m_udimTableBuffer.cleanup(context);
    m_envCdfHeaderBuffer.cleanup(context);
    m_envMarginalCdfBuffer.cleanup(context);
    m_envCondCdfBuffer.cleanup(context);
    m_envPdfTableBuffer.cleanup(context);
    m_emissiveTriBuffer.cleanup(context);
    m_emissiveAliasBuffer.cleanup(context);

    m_materialCache.cleanup(context);
    m_textureManager.cleanup(context);

    m_gpuMaterialsCpu.clear();
    m_envCdfWidth = 0u;
    m_envCdfHeight = 0u;
    m_envCdfActive = false;
    m_emissiveTriCount = 0u;
    m_emissiveTotalPower = 0.0f;
    m_lastCdfDomeTexSlot = -2;
    m_lastCdfDomeLightIndex = -2;
    m_lastCdfDomeColor = glm::vec3(-1.0f);
    m_lastCdfDomeIntensity = -1.0f;

    m_drawCommands.clear();
    m_gpuToSceneInstanceIdx.clear();
    m_committedGpuToSceneInstanceIdx.clear();
    m_sceneToGpuInstanceIdx.clear();
    m_gpuInstancesCpu.clear();
    m_stagedGpuInstancesCpu.clear();
    m_stagedNextPrevDynamicPos.clear();
    m_lastUploadedLights.clear();
    m_lightsChangedThisSync = false;
    m_hasDynamicMotion = false;
    m_hasTransformMotion = false;
    m_tlasBuildCount = 0;
    m_motionFlushCount = 0;
    m_lightUploadCount = 0;
    m_lastUploadedSubMeshRefCount = 0;
    m_hasLoggedCoreBounds = false;
    m_pendingUpdate = PendingFrameUpdate{};
    ++m_instanceMappingRevision;
    m_materialGBufferShaders.clear();
    m_materialNonOpaque.clear();
    m_activeMaterialTexSlots.clear();
    m_activeLightTexSlots.clear();
    m_lastScenePtr = nullptr;
    m_lastGeometryRevision = UINT64_MAX;
    m_lastDynamicVertexRevision = UINT64_MAX;
    m_lastTransformRevision = UINT64_MAX;
    m_lastLightRevision = UINT64_MAX;
    m_materialCount = 0;
    m_lightCount = 0;
    m_instanceCount = 0;
    m_udimSetCount = 0;
    m_udimTileCount = 0;
    m_totalTriangleCount = 0;
    m_prototypeTriangleCount = 0;
    m_pendingGpuSkinning = false;
    m_recordedGpuSkinningThisFrame = false;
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
    if (m_envCdfHeaderBuffer.isInitialized())
        total += static_cast<uint64_t>(m_envCdfHeaderBuffer.getSize());
    if (m_envMarginalCdfBuffer.isInitialized())
        total += static_cast<uint64_t>(m_envMarginalCdfBuffer.getSize());
    if (m_envCondCdfBuffer.isInitialized())
        total += static_cast<uint64_t>(m_envCondCdfBuffer.getSize());
    if (m_envPdfTableBuffer.isInitialized())
        total += static_cast<uint64_t>(m_envPdfTableBuffer.getSize());
    if (m_emissiveTriBuffer.isInitialized())
        total += static_cast<uint64_t>(m_emissiveTriBuffer.getSize());
    if (m_emissiveAliasBuffer.isInitialized())
        total += static_cast<uint64_t>(m_emissiveAliasBuffer.getSize());
    return total;
}

bool SceneGpuBridge::uploadDummyBuffers(VulkanContext& context) {
    OpenPBRParams defMat{};
    std::vector<GpuOpenPBRMaterial> mats = {packGpuOpenPBRMaterial(defMat)};
    std::vector<GpuLight> lights(1);
    std::vector<GpuInstanceData> insts(1);
    std::vector<GpuSubMeshRef> refs(1);
    std::vector<GpuUdimTableEntry> udims(1);
    std::vector<GpuEnvCdfHeader> cdfHdr(1);
    std::vector<float> dummyFloat = {1.0f};
    std::vector<GpuEmissiveTri> dummyTris(1);
    std::vector<GpuAliasEntry> dummyAlias(1);

    return uploadStorageBuffer(context, m_materialBuffer, mats) &&
           uploadStorageBuffer(context, m_lightBuffer, lights) &&
           uploadStorageBuffer(context, m_instanceBuffer, insts) &&
           uploadStorageBuffer(context, m_subMeshRefBuffer, refs) &&
           uploadStorageBuffer(context, m_udimTableBuffer, udims) &&
           uploadStorageBuffer(context, m_envCdfHeaderBuffer, cdfHdr) &&
           uploadStorageBuffer(context, m_envMarginalCdfBuffer, dummyFloat) &&
           uploadStorageBuffer(context, m_envCondCdfBuffer, dummyFloat) &&
           uploadStorageBuffer(context, m_envPdfTableBuffer, dummyFloat) &&
           uploadStorageBuffer(context, m_emissiveTriBuffer, dummyTris) &&
           uploadStorageBuffer(context, m_emissiveAliasBuffer, dummyAlias);
}

void SceneGpuBridge::cleanupStagingRings(VulkanContext& context) {
    for (uint32_t i = 0u; i < kStagingRingSize; ++i) {
        m_dynamicVertexStagingBuffers[i].cleanup(context);
        m_instanceStagingBuffers[i].cleanup(context);
        m_subMeshRefStagingBuffers[i].cleanup(context);
        m_lightStagingBuffers[i].cleanup(context);
    }
}

bool SceneGpuBridge::ensureDeviceStorageBufferCapacity(VulkanContext& context, VulkanBuffer& buf,
                                                       vk::DeviceSize requiredBytes, bool& outRecreated,
                                                       const char* debugLabel) {
    outRecreated = false;
    const vk::DeviceSize minBytes = std::max<vk::DeviceSize>(requiredBytes, 64u);
    if (buf.isInitialized() && buf.getSize() >= minBytes) {
        return true;
    }

    if (buf.isInitialized()) {
        context.waitIdle();
    }
    const vk::DeviceSize allocBytes = std::max<vk::DeviceSize>(minBytes, buf.getSize() * 2u);
    buf.cleanup(context);
    if (!buf.createVma(context, allocBytes,
                       vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst |
                           vk::BufferUsageFlagBits::eTransferSrc,
                       VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE)) {
        SPDLOG_ERROR("SceneGpuBridge: Failed to allocate device storage buffer '{}' ({} bytes)",
                     debugLabel ? debugLabel : "", static_cast<uint64_t>(allocBytes));
        return false;
    }
    outRecreated = true;
    return true;
}

bool SceneGpuBridge::ensureHostStagingBuffer(VulkanContext& context, VulkanBuffer& buf, vk::DeviceSize requiredBytes,
                                             const char* debugLabel) {
    const vk::DeviceSize minBytes = std::max<vk::DeviceSize>(requiredBytes, 64u);
    if (buf.isInitialized() && buf.getSize() >= minBytes && buf.getMappedData() != nullptr) {
        return true;
    }

    const vk::DeviceSize allocBytes = std::max<vk::DeviceSize>(minBytes, buf.getSize() * 2u);
    buf.cleanup(context);
    if (!buf.createVma(context, allocBytes, vk::BufferUsageFlagBits::eTransferSrc, VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                       VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                       vk::MemoryPropertyFlagBits::eHostVisible) ||
        buf.getMappedData() == nullptr) {
        SPDLOG_ERROR("SceneGpuBridge: Failed to allocate host staging buffer '{}' ({} bytes)",
                     debugLabel ? debugLabel : "", static_cast<uint64_t>(allocBytes));
        return false;
    }
    return true;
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
    for (uint32_t i = 0u; i < kStagingRingSize; ++i) {
        m_dynamicVertexStagingBuffers[i].cleanup(context);
    }
    m_prevDynamicPosCpu.clear();
    m_prevDynamicPosCpu.shrink_to_fit();
    m_stagedNextPrevDynamicPos.clear();
    m_mergedVertexCount = 0;
    m_mergedIndexCount = 0;
    m_prevDynamicPosCount = 0;
    m_lastUploadedSubMeshRefCount = 0;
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
        const bool boundsChanged =
            !m_hasLoggedCoreBounds || glm::length(m_sceneCenter - m_lastLoggedCoreCenter) > 1e-3f ||
            std::abs(coreSpan - m_lastLoggedCoreSpan) > 1e-3f || std::abs(rawSpan - m_lastLoggedRawSpan) > 1e-3f ||
            std::abs(m_surfaceCacheCellSize - m_lastLoggedCellSize) > 1e-3f;
        if (boundsChanged) {
            SPDLOG_INFO("SceneGpuBridge: Core scene bounds center=({:.2f},{:.2f},{:.2f}) coreSpan={:.2f}m "
                        "(rawSpan={:.2f}m excl. sky/backdrop) cellSize={:.4f}m",
                        m_sceneCenter.x, m_sceneCenter.y, m_sceneCenter.z, coreSpan, rawSpan, m_surfaceCacheCellSize);
            m_hasLoggedCoreBounds = true;
            m_lastLoggedCoreCenter = m_sceneCenter;
            m_lastLoggedCoreSpan = coreSpan;
            m_lastLoggedRawSpan = rawSpan;
            m_lastLoggedCellSize = m_surfaceCacheCellSize;
        } else {
            SPDLOG_DEBUG("SceneGpuBridge: Core scene bounds center=({:.2f},{:.2f},{:.2f}) coreSpan={:.2f}m "
                         "(rawSpan={:.2f}m excl. sky/backdrop) cellSize={:.4f}m",
                         m_sceneCenter.x, m_sceneCenter.y, m_sceneCenter.z, coreSpan, rawSpan, m_surfaceCacheCellSize);
        }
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

bool SceneGpuBridge::needsColdSync(const Scene* scene) const {
    if (!m_initialized) {
        return false;
    }

    if (!scene || !scene->isLoaded()) {
        return (m_lastScenePtr != nullptr || !m_prototypes.empty() || !m_volumes.empty());
    }

    const bool effectiveGpuSkinning = m_gpuSkinningEnabled || scene->isGpuSkinningEnabled();
    if (effectiveGpuSkinning != m_lastEffectiveGpuSkinning) {
        return true;
    }
    if (scene != m_lastScenePtr || m_forceFullRebuild || m_materialXLiveShadersDirty) {
        return true;
    }
    if (scene->getGeometryRevision() != m_lastGeometryRevision) {
        return true;
    }

    // Check if dynamic geocache topology unexpectedly diverged from m_prototypes
    if (scene->getDynamicVertexRevision() != m_lastDynamicVertexRevision) {
        const auto& sceneProtos = scene->getPrototypes();
        if (!m_mergedVertexBuffer.isInitialized() || sceneProtos.size() != m_prototypes.size()) {
            return true;
        }
        const auto dirtyProtos = scene->getDirtyDynamicPrototypeIdsSince(m_lastDynamicVertexRevision);
        for (uint32_t pid : dirtyProtos) {
            if (pid >= m_prototypes.size() || pid >= sceneProtos.size()) {
                return true;
            }
            const auto& gp = m_prototypes[pid];
            const auto& mesh = sceneProtos[pid];
            if (!gp.valid || gp.isDynamic) {
                continue;
            }
            if (!gp.isDynamicGeocache || mesh.getVertices().size() != gp.vertexCount ||
                mesh.getIndices().size() != gp.indexCount) {
                return true;
            }
        }
    }

    return false;
}

SceneSyncFlags SceneGpuBridge::syncSceneCold(VulkanContext& context, const Scene* scene) {
    SceneSyncFlags flags{};
    if (!m_initialized) {
        return flags;
    }

    discardPendingFrameUpdates();

    if (!scene || !scene->isLoaded()) {
        if (m_lastScenePtr != nullptr || !m_prototypes.empty() || !m_volumes.empty()) {
            context.waitIdle();
            m_materialCache.clearPipelines(context);
            destroyVolumes(context);
            m_gpuSkinner.clearMeshes(context);
            m_accelStructures.destroyTLAS(context);
            m_accelStructures.destroyAllBLAS(context);
            destroyPrototypes(context);
            cleanupStagingRings(context);
            m_textureManager.resetToDefaults(context);
            m_activeMaterialTexSlots.clear();
            m_activeLightTexSlots.clear();

            m_materialBuffer.cleanup(context);
            m_lightBuffer.cleanup(context);
            m_instanceBuffer.cleanup(context);
            m_subMeshRefBuffer.cleanup(context);
            m_udimTableBuffer.cleanup(context);
            m_envCdfHeaderBuffer.cleanup(context);
            m_envMarginalCdfBuffer.cleanup(context);
            m_envCondCdfBuffer.cleanup(context);
            m_envPdfTableBuffer.cleanup(context);
            m_emissiveTriBuffer.cleanup(context);
            m_emissiveAliasBuffer.cleanup(context);
            m_gpuMaterialsCpu.clear();
            m_envCdfWidth = 0u;
            m_envCdfHeight = 0u;
            m_envCdfActive = false;
            m_emissiveTriCount = 0u;
            m_emissiveTotalPower = 0.0f;
            m_lastCdfDomeTexSlot = -2;
            m_lastCdfDomeLightIndex = -2;
            m_lastCdfDomeColor = glm::vec3(-1.0f);
            m_lastCdfDomeIntensity = -1.0f;
            (void)uploadDummyBuffers(context);

            m_drawCommands.clear();
            m_gpuToSceneInstanceIdx.clear();
            m_committedGpuToSceneInstanceIdx.clear();
            m_sceneToGpuInstanceIdx.clear();
            m_gpuInstancesCpu.clear();
            m_stagedGpuInstancesCpu.clear();
            m_lastUploadedLights.clear();
            m_lightsChangedThisSync = false;
            m_hasDynamicMotion = false;
            m_hasTransformMotion = false;
            m_hasLoggedCoreBounds = false;
            m_lastUploadedSubMeshRefCount = 0u;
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
            m_recordedGpuSkinningThisFrame = false;
            m_lastScenePtr = nullptr;
            m_lastGeometryRevision = UINT64_MAX;
            m_lastDynamicVertexRevision = UINT64_MAX;
            m_lastTransformRevision = UINT64_MAX;
            m_lastLightRevision = UINT64_MAX;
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
    const uint64_t lightRev = scene->getLightRevision();
    const bool sceneChanged = (scene != m_lastScenePtr) || m_forceFullRebuild;
    const bool geomDirty = sceneChanged || (geomRev != m_lastGeometryRevision);
    const bool mtlxModeDirty = m_materialXLiveShadersDirty;

    if (!geomDirty && !mtlxModeDirty) {
        return flags;
    }

    context.waitIdle();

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
    }

    if (m_materialXLiveShadersEnabled && (geomDirty || mtlxModeDirty)) {
        ensureMaterialXLiveShadersCompiled();
    }
    if (mtlxModeDirty) {
        m_materialXLiveShadersDirty = false;
        flags.cullInstancesDirty = true;
        flags.resetHistory = true;
    }

    if (geomDirty) {
        m_lightsChangedThisSync = false;
        bool lightBufRecreated = false;
        bool lightTexAdded = false;
        if (!buildAndUploadLights(context, *scene, /*coldUpload=*/true, 0u, lightBufRecreated, lightTexAdded)) {
            SPDLOG_ERROR("SceneGpuBridge: Failed to rebuild GPU lights");
        }
        bool instDescriptorsDirty = false;
        if (!buildAndUploadInstancesAndTLAS(context, *scene, /*coldUpload=*/true, /*fallbackGeomRebuilt=*/false, 0u,
                                            nullptr, instDescriptorsDirty)) {
            SPDLOG_ERROR("SceneGpuBridge: Failed to rebuild GPU instances/TLAS");
        }
        bool cdfRecreated = false;
        (void)rebuildEnvCdf(context, m_lastUploadedLights, /*waitIdleIfChanged=*/false, cdfRecreated);
        bool emRecreated = false;
        (void)rebuildEmissiveAliasTable(context, *scene, emRecreated);
        if (cdfRecreated || emRecreated) {
            flags.descriptorsDirty = true;
        }

        // Upload initial skinning palettes into all ring slots (cold path already waited idle)
        if (effectiveGpuSkinning && m_gpuSkinner.isInitialized() && m_gpuSkinner.getRegisteredMeshCount() > 0u) {
            bool anyUploaded = false;
            for (const auto& sm : scene->getGpuSkinnedMeshes()) {
                if (sm.prototypeId < 0) {
                    continue;
                }
                const uint32_t pid = static_cast<uint32_t>(sm.prototypeId);
                if (m_gpuSkinner.hasSkinnedMesh(pid) && !sm.skinningMatrices.empty()) {
                    bool okAll = true;
                    for (uint32_t f = 0u; f < kStagingRingSize; ++f) {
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

        // Evict any GPU textures no longer referenced by active materials or lights
        std::unordered_set<uint32_t> usedSlots = m_activeMaterialTexSlots;
        usedSlots.insert(m_activeLightTexSlots.begin(), m_activeLightTexSlots.end());
        if (m_textureManager.evictUnreferenced(context, usedSlots) > 0u) {
            flags.descriptorsDirty = true;
            flags.bindlessTexturesDirty = true;
        }

        flags.transformsUpdated = true;
        flags.descriptorsDirty = true;
        flags.cullInstancesDirty = true;

        m_lastScenePtr = scene;
        m_lastGeometryRevision = geomRev;
        m_lastDynamicVertexRevision = dynVtxRev;
        m_lastTransformRevision = xfRev;
        m_lastLightRevision = lightRev;
        m_lastEffectiveGpuSkinning = effectiveGpuSkinning;
        m_forceFullRebuild = false;
    }

    return flags;
}

SceneSyncFlags SceneGpuBridge::syncSceneForFrame(VulkanContext& context, const Scene* scene, uint32_t frameSlot) {
    SceneSyncFlags flags{};
    if (!m_initialized) {
        return flags;
    }

    if (needsColdSync(scene)) {
        return syncSceneCold(context, scene);
    }

    if (!scene || !scene->isLoaded()) {
        return flags;
    }

    const uint32_t slot = frameSlot % kStagingRingSize;
    const bool effectiveGpuSkinning = m_gpuSkinningEnabled || scene->isGpuSkinningEnabled();
    const uint64_t geomRev = scene->getGeometryRevision();
    const uint64_t dynVtxRev = scene->getDynamicVertexRevision();
    const uint64_t xfRev = scene->getTransformRevision();
    const uint64_t lightRev = scene->getLightRevision();

    const bool dynVtxDirty = (dynVtxRev != m_lastDynamicVertexRevision);
    const bool xfRevChanged = (xfRev != m_lastTransformRevision);
    const bool lightRevChanged = (lightRev != m_lastLightRevision);
    const bool geometryOrTransformUpdate = dynVtxDirty || xfRevChanged;
    const bool flushRestingMotion = !geometryOrTransformUpdate && (m_hasDynamicMotion || m_hasTransformMotion);
    const bool lightsDirty = lightRevChanged;

    if (!geometryOrTransformUpdate && !flushRestingMotion && !lightsDirty) {
        return flags;
    }

    discardPendingFrameUpdates();
    m_pendingUpdate.active = true;
    m_pendingUpdate.recorded = false;
    m_pendingUpdate.frameSlot = slot;
    m_pendingUpdate.nextScenePtr = scene;
    m_pendingUpdate.nextGeomRev = geomRev;
    m_pendingUpdate.nextDynVtxRev = dynVtxRev;
    m_pendingUpdate.nextTransformRev = xfRev;
    m_pendingUpdate.nextLightRev = lightRev;
    m_pendingUpdate.nextEffectiveGpuSkinning = effectiveGpuSkinning;

    bool fallbackGeomRebuilt = false;
    std::vector<uint8_t> frameProtoHasDynamicMotion(m_prototypes.size(), 0u);

    // 1. Dynamic geocache vertex staging (in-frame copy + BLAS refit/rebuild)
    if (dynVtxDirty) {
        const std::vector<uint32_t> dirtyProtos = scene->getDirtyDynamicPrototypeIdsSince(m_lastDynamicVertexRevision);
        if (!stageDynamicGeocacheVertices(context, *scene, dirtyProtos, slot, frameProtoHasDynamicMotion)) {
            SPDLOG_WARN("SceneGpuBridge: Dynamic geocache staging fell back to cold prototype rebuild");
            context.waitIdle();
            if (!rebuildPrototypesAndBLAS(context, *scene)) {
                SPDLOG_ERROR("SceneGpuBridge: Fallback prototype rebuild failed");
            }
            fallbackGeomRebuilt = true;
            flags.geometryRebuilt = true;
            flags.descriptorsDirty = true;
            flags.clearSurfaceCache = true;
            frameProtoHasDynamicMotion.assign(m_prototypes.size(), 0u);
            m_pendingUpdate.dynVertCopies.clear();
            m_pendingUpdate.dynPrevPosCopies.clear();
            m_pendingUpdate.dirtyDynamicBlasProtos.clear();
            m_pendingUpdate.pendingDynCommits.clear();
            m_pendingUpdate.clearAllDynamicMotionOnCommit = true;
            m_pendingUpdate.setHasDynamicMotion = false;
        } else if (scene->isDynamicVertexMotionSuppressed()) {
            std::fill(frameProtoHasDynamicMotion.begin(), frameProtoHasDynamicMotion.end(), 0u);
            m_pendingUpdate.clearAllDynamicMotionOnCommit = true;
            m_pendingUpdate.setHasDynamicMotion = false;
        }
    } else if (xfRevChanged && m_hasDynamicMotion) {
        // Rigid-only transform update after a dynamic geocache frame: clear stale per-vertex motion
        m_pendingUpdate.clearAllDynamicMotionOnCommit = true;
        m_pendingUpdate.setHasDynamicMotion = false;
    }

    // 2. Lights update — strictly gated on lightRevChanged (combines cleanly with resting motion flush!)
    if (lightsDirty) {
        m_lightsChangedThisSync = false;
        bool lightBufRecreated = false;
        bool lightTexAdded = false;
        if (!buildAndUploadLights(context, *scene, /*coldUpload=*/false, slot, lightBufRecreated, lightTexAdded)) {
            SPDLOG_ERROR("SceneGpuBridge: Failed to stage GPU lights");
        }
        flags.lightsChanged = m_lightsChangedThisSync;
        if (lightBufRecreated) {
            flags.descriptorsDirty = true;
        }
        if (lightTexAdded) {
            flags.descriptorsDirty = true;
            flags.bindlessTexturesDirty = true;
        }
        if (m_lightsChangedThisSync) {
            const auto& activeLights =
                m_pendingUpdate.hasLightUpload ? m_pendingUpdate.pendingUploadedLights : m_lastUploadedLights;
            bool cdfRecreated = false;
            if (rebuildEnvCdf(context, activeLights, /*waitIdleIfChanged=*/true, cdfRecreated) && cdfRecreated) {
                flags.descriptorsDirty = true;
            }
        }

        // Gate unreferenced texture eviction strictly on geomDirty || lightsDirty
        std::unordered_set<uint32_t> usedSlots = m_activeMaterialTexSlots;
        usedSlots.insert(m_activeLightTexSlots.begin(), m_activeLightTexSlots.end());
        if (m_textureManager.evictUnreferenced(context, usedSlots) > 0u) {
            flags.descriptorsDirty = true;
            flags.bindlessTexturesDirty = true;
        }
    } else {
        m_lightsChangedThisSync = false;
    }

    // 3. Instance transforms / TLAS / GPU skinning OR zero-TLAS resting motion flush
    if (geometryOrTransformUpdate) {
        bool instDescriptorsDirty = false;
        if (!buildAndUploadInstancesAndTLAS(context, *scene, /*coldUpload=*/false, fallbackGeomRebuilt, slot,
                                            &frameProtoHasDynamicMotion, instDescriptorsDirty)) {
            SPDLOG_ERROR("SceneGpuBridge: Failed to stage GPU instances/TLAS");
        }
        if (instDescriptorsDirty) {
            flags.descriptorsDirty = true;
        }
        updateVolumeTransforms(*scene);

        // Upload animated skinning palettes ONLY to the active frameSlot (zero cross-slot clobber!)
        if (effectiveGpuSkinning && m_gpuSkinner.isInitialized() && m_gpuSkinner.getRegisteredMeshCount() > 0u) {
            bool anyUploaded = false;
            for (const auto& sm : scene->getGpuSkinnedMeshes()) {
                if (sm.prototypeId < 0) {
                    continue;
                }
                const uint32_t pid = static_cast<uint32_t>(sm.prototypeId);
                if (m_gpuSkinner.hasSkinnedMesh(pid) && !sm.skinningMatrices.empty()) {
                    if (m_gpuSkinner.uploadJointMatrices(context, pid, sm.skinningMatrices, slot)) {
                        anyUploaded = true;
                    }
                }
            }
            if (anyUploaded) {
                m_pendingUpdate.runGpuSkinning = true;
                m_pendingGpuSkinning = true;
            }
        }

        flags.transformsUpdated = true;
        flags.cullInstancesDirty = true;
    } else if (flushRestingMotion) {
        bool instBufRecreated = false;
        if (!stageRestingMotionFlush(context, slot, instBufRecreated)) {
            SPDLOG_ERROR("SceneGpuBridge: Failed to stage resting motion-vector flush");
        }
        if (instBufRecreated) {
            flags.descriptorsDirty = true;
        }
    }

    return flags;
}

SceneSyncFlags SceneGpuBridge::syncScene(VulkanContext& context, const Scene* scene) {
    if (!m_initialized) {
        return {};
    }

    if (needsColdSync(scene)) {
        return syncSceneCold(context, scene);
    }

    // Standalone synchronous path: drain GPU before mutating slot 0 staging buffers
    context.waitIdle();
    SceneSyncFlags flags = syncSceneForFrame(context, scene, /*frameSlot=*/0u);
    if (m_pendingUpdate.active) {
        const bool preserveSkinning = m_pendingUpdate.runGpuSkinning || m_pendingGpuSkinning;
        m_pendingUpdate.runGpuSkinning = false;
        m_pendingGpuSkinning = false;

        const bool hasGpuWork = !m_pendingUpdate.dynVertCopies.empty() || !m_pendingUpdate.dynPrevPosCopies.empty() ||
                                m_pendingUpdate.instanceCopyBytes > 0u || m_pendingUpdate.subMeshRefCopyBytes > 0u ||
                                m_pendingUpdate.lightCopyBytes > 0u || m_pendingUpdate.hasTlasInstanceCopy ||
                                m_pendingUpdate.needsTlasBuild || !m_pendingUpdate.dirtyDynamicBlasProtos.empty();
        if (hasGpuWork) {
            auto cmdScope = context.acquireSingleTimeCommands();
            if (cmdScope) {
                recordPendingFrameUpdates(cmdScope.get(), context, /*frameSlot=*/0u);
                if (cmdScope.submitAndWait()) {
                    commitPendingFrameUpdates();
                } else {
                    discardPendingFrameUpdates();
                }
            } else {
                discardPendingFrameUpdates();
            }
        } else {
            commitPendingFrameUpdates();
        }

        if (preserveSkinning) {
            m_pendingGpuSkinning = true;
        }
    }
    return flags;
}

void SceneGpuBridge::recordPendingFrameUpdates(vk::CommandBuffer cmd, VulkanContext& context, uint32_t frameSlot) {
    (void)context;
    if (!m_initialized || !cmd) {
        return;
    }

    const uint32_t slot = frameSlot % kStagingRingSize;
    const bool useRT = m_accelStructures.isRayTracingActive();

    const bool hasDynVertCopy = m_pendingUpdate.active && !m_pendingUpdate.dynVertCopies.empty();
    const bool hasDynPrevCopy = m_pendingUpdate.active && !m_pendingUpdate.dynPrevPosCopies.empty();
    const bool hasInstCopy = m_pendingUpdate.active && m_pendingUpdate.instanceCopyBytes > 0u;
    const bool hasSubRefCopy = m_pendingUpdate.active && m_pendingUpdate.subMeshRefCopyBytes > 0u;
    const bool hasLightCopy = m_pendingUpdate.active && m_pendingUpdate.lightCopyBytes > 0u;
    const bool hasTlasInstCopy = m_pendingUpdate.active && useRT && m_pendingUpdate.hasTlasInstanceCopy;
    const bool hasAnyCopy =
        hasDynVertCopy || hasDynPrevCopy || hasInstCopy || hasSubRefCopy || hasLightCopy || hasTlasInstCopy;

    const bool runSkinning = ((m_pendingUpdate.active && m_pendingUpdate.runGpuSkinning) || m_pendingGpuSkinning) &&
                             m_gpuSkinner.isInitialized() && m_gpuSkinner.getRegisteredMeshCount() > 0u;
    const bool hasDirtyDynBlas = m_pendingUpdate.active && useRT && !m_pendingUpdate.dirtyDynamicBlasProtos.empty();
    const bool needsStagedTlasBuild = m_pendingUpdate.active && useRT && m_pendingUpdate.needsTlasBuild;

    if (!hasAnyCopy && !runSkinning && !hasDirtyDynBlas && !needsStagedTlasBuild) {
        if (m_pendingUpdate.active) {
            m_pendingUpdate.recorded = true;
        }
        return;
    }

    // 1. Consolidated Pre-Copy WAR/WAW barrier (all *AccelerationStructure* stages/accesses strictly behind if (useRT))
    if (hasAnyCopy) {
        vk::PipelineStageFlags srcStage =
            vk::PipelineStageFlagBits::eVertexInput | vk::PipelineStageFlagBits::eVertexShader |
            vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eComputeShader |
            vk::PipelineStageFlagBits::eTransfer;
        vk::AccessFlags srcAccess = vk::AccessFlagBits::eVertexAttributeRead | vk::AccessFlagBits::eShaderRead |
                                    vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eTransferRead |
                                    vk::AccessFlagBits::eTransferWrite;
        vk::PipelineStageFlags dstStage =
            vk::PipelineStageFlagBits::eTransfer | vk::PipelineStageFlagBits::eComputeShader;
        vk::AccessFlags dstAccess = vk::AccessFlagBits::eTransferWrite | vk::AccessFlagBits::eShaderWrite;
        if (useRT) {
            srcStage |= vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR;
            srcAccess |=
                vk::AccessFlagBits::eAccelerationStructureReadKHR | vk::AccessFlagBits::eAccelerationStructureWriteKHR;
            dstStage |= vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR;
            dstAccess |=
                vk::AccessFlagBits::eAccelerationStructureReadKHR | vk::AccessFlagBits::eAccelerationStructureWriteKHR;
        }

        vk::MemoryBarrier warBarrier{};
        warBarrier.setSrcAccessMask(srcAccess);
        warBarrier.setDstAccessMask(dstAccess);
        cmd.pipelineBarrier(srcStage, dstStage, {}, 1u, &warBarrier, 0u, nullptr, 0u, nullptr);

        // 2. Batched host->device copyBuffers
        if (hasDynVertCopy && m_dynamicVertexStagingBuffers[slot].isInitialized() &&
            m_mergedVertexBuffer.isInitialized()) {
            cmd.copyBuffer(m_dynamicVertexStagingBuffers[slot].getBuffer(), m_mergedVertexBuffer.getBuffer(),
                           static_cast<uint32_t>(m_pendingUpdate.dynVertCopies.size()),
                           m_pendingUpdate.dynVertCopies.data());
        }
        if (hasDynPrevCopy && m_dynamicVertexStagingBuffers[slot].isInitialized() &&
            m_prevDynamicPosBuffer.isInitialized()) {
            cmd.copyBuffer(m_dynamicVertexStagingBuffers[slot].getBuffer(), m_prevDynamicPosBuffer.getBuffer(),
                           static_cast<uint32_t>(m_pendingUpdate.dynPrevPosCopies.size()),
                           m_pendingUpdate.dynPrevPosCopies.data());
        }
        if (hasLightCopy && m_lightStagingBuffers[slot].isInitialized() && m_lightBuffer.isInitialized()) {
            vk::BufferCopy r{0u, 0u, m_pendingUpdate.lightCopyBytes};
            cmd.copyBuffer(m_lightStagingBuffers[slot].getBuffer(), m_lightBuffer.getBuffer(), 1u, &r);
        }
        if (hasInstCopy && m_instanceStagingBuffers[slot].isInitialized() && m_instanceBuffer.isInitialized()) {
            vk::BufferCopy r{0u, 0u, m_pendingUpdate.instanceCopyBytes};
            cmd.copyBuffer(m_instanceStagingBuffers[slot].getBuffer(), m_instanceBuffer.getBuffer(), 1u, &r);
        }
        if (hasSubRefCopy && m_subMeshRefStagingBuffers[slot].isInitialized() && m_subMeshRefBuffer.isInitialized()) {
            vk::BufferCopy r{0u, 0u, m_pendingUpdate.subMeshRefCopyBytes};
            cmd.copyBuffer(m_subMeshRefStagingBuffers[slot].getBuffer(), m_subMeshRefBuffer.getBuffer(), 1u, &r);
        }
        if (hasTlasInstCopy) {
            (void)m_accelStructures.recordStagedTLASInstanceCopy(cmd, slot);
        }

        // 3. Post-Copy Transfer -> Consumer barrier (eShaderRead mandatory for AS build-input buffers!)
        vk::PipelineStageFlags postDstStage =
            vk::PipelineStageFlagBits::eVertexInput | vk::PipelineStageFlagBits::eVertexShader |
            vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eComputeShader;
        vk::AccessFlags postDstAccess = vk::AccessFlagBits::eVertexAttributeRead | vk::AccessFlagBits::eShaderRead;
        if (useRT) {
            postDstStage |= vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR;
            postDstAccess |= vk::AccessFlagBits::eAccelerationStructureReadKHR;
        }
        vk::MemoryBarrier postCopyBarrier{};
        postCopyBarrier.setSrcAccessMask(vk::AccessFlagBits::eTransferWrite);
        postCopyBarrier.setDstAccessMask(postDstAccess);
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, postDstStage, {}, 1u, &postCopyBarrier, 0u, nullptr,
                            0u, nullptr);
    }

    // 4. GPU Compute Skinning + Merged-VB Mirror
    std::vector<uint32_t> skinnedIds;
    if (runSkinning) {
        m_gpuSkinner.recordSkinning(cmd, slot);
        skinnedIds = m_gpuSkinner.getRegisteredPrototypeIds();

        if (hasMergedGeometry() && !skinnedIds.empty()) {
            vk::MemoryBarrier preMirrorWar{};
            preMirrorWar.setSrcAccessMask(vk::AccessFlagBits::eVertexAttributeRead | vk::AccessFlagBits::eShaderRead |
                                          vk::AccessFlagBits::eTransferWrite);
            preMirrorWar.setDstAccessMask(vk::AccessFlagBits::eTransferWrite);
            cmd.pipelineBarrier(vk::PipelineStageFlagBits::eVertexInput | vk::PipelineStageFlagBits::eVertexShader |
                                    vk::PipelineStageFlagBits::eFragmentShader |
                                    vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eTransfer,
                                vk::PipelineStageFlagBits::eTransfer, {}, 1u, &preMirrorWar, 0u, nullptr, 0u, nullptr);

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
                vk::MemoryBarrier postMirror{};
                postMirror.setSrcAccessMask(vk::AccessFlagBits::eTransferWrite);
                postMirror.setDstAccessMask(vk::AccessFlagBits::eVertexAttributeRead | vk::AccessFlagBits::eShaderRead);
                cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                                    vk::PipelineStageFlagBits::eVertexInput | vk::PipelineStageFlagBits::eVertexShader |
                                        vk::PipelineStageFlagBits::eComputeShader |
                                        vk::PipelineStageFlagBits::eFragmentShader,
                                    {}, 1u, &postMirror, 0u, nullptr, 0u, nullptr);
            }
        }
        // Defer clearing m_pendingGpuSkinning until commitPendingFrameUpdates() after queue submit succeeds
        m_recordedGpuSkinningThisFrame = true;
    }

    // 5. Dynamic BLAS Refits / Staggered Periodic Clean Rebuilds (capped to 2 clean rebuilds/frame, most-overdue first)
    bool anyBlasUpdated = false;
    if (useRT && (hasDirtyDynBlas || !skinnedIds.empty())) {
        std::vector<uint32_t> dirtyBlasProtos;
        dirtyBlasProtos.reserve((hasDirtyDynBlas ? m_pendingUpdate.dirtyDynamicBlasProtos.size() : 0u) +
                                skinnedIds.size());
        if (hasDirtyDynBlas) {
            dirtyBlasProtos.insert(dirtyBlasProtos.end(), m_pendingUpdate.dirtyDynamicBlasProtos.begin(),
                                   m_pendingUpdate.dirtyDynamicBlasProtos.end());
        }
        dirtyBlasProtos.insert(dirtyBlasProtos.end(), skinnedIds.begin(), skinnedIds.end());
        std::sort(dirtyBlasProtos.begin(), dirtyBlasProtos.end());
        dirtyBlasProtos.erase(std::unique(dirtyBlasProtos.begin(), dirtyBlasProtos.end()), dirtyBlasProtos.end());

        if (!dirtyBlasProtos.empty()) {
            vk::MemoryBarrier preBlasWar{};
            preBlasWar.setSrcAccessMask(vk::AccessFlagBits::eAccelerationStructureReadKHR |
                                        vk::AccessFlagBits::eAccelerationStructureWriteKHR |
                                        vk::AccessFlagBits::eShaderRead);
            preBlasWar.setDstAccessMask(vk::AccessFlagBits::eAccelerationStructureReadKHR |
                                        vk::AccessFlagBits::eAccelerationStructureWriteKHR |
                                        vk::AccessFlagBits::eShaderRead);
            cmd.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eFragmentShader |
                                    vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR,
                                vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR, {}, 1u, &preBlasWar, 0u,
                                nullptr, 0u, nullptr);

            constexpr uint32_t kMaxCleanBlasRebuildsPerFrame = 2u;
            const uint32_t cleanInterval = m_accelStructures.getPeriodicBlasRebuildInterval();
            std::array<uint32_t, kMaxCleanBlasRebuildsPerFrame> selectedCleanProtos{};
            uint32_t selectedCleanCount = 0u;
            if (cleanInterval > 0u) {
                std::vector<std::pair<uint32_t, uint32_t>> overdue;
                overdue.reserve(dirtyBlasProtos.size());
                for (uint32_t protoId : dirtyBlasProtos) {
                    if (m_accelStructures.isPrototypeDynamic(protoId)) {
                        const uint32_t rc = m_accelStructures.getPrototypeBlasRefitCount(protoId);
                        if (rc >= cleanInterval) {
                            overdue.emplace_back(rc, protoId);
                        }
                    }
                }
                if (!overdue.empty()) {
                    const size_t pickCount = std::min<size_t>(overdue.size(), kMaxCleanBlasRebuildsPerFrame);
                    std::partial_sort(overdue.begin(), overdue.begin() + static_cast<std::ptrdiff_t>(pickCount),
                                      overdue.end(), [](const auto& a, const auto& b) {
                                          return (a.first != b.first) ? (a.first > b.first) : (a.second < b.second);
                                      });
                    for (size_t i = 0; i < pickCount; ++i) {
                        selectedCleanProtos[i] = overdue[i].second;
                    }
                    selectedCleanCount = static_cast<uint32_t>(pickCount);
                }
            }
            for (uint32_t protoId : dirtyBlasProtos) {
                if (m_accelStructures.isPrototypeDynamic(protoId)) {
                    bool allowClean = false;
                    for (uint32_t i = 0u; i < selectedCleanCount; ++i) {
                        if (selectedCleanProtos[i] == protoId) {
                            allowClean = true;
                            break;
                        }
                    }
                    if (m_accelStructures.refitPrototypeBLAS(cmd, protoId, slot, allowClean)) {
                        anyBlasUpdated = true;
                    }
                }
            }

            if (anyBlasUpdated) {
                vk::MemoryBarrier blasToTlas{};
                blasToTlas.setSrcAccessMask(vk::AccessFlagBits::eAccelerationStructureWriteKHR);
                blasToTlas.setDstAccessMask(vk::AccessFlagBits::eAccelerationStructureReadKHR |
                                            vk::AccessFlagBits::eAccelerationStructureWriteKHR);
                cmd.pipelineBarrier(vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR,
                                    vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR, {}, 1u, &blasToTlas, 0u,
                                    nullptr, 0u, nullptr);
            }
        }
    }

    // 6. SINGLE TLAS build per frame (coordinating instance transform updates, geocache BLASes, and GPU skinning!)
    if (useRT) {
        if (needsStagedTlasBuild) {
            (void)m_accelStructures.recordStagedTLASBuild(cmd, slot);
        } else if (anyBlasUpdated && m_accelStructures.hasValidTLAS()) {
            (void)m_accelStructures.recordTLASUpdate(cmd, slot);
        }
    }

    if (m_pendingUpdate.active) {
        m_pendingUpdate.recorded = true;
    }
}

void SceneGpuBridge::commitPendingFrameUpdates() {
    if (m_recordedGpuSkinningThisFrame) {
        m_pendingGpuSkinning = false;
        m_recordedGpuSkinningThisFrame = false;
    }
    if (!m_pendingUpdate.active) {
        return;
    }

    // Commit staged next-frame previous-position mirror strictly after GPU submission succeeded
    for (const auto& commit : m_pendingUpdate.pendingDynCommits) {
        if (commit.hasPrevCopy &&
            static_cast<size_t>(commit.prevSliceOff) + commit.vertexCount <= m_prevDynamicPosCpu.size() &&
            static_cast<size_t>(commit.stagedPrevOffset) + commit.vertexCount <= m_stagedNextPrevDynamicPos.size()) {
            std::memcpy(m_prevDynamicPosCpu.data() + commit.prevSliceOff,
                        m_stagedNextPrevDynamicPos.data() + commit.stagedPrevOffset,
                        static_cast<size_t>(commit.vertexCount) * sizeof(glm::vec4));
        }
    }

    if (m_pendingUpdate.clearAllDynamicMotionOnCommit) {
        for (auto& proto : m_prototypes) {
            proto.hasDynamicMotion = false;
        }
        m_hasDynamicMotion = false;
    } else if (m_pendingUpdate.setHasDynamicMotion) {
        for (auto& proto : m_prototypes) {
            proto.hasDynamicMotion = false;
        }
        m_hasDynamicMotion = false;
        for (const auto& commit : m_pendingUpdate.pendingDynCommits) {
            if (commit.hasPrevCopy && commit.protoId < m_prototypes.size()) {
                m_prototypes[commit.protoId].hasDynamicMotion = true;
                m_hasDynamicMotion = true;
            }
        }
    }

    if (m_pendingUpdate.hasLightUpload) {
        m_lastUploadedLights = std::move(m_pendingUpdate.pendingUploadedLights);
        ++m_lightUploadCount;
    }

    if (m_pendingUpdate.subMeshRefCopyBytes > 0u) {
        m_lastUploadedSubMeshRefCount = m_pendingUpdate.subMeshRefCountToCommit;
    }
    if (m_pendingUpdate.hasInstanceMappingUpdate) {
        m_committedGpuToSceneInstanceIdx = m_gpuToSceneInstanceIdx;
    }

    if (m_pendingUpdate.incrementBridgeTlasBuildCount) {
        ++m_tlasBuildCount;
    }

    if (m_pendingUpdate.isRestingMotionFlush) {
        ++m_motionFlushCount;
        m_hasTransformMotion = false;
        m_hasDynamicMotion = false;
        m_gpuInstancesCpu = m_stagedGpuInstancesCpu;
    } else if (m_pendingUpdate.instanceCopyBytes > 0u || m_instanceCount == 0u) {
        m_gpuInstancesCpu = m_stagedGpuInstancesCpu;
        m_hasTransformMotion = m_pendingUpdate.nextHasTransformMotion;
    }

    m_lastScenePtr = m_pendingUpdate.nextScenePtr;
    m_lastGeometryRevision = m_pendingUpdate.nextGeomRev;
    m_lastDynamicVertexRevision = m_pendingUpdate.nextDynVtxRev;
    m_lastTransformRevision = m_pendingUpdate.nextTransformRev;
    m_lastLightRevision = m_pendingUpdate.nextLightRev;
    m_lastEffectiveGpuSkinning = m_pendingUpdate.nextEffectiveGpuSkinning;
    m_forceFullRebuild = false;

    m_pendingUpdate = PendingFrameUpdate{};
}

void SceneGpuBridge::discardPendingFrameUpdates() {
    m_recordedGpuSkinningThisFrame = false;
    if (m_pendingUpdate.active) {
        m_accelStructures.clearStagedTLAS(m_pendingUpdate.frameSlot);
        m_pendingUpdate = PendingFrameUpdate{};
    }
}

bool SceneGpuBridge::tryGpuUvBakeMaterialX(VulkanContext& context, const std::string& mtlxPath,
                                           const std::string& mtlxMatName, OpenPBRParams& inOutParams,
                                           OpenPBRTextureSlots& inOutSlots) {
    if (mtlxPath.empty() || !m_mtlxCompiler.isInitialized() || !context.isInitialized() || !context.getDevice()) {
        return false;
    }

    const MaterialCompiledArtifact artifact = m_mtlxCompiler.compileUvBakeShader(mtlxPath, mtlxMatName);
    if (!artifact.hasValidSpirv() || !artifact.samplerBindings.empty()) {
        return false;
    }

    constexpr uint32_t kBakeRes = 512u;
    constexpr uint32_t kMrtCount = 4u;
    const vk::Device device = context.getDevice();
    const VmaAllocator allocator = context.getVmaAllocator();
    const vk::Format mrtFormat = vk::Format::eR32G32B32A32Sfloat;
    const vk::DeviceSize sliceBytes = static_cast<vk::DeviceSize>(kBakeRes) * kBakeRes * 4u * sizeof(float);
    const vk::DeviceSize totalStagingBytes = sliceBytes * kMrtCount;

    std::array<VkImage, kMrtCount> images{};
    std::array<VmaAllocation, kMrtCount> allocs{};
    std::array<vk::ImageView, kMrtCount> views{};
    VulkanBuffer readbackBuf;
    vk::RenderPass renderPass;
    vk::Framebuffer framebuffer;
    vk::PipelineLayout pipelineLayout;
    vk::ShaderModule vertModule;
    vk::ShaderModule fragModule;
    vk::Pipeline pipeline;

    auto cleanupBake = [&]() {
        if (pipeline)
            device.destroyPipeline(pipeline);
        if (fragModule)
            device.destroyShaderModule(fragModule);
        if (vertModule)
            device.destroyShaderModule(vertModule);
        if (pipelineLayout)
            device.destroyPipelineLayout(pipelineLayout);
        if (framebuffer)
            device.destroyFramebuffer(framebuffer);
        if (renderPass)
            device.destroyRenderPass(renderPass);
        for (uint32_t i = 0u; i < kMrtCount; ++i) {
            if (views[i])
                device.destroyImageView(views[i]);
            if (images[i] != VK_NULL_HANDLE)
                vmaDestroyImage(allocator, images[i], allocs[i]);
        }
        readbackBuf.cleanup(context);
    };

    try {
        for (uint32_t i = 0u; i < kMrtCount; ++i) {
            vk::ImageCreateInfo imgInfo{};
            imgInfo.setImageType(vk::ImageType::e2D)
                .setFormat(mrtFormat)
                .setExtent(vk::Extent3D{kBakeRes, kBakeRes, 1u})
                .setMipLevels(1u)
                .setArrayLayers(1u)
                .setSamples(vk::SampleCountFlagBits::e1)
                .setTiling(vk::ImageTiling::eOptimal)
                .setUsage(vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferSrc)
                .setSharingMode(vk::SharingMode::eExclusive)
                .setInitialLayout(vk::ImageLayout::eUndefined);
            const VkImageCreateInfo rawImgInfo = static_cast<VkImageCreateInfo>(imgInfo);

            VmaAllocationCreateInfo allocInfo{};
            allocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
            if (vmaCreateImage(allocator, &rawImgInfo, &allocInfo, &images[i], &allocs[i], nullptr) != VK_SUCCESS) {
                cleanupBake();
                return false;
            }

            vk::ImageViewCreateInfo viewInfo{};
            viewInfo.setImage(vk::Image(images[i]))
                .setViewType(vk::ImageViewType::e2D)
                .setFormat(mrtFormat)
                .setSubresourceRange(vk::ImageSubresourceRange(vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u));
            views[i] = device.createImageView(viewInfo);
        }

        if (!readbackBuf.createVma(context, totalStagingBytes, vk::BufferUsageFlagBits::eTransferDst,
                                   VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                   VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                                   vk::MemoryPropertyFlagBits::eHostVisible) ||
            readbackBuf.getMappedData() == nullptr) {
            cleanupBake();
            return false;
        }

        static_assert(kMrtCount == 4u, "attDescs initializer expects 4 MRT attachments");
        const vk::AttachmentDescription mrtAttachmentDesc{
            vk::AttachmentDescriptionFlags{},    mrtFormat,
            vk::SampleCountFlagBits::e1,         vk::AttachmentLoadOp::eClear,
            vk::AttachmentStoreOp::eStore,       vk::AttachmentLoadOp::eDontCare,
            vk::AttachmentStoreOp::eDontCare,    vk::ImageLayout::eUndefined,
            vk::ImageLayout::eTransferSrcOptimal};
        const std::array<vk::AttachmentDescription, kMrtCount> attDescs = {mrtAttachmentDesc, mrtAttachmentDesc,
                                                                           mrtAttachmentDesc, mrtAttachmentDesc};
        std::array<vk::AttachmentReference, kMrtCount> attRefs{};
        for (uint32_t i = 0u; i < kMrtCount; ++i) {
            attRefs[i].setAttachment(i).setLayout(vk::ImageLayout::eColorAttachmentOptimal);
        }

        vk::SubpassDescription subpass{};
        subpass.setPipelineBindPoint(vk::PipelineBindPoint::eGraphics)
            .setColorAttachmentCount(kMrtCount)
            .setPColorAttachments(attRefs.data());

        vk::SubpassDependency dep{};
        dep.setSrcSubpass(0u)
            .setDstSubpass(VK_SUBPASS_EXTERNAL)
            .setSrcStageMask(vk::PipelineStageFlagBits::eColorAttachmentOutput)
            .setDstStageMask(vk::PipelineStageFlagBits::eTransfer)
            .setSrcAccessMask(vk::AccessFlagBits::eColorAttachmentWrite)
            .setDstAccessMask(vk::AccessFlagBits::eTransferRead);

        vk::RenderPassCreateInfo rpInfo{};
        rpInfo.setAttachmentCount(kMrtCount)
            .setPAttachments(attDescs.data())
            .setSubpassCount(1u)
            .setPSubpasses(&subpass)
            .setDependencyCount(1u)
            .setPDependencies(&dep);
        renderPass = device.createRenderPass(rpInfo);

        vk::FramebufferCreateInfo fbInfo{};
        fbInfo.setRenderPass(renderPass)
            .setAttachmentCount(kMrtCount)
            .setPAttachments(views.data())
            .setWidth(kBakeRes)
            .setHeight(kBakeRes)
            .setLayers(1u);
        framebuffer = device.createFramebuffer(fbInfo);

        vk::PipelineLayoutCreateInfo plInfo{};
        pipelineLayout = device.createPipelineLayout(plInfo);

        vk::ShaderModuleCreateInfo vsInfo{};
        vsInfo.setCodeSize(artifact.vertexSpirv.size() * sizeof(uint32_t)).setPCode(artifact.vertexSpirv.data());
        vertModule = device.createShaderModule(vsInfo);

        vk::ShaderModuleCreateInfo fsInfo{};
        fsInfo.setCodeSize(artifact.fragmentSpirv.size() * sizeof(uint32_t)).setPCode(artifact.fragmentSpirv.data());
        fragModule = device.createShaderModule(fsInfo);

        const std::array<vk::PipelineShaderStageCreateInfo, 2> stages = {
            vk::PipelineShaderStageCreateInfo{{}, vk::ShaderStageFlagBits::eVertex, vertModule, "main"},
            vk::PipelineShaderStageCreateInfo{{}, vk::ShaderStageFlagBits::eFragment, fragModule, "main"},
        };

        vk::PipelineVertexInputStateCreateInfo viInfo{};
        vk::PipelineInputAssemblyStateCreateInfo iaInfo{};
        iaInfo.setTopology(vk::PrimitiveTopology::eTriangleList);

        vk::Viewport vp{0.0f, 0.0f, static_cast<float>(kBakeRes), static_cast<float>(kBakeRes), 0.0f, 1.0f};
        vk::Rect2D scissor{{0, 0}, {kBakeRes, kBakeRes}};
        vk::PipelineViewportStateCreateInfo vpState{};
        vpState.setViewportCount(1u).setPViewports(&vp).setScissorCount(1u).setPScissors(&scissor);

        vk::PipelineRasterizationStateCreateInfo rsInfo{};
        rsInfo.setPolygonMode(vk::PolygonMode::eFill)
            .setCullMode(vk::CullModeFlagBits::eNone)
            .setFrontFace(vk::FrontFace::eCounterClockwise)
            .setLineWidth(1.0f);

        vk::PipelineMultisampleStateCreateInfo msInfo{};
        msInfo.setRasterizationSamples(vk::SampleCountFlagBits::e1);

        std::array<vk::PipelineColorBlendAttachmentState, kMrtCount> blendAtts{};
        for (auto& ba : blendAtts) {
            ba.setColorWriteMask(vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                                 vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA);
        }
        vk::PipelineColorBlendStateCreateInfo cbInfo{};
        cbInfo.setAttachmentCount(kMrtCount).setPAttachments(blendAtts.data());

        vk::GraphicsPipelineCreateInfo gpInfo{};
        gpInfo.setStageCount(static_cast<uint32_t>(stages.size()))
            .setPStages(stages.data())
            .setPVertexInputState(&viInfo)
            .setPInputAssemblyState(&iaInfo)
            .setPViewportState(&vpState)
            .setPRasterizationState(&rsInfo)
            .setPMultisampleState(&msInfo)
            .setPColorBlendState(&cbInfo)
            .setLayout(pipelineLayout)
            .setRenderPass(renderPass)
            .setSubpass(0u);
        auto pipeRes = device.createGraphicsPipeline(nullptr, gpInfo);
        if (pipeRes.result != vk::Result::eSuccess) {
            cleanupBake();
            return false;
        }
        pipeline = pipeRes.value;

        auto cmdScope = context.acquireSingleTimeCommands();
        if (!cmdScope) {
            cleanupBake();
            return false;
        }
        vk::CommandBuffer cmd = cmdScope.get();

        std::array<vk::ClearValue, kMrtCount> clearVals{};
        for (auto& cv : clearVals) {
            cv.color = vk::ClearColorValue(std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f});
        }
        vk::RenderPassBeginInfo rpBegin{};
        rpBegin.setRenderPass(renderPass)
            .setFramebuffer(framebuffer)
            .setRenderArea({{0, 0}, {kBakeRes, kBakeRes}})
            .setClearValueCount(kMrtCount)
            .setPClearValues(clearVals.data());
        cmd.beginRenderPass(rpBegin, vk::SubpassContents::eInline);
        cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline);
        cmd.draw(3u, 1u, 0u, 0u);
        cmd.endRenderPass();

        for (uint32_t i = 0u; i < kMrtCount; ++i) {
            vk::BufferImageCopy region{};
            region.setBufferOffset(static_cast<vk::DeviceSize>(i) * sliceBytes)
                .setImageSubresource(vk::ImageSubresourceLayers(vk::ImageAspectFlagBits::eColor, 0u, 0u, 1u))
                .setImageExtent({kBakeRes, kBakeRes, 1u});
            cmd.copyImageToBuffer(vk::Image(images[i]), vk::ImageLayout::eTransferSrcOptimal, readbackBuf.getBuffer(),
                                  1u, &region);
        }

        if (!cmdScope.submitAndWait()) {
            cleanupBake();
            return false;
        }

        (void)vmaInvalidateAllocation(allocator, readbackBuf.getAllocation(), 0u, totalStagingBytes);
        const auto* allFloats = static_cast<const float*>(readbackBuf.getMappedData());
        const size_t pxCount = static_cast<size_t>(kBakeRes) * kBakeRes;
        const float* mrt0 = allFloats + 0u * pxCount * 4u; // (baseColor*baseWeight, metalness)
        const float* mrt1 = allFloats + 1u * pxCount * 4u; // (tsNormal*0.5+0.5, roughness)
        const float* mrt2 = allFloats + 2u * pxCount * 4u; // (emissiveRadiance, opacity)
        const float* mrt3 = allFloats + 3u * pxCount * 4u; // (transWeight, coatRoughness, fuzzWeight, coatWeight)

        auto checkChannelStats = [&](const float* buf, uint32_t compOffset, uint32_t compCount, float& outMaxSpread,
                                     float& outMaxVal, double& outMean0) {
            float mn[4] = {1e30f, 1e30f, 1e30f, 1e30f};
            float mx[4] = {-1e30f, -1e30f, -1e30f, -1e30f};
            double sum0 = 0.0;
            for (size_t i = 0; i < pxCount; ++i) {
                const float* p = buf + i * 4u + compOffset;
                for (uint32_t c = 0u; c < compCount; ++c) {
                    const float v = std::isfinite(p[c]) ? p[c] : 0.0f;
                    mn[c] = std::min(mn[c], v);
                    mx[c] = std::max(mx[c], v);
                }
                sum0 += std::isfinite(p[0]) ? static_cast<double>(p[0]) : 0.0;
            }
            outMaxSpread = 0.0f;
            outMaxVal = 0.0f;
            for (uint32_t c = 0u; c < compCount; ++c) {
                outMaxSpread = std::max(outMaxSpread, mx[c] - mn[c]);
                outMaxVal = std::max(outMaxVal, mx[c]);
            }
            outMean0 = sum0 / static_cast<double>(pxCount);
        };

        auto packScalarRgba8 = [&](const float* buf, uint32_t comp) -> std::vector<uint8_t> {
            std::vector<uint8_t> out(pxCount * 4u);
            for (size_t i = 0; i < pxCount; ++i) {
                const float v = buf[i * 4u + comp];
                const uint8_t b =
                    static_cast<uint8_t>(std::lround(std::clamp(std::isfinite(v) ? v : 0.0f, 0.0f, 1.0f) * 255.0f));
                out[i * 4u + 0u] = b;
                out[i * 4u + 1u] = b;
                out[i * 4u + 2u] = b;
                out[i * 4u + 3u] = 255u;
            }
            return out;
        };

        const std::string keyBase = "mtlx_gpubake:" + mtlxPath + "|" + mtlxMatName + "|" + artifact.contentHashHex;
        bool uploadedAny = false;

        float spread = 0.0f, maxVal = 0.0f;
        double mean0 = 0.0;

        // 1. Base color
        checkChannelStats(mrt0, 0u, 3u, spread, maxVal, mean0);
        if (spread > 2e-3f) {
            std::vector<float> rgba(pxCount * 4u);
            for (size_t i = 0; i < pxCount; ++i) {
                rgba[i * 4u + 0u] = std::max(std::isfinite(mrt0[i * 4u + 0u]) ? mrt0[i * 4u + 0u] : 0.0f, 0.0f);
                rgba[i * 4u + 1u] = std::max(std::isfinite(mrt0[i * 4u + 1u]) ? mrt0[i * 4u + 1u] : 0.0f, 0.0f);
                rgba[i * 4u + 2u] = std::max(std::isfinite(mrt0[i * 4u + 2u]) ? mrt0[i * 4u + 2u] : 0.0f, 0.0f);
                rgba[i * 4u + 3u] = 1.0f;
            }
            TextureCreateParams tp{};
            tp.colorSpace = TextureColorSpace::Linear;
            tp.generateMipmaps = true;
            tp.debugName = "mtlx_gpubake_albedo_" + mtlxMatName;
            const uint32_t slot = m_textureManager.createTextureRGBAFloat(context, kBakeRes, kBakeRes, rgba.data(), tp,
                                                                          keyBase + "|albedo");
            if (slot != TextureManager::kInvalidSlot && slot < m_maxBindlessTextures) {
                inOutSlots.baseColorTex = static_cast<int32_t>(slot);
                inOutParams.baseColor = glm::vec3(1.0f);
                inOutParams.baseWeight = 1.0f;
                uploadedAny = true;
            }
        }

        // 2. Metalness
        checkChannelStats(mrt0, 3u, 1u, spread, maxVal, mean0);
        if (spread > 2e-3f) {
            auto rgba8 = packScalarRgba8(mrt0, 3u);
            TextureCreateParams tp{};
            tp.colorSpace = TextureColorSpace::Linear;
            tp.generateMipmaps = true;
            tp.debugName = "mtlx_gpubake_metal_" + mtlxMatName;
            const uint32_t slot =
                m_textureManager.createTextureRGBA8(context, kBakeRes, kBakeRes, rgba8.data(), tp, keyBase + "|metal");
            if (slot != TextureManager::kInvalidSlot && slot < m_maxBindlessTextures) {
                inOutSlots.metallicTex = static_cast<int32_t>(slot);
                inOutParams.baseMetalness = 1.0f;
                uploadedAny = true;
            }
        }

        // 3. Tangent-space normal
        checkChannelStats(mrt1, 0u, 3u, spread, maxVal, mean0);
        if (spread > 4e-3f) {
            std::vector<uint8_t> rgba8(pxCount * 4u);
            for (size_t i = 0; i < pxCount; ++i) {
                for (uint32_t c = 0u; c < 3u; ++c) {
                    const float v = mrt1[i * 4u + c];
                    rgba8[i * 4u + c] =
                        static_cast<uint8_t>(std::lround(std::clamp(std::isfinite(v) ? v : 0.5f, 0.0f, 1.0f) * 255.0f));
                }
                rgba8[i * 4u + 3u] = 255u;
            }
            TextureCreateParams tp{};
            tp.colorSpace = TextureColorSpace::Linear;
            tp.generateMipmaps = true;
            tp.isNormalMap = true;
            tp.debugName = "mtlx_gpubake_normal_" + mtlxMatName;
            const uint32_t slot =
                m_textureManager.createTextureRGBA8(context, kBakeRes, kBakeRes, rgba8.data(), tp, keyBase + "|normal");
            if (slot != TextureManager::kInvalidSlot && slot < m_maxBindlessTextures) {
                inOutSlots.normalTex = static_cast<int32_t>(slot);
                uploadedAny = true;
            }
        }

        // 4. Roughness
        checkChannelStats(mrt1, 3u, 1u, spread, maxVal, mean0);
        if (spread > 2e-3f) {
            auto rgba8 = packScalarRgba8(mrt1, 3u);
            TextureCreateParams tp{};
            tp.colorSpace = TextureColorSpace::Linear;
            tp.generateMipmaps = true;
            tp.debugName = "mtlx_gpubake_rough_" + mtlxMatName;
            const uint32_t slot =
                m_textureManager.createTextureRGBA8(context, kBakeRes, kBakeRes, rgba8.data(), tp, keyBase + "|rough");
            if (slot != TextureManager::kInvalidSlot && slot < m_maxBindlessTextures) {
                inOutSlots.roughnessTex = static_cast<int32_t>(slot);
                inOutParams.specularRoughness = 1.0f;
                uploadedAny = true;
            }
        }

        // 5. Emission
        checkChannelStats(mrt2, 0u, 3u, spread, maxVal, mean0);
        if (spread > 2e-3f && maxVal > 1e-4f) {
            std::vector<float> rgba(pxCount * 4u);
            for (size_t i = 0; i < pxCount; ++i) {
                rgba[i * 4u + 0u] = std::max(std::isfinite(mrt2[i * 4u + 0u]) ? mrt2[i * 4u + 0u] : 0.0f, 0.0f);
                rgba[i * 4u + 1u] = std::max(std::isfinite(mrt2[i * 4u + 1u]) ? mrt2[i * 4u + 1u] : 0.0f, 0.0f);
                rgba[i * 4u + 2u] = std::max(std::isfinite(mrt2[i * 4u + 2u]) ? mrt2[i * 4u + 2u] : 0.0f, 0.0f);
                rgba[i * 4u + 3u] = 1.0f;
            }
            TextureCreateParams tp{};
            tp.colorSpace = TextureColorSpace::Linear;
            tp.generateMipmaps = true;
            tp.debugName = "mtlx_gpubake_emissive_" + mtlxMatName;
            const uint32_t slot = m_textureManager.createTextureRGBAFloat(context, kBakeRes, kBakeRes, rgba.data(), tp,
                                                                          keyBase + "|emissive");
            if (slot != TextureManager::kInvalidSlot && slot < m_maxBindlessTextures) {
                inOutSlots.emissionTex = static_cast<int32_t>(slot);
                inOutParams.emissionColor = glm::vec3(1.0f);
                inOutParams.emissionLuminance = 100.0f; // 100 nits * 0.01 = 1.0 scene radiance multiplier
                uploadedAny = true;
            }
        }

        // 6. Opacity
        checkChannelStats(mrt2, 3u, 1u, spread, maxVal, mean0);
        if (spread > 2e-3f) {
            auto rgba8 = packScalarRgba8(mrt2, 3u);
            TextureCreateParams tp{};
            tp.colorSpace = TextureColorSpace::Linear;
            tp.generateMipmaps = true;
            tp.debugName = "mtlx_gpubake_opacity_" + mtlxMatName;
            const uint32_t slot = m_textureManager.createTextureRGBA8(context, kBakeRes, kBakeRes, rgba8.data(), tp,
                                                                      keyBase + "|opacity");
            if (slot != TextureManager::kInvalidSlot && slot < m_maxBindlessTextures) {
                inOutSlots.opacityTex = static_cast<int32_t>(slot);
                inOutParams.opacity = 1.0f;
                uploadedAny = true;
            }
        }

        // 7. Transmission weight
        checkChannelStats(mrt3, 0u, 1u, spread, maxVal, mean0);
        if (spread > 2e-3f) {
            auto rgba8 = packScalarRgba8(mrt3, 0u);
            TextureCreateParams tp{};
            tp.colorSpace = TextureColorSpace::Linear;
            tp.generateMipmaps = true;
            tp.debugName = "mtlx_gpubake_trans_" + mtlxMatName;
            const uint32_t slot =
                m_textureManager.createTextureRGBA8(context, kBakeRes, kBakeRes, rgba8.data(), tp, keyBase + "|trans");
            if (slot != TextureManager::kInvalidSlot && slot < m_maxBindlessTextures) {
                inOutSlots.transmissionTex = static_cast<int32_t>(slot);
                inOutParams.transmissionWeight = 1.0f;
                uploadedAny = true;
            }
        }

        // 8. Coat roughness & average fuzz weight
        checkChannelStats(mrt3, 1u, 1u, spread, maxVal, mean0);
        if (spread > 2e-3f) {
            auto rgba8 = packScalarRgba8(mrt3, 1u);
            TextureCreateParams tp{};
            tp.colorSpace = TextureColorSpace::Linear;
            tp.generateMipmaps = true;
            tp.debugName = "mtlx_gpubake_coatrough_" + mtlxMatName;
            const uint32_t slot = m_textureManager.createTextureRGBA8(context, kBakeRes, kBakeRes, rgba8.data(), tp,
                                                                      keyBase + "|coatrough");
            if (slot != TextureManager::kInvalidSlot && slot < m_maxBindlessTextures) {
                inOutSlots.coatRoughnessTex = static_cast<int32_t>(slot);
                inOutParams.coatRoughness = 1.0f;
                uploadedAny = true;
            }
        }
        checkChannelStats(mrt3, 2u, 1u, spread, maxVal, mean0);
        if (mean0 > 1e-3 && inOutParams.fuzzWeight <= 1e-4f) {
            inOutParams.fuzzWeight = static_cast<float>(std::clamp(mean0, 0.0, 1.0));
        }

        cleanupBake();
        if (uploadedAny) {
            SPDLOG_INFO("SceneGpuBridge: GPU UV-baked MaterialX procedural graph '{}' ({}x{}, albedo={}, metal={}, "
                        "rough={}, normal={}, emissive={}, opacity={}, trans={}, coatRough={})",
                        mtlxMatName, kBakeRes, kBakeRes, inOutSlots.baseColorTex, inOutSlots.metallicTex,
                        inOutSlots.roughnessTex, inOutSlots.normalTex, inOutSlots.emissionTex, inOutSlots.opacityTex,
                        inOutSlots.transmissionTex, inOutSlots.coatRoughnessTex);
            return true;
        }
        return false;
    } catch (const std::exception& e) {
        SPDLOG_WARN("SceneGpuBridge: GPU UV-bake exception for '{}': {} (falling back to CPU bake)", mtlxMatName,
                    e.what());
        cleanupBake();
        return false;
    }
}

bool SceneGpuBridge::bakeProceduralMaterialX(VulkanContext& context, const std::string& mtlxPath,
                                             const std::string& mtlxMatName, OpenPBRParams& inOutParams,
                                             OpenPBRTextureSlots& inOutSlots) {
    if (mtlxPath.empty() || !m_mtlxCompiler.isInitialized()) {
        return false;
    }

    // Prefer exact GPU MaterialX UV-bake shader (covers full MaterialX 1.39 stdlib); fall back cleanly to CPU bake
    if (tryGpuUvBakeMaterialX(context, mtlxPath, mtlxMatName, inOutParams, inOutSlots)) {
        return true;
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
        if (st.slots.transmissionColorTex == kUnboundTextureSlot && !st.params.transmissionColorTex.empty()) {
            st.slots.transmissionColorTex =
                loadTexSlot(st.params.transmissionColorTex, UsdTextureInfo{}, TextureColorSpace::SRGB, true);
        }
        if (st.slots.specularColorTex == kUnboundTextureSlot && !st.params.specularColorTex.empty()) {
            st.slots.specularColorTex =
                loadTexSlot(st.params.specularColorTex, UsdTextureInfo{}, TextureColorSpace::SRGB, true);
        }
        if (st.slots.iorTex == kUnboundTextureSlot && !st.params.iorTex.empty()) {
            st.slots.iorTex = loadTexSlot(st.params.iorTex, UsdTextureInfo{}, TextureColorSpace::Linear, false);
        }

        recordActiveTexSlot(st.slots.baseColorTex, udimEntries, m_activeMaterialTexSlots);
        recordActiveTexSlot(st.slots.metallicTex, udimEntries, m_activeMaterialTexSlots);
        recordActiveTexSlot(st.slots.roughnessTex, udimEntries, m_activeMaterialTexSlots);
        recordActiveTexSlot(st.slots.normalTex, udimEntries, m_activeMaterialTexSlots);
        recordActiveTexSlot(st.slots.emissionTex, udimEntries, m_activeMaterialTexSlots);
        recordActiveTexSlot(st.slots.coatRoughnessTex, udimEntries, m_activeMaterialTexSlots);
        recordActiveTexSlot(st.slots.transmissionTex, udimEntries, m_activeMaterialTexSlots);
        recordActiveTexSlot(st.slots.opacityTex, udimEntries, m_activeMaterialTexSlots);
        recordActiveTexSlot(st.slots.transmissionColorTex, udimEntries, m_activeMaterialTexSlots);
        recordActiveTexSlot(st.slots.specularColorTex, udimEntries, m_activeMaterialTexSlots);
        recordActiveTexSlot(st.slots.iorTex, udimEntries, m_activeMaterialTexSlots);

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
        if (st.opaqueFabricRoughnessFloor > 0.0f) {
            gpuMat.flags.x |= kGiMatFlagOpaqueFabric;
            gpuMat.dispersionCoatRotFabric.z = std::clamp(st.opaqueFabricRoughnessFloor, 0.45f, 1.0f);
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

    m_gpuMaterialsCpu = gpuMaterials;

    return uploadStorageBuffer(context, m_materialBuffer, gpuMaterials) &&
           uploadStorageBuffer(context, m_udimTableBuffer, udimEntries);
}

bool SceneGpuBridge::rebuildEnvCdf(VulkanContext& context, const std::vector<GpuLight>& activeLights,
                                   bool waitIdleIfChanged, bool& outBufferRecreated) {
    outBufferRecreated = false;
    int32_t domeIdx = -1;
    int32_t envSlot = -1;
    glm::vec3 domeColor(1.0f);
    float domeIntensity = 1.0f;

    for (size_t i = 0; i < activeLights.size(); ++i) {
        const uint32_t lType = static_cast<uint32_t>(std::lround(activeLights[i].positionType.w));
        if (lType == 4u) { // LIGHT_TYPE_DOME
            domeIdx = static_cast<int32_t>(i);
            envSlot = static_cast<int32_t>(std::floor(activeLights[i].extra.y + 0.5f));
            domeColor = glm::vec3(activeLights[i].colorParam);
            domeIntensity = activeLights[i].directionIntensity.w;
            break;
        }
    }

    const bool sameDome = (domeIdx == m_lastCdfDomeLightIndex) && (envSlot == m_lastCdfDomeTexSlot) &&
                          (glm::length(domeColor - m_lastCdfDomeColor) < 1e-5f) &&
                          (std::abs(domeIntensity - m_lastCdfDomeIntensity) < 1e-5f) &&
                          m_envCdfHeaderBuffer.isInitialized();
    if (sameDome) {
        return true;
    }

    if (waitIdleIfChanged) {
        context.waitIdle();
    }

    EnvCdfBuildResult res{};
    if (domeIdx >= 0) {
        if (envSlot >= 0) {
            uint32_t rbW = 0u, rbH = 0u;
            std::vector<float> rbPixels;
            if (m_textureManager.readbackTextureRgbaFloat(context, static_cast<uint32_t>(envSlot), 256u, 128u, rbW, rbH,
                                                          rbPixels)) {
                res = buildEnvCdfFromRgba32f(rbPixels.data(), rbW, rbH, 256u, 128u, domeIdx, domeColor, domeIntensity);
            }
        }
        if (!res.valid) {
            res = buildStudioDomeCdf(domeColor, domeIntensity, domeIdx, 128u, 64u);
        }
    }

    auto uploadChecked = [&](VulkanBuffer& buf, const auto& vec) -> bool {
        const vk::Buffer oldHandle = buf.getBuffer();
        const bool ok = uploadStorageBuffer(context, buf, vec);
        if (buf.getBuffer() != oldHandle) {
            outBufferRecreated = true;
        }
        return ok;
    };

    bool ok = true;
    if (res.valid) {
        std::vector<GpuEnvCdfHeader> hdrs = {res.header};
        ok = uploadChecked(m_envCdfHeaderBuffer, hdrs) && uploadChecked(m_envMarginalCdfBuffer, res.marginalCdf) &&
             uploadChecked(m_envCondCdfBuffer, res.condCdf) && uploadChecked(m_envPdfTableBuffer, res.pdfTable);
        m_envCdfWidth = res.header.width;
        m_envCdfHeight = res.header.height;
        m_envCdfActive = ok;
        if (ok) {
            SPDLOG_INFO("SceneGpuBridge: Built 2D DomeLight importance-sampling CDF ({}x{}, domeIdx={}, envSlot={})",
                        m_envCdfWidth, m_envCdfHeight, domeIdx, envSlot);
        }
    } else {
        std::vector<GpuEnvCdfHeader> hdrs(1);
        std::vector<float> dummy = {1.0f};
        ok = uploadChecked(m_envCdfHeaderBuffer, hdrs) && uploadChecked(m_envMarginalCdfBuffer, dummy) &&
             uploadChecked(m_envCondCdfBuffer, dummy) && uploadChecked(m_envPdfTableBuffer, dummy);
        m_envCdfWidth = 0u;
        m_envCdfHeight = 0u;
        m_envCdfActive = false;
    }

    m_lastCdfDomeLightIndex = domeIdx;
    m_lastCdfDomeTexSlot = envSlot;
    m_lastCdfDomeColor = domeColor;
    m_lastCdfDomeIntensity = domeIntensity;
    return ok;
}

bool SceneGpuBridge::rebuildEmissiveAliasTable(VulkanContext& context, const Scene& scene, bool& outBufferRecreated) {
    outBufferRecreated = false;
    const auto& sceneProtos = scene.getPrototypes();
    const auto& sceneInstances = scene.getInstances();

    constexpr size_t kMaxEmissiveTris = 65536u;
    std::vector<GpuEmissiveTri> emissiveTris;
    emissiveTris.reserve(1024u);

    auto bitCastF = [](uint32_t u) -> float {
        float f = 0.0f;
        std::memcpy(&f, &u, sizeof(float));
        return f;
    };

    for (const auto& dc : m_drawCommands) {
        if (dc.materialIndex >= m_gpuMaterialsCpu.size()) {
            continue;
        }
        const auto& mat = m_gpuMaterialsCpu[dc.materialIndex];
        const float nits = mat.emissionColorLuminance.a;
        const glm::vec3 emCol = glm::max(glm::vec3(mat.emissionColorLuminance), glm::vec3(0.0f));
        const glm::vec3 rad = emCol * std::max(nits, 0.0f) * 0.01f;
        const float lum = 0.2126f * rad.r + 0.7152f * rad.g + 0.0722f * rad.b;
        if (lum <= 1e-4f) {
            continue;
        }
        if (dc.prototypeId >= sceneProtos.size() || dc.instanceId >= m_gpuToSceneInstanceIdx.size()) {
            continue;
        }
        const uint32_t sceneInstIdx = m_gpuToSceneInstanceIdx[dc.instanceId];
        if (sceneInstIdx >= sceneInstances.size()) {
            continue;
        }
        const Mesh& mesh = sceneProtos[dc.prototypeId];
        const auto& verts = mesh.getVertices();
        const auto& indices = mesh.getIndices();
        const glm::mat4& model = sceneInstances[sceneInstIdx].transform;

        const uint32_t triCount = dc.indexCount / 3u;
        const uint32_t subTriBase = dc.indexOffset / 3u;
        for (uint32_t t = 0u; t < triCount; ++t) {
            if (emissiveTris.size() >= kMaxEmissiveTris) {
                break;
            }
            const uint32_t idxBase = dc.indexOffset + t * 3u;
            if (idxBase + 2u >= indices.size()) {
                break;
            }
            const uint32_t i0 = indices[idxBase + 0u];
            const uint32_t i1 = indices[idxBase + 1u];
            const uint32_t i2 = indices[idxBase + 2u];
            if (i0 >= verts.size() || i1 >= verts.size() || i2 >= verts.size()) {
                continue;
            }
            const glm::vec3 p0 = glm::vec3(model * glm::vec4(verts[i0], 1.0f));
            const glm::vec3 p1 = glm::vec3(model * glm::vec4(verts[i1], 1.0f));
            const glm::vec3 p2 = glm::vec3(model * glm::vec4(verts[i2], 1.0f));
            const float area = 0.5f * glm::length(glm::cross(p1 - p0, p2 - p0));
            if (!std::isfinite(area) || area <= 1e-8f) {
                continue;
            }
            GpuEmissiveTri et{};
            et.v0Area = glm::vec4(p0, area);
            et.v1Inst = glm::vec4(p1, bitCastF(dc.instanceId));
            et.v2Sub = glm::vec4(p2, bitCastF(dc.subMeshRefIndex));
            et.radiancePrim = glm::vec4(rad, bitCastF(subTriBase + t));
            emissiveTris.push_back(et);
        }
        if (emissiveTris.size() >= kMaxEmissiveTris) {
            break;
        }
    }

    std::vector<GpuAliasEntry> aliasEntries;
    float totalPower = 0.0f;
    if (!emissiveTris.empty()) {
        (void)buildEmissiveAliasTable(emissiveTris, aliasEntries, totalPower);
    }

    auto uploadChecked = [&](VulkanBuffer& buf, const auto& vec) -> bool {
        const vk::Buffer oldHandle = buf.getBuffer();
        const bool ok = uploadStorageBuffer(context, buf, vec);
        if (buf.getBuffer() != oldHandle) {
            outBufferRecreated = true;
        }
        return ok;
    };

    const bool ok =
        uploadChecked(m_emissiveTriBuffer, emissiveTris) && uploadChecked(m_emissiveAliasBuffer, aliasEntries);
    m_emissiveTriCount = (ok && !aliasEntries.empty()) ? static_cast<uint32_t>(emissiveTris.size()) : 0u;
    m_emissiveTotalPower = (ok && !aliasEntries.empty()) ? totalPower : 0.0f;
    if (m_emissiveTriCount > 0u) {
        SPDLOG_INFO("SceneGpuBridge: Built Emissive-Triangle Alias Table ({} triangles, totalPower={:.2f})",
                    m_emissiveTriCount, m_emissiveTotalPower);
    }
    return ok;
}

bool SceneGpuBridge::buildAndUploadLights(VulkanContext& context, const Scene& scene, bool coldUpload,
                                          uint32_t frameSlot, bool& outBufferRecreated, bool& outBindlessTextureAdded) {
    outBufferRecreated = false;
    outBindlessTextureAdded = false;

    const auto& sceneLights = scene.getLights();
    std::vector<GpuLight> gpuLights;
    gpuLights.reserve(sceneLights.size() + 2u);
    m_domeEnvTexSlot = -1;
    m_activeLightTexSlots.clear();

    const uint64_t texMutRevBefore = m_textureManager.getMutationRevision();
    bool foundDistantLight = false;
    float bestAreaLum = -1.0f;
    m_primaryLightToDir = glm::normalize(glm::vec3(0.55f, 0.78f, 0.42f));
    m_primaryLightColor = glm::vec3(3.0f, 2.88f, 2.64f);

    for (const auto& light : sceneLights) {
        if (!light.visible) {
            continue;
        }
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

    outBindlessTextureAdded = (m_textureManager.getMutationRevision() != texMutRevBefore);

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
    m_lightCount = static_cast<uint32_t>(gpuLights.size());

    if (!coldUpload && !lightsDiffer && m_lightBuffer.isInitialized()) {
        return true;
    }

    const vk::DeviceSize copyBytes =
        gpuLights.empty() ? sizeof(GpuLight) : (sizeof(GpuLight) * static_cast<vk::DeviceSize>(gpuLights.size()));
    const vk::DeviceSize allocCapBytes = std::max<vk::DeviceSize>(
        copyBytes, static_cast<vk::DeviceSize>(std::max<size_t>(gpuLights.size(), 16u)) * sizeof(GpuLight));

    if (!ensureDeviceStorageBufferCapacity(context, m_lightBuffer, coldUpload ? allocCapBytes : copyBytes,
                                           outBufferRecreated, "lightBuffer")) {
        return false;
    }

    if (coldUpload) {
        // Pre-size both persistent host staging slots on cold load so steady-state light edits never allocate
        for (uint32_t i = 0u; i < kStagingRingSize; ++i) {
            (void)ensureHostStagingBuffer(context, m_lightStagingBuffers[i], m_lightBuffer.getSize(), "lightStaging");
        }
        bool ok = false;
        if (gpuLights.empty()) {
            GpuLight zero{};
            ok = m_lightBuffer.uploadViaStaging(context, &zero, sizeof(GpuLight), 0);
        } else {
            ok = m_lightBuffer.uploadViaStaging(context, gpuLights.data(), copyBytes, 0);
        }
        if (ok) {
            m_lastUploadedLights = std::move(gpuLights);
            ++m_lightUploadCount;
        }
        return ok;
    }

    // Hot in-frame staged upload into frameSlot's system-RAM staging buffer
    const uint32_t slot = frameSlot % kStagingRingSize;
    if (!ensureHostStagingBuffer(context, m_lightStagingBuffers[slot], copyBytes, "lightStaging")) {
        return false;
    }
    if (gpuLights.empty()) {
        GpuLight zero{};
        std::memcpy(m_lightStagingBuffers[slot].getMappedData(), &zero, sizeof(GpuLight));
    } else {
        std::memcpy(m_lightStagingBuffers[slot].getMappedData(), gpuLights.data(), static_cast<size_t>(copyBytes));
    }
    (void)vmaFlushAllocation(context.getVmaAllocator(), m_lightStagingBuffers[slot].getAllocation(), 0, copyBytes);

    m_pendingUpdate.lightCopyBytes = copyBytes;
    m_pendingUpdate.hasLightUpload = true;
    m_pendingUpdate.pendingUploadedLights = std::move(gpuLights);
    return true;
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

    // Pre-size 2-slot host-RAM staging ring to total dynamic geocache bytes so playback never reallocates!
    vk::DeviceSize totalDynamicStagingBytes = 0u;
    for (const auto& gp : m_prototypes) {
        if (gp.valid && gp.isDynamicGeocache && gp.vertexCount > 0u) {
            totalDynamicStagingBytes += static_cast<vk::DeviceSize>(gp.vertexCount) * sizeof(GpuVertex);
            if (gp.prevPosBDA != 0u) {
                totalDynamicStagingBytes += static_cast<vk::DeviceSize>(gp.vertexCount) * sizeof(glm::vec4);
            }
        }
    }
    if (totalDynamicStagingBytes > 0u) {
        const vk::DeviceSize allocBytes = std::max<vk::DeviceSize>(totalDynamicStagingBytes, 64u * 1024u);
        for (uint32_t i = 0u; i < kStagingRingSize; ++i) {
            if (!ensureHostStagingBuffer(context, m_dynamicVertexStagingBuffers[i], allocBytes,
                                         "dynamicVertexStaging")) {
                return false;
            }
        }
        m_stagedNextPrevDynamicPos.reserve(m_prevDynamicPosCpu.size());
    }

    if (useRT) {
        return m_accelStructures.buildAllBLAS(context, blasInputs, dynamicPrototypes);
    }
    return true;
}

bool SceneGpuBridge::stageDynamicGeocacheVertices(VulkanContext& context, const Scene& scene,
                                                  const std::vector<uint32_t>& dirtyProtoIds, uint32_t frameSlot,
                                                  std::vector<uint8_t>& outFrameProtoHasDynamicMotion) {
    outFrameProtoHasDynamicMotion.assign(m_prototypes.size(), 0u);
    m_pendingUpdate.dynVertCopies.clear();
    m_pendingUpdate.dynPrevPosCopies.clear();
    m_pendingUpdate.dirtyDynamicBlasProtos.clear();
    m_pendingUpdate.pendingDynCommits.clear();
    m_stagedNextPrevDynamicPos.clear();

    if (dirtyProtoIds.empty()) {
        m_pendingUpdate.clearAllDynamicMotionOnCommit = true;
        m_pendingUpdate.setHasDynamicMotion = false;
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
    size_t totalPrevElems = 0u;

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
            totalPrevElems += gp.vertexCount;
        }

        slices.push_back(ds);
    }

    if (slices.empty() || totalStagingBytes == 0u) {
        m_pendingUpdate.clearAllDynamicMotionOnCommit = true;
        m_pendingUpdate.setHasDynamicMotion = false;
        return true;
    }

    const uint32_t slot = frameSlot % kStagingRingSize;
    if (!ensureHostStagingBuffer(context, m_dynamicVertexStagingBuffers[slot],
                                 std::max<vk::DeviceSize>(totalStagingBytes, 64u * 1024u), "dynamicVertexStaging")) {
        return false;
    }

    auto* mappedBytes = static_cast<uint8_t*>(m_dynamicVertexStagingBuffers[slot].getMappedData());
    if (!mappedBytes) {
        return false;
    }

    m_pendingUpdate.dynVertCopies.reserve(slices.size());
    m_pendingUpdate.dynPrevPosCopies.reserve(slices.size());
    m_pendingUpdate.dirtyDynamicBlasProtos.reserve(slices.size());
    m_pendingUpdate.pendingDynCommits.reserve(slices.size());
    m_stagedNextPrevDynamicPos.resize(totalPrevElems);
    uint32_t stagedPrevCursor = 0u;
    bool anyDynamicMotion = false;

    for (const auto& slice : slices) {
        const Mesh& mesh = sceneProtos[slice.protoId];
        const auto& verts = mesh.getVertices();
        const auto& normals = mesh.getNormals();
        const auto& tangents = mesh.getTangents();
        const auto& uvs = mesh.getUVs();
        const auto& colors = mesh.getColors();
        const auto& halfWidths = mesh.getCurveHalfWidths();

        // Stage previous-frame vec4(pos, halfWidth) from COMMITTED m_prevDynamicPosCpu without mutating it yet!
        if (slice.hasPrevCopy) {
            std::memcpy(mappedBytes + slice.prevSrcOffset, m_prevDynamicPosCpu.data() + slice.prevSliceOff,
                        static_cast<size_t>(slice.prevByteSize));
            m_pendingUpdate.dynPrevPosCopies.emplace_back(slice.prevSrcOffset, slice.prevDstOffset, slice.prevByteSize);
        }

        auto* dstVerts = reinterpret_cast<GpuVertex*>(mappedBytes + slice.vertSrcOffset);
        glm::vec4* nextPrevMirror =
            slice.hasPrevCopy ? (m_stagedNextPrevDynamicPos.data() + stagedPrevCursor) : nullptr;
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
            if (nextPrevMirror) {
                nextPrevMirror[v] = glm::vec4(pos, halfW);
            }
        }

        m_pendingUpdate.dynVertCopies.emplace_back(slice.vertSrcOffset, slice.vertDstOffset, slice.vertByteSize);
        m_pendingUpdate.dirtyDynamicBlasProtos.push_back(slice.protoId);

        PendingDynamicSliceCommit commit{};
        commit.protoId = slice.protoId;
        commit.prevSliceOff = slice.prevSliceOff;
        commit.stagedPrevOffset = stagedPrevCursor;
        commit.vertexCount = slice.vertexCount;
        commit.hasPrevCopy = slice.hasPrevCopy;
        m_pendingUpdate.pendingDynCommits.push_back(commit);

        if (slice.hasPrevCopy) {
            stagedPrevCursor += slice.vertexCount;
            outFrameProtoHasDynamicMotion[slice.protoId] = 1u;
            anyDynamicMotion = true;
        }
    }

    (void)vmaFlushAllocation(context.getVmaAllocator(), m_dynamicVertexStagingBuffers[slot].getAllocation(), 0,
                             totalStagingBytes);

    m_pendingUpdate.clearAllDynamicMotionOnCommit = !anyDynamicMotion;
    m_pendingUpdate.setHasDynamicMotion = anyDynamicMotion;
    return true;
}

bool SceneGpuBridge::buildAndUploadInstancesAndTLAS(VulkanContext& context, const Scene& scene, bool coldUpload,
                                                    bool fallbackGeomRebuilt, uint32_t frameSlot,
                                                    const std::vector<uint8_t>* frameProtoHasDynamicMotion,
                                                    bool& outDescriptorsDirty) {
    outDescriptorsDirty = false;
    const auto& instances = scene.getInstances();
    const auto& meshes = scene.getMeshes();

    std::vector<GpuInstanceData> gpuInstances;
    std::vector<GpuSubMeshRef> gpuSubMeshRefs;
    std::vector<TlasInstanceInput> tlasInputs;
    std::vector<uint32_t> newGpuToSceneInstanceIdx;
    m_drawCommands.clear();
    m_sceneToGpuInstanceIdx.assign(instances.size(), UINT32_MAX);

    gpuInstances.reserve(instances.size());
    tlasInputs.reserve(instances.size());
    newGpuToSceneInstanceIdx.reserve(instances.size());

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
        const size_t pid = static_cast<size_t>(inst.prototypeId);
        const GpuPrototypeMesh& proto = m_prototypes[pid];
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
        const bool protoHasDynMotion = (frameProtoHasDynamicMotion && pid < frameProtoHasDynamicMotion->size())
                                           ? ((*frameProtoHasDynamicMotion)[pid] != 0u)
                                           : proto.hasDynamicMotion;
        glm::uvec4 prevVertMeta(0u, 0u, proto.mergedVertexOffset, proto.vertexCount);
        if (protoHasDynMotion && proto.prevPosBDA != 0u) {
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
        newGpuToSceneInstanceIdx.push_back(static_cast<uint32_t>(i));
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

    const bool instanceMappingChanged = (newGpuToSceneInstanceIdx != m_gpuToSceneInstanceIdx);
    const bool instanceMappingDiffersFromGpu = (newGpuToSceneInstanceIdx != m_committedGpuToSceneInstanceIdx);
    m_gpuToSceneInstanceIdx = std::move(newGpuToSceneInstanceIdx);
    if (instanceMappingChanged || coldUpload) {
        ++m_instanceMappingRevision;
    }

    m_instanceCount = static_cast<uint32_t>(gpuInstances.size());
    m_totalTriangleCount = 0u;
    for (const auto& dc : m_drawCommands) {
        m_totalTriangleCount += static_cast<uint64_t>(dc.indexCount / 3u);
    }

    const vk::DeviceSize instCopyBytes =
        gpuInstances.empty() ? sizeof(GpuInstanceData)
                             : (sizeof(GpuInstanceData) * static_cast<vk::DeviceSize>(gpuInstances.size()));
    const vk::DeviceSize subRefCopyBytes =
        gpuSubMeshRefs.empty() ? sizeof(GpuSubMeshRef)
                               : (sizeof(GpuSubMeshRef) * static_cast<vk::DeviceSize>(gpuSubMeshRefs.size()));

    const bool needSubMeshRefUpload = coldUpload || fallbackGeomRebuilt || instanceMappingDiffersFromGpu ||
                                      (gpuSubMeshRefs.size() != m_lastUploadedSubMeshRefCount) ||
                                      !m_subMeshRefBuffer.isInitialized();

    if (coldUpload) {
        m_hasTransformMotion = anyTransformMotion;
        m_gpuInstancesCpu = gpuInstances;
        m_stagedGpuInstancesCpu = gpuInstances;
        m_committedGpuToSceneInstanceIdx = m_gpuToSceneInstanceIdx;

        bool instRecreated = false;
        bool subRecreated = false;
        const vk::DeviceSize instCap = std::max<vk::DeviceSize>(
            instCopyBytes,
            static_cast<vk::DeviceSize>(std::max<size_t>(gpuInstances.size(), 64u)) * sizeof(GpuInstanceData));
        const vk::DeviceSize subCap = std::max<vk::DeviceSize>(
            subRefCopyBytes,
            static_cast<vk::DeviceSize>(std::max<size_t>(gpuSubMeshRefs.size(), 64u)) * sizeof(GpuSubMeshRef));
        if (!ensureDeviceStorageBufferCapacity(context, m_instanceBuffer, instCap, instRecreated, "instanceBuffer") ||
            !ensureDeviceStorageBufferCapacity(context, m_subMeshRefBuffer, subCap, subRecreated, "subMeshRefBuffer")) {
            return false;
        }
        if (instRecreated || subRecreated) {
            outDescriptorsDirty = true;
        }

        // Pre-size both staging ring slots on cold load so steady-state frames incur 0 VMA allocations
        for (uint32_t i = 0u; i < kStagingRingSize; ++i) {
            (void)ensureHostStagingBuffer(context, m_instanceStagingBuffers[i], m_instanceBuffer.getSize(),
                                          "instanceStaging");
            (void)ensureHostStagingBuffer(context, m_subMeshRefStagingBuffers[i], m_subMeshRefBuffer.getSize(),
                                          "subMeshRefStaging");
        }

        bool okInst = false;
        if (gpuInstances.empty()) {
            GpuInstanceData zero{};
            okInst = m_instanceBuffer.uploadViaStaging(context, &zero, sizeof(GpuInstanceData), 0);
        } else {
            okInst = m_instanceBuffer.uploadViaStaging(context, gpuInstances.data(), instCopyBytes, 0);
        }
        bool okSub = false;
        if (gpuSubMeshRefs.empty()) {
            GpuSubMeshRef zero{};
            okSub = m_subMeshRefBuffer.uploadViaStaging(context, &zero, sizeof(GpuSubMeshRef), 0);
        } else {
            okSub = m_subMeshRefBuffer.uploadViaStaging(context, gpuSubMeshRefs.data(), subRefCopyBytes, 0);
        }
        if (!okInst || !okSub) {
            return false;
        }
        m_lastUploadedSubMeshRefCount = static_cast<uint32_t>(gpuSubMeshRefs.size());

        if (m_accelStructures.isRayTracingActive()) {
            ++m_tlasBuildCount;
            if (!m_accelStructures.buildTLAS(context, tlasInputs)) {
                return false;
            }
            outDescriptorsDirty = true;
        }
        return true;
    }

    // Hot in-frame staged path (0 waitIdle / 0 single-time submits unless buffer/TLAS capacity grows)
    const uint32_t slot = frameSlot % kStagingRingSize;
    m_stagedGpuInstancesCpu = std::move(gpuInstances);
    m_pendingUpdate.nextHasTransformMotion = anyTransformMotion;
    m_pendingUpdate.hasInstanceMappingUpdate = true;

    if (!m_stagedGpuInstancesCpu.empty()) {
        bool instRecreated = false;
        if (!ensureDeviceStorageBufferCapacity(context, m_instanceBuffer, instCopyBytes, instRecreated,
                                               "instanceBuffer")) {
            return false;
        }
        if (instRecreated) {
            outDescriptorsDirty = true;
        }
        if (!ensureHostStagingBuffer(context, m_instanceStagingBuffers[slot], instCopyBytes, "instanceStaging")) {
            return false;
        }
        std::memcpy(m_instanceStagingBuffers[slot].getMappedData(), m_stagedGpuInstancesCpu.data(),
                    static_cast<size_t>(instCopyBytes));
        (void)vmaFlushAllocation(context.getVmaAllocator(), m_instanceStagingBuffers[slot].getAllocation(), 0,
                                 instCopyBytes);
        m_pendingUpdate.instanceCopyBytes = instCopyBytes;
    } else {
        m_pendingUpdate.instanceCopyBytes = 0u;
    }

    if (needSubMeshRefUpload) {
        bool subRecreated = false;
        if (!ensureDeviceStorageBufferCapacity(context, m_subMeshRefBuffer, subRefCopyBytes, subRecreated,
                                               "subMeshRefBuffer")) {
            return false;
        }
        if (subRecreated) {
            outDescriptorsDirty = true;
        }
        if (!ensureHostStagingBuffer(context, m_subMeshRefStagingBuffers[slot], subRefCopyBytes, "subMeshRefStaging")) {
            return false;
        }
        if (gpuSubMeshRefs.empty()) {
            GpuSubMeshRef zero{};
            std::memcpy(m_subMeshRefStagingBuffers[slot].getMappedData(), &zero, sizeof(GpuSubMeshRef));
        } else {
            std::memcpy(m_subMeshRefStagingBuffers[slot].getMappedData(), gpuSubMeshRefs.data(),
                        static_cast<size_t>(subRefCopyBytes));
        }
        (void)vmaFlushAllocation(context.getVmaAllocator(), m_subMeshRefStagingBuffers[slot].getAllocation(), 0,
                                 subRefCopyBytes);
        m_pendingUpdate.subMeshRefCopyBytes = subRefCopyBytes;
        m_pendingUpdate.subMeshRefCountToCommit = static_cast<uint32_t>(gpuSubMeshRefs.size());
    } else {
        m_pendingUpdate.subMeshRefCopyBytes = 0u;
    }

    if (m_accelStructures.isRayTracingActive()) {
        bool needsColdTlas = false;
        if (!m_accelStructures.stageTLASUpdate(context, tlasInputs, slot, needsColdTlas)) {
            return false;
        }
        if (needsColdTlas) {
            context.waitIdle();
            if (tlasInputs.empty()) {
                m_accelStructures.destroyTLAS(context);
                outDescriptorsDirty = true;
            } else {
                ++m_tlasBuildCount;
                if (!m_accelStructures.buildTLAS(context, tlasInputs)) {
                    return false;
                }
                outDescriptorsDirty = true;
            }
            m_pendingUpdate.hasTlasInstanceCopy = false;
            m_pendingUpdate.needsTlasBuild = false;
            m_pendingUpdate.incrementBridgeTlasBuildCount = false;
        } else if (!tlasInputs.empty() && m_accelStructures.hasValidTLAS()) {
            m_pendingUpdate.hasTlasInstanceCopy = true;
            m_pendingUpdate.needsTlasBuild = true;
            m_pendingUpdate.incrementBridgeTlasBuildCount = true;
        }
    }

    return true;
}

bool SceneGpuBridge::stageRestingMotionFlush(VulkanContext& context, uint32_t frameSlot, bool& outBufferRecreated) {
    outBufferRecreated = false;
    m_stagedGpuInstancesCpu = m_gpuInstancesCpu;
    for (auto& gi : m_stagedGpuInstancesCpu) {
        gi.prevModel = gi.model;
        gi.prevVertMeta.x = 0u;
        gi.prevVertMeta.y = 0u;
    }

    m_pendingUpdate.isRestingMotionFlush = true;
    m_pendingUpdate.clearAllDynamicMotionOnCommit = true;
    m_pendingUpdate.nextHasTransformMotion = false;
    m_pendingUpdate.hasTlasInstanceCopy = false;
    m_pendingUpdate.needsTlasBuild = false;
    m_pendingUpdate.incrementBridgeTlasBuildCount = false;

    if (m_stagedGpuInstancesCpu.empty()) {
        m_pendingUpdate.instanceCopyBytes = 0u;
        return true;
    }

    const vk::DeviceSize copyBytes =
        sizeof(GpuInstanceData) * static_cast<vk::DeviceSize>(m_stagedGpuInstancesCpu.size());
    if (!ensureDeviceStorageBufferCapacity(context, m_instanceBuffer, copyBytes, outBufferRecreated,
                                           "instanceBuffer")) {
        return false;
    }
    const uint32_t slot = frameSlot % kStagingRingSize;
    if (!ensureHostStagingBuffer(context, m_instanceStagingBuffers[slot], copyBytes, "instanceStaging")) {
        return false;
    }
    std::memcpy(m_instanceStagingBuffers[slot].getMappedData(), m_stagedGpuInstancesCpu.data(),
                static_cast<size_t>(copyBytes));
    (void)vmaFlushAllocation(context.getVmaAllocator(), m_instanceStagingBuffers[slot].getAllocation(), 0, copyBytes);
    m_pendingUpdate.instanceCopyBytes = copyBytes;
    return true;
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
